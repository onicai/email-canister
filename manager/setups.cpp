#include "setups.h"

#include <algorithm>
#include <set>
#include <string_view>

#include "candid_serialize.h"
#include "database.h"
#include "ic_api.h"
#include "jobs.h"
#include "rollout.h"
#include "rules.h"
#include "sha256.h"

using database::k_second_ns;
using database::log;
using database::now;
using database::number;
using database::Query;
using database::run;

namespace {

const size_t k_max_addresses = 10; // the webmail's own limit

void require(bool ok, const std::string &refused) {
  if (!ok) IC_API::trap(refused);
}

// A lower-case name of at least two labels, as mail.example.com. The programs
// check it again when they are installed.
bool is_domain(std::string_view name) {
  if (name.size() > 253) return false;
  for (size_t labels = 1;; ++labels) {
    const size_t dot = name.find('.');
    const std::string_view label = name.substr(0, dot);
    if (label.empty() || label.size() > 63 || label.front() == '-' ||
        label.back() == '-')
      return false;
    bool letter = false;
    for (const char c : label) {
      const bool small = c >= 'a' && c <= 'z';
      if (!small && !(c >= '0' && c <= '9') && c != '-') return false;
      letter = letter || small;
    }
    if (dot == std::string_view::npos) return labels > 1 && letter;
    name.remove_prefix(dot + 1);
  }
}

// All of a request in one text. No part of it can hold a line's end.
std::string text_of(const setups::Setup &s) {
  std::string text = s.backend + "\n" + s.webmail + "\n" + s.domain + "\n" +
                     s.website + "\n" + s.mail_domain + "\n" +
                     sha256_hex(s.claim_hash.data(), s.claim_hash.size());
  for (const std::string &address : s.addresses)
    text += "\n" + address;
  return text;
}

void require_valid(const setups::Setup &s, const std::string &self) {
  require(is_domain(s.mail_domain), "give a mail domain like example.com");
  require(s.claim_hash.size() == 32,
          "claim_hash is the SHA-256 of the link's code, 32 bytes");
  require(s.addresses.size() <= k_max_addresses, "at most 10 addresses");
  std::set<std::string> known;
  for (const std::string &address : s.addresses) {
    require(is_domain(address) && address.ends_with("." + s.mail_domain),
            "an address is a name under the mail domain");
    require(known.insert(address).second, "an address is given twice");
  }
  if (!s.domain.empty())
    require(s.website.starts_with("https://") &&
                is_domain(std::string_view(s.website).substr(8)) &&
                s.website.substr(8) != s.mail_domain,
            "give a website like https://www.example.com");
  std::set<std::string> named;
  for (const std::string &canister : {s.backend, s.webmail, s.domain}) {
    if (canister.empty()) continue;
    require(canister != self && canister != s.creator &&
                canister.ends_with("-cai"),
            canister + " is no new canister");
    require(named.insert(canister).second, canister + " is named twice");
    // Its history says the same later, but this costs nothing
    require(number("SELECT (SELECT count(*) FROM parts WHERE canister = ?1) + "
                   "(SELECT count(*) FROM deployments WHERE canister = ?1) + "
                   "(SELECT count(*) FROM job_parts WHERE target = ?1)",
                   canister) == 0,
            canister + " is known to the manager already");
  }
}

std::string state_of(int64_t id) {
  Query row("SELECT step FROM jobs WHERE kind = 'setup' AND of = ?", id);
  require(row.next(), "no such setup");
  return row.text(0);
}

} // namespace

namespace setups {

std::string request(const Setup &setup, const std::string &self, bool can_pay) {
  const std::string text = text_of(setup);
  {
    Query row("SELECT id, request FROM setups WHERE creator = ? AND number = ?",
              setup.creator, setup.number);
    if (row.next()) {
      require(row.text(1) == text, "this number was for another deployment");
      return state_of(row.integer(0));
    }
  }
  require_valid(setup, self);
  const std::optional<rollout::Release> release = rollout::proven();
  if (!release)
    IC_API::trap("no release has passed the checks of both groups yet");
  require(can_pay, "the manager has too few cycles itself");
  // Also those that failed, or somebody could go on for ever
  require(number("SELECT count(*) FROM setups WHERE created_ns > ?",
                 now() - 86'400 * k_second_ns) <
              static_cast<int64_t>(rules::present().new_per_day),
          "the limit of new deployments a day is reached");
  std::string addresses;
  for (const std::string &address : setup.addresses)
    addresses += address + " ";
  run("INSERT INTO setups(creator, number, request, backend, webmail, domain, "
      "website, mail_domain, addresses, claim_hash, created_ns) "
      "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
      setup.creator, setup.number, text, setup.backend, setup.webmail,
      setup.domain, setup.website, setup.mail_domain, addresses,
      setup.claim_hash, now());
  jobs::Job job;
  job.kind = jobs::k_setup;
  job.canister = setup.backend;
  job.version = release->version;
  job.sha256 = release->sha256;
  job.webmail_sha256 = release->webmail_sha256;
  job.proposal = release->proposal;
  job.of = db::last_insert_id(database::connection());
  const jobs::Job added = jobs::add(job);
  // Not the domain: the log is public
  log(setup.creator, "asked for a new deployment, " + setup.backend +
                         ", with release " + release->version);
  return added.step;
}

std::optional<Setup> of(int64_t id) {
  Query row("SELECT creator, number, backend, webmail, domain, website, "
            "mail_domain, addresses, claim_hash FROM setups WHERE id = ?",
            id);
  if (!row.next()) return std::nullopt;
  Setup setup;
  setup.creator = row.text(0);
  setup.number = row.integer(1);
  setup.backend = row.text(2);
  setup.webmail = row.text(3);
  setup.domain = row.text(4);
  setup.website = row.text(5);
  setup.mail_domain = row.text(6);
  const std::string addresses = row.text(7);
  for (size_t at = 0; at < addresses.size();) {
    const size_t end = addresses.find(' ', at);
    setup.addresses.push_back(addresses.substr(at, end - at));
    at = end + 1;
  }
  setup.claim_hash = row.blob(8);
  return setup;
}

bool holds(const std::string &canister) {
  return number("SELECT count(*) FROM job_parts p JOIN jobs j ON j.id = p.job "
                "WHERE j.kind = 'setup' AND j.ended_ns = 0 AND p.target = ?",
                canister) != 0;
}

std::vector<uint8_t> argument(const Setup &setup, int64_t part) {
  CandidTypeRecord r;
  if (part == jobs::k_backend) {
    r.append("domain", CandidTypeText{setup.mail_domain});
    r.append("claim_hash", CandidTypeVecNat8{setup.claim_hash});
    r.append("managed", CandidTypeOptBool{std::optional<bool>{true}});
    r.append("bridge", CandidTypeOptPrincipal{std::optional<std::string>{}});
  } else {
    r.append("backend", CandidTypePrincipal{setup.backend});
#ifdef MANAGER_TEST_HOOKS
    r.append("network", CandidTypeText{std::string("local")});
#else
    r.append("network", CandidTypeText{std::string("ic")});
#endif
    if (part == jobs::k_domain) {
      // Only its controllers change it
      r.append("domains",
               CandidTypeVecText{std::vector<std::string>{setup.mail_domain}});
      r.append("mail_domain", CandidTypeOptText{std::optional<std::string>{}});
      r.append("shows",
               CandidTypeVariant{"website", CandidTypeText{setup.website}});
    } else {
      r.append("domains", CandidTypeVecText{setup.addresses});
      r.append("mail_domain", CandidTypeOptText{std::optional<std::string>{
                                  setup.mail_domain}});
      // Plain, until the deployment's admin gives it a look
      const auto texts = [](std::initializer_list<const char *> names) {
        CandidTypeRecord item;
        for (const char *name : names)
          item.append(name, CandidTypeText{std::string()});
        return item;
      };
      const std::vector<CandidType> none;
      CandidTypeRecord file = texts({"name"});
      file.append("content", CandidTypeVecNat8{std::vector<uint8_t>{}});
      CandidTypeRecord look;
      look.append("name", CandidTypeText{setup.mail_domain});
      look.append("label", CandidTypeText{std::string("Mail")});
      look.append("tagline", CandidTypeText{std::string()});
      look.append("dark", CandidTypeBool{true});
      look.append("roles",
                  CandidTypeVecOf(texts({"name", "light", "dark"}), none));
      look.append("families", CandidTypeVecOf(texts({"name", "fonts"}), none));
      look.append(
          "fonts",
          CandidTypeVecOf(texts({"family", "file", "weight", "style"}), none));
      look.append("icons", CandidTypeVecOf(texts({"file", "sizes"}), none));
      look.append("files", CandidTypeVecOf(file, none));
      look.append("apple_touch",
                  CandidTypeOptText{std::optional<std::string>{}});
      r.append("shows", CandidTypeVariant{"webmail", look});
    }
  }
  CandidArgs args;
  args.append(r);
  return CandidSerialize(args).get_B().vec_uint8_t();
}

} // namespace setups
