// What everyone can read

#include <algorithm>
#include <optional>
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

CandidType snapshot_value(const std::string &canister, const std::string &id) {
  CandidTypeRecord r;
  r.append("canister", CandidTypePrincipal{canister});
  r.append("snapshot", CandidTypeText{id});
  return r;
}

CandidType job_value(const jobs::Job &job) {
  std::vector<CandidType> snapshots;
  for (const jobs::Snapshot &kept : jobs::snapshots_of(job.id))
    snapshots.push_back(snapshot_value(kept.canister, kept.id));
  CandidTypeRecord r;
  r.append("id", nat64(job.id));
  r.append("kind", CandidTypeText{job.kind});
  r.append("canister", CandidTypePrincipal{job.canister});
  r.append("version", CandidTypeText{job.version});
  r.append("part", CandidTypeText{jobs::name_of_part(job.part)});
  r.append("step", CandidTypeText{job.step});
  r.append("note", CandidTypeText{job.note});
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
  if (const std::string why = rules::paused(); !why.empty()) paused = why;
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
  r.append("settings", settings_value(rules::present()));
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
    p.text = row.text(1);
    p.hash = row.text(2);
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
  std::vector<CandidType> values;
  for (const jobs::Job &job : jobs::list(page.before, page.limit))
    values.push_back(job_value(job));
  jobs::Job none;
  none.canister = "aaaaa-aa";
  ic_api.to_wire(CandidTypeVecOf(job_value(none), values));
}

void deployments() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  ic_api.from_wire();
  std::vector<CandidType> values;
  const rules::Settings settings = rules::present();
  Query row("SELECT canister, added_ns, ended_ns, passed FROM deployments "
            "ORDER BY added_ns, canister");
  while (row.next())
    values.push_back(deployment_value(row.text(0), row.integer(1),
                                      rollout::group_of(settings, row.text(0)),
                                      row.integer(2), row.text(3)));
  ic_api.to_wire(
      CandidTypeVecOf(deployment_value("aaaaa-aa", 0, 0, 0, ""), values));
}

void events() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  const Page page = read_page(ic_api);
  std::vector<CandidType> values;
  Query row("SELECT id, at_ns, who, what FROM events WHERE id < ? "
            "ORDER BY id DESC LIMIT ?",
            page.before, page.limit);
  while (row.next())
    values.push_back(
        event_value(row.integer(0), row.integer(1), row.text(2), row.text(3)));
  ic_api.to_wire(CandidTypeVecOf(event_value(0, 0, "", ""), values));
}
