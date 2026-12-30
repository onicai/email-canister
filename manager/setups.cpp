#include "setups.h"

#include <optional>
#include <set>

#include "candid_serialize.h"
#include "database.h"
#include "ic_api.h"
#include "jobs.h"
#include "rollout.h"
#include "rules.h"
#include "texts.h"

using database::k_second_ns;
using database::log;
using database::now;
using database::number;
using database::Query;
using database::require;
using database::run;

namespace {

void require_valid(const setups::Setup &s, const std::string &self) {
  const std::string wrong = texts::wrong_with(s.mail_domain);
  require(wrong.empty(), wrong);
  std::set<std::string> named;
  for (const std::string &canister : {s.backend, s.webmail, s.domain}) {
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

// The setup's row, and its last job
struct Known {
  int64_t id{0};
  int64_t attempt{0};
  std::string step;
  int64_t ended_ns{0};
};
std::optional<Known> known(const std::string &creator, int64_t setup_number) {
  Query row("SELECT s.id, s.attempt, j.step, j.ended_ns FROM setups s "
            "JOIN jobs j ON "
            "j.kind = 'setup' AND j.of = s.id WHERE s.creator = ? AND "
            "s.number = ? ORDER BY j.id DESC LIMIT 1",
            creator, setup_number);
  if (!row.next()) return std::nullopt;
  return Known{row.integer(0), row.integer(1), row.text(2), row.integer(3)};
}

} // namespace

namespace setups {

std::string request(const Setup &setup, int64_t attempt,
                    const std::string &self, bool can_pay) {
  int64_t id = 0;
  if (const std::optional<Known> before = known(setup.creator, setup.number)) {
    require(of(before->id) == setup, "this number was for another deployment");
    // An earlier attempt cannot come back
    require(attempt >= before->attempt, "a later attempt was asked for");
    if (attempt == before->attempt || before->step == "done")
      return before->step;
    require(before->ended_ns != 0, "the attempt before has not ended yet");
    // People can be handing back what was left of it. One that they gave
    // another deployment fails this attempt later: that does not pass.
    require(number("SELECT count(*) FROM jobs WHERE kind = 'hand_back' AND "
                   "ended_ns = 0 AND canister IN (?, ?, ?)",
                   setup.backend, setup.webmail, setup.domain) == 0,
            "one of its canisters is being handed back");
    id = before->id;
  } else {
    require_valid(setup, self);
  }
  const std::optional<rollout::Release> release = rollout::proven();
  if (!release)
    IC_API::trap("no release has passed the checks of both groups yet");
  require(can_pay, "the manager has too few cycles itself");
  // Each attempt, also those that failed, or somebody could go on for ever
  require(number("SELECT count(*) FROM jobs WHERE kind = 'setup' AND "
                 "created_ns > ?",
                 now() - 86'400 * k_second_ns) <
              static_cast<int64_t>(rules::present().new_per_day),
          "the limit of new deployments a day is reached");
  if (id == 0) {
    run("INSERT INTO setups(creator, number, attempt, backend, webmail, "
        "domain, mail_domain) VALUES(?, ?, ?, ?, ?, ?, ?)",
        setup.creator, setup.number, attempt, setup.backend, setup.webmail,
        setup.domain, setup.mail_domain);
    id = db::last_insert_id(database::connection());
  } else {
    run("UPDATE setups SET attempt = ? WHERE id = ?", attempt, id);
  }
  jobs::Job job;
  job.kind = jobs::k_setup;
  job.canister = setup.backend;
  job.version = release->version;
  job.sha256 = release->sha256;
  job.webmail_sha256 = release->webmail_sha256;
  job.proposal = release->proposal;
  job.of = id;
  const jobs::Job added = jobs::add(job);
  // Not the domain: the log is public
  log(setup.creator, "asked for a new deployment, " + setup.backend +
                         ", with release " + release->version + ", attempt " +
                         std::to_string(attempt));
  return added.step;
}

std::string backend_of(const std::string &creator, int64_t setup_number) {
  const std::optional<Known> found = known(creator, setup_number);
  require(found && found->step == "done",
          "there is no such deployment, or it is not set up yet");
  const std::string backend = of(found->id).backend;
  // The very deployment that the setup made, in the same moment: one that was
  // added again since can be somebody else's by now
  require(number("SELECT count(*) FROM deployments WHERE canister = ? AND "
                 "ended_ns = 0 AND added_ns = ?",
                 backend, found->ended_ns) != 0,
          "the deployment is no longer under the manager, or was added again");
  return backend;
}

Setup of(int64_t id) {
  Query row("SELECT creator, number, backend, webmail, domain, "
            "mail_domain FROM setups WHERE id = ?",
            id);
  require(row.next(), "the setup has no request");
  Setup setup;
  setup.creator = row.text(0);
  setup.number = row.integer(1);
  setup.backend = row.text(2);
  setup.webmail = row.text(3);
  setup.domain = row.text(4);
  setup.mail_domain = row.text(5);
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
    // No link yet: new_link gives it one, when somebody is about to use it
    r.append("claim_hash", CandidTypeVecNat8{std::vector<uint8_t>{}});
    r.append("managed", CandidTypeOptBool{std::optional<bool>{true}});
    const rules::Settings settings = rules::present();
    r.append("bridge", CandidTypeOptPrincipal{settings.sender});
    r.append("payer", CandidTypeOptPrincipal{settings.payer});
    r.append("excess_to", CandidTypeOptPrincipal{settings.excess_to});
    // For the checks of its own names
    r.append("webmail",
             CandidTypeOptPrincipal{std::optional<std::string>{setup.webmail}});
    r.append("domain_canister",
             CandidTypeOptPrincipal{std::optional<std::string>{setup.domain}});
  } else {
    r.append("backend", CandidTypePrincipal{setup.backend});
#ifdef MANAGER_TEST_HOOKS
    r.append("network", CandidTypeText{std::string("local")});
#else
    r.append("network", CandidTypeText{std::string("ic")});
#endif
    // The backend may change the look, and the website
    r.append("mail_domain",
             CandidTypeOptText{std::optional<std::string>{setup.mail_domain}});
    if (part == jobs::k_domain) {
      r.append("domains",
               CandidTypeVecText{std::vector<std::string>{setup.mail_domain}});
      // Without a website yet
      r.append("shows",
               CandidTypeVariant{"website", CandidTypeText{std::string()}});
    } else {
      // Every webmail's address. Until its DNS records are there, the webmail
      // works at the canister's own, with the same users.
      r.append("domains", CandidTypeVecText{std::vector<std::string>{
                              "mail." + setup.mail_domain}});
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
