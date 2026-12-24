#include "jobs.h"

#include "database.h"
#include "ic_api.h"
#include "rollout.h"
#include "rules.h"

using database::k_second_ns;
using database::log;
using database::now;
using database::number;
using database::Query;
using database::run;

namespace {

const char *const k_columns =
    "SELECT id, kind, canister, step, note, version, sha256, old_sha256, "
    "snapshot, snapshots_before, proposal, of, sent, held_until_ns, asked_ns, "
    "asked_at, next_ns, tries, created_ns, ended_ns, unseen, trouble_ns, "
    "aside FROM jobs ";

jobs::Job read(Query &row) {
  jobs::Job job;
  job.id = row.integer(0);
  job.kind = row.text(1);
  job.canister = row.text(2);
  job.step = row.text(3);
  job.note = row.text(4);
  job.version = row.text(5);
  job.sha256 = row.text(6);
  job.old_sha256 = row.text(7);
  job.snapshot = row.text(8);
  job.snapshots_before = row.text(9);
  job.proposal = row.integer(10);
  job.of = row.integer(11);
  job.sent = row.integer(12);
  job.held_until_ns = row.integer(13);
  job.asked_ns = row.integer(14);
  job.asked_at = row.integer(15);
  job.next_ns = row.integer(16);
  job.tries = row.integer(17);
  job.created_ns = row.integer(18);
  job.ended_ns = row.integer(19);
  job.unseen = row.integer(20);
  job.trouble_ns = row.integer(21);
  job.aside = row.integer(22);
  return job;
}

template <class... Args>
std::optional<jobs::Job> one(const std::string &where, const Args &...args) {
  const std::string sql = k_columns + where + " LIMIT 1";
  Query row(sql.c_str(), args...);
  if (!row.next()) return std::nullopt;
  return read(row);
}

// The snapshots to delete some day, but not one that a proposal asks to go back
// to
template <class T>
std::vector<jobs::Snapshot> snapshots_with(const std::string &condition,
                                           const T &value) {
  const std::string sql =
      "SELECT id, canister, snapshot FROM jobs WHERE delete_ns != 0 AND " +
      condition +
      " AND NOT EXISTS (SELECT 1 FROM proposals WHERE state = 'open' AND "
      "kind = 'restore' AND upgrade = jobs.id) AND NOT EXISTS (SELECT 1 FROM "
      "jobs r WHERE r.of = jobs.id AND r.ended_ns = 0) "
      "ORDER BY delete_ns";
  Query row(sql.c_str(), value);
  std::vector<jobs::Snapshot> found;
  while (row.next())
    found.push_back({row.integer(0), row.text(1), row.text(2)});
  return found;
}

std::string name_of(const jobs::Job &job) {
  return "job " + std::to_string(job.id) + ", " + job.kind + " of " +
         job.canister;
}

// Whether an upgrade may begin now. In the last group, many deployments follow
// each other: there it does not wait for the last look at the ones before.
bool may_begin(const jobs::Job &job) {
  const bool last_group = rollout::group_of(rules::present(), job.canister) ==
                          rollout::k_last_group;
  return number("SELECT count(*) FROM jobs WHERE ended_ns = 0 AND "
                "step = 'watch' AND (proposal != ? OR NOT ?)",
                job.proposal, last_group ? 1 : 0) == 0;
}

} // namespace

namespace jobs {

int64_t add(const Job &job) {
  run("INSERT INTO jobs(kind, canister, step, version, sha256, old_sha256, "
      "snapshot, proposal, of, created_ns) "
      "VALUES(?, ?, 'queued', ?, ?, ?, ?, ?, ?, ?)",
      job.kind, job.canister, job.version, job.sha256, job.old_sha256,
      job.snapshot, job.proposal, job.of, now());
  return db::last_insert_id(database::connection());
}

std::string restorable(int64_t upgrade) {
  const std::optional<Job> job = one("WHERE id = ?", upgrade);
  if (!job || job->kind != k_upgrade) IC_API::trap("no such upgrade");
  if (job->ended_ns == 0 && job->step != "watch")
    IC_API::trap("the upgrade has not ended yet");
  if (job->snapshot.empty()) IC_API::trap("the upgrade has no snapshot");
  return job->canister;
}

void add_restore(int64_t proposal, int64_t upgrade) {
  std::optional<Job> undone = one("WHERE id = ?", upgrade);
  if (!undone) IC_API::trap("no such upgrade");
  Job job = *undone;
  job.kind = k_restore;
  job.proposal = proposal;
  job.of = upgrade;
  add(job);
}

void add_hand_back(int64_t proposal, const std::string &canister) {
  Job job;
  job.kind = k_hand_back;
  job.canister = canister;
  job.proposal = proposal;
  add(job);
}

std::optional<Job> next() {
  if (std::optional<Job> job = one("WHERE ended_ns = 0 AND aside = 0 AND "
                                   "step NOT IN ('queued', 'watch') "
                                   "ORDER BY id"))
    return job;
  // Those that wait, once their time has come
  if (std::optional<Job> job = one("WHERE ended_ns = 0 AND step != 'queued' "
                                   "AND next_ns <= ? ORDER BY next_ns",
                                   now()))
    return job;
  // People approved these for this one deployment, so a pause, as after the
  // very failure that a restore repairs, does not hold them up
  if (std::optional<Job> job =
          one("WHERE ended_ns = 0 AND step = 'queued' AND kind != 'upgrade' "
              "AND (kind = 'hand_back' OR NOT EXISTS (SELECT 1 FROM jobs a "
              "WHERE a.canister = jobs.canister AND a.aside = 1 AND "
              "a.ended_ns = 0)) ORDER BY id"))
    return job;
  if (rules::paused().empty()) {
    std::optional<Job> job =
        one("WHERE ended_ns = 0 AND step = 'queued' AND kind = 'upgrade' "
            "ORDER BY id");
    if (!job) job = rollout::due();
    if (job && may_begin(*job)) return job;
  }
  return one("WHERE ended_ns = 0 AND step != 'queued' ORDER BY next_ns");
}

bool waits(const Job &job) {
  return (job.step == "watch" || job.aside != 0) && job.next_ns > now();
}

bool idle() {
  return number("SELECT count(*) FROM jobs WHERE ended_ns = 0 AND "
                "step != 'queued' AND aside = 0") == 0;
}

void save(const Job &job) {
  run("UPDATE jobs SET step = ?, note = ?, old_sha256 = ?, snapshot = ?, "
      "snapshots_before = ?, sent = ?, held_until_ns = ?, asked_ns = ?, "
      "asked_at = ?, next_ns = ?, tries = ?, ended_ns = ?, unseen = ?, "
      "trouble_ns = ?, aside = ? WHERE id = ?",
      job.step, job.note, job.old_sha256, job.snapshot, job.snapshots_before,
      job.sent, job.held_until_ns, job.asked_ns, job.asked_at, job.next_ns,
      job.tries, job.ended_ns, job.unseen, job.trouble_ns, job.aside, job.id);
}

void go(Job &job, const std::string &step) {
  job.step = step;
  job.asked_ns = job.asked_at = job.next_ns = job.tries = 0;
  job.trouble_ns = job.aside = 0;
  save(job);
  log("", name_of(job) + ": " + step +
              (job.note.empty() ? "" : " (" + job.note + ")"));
}

void again(Job &job, int64_t seconds) {
  job.next_ns = now() + seconds * k_second_ns;
  save(job);
}

void end(Job &job, const std::string &how) {
  job.ended_ns = now();
  go(job, how);
  const auto keep = static_cast<int64_t>(rules::present().keep_seconds);
  if (how == "done" && job.kind != k_hand_back) {
    // This and every earlier snapshot of it is past its use after a while
    run("UPDATE jobs SET delete_ns = ? WHERE canister = ? AND snapshot != '' "
        "AND delete_ns = 0 AND kind = 'upgrade'",
        now() + keep * k_second_ns, job.canister);
  }
  if (how == "restored") {
    run("UPDATE jobs SET delete_ns = ? WHERE id = ?",
        now() + keep * k_second_ns, job.of != 0 ? job.of : job.id);
  }
  // Every deployment runs the same code: the next one would fail as well
  if (how == "failed" || how == "restored")
    rules::halt(name_of(job) + " " + how + ": " + job.note);
}

void end_upgrades(const std::string &canister) {
  run("UPDATE jobs SET step = 'cancelled', ended_ns = ?, note = 'people went "
      "back to a snapshot' WHERE canister = ? AND step = 'queued' AND "
      "kind = 'upgrade'",
      now(), canister);
  std::optional<Job> job =
      one("WHERE canister = ? AND step = 'watch' ORDER BY id", canister);
  if (!job) return;
  job->note = "people went back to a snapshot";
  end(*job, "cancelled");
}

bool call_off(int64_t proposal) {
  return run("UPDATE jobs SET step = 'cancelled', ended_ns = ? "
             "WHERE proposal = ? AND kind != 'upgrade' AND step = 'queued'",
             now(), proposal) != 0;
}

void handed_back(Job &job) {
  run("DELETE FROM deployments WHERE canister = ?", job.canister);
  run("UPDATE jobs SET step = 'cancelled', ended_ns = ? WHERE canister = ? AND "
      "ended_ns = 0 AND (step IN ('queued', 'watch') OR aside = 1)",
      now(), job.canister);
  // Its snapshots are its controllers' now
  run("UPDATE jobs SET delete_ns = 0, snapshot = '' WHERE canister = ?",
      job.canister);
  rules::drop_proposals(job.canister);
  end(job, "done");
}

std::optional<Snapshot> old_snapshot() {
  const std::vector<Snapshot> found = snapshots_with("delete_ns <= ?", now());
  if (found.empty()) return std::nullopt;
  return found.front();
}

std::vector<Snapshot> kept_snapshots(const std::string &canister) {
  return snapshots_with("canister = ?", canister);
}

void snapshot_deleted(int64_t job) {
  run("UPDATE jobs SET snapshot = '', delete_ns = 0 WHERE id = ?", job);
  log("", "deleted the snapshot of job " + std::to_string(job));
}

void keep_snapshot(int64_t job, int64_t seconds) {
  run("UPDATE jobs SET delete_ns = ? WHERE id = ?",
      now() + seconds * k_second_ns, job);
}

std::optional<Reserve> lowered(int64_t settled_ns) {
  Query row("SELECT canister, reserve FROM deployments d WHERE reserve != 0 "
            "AND reserve_next_ns <= ?1 AND ended_ns = 0 AND NOT EXISTS "
            "(SELECT 1 FROM jobs j WHERE j.canister = d.canister AND "
            "((kind = 'upgrade' AND snapshot != '') OR ended_ns = 0 OR "
            "ended_ns > ?2)) "
            "ORDER BY reserve_next_ns LIMIT 1",
            now(), now() - settled_ns);
  if (!row.next()) return std::nullopt;
  return Reserve{row.text(0), row.integer(1)};
}

int64_t reserve_of(const std::string &canister) {
  return number("SELECT reserve FROM deployments WHERE canister = ?", canister);
}

void set_reserve(const std::string &canister, int64_t seconds) {
  run("UPDATE deployments SET reserve = ?, reserve_next_ns = 0 "
      "WHERE canister = ?",
      seconds, canister);
}

void keep_reserve(const std::string &canister, int64_t seconds) {
  run("UPDATE deployments SET reserve_next_ns = ? WHERE canister = ?",
      now() + seconds * k_second_ns, canister);
}

std::vector<Job> list(int64_t before, int64_t limit) {
  std::vector<Job> found;
  const std::string sql =
      std::string(k_columns) + "WHERE id < ? ORDER BY id DESC LIMIT ?";
  Query row(sql.c_str(), before, limit);
  while (row.next())
    found.push_back(read(row));
  return found;
}

} // namespace jobs
