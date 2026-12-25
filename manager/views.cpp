// What everyone can read. Approvers and operators see all of it. For others, the
// deployments have no ids, and texts that people or canisters wrote are shown
// without anything that looks like an id, a domain or a mail address. That is no
// secrecy: the IC's public dashboards list canisters by their controller.

#include <algorithm>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "api.h"
#include "database.h"
#include "ic_api.h"
#include "jobs.h"
#include "rollout.h"
#include "rules.h"
#include "version.h"

using database::Query;

namespace {

const uint64_t k_max_page = 100;

CandidTypeNat64 nat64(int64_t value) {
  return CandidTypeNat64{static_cast<uint64_t>(value)};
}

// 0 is none
CandidTypeOptNat64 opt_time(int64_t ns) {
  std::optional<uint64_t> value;
  if (ns != 0) value = static_cast<uint64_t>(ns);
  return CandidTypeOptNat64{value};
}

// A piece of a character that is not ASCII
bool is_wide(char c) { return static_cast<unsigned char>(c) > 127; }

bool is_letter(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

// Whether the word can be a principal, or a piece of one that was cut off: two
// groups of five characters, or one with more after it
bool like_principal(const std::string &word) {
  size_t fives = 0; // in a row
  size_t groups = 0;
  for (size_t at = 0; at <= word.size();) {
    const size_t end = std::min(word.find('-', at), word.size());
    fives = end - at == 5 ? fives + 1 : 0;
    ++groups;
    if (fives == 2 || (fives == 1 && groups == 1 && end < word.size()))
      return true;
    at = end + 1;
  }
  return false;
}

// Whether it can be a snapshot's id: it has the canister's in it. A wasm's hash
// has 64 digits, and is public.
bool like_snapshot(const std::string &word) {
  return word.size() >= 20 && word.size() != 64 &&
         word.find_first_not_of("0123456789abcdef") == std::string::npos;
}

// Whether it can be a domain or a mail address: it ends in letters after a dot
bool like_domain(const std::string &word) {
  const size_t dot = word.rfind('.');
  return word.find('@') != std::string::npos ||
         (dot != std::string::npos && word.size() - dot > 2 &&
          std::any_of(word.begin() + static_cast<std::ptrdiff_t>(dot),
                      word.end(),
                      [](char c) { return is_letter(c) || is_wide(c); }));
}

// Who reads, and so what they see of a text
struct Reader {
  bool all{false};
  std::set<std::string> named; // who acts under the manager: they are public

  std::string text(const std::string &text) const {
    return all ? text : hidden(text);
  }

private:
  std::string hidden(const std::string &text) const;
};

Reader reader_of(IC_API &ic_api) {
  Reader reader;
  reader.all = rules::is_member(ic_api.get_caller().get_text());
  if (reader.all) return reader;
  // By any settings, as the log has them all
  Query row("SELECT principal FROM approvers UNION SELECT principal FROM "
            "operators UNION SELECT creator FROM settings");
  while (row.next())
    reader.named.insert(row.text(0));
  return reader;
}

std::string Reader::hidden(const std::string &text) const {
  const auto in_word = [](char c) {
    return is_letter(c) || (c >= '0' && c <= '9') ||
           std::string("-._@+").find(c) != std::string::npos;
  };
  std::string out;
  for (size_t at = 0; at < text.size();) {
    // A domain can also have letters that are not ASCII
    size_t end = at;
    while (end < text.size() && (in_word(text[end]) || is_wide(text[end])))
      ++end;
    while (end > at && (text[end - 1] == '.' || text[end - 1] == '-'))
      --end;
    if (like_domain(text.substr(at, end - at))) {
      out += "(hidden)";
      at = end;
      continue;
    }
    end = at;
    while (end < text.size() && in_word(text[end]))
      ++end;
    if (end == at) {
      out += text[at++];
      continue;
    }
    std::string word = text.substr(at, end - at);
    at = end;
    std::string after; // the end of a sentence is no part of it
    while (!word.empty() && (word.back() == '.' || word.back() == '-')) {
      after.insert(after.begin(), word.back());
      word.pop_back();
    }
    const bool hide =
        like_domain(word) || like_snapshot(word) ||
        (word != "aaaaa-aa" && like_principal(word) && !named.contains(word));
    out += (hide ? "(hidden)" : word) + after;
  }
  return out;
}

struct Page {
  int64_t before{INT64_MAX};
  int64_t limit{0};
};

Page read_page(IC_API &ic_api) {
  std::optional<uint64_t> before;
  uint64_t limit = 0;
  CandidTypeRecord in;
  in.append("before", CandidTypeOptNat64{&before});
  in.append("limit", CandidTypeNat64{&limit});
  ic_api.from_wire(in);
  Page page;
  if (before)
    page.before = static_cast<int64_t>(
        std::min(*before, static_cast<uint64_t>(INT64_MAX)));
  page.limit = static_cast<int64_t>(std::min(limit, k_max_page));
  return page;
}

CandidTypeRecord level_value(const rules::Level &level) {
  CandidTypeRecord r;
  r.append("approvals", CandidTypeNat64{level.approvals});
  r.append("wait_seconds", CandidTypeNat64{level.wait_seconds});
  return r;
}

CandidTypeRecord settings_value(const rules::Settings &s) {
  CandidTypeRecord r;
  r.append("approvers", CandidTypeVecPrincipal{s.approvers});
  r.append("group_1", CandidTypeVecPrincipal{s.first});
  r.append("group_2", CandidTypeVecPrincipal{s.second});
  r.append("routine", level_value(s.routine));
  r.append("release", level_value(s.release));
  r.append("urgent", level_value(s.urgent));
  r.append("restore", level_value(s.restore));
  r.append("settings", level_value(s.settings));
  r.append("expire_seconds", CandidTypeNat64{s.expire_seconds});
  r.append("hold_seconds", CandidTypeNat64{s.hold_seconds});
  r.append("look_again_seconds", CandidTypeNat64{s.look_again_seconds});
  r.append("keep_seconds", CandidTypeNat64{s.keep_seconds});
  r.append("operators", CandidTypeVecPrincipal{s.operators});
  r.append("creator", CandidTypeOptPrincipal{s.creator});
  r.append("new_per_day", CandidTypeNat64{s.new_per_day});
  return r;
}

struct Proposal {
  int64_t id{0};
  std::string text;
  std::string hash;
  std::string proposed_by{"aaaaa-aa"};
  int64_t created_ns{0};
  std::vector<std::string> approvals;
  uint64_t needed{0};
  int64_t due_ns{0};
  std::string state;
  int64_t ended_ns{0};
};

CandidType proposal_value(const Proposal &p) {
  CandidTypeRecord r;
  r.append("id", nat64(p.id));
  r.append("text", CandidTypeText{p.text});
  r.append("hash", CandidTypeText{p.hash});
  r.append("proposed_by", CandidTypePrincipal{p.proposed_by});
  r.append("created_ns", nat64(p.created_ns));
  r.append("approvals", CandidTypeVecPrincipal{p.approvals});
  r.append("needed", CandidTypeNat64{p.needed});
  r.append("due_ns", opt_time(p.due_ns));
  r.append("state", CandidTypeText{p.state});
  r.append("ended_ns", opt_time(p.ended_ns));
  return r;
}

CandidType release_value(const rollout::Release &release, int64_t size,
                         int64_t webmail_size, int64_t approved_ns) {
  CandidTypeRecord r;
  r.append("version", CandidTypeText{release.version});
  r.append("backend_sha256", CandidTypeText{release.sha256});
  r.append("backend_size", nat64(size));
  r.append("webmail_sha256", CandidTypeText{release.webmail_sha256});
  r.append("webmail_size", nat64(webmail_size));
  r.append("proposal", nat64(release.proposal));
  r.append("approved_ns", opt_time(approved_ns));
  return r;
}

CandidType part_value(int64_t part, const std::string &canister,
                      int64_t reserve) {
  CandidTypeRecord r;
  r.append("part", CandidTypeText{jobs::name_of_part(part)});
  r.append("canister", CandidTypePrincipal{canister});
  r.append("lowered_from_seconds", opt_time(reserve));
  return r;
}

CandidType deployment_value(const std::string &canister, int64_t added_ns,
                            int64_t group, int64_t ended_ns,
                            const std::string &passed) {
  std::vector<CandidType> parts;
  Query row("SELECT part, canister, reserve FROM parts WHERE deployment = ? "
            "ORDER BY part",
            canister);
  while (row.next())
    parts.push_back(part_value(row.integer(0), row.text(1), row.integer(2)));
  CandidTypeRecord r;
  r.append("canister", CandidTypePrincipal{canister});
  r.append("parts", CandidTypeVecOf(part_value(0, "aaaaa-aa", 0), parts));
  r.append("added_ns", nat64(added_ns));
  r.append("group", nat64(group));
  r.append("ended_ns", opt_time(ended_ns));
  std::optional<std::string> sha256;
  if (!passed.empty()) sha256 = passed;
  r.append("passed", CandidTypeOptText{sha256});
  return r;
}

void reply_deployments(IC_API &ic_api, Query &row) {
  std::vector<CandidType> values;
  const rules::Settings settings = rules::present();
  while (row.next())
    values.push_back(deployment_value(row.text(0), row.integer(1),
                                      rollout::group_of(settings, row.text(0)),
                                      row.integer(2), row.text(3)));
  ic_api.to_wire(
      CandidTypeVecOf(deployment_value("aaaaa-aa", 0, 0, 0, ""), values));
}

CandidType snapshot_value(const std::string &canister, const std::string &id) {
  CandidTypeRecord r;
  r.append("canister", CandidTypePrincipal{canister});
  r.append("snapshot", CandidTypeText{id});
  return r;
}

CandidType job_value(const jobs::Job &job, const Reader &reader) {
  std::vector<CandidType> snapshots;
  if (reader.all) // a snapshot's id has the canister's in it
    for (const jobs::Snapshot &kept : jobs::snapshots_of(job.id))
      snapshots.push_back(snapshot_value(kept.canister, kept.id));
  std::optional<std::string> canister;
  if (reader.all) canister = job.canister;
  CandidTypeRecord r;
  r.append("id", nat64(job.id));
  r.append("kind", CandidTypeText{job.kind});
  r.append("canister", CandidTypeOptPrincipal{canister});
  r.append("version", CandidTypeText{job.version});
  r.append("part", CandidTypeText{jobs::name_of_part(job.part)});
  r.append("step", CandidTypeText{job.step});
  r.append("note", CandidTypeText{reader.text(job.note)});
  r.append("snapshots",
           CandidTypeVecOf(snapshot_value("aaaaa-aa", ""), snapshots));
  r.append("aside", CandidTypeBool{job.aside != 0});
  r.append("created_ns", nat64(job.created_ns));
  r.append("ended_ns", opt_time(job.ended_ns));
  return r;
}

CandidType event_value(int64_t id, int64_t at_ns, const std::string &who,
                       const std::string &what) {
  std::optional<std::string> by;
  if (!who.empty()) by = who;
  CandidTypeRecord r;
  r.append("id", nat64(id));
  r.append("at_ns", nat64(at_ns));
  r.append("who", CandidTypeOptPrincipal{by});
  r.append("what", CandidTypeText{what});
  return r;
}

} // namespace

void status() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  ic_api.from_wire();
  std::optional<std::string> paused;
  const Reader reader = reader_of(ic_api);
  if (const std::string why = rules::paused(); !why.empty())
    paused = reader.text(why);
  CandidTypeRecord r;
  r.append("version", CandidTypeText{k_version});
  r.append("paused", CandidTypeOptText{paused});
  r.append("idle", CandidTypeBool{jobs::idle()});
  std::optional<std::string> version;
  int64_t group = 0;
  int64_t waits_since = 0;
  if (const std::optional<rollout::Release> release = rollout::present()) {
    version = release->version;
    group = release->group;
    waits_since = rollout::waits_since(*release);
  }
  CandidTypeRecord going_out;
  going_out.append("version", CandidTypeOptText{version});
  going_out.append("group", nat64(group));
  going_out.append("waits_since_ns", opt_time(waits_since));
  r.append("rollout", going_out);
  rules::Settings settings = rules::present();
  if (!reader.all) {
    settings.first.clear();
    settings.second.clear();
  }
  r.append("settings", settings_value(settings));
  r.append("open_proposals",
           nat64(database::number(
               "SELECT count(*) FROM proposals WHERE state = 'open'")));
  r.append("cycles", CandidTypeNat{ic_api.get_canister_self_cycle_balance()});
  r.append("memory_bytes", nat64(db::stable_memory_bytes()));
  ic_api.to_wire(r);
}

void releases() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  ic_api.from_wire();
  std::vector<CandidType> values;
  Query row("SELECT version, sha256, size, webmail_sha256, webmail_size, "
            "proposal, approved_ns FROM releases ORDER BY proposal DESC");
  while (row.next()) {
    rollout::Release release;
    release.version = row.text(0);
    release.sha256 = row.text(1);
    release.webmail_sha256 = row.text(3);
    release.proposal = row.integer(5);
    values.push_back(
        release_value(release, row.integer(2), row.integer(4), row.integer(6)));
  }
  ic_api.to_wire(
      CandidTypeVecOf(release_value(rollout::Release{}, 0, 0, 0), values));
}

void proposals() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  const Page page = read_page(ic_api);
  const Reader reader = reader_of(ic_api);
  const rules::Settings settings = rules::present();
  std::vector<CandidType> values;
  Query row(
      "SELECT id, text, hash, proposed_by, created_ns, kind, "
      "state, ended_ns, needed FROM proposals WHERE id < ? ORDER BY id DESC "
      "LIMIT ?",
      page.before, page.limit);
  while (row.next()) {
    const rules::Level &level = rules::level_of(settings, row.text(5));
    Proposal p;
    p.id = row.integer(0);
    p.text = reader.text(row.text(1));
    // From the hash of a text with a gap, the ids in it could be tried out
    if (p.text == row.text(1)) p.hash = row.text(2);
    p.proposed_by = row.text(3);
    p.created_ns = row.integer(4);
    p.needed = row.integer(8) != 0 ? row.integer(8) : level.approvals;
    p.state = row.text(6);
    p.ended_ns = row.integer(7);
    if (p.state == "open") p.due_ns = rules::due_ns(p.id, level);
    Query by("SELECT principal FROM approvals WHERE proposal = ? "
             "ORDER BY at_ns",
             p.id);
    while (by.next())
      p.approvals.push_back(by.text(0));
    values.push_back(proposal_value(p));
  }
  ic_api.to_wire(CandidTypeVecOf(proposal_value(Proposal{}), values));
}

void upgrades() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  const Page page = read_page(ic_api);
  const Reader reader = reader_of(ic_api);
  std::vector<CandidType> values;
  for (const jobs::Job &job : jobs::list(page.before, page.limit))
    values.push_back(job_value(job, reader));
  ic_api.to_wire(CandidTypeVecOf(job_value(jobs::Job{}, reader), values));
}

void deployments() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  if (!reader_of(ic_api).all) IC_API::trap(rules::k_members_only);
  ic_api.from_wire();
  Query row("SELECT canister, added_ns, ended_ns, passed FROM deployments "
            "ORDER BY added_ns, canister");
  reply_deployments(ic_api, row);
}

void deployment() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  std::string canister;
  ic_api.from_wire(CandidTypePrincipal{&canister});
  Query row("SELECT d.canister, added_ns, ended_ns, passed FROM deployments d "
            "JOIN parts p ON p.deployment = d.canister WHERE p.canister = ?",
            canister);
  reply_deployments(ic_api, row); // at most one
}

void events() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  const Page page = read_page(ic_api);
  const Reader reader = reader_of(ic_api);
  std::vector<CandidType> values;
  Query row("SELECT id, at_ns, who, what FROM events WHERE id < ? "
            "ORDER BY id DESC LIMIT ?",
            page.before, page.limit);
  while (row.next())
    values.push_back(event_value(row.integer(0), row.integer(1), row.text(2),
                                 reader.text(row.text(3))));
  ic_api.to_wire(CandidTypeVecOf(event_value(0, 0, "", ""), values));
}
