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
    "aside, jobs.part, target, webmail_sha256 FROM jobs "
    "JOIN job_parts p ON p.job = jobs.id AND p.part = jobs.part ";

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
  job.part = row.integer(23);
  job.on = row.text(24);
  job.webmail_sha256 = row.text(25);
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
// to (an operator's only once somebody approved it), nor a later one, as a part
// may go back to that: add()
template <class T>
std::vector<jobs::Snapshot> snapshots_with(const std::string &condition,
                                           const T &value) {
  const std::string sql =
      "SELECT id, p.part, target, snapshot FROM job_parts p "
      "JOIN jobs ON jobs.id = p.job WHERE delete_ns != 0 AND " +
      condition +
      " AND NOT EXISTS (SELECT 1 FROM proposals o WHERE o.state = 'open' AND "
      "o.kind = 'restore' AND o.canister = jobs.canister AND "
      "o.upgrade <= jobs.id AND (EXISTS (SELECT 1 FROM approvals a WHERE "
      "a.proposal = o.id) OR o.proposed_by NOT IN (SELECT principal FROM "
      "operators WHERE settings = o.present))) AND NOT EXISTS (SELECT 1 FROM jobs r WHERE "
      "r.kind = 'restore' AND r.canister = jobs.canister AND "
      "r.of <= jobs.id AND r.ended_ns = 0) "
      "ORDER BY delete_ns";
  Query row(sql.c_str(), value);
  std::vector<jobs::Snapshot> found;
  while (row.next())
    found.push_back({row.integer(0), row.integer(1), row.text(2), row.text(3)});
  return found;
}

std::string name_of(const jobs::Job &job) {
  return "job " + std::to_string(job.id) + ", " + job.kind + " of " +
         job.canister +
         (job.part == jobs::k_backend
              ? ""
              : ", its " + std::string(jobs::name_of_part(job.part)));
}

const char *among_text(jobs::Among among) {
  switch (among) {
  case jobs::Among::Changed:
    return "AND old_sha256 != ''";
  case jobs::Among::Kept:
    return "AND snapshot != ''";
  case jobs::Among::All:
    break;
  }
  return "";
}

// Works out what the job does to each canister, and turns to the first one
void fill(jobs::Job &job) {
  using namespace jobs;
  run("DELETE FROM job_parts WHERE job = ?", job.id);
  if (job.kind == k_restore)
    // To before this upgrade. A part that it did not change, or that went back
    // by itself, goes back to before the next upgrade that did change it: else
    // the backend and the webmail would be of two releases. Only what is part
    // of the deployment still. A snapshot whose deletion was under way when
    // people decided is gone by now: the job then says so.
    run("INSERT INTO job_parts(job, part, target, old_sha256, snapshot) "
        "SELECT ?1, p.part, p.target, p.old_sha256, p.snapshot "
        "FROM job_parts p JOIN parts s ON s.canister = p.target AND "
        "s.part = p.part AND s.deployment = ?3 "
        "WHERE p.job = (SELECT min(q.job) FROM job_parts q JOIN jobs u "
        "ON u.id = q.job WHERE q.target = p.target AND q.part = p.part AND "
        "q.job >= ?2 AND u.canister = ?3 AND u.kind = 'upgrade' AND "
        "q.undone = 0 AND (q.snapshot != '' OR q.deleted != 0))",
        job.id, job.of, job.canister);
  else if (job.kind == k_setup)
    run("INSERT INTO job_parts(job, part, target) "
        "SELECT ?1, 0, backend FROM setups WHERE id = ?2 UNION ALL "
        "SELECT ?1, 1, webmail FROM setups WHERE id = ?2 UNION ALL "
        "SELECT ?1, 2, domain FROM setups WHERE id = ?2",
        job.id, job.of);
  else
    run("INSERT INTO job_parts(job, part, target) SELECT ?, part, canister "
        "FROM parts WHERE deployment = ?",
        job.id, job.canister);
  if (job.kind == k_hand_back) {
    // A canister that is in no deployment, by itself
    run("INSERT INTO job_parts(job, part, target) SELECT ?1, 0, ?2 WHERE NOT "
        "EXISTS (SELECT 1 FROM job_parts WHERE job = ?1)",
        job.id, job.canister);
    run("UPDATE jobs SET part = (SELECT max(part) FROM job_parts WHERE "
        "job = ?1) WHERE id = ?1",
        job.id);
  }
  const std::optional<Job> filled = one("WHERE id = ?", job.id);
  if (!filled) IC_API::trap("the job has no part");
  job = *filled;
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

const char *name_of_part(int64_t part) {
  return part == k_backend   ? "backend"
         : part == k_webmail ? "webmail"
                             : "domain canister";
}

const char *program_of(int64_t part) {
  return part == k_backend ? "backend" : "webmail";
}

Job add(const Job &job) {
  run("INSERT INTO jobs(kind, canister, step, version, sha256, "
      "webmail_sha256, proposal, of, created_ns) "
      "VALUES(?, ?, 'queued', ?, ?, ?, ?, ?, ?)",
      job.kind, job.canister, job.version, job.sha256, job.webmail_sha256,
      job.proposal, job.of, now());
  const int64_t id = db::last_insert_id(database::connection());
  Job added = job;
  added.id = id;
  fill(added);
  return added;
}

void begin(Job &job) {
  // From its first part, also after a failed call at another one. The release it
  // was asked with may be withdrawn since, or an older one.
  if (job.kind == k_setup)
    if (const std::optional<rollout::Release> release = rollout::proven())
      run("UPDATE jobs SET version = ?, sha256 = ?, webmail_sha256 = ?, "
          "proposal = ?, part = 0 WHERE id = ?",
          release->version, release->sha256, release->webmail_sha256,
          release->proposal, job.id);
  // Another job may have changed more parts, or people the deployment
  if (job.kind != k_upgrade) fill(job);
  go(job, job.kind == k_upgrade   ? "look"
          : job.kind == k_setup   ? "vet"
          : job.kind == k_restore ? "look_back"
                                  : "hand_back");
}

std::string not_restorable(int64_t upgrade) {
  const std::optional<Job> job = one("WHERE id = ?", upgrade);
  if (!job || job->kind != k_upgrade) return "no such upgrade";
  if (job->ended_ns == 0 && job->step != "watch" && job->step != "own")
    return "the upgrade has not ended yet";
  // Else the webmail alone would go back
  if (number("SELECT count(*) FROM job_parts WHERE job = ? AND part = 0 AND "
             "snapshot != ''",
             upgrade) == 0)
    return "the upgrade has no snapshot of the backend";
  if (number("SELECT count(*) FROM job_parts p JOIN parts s ON "
             "s.canister = p.target AND s.part = p.part WHERE p.job = ? AND "
             "s.deployment = ? AND p.deleted != 0 AND p.undone = 0",
             upgrade, job->canister) != 0)
    return "the upgrade has no snapshot of all its parts any more";
  return "";
}

std::string restorable(int64_t upgrade) {
  if (const std::string why = not_restorable(upgrade); !why.empty())
    IC_API::trap(why);
  return one("WHERE id = ?", upgrade)->canister;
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
  if (std::optional<Job> job = one(
          "WHERE ended_ns = 0 AND step = 'queued' AND "
          "kind IN ('restore', 'hand_back') AND (kind = 'hand_back' OR NOT EXISTS (SELECT 1 FROM jobs a "
          "WHERE a.canister = jobs.canister AND a.aside = 1 AND "
          "a.ended_ns = 0)) ORDER BY id"))
    return job;
  if (rules::paused().empty()) {
    // An urgent release, then new deployments, as somebody waits for each and
    // there are only so many a day, then the other releases
    std::optional<Job> upgrade = rollout::due();
    if (upgrade && !may_begin(*upgrade)) upgrade.reset();
    if (upgrade && number("SELECT count(*) FROM proposals WHERE id = ? AND "
                          "kind = 'urgent'",
                          upgrade->proposal) != 0)
      return upgrade;
    if (std::optional<Job> setup =
            one("WHERE ended_ns = 0 AND step = 'queued' AND kind = 'setup' "
                "AND next_ns <= ? ORDER BY id",
                now());
        setup && rollout::proven())
      return setup;
    if (upgrade) return upgrade;
  }
  return one("WHERE ended_ns = 0 AND (step != 'queued' OR next_ns > ?) "
             "ORDER BY next_ns",
             now());
}

bool waits(const Job &job) {
  return (job.step == "watch" || job.step == "queued" || job.aside != 0) &&
         job.next_ns > now();
}

bool begun(const Job &job) {
  return job.kind != k_setup || job.step == "try" || job.asked_ns != 0 ||
         (job.part != k_backend && job.step != "vet");
}

bool idle() {
  return number("SELECT count(*) FROM jobs WHERE ended_ns = 0 AND "
                "step != 'queued' AND aside = 0") == 0;
}

void save(const Job &job) {
  run("UPDATE jobs SET step = ?, note = ?, part = ?, sent = ?, "
      "held_until_ns = ?, asked_ns = ?, asked_at = ?, next_ns = ?, tries = ?, "
      "ended_ns = ?, unseen = ?, trouble_ns = ?, aside = ? WHERE id = ?",
      job.step, job.note, job.part, job.sent, job.held_until_ns, job.asked_ns,
      job.asked_at, job.next_ns, job.tries, job.ended_ns, job.unseen,
      job.trouble_ns, job.aside, job.id);
  run("UPDATE job_parts SET old_sha256 = ?, snapshot = ?, "
      "snapshots_before = ? WHERE job = ? AND part = ?",
      job.old_sha256, job.snapshot, job.snapshots_before, job.id, job.part);
}

void go(Job &job, const std::string &step) {
  job.step = step;
  job.asked_ns = job.asked_at = job.next_ns = job.tries = 0;
  // A setup that went back to the queue has not come further than before yet
  if (begun(job)) job.trouble_ns = 0;
  job.aside = 0;
  save(job);
  log("", name_of(job) + ": " + step +
              (job.note.empty() ? "" : " (" + job.note + ")"));
}

int64_t part_after(const Job &job, int64_t part, Among among) {
  const std::string sql =
      std::string("SELECT coalesce(min(part), -1) FROM job_parts "
                  "WHERE job = ? AND part > ? ") +
      among_text(among);
  return number(sql.c_str(), job.id, part);
}

int64_t part_before(const Job &job, int64_t part, Among among) {
  const std::string sql =
      std::string("SELECT coalesce(max(part), -1) FROM job_parts "
                  "WHERE job = ? AND part < ? ") +
      among_text(among);
  return number(sql.c_str(), job.id, part);
}

void turn_to(Job &job, int64_t part, const std::string &step) {
  save(job);
  run("UPDATE jobs SET part = ?, sent = 0 WHERE id = ?", part, job.id);
  const std::optional<Job> turned = one("WHERE id = ?", job.id);
  if (!turned) IC_API::trap("the job has no such part");
  job = *turned;
  go(job, step);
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
    run("UPDATE job_parts SET delete_ns = ? WHERE snapshot != '' AND "
        "delete_ns = 0 AND job IN (SELECT id FROM jobs WHERE canister = ? AND "
        "kind = 'upgrade')",
        now() + keep * k_second_ns, job.canister);
  }
  if (how == "restored" && job.kind == k_restore)
    run("UPDATE job_parts SET delete_ns = ? WHERE snapshot != '' AND "
        "snapshot IN (SELECT snapshot FROM job_parts WHERE job = ?) AND "
        "job IN (SELECT id FROM jobs WHERE canister = ? AND "
        "kind = 'upgrade')",
        now() + keep * k_second_ns, job.id, job.canister);
  // Every deployment runs the same code: the next one would fail as well. Not so
  // a new one, or a canister that is in none.
  if ((how == "failed" || how == "restored") && job.kind != k_setup &&
      number("SELECT count(*) FROM deployments WHERE canister = ?",
             job.canister) != 0)
    rules::halt(name_of(job) + " " + how + ": " + job.note);
}

void end_watch(const std::string &canister) {
  std::optional<Job> job =
      one("WHERE canister = ? AND step = 'watch' ORDER BY id", canister);
  if (!job) return;
  job->note = "people went back to a snapshot";
  end(*job, "cancelled");
}

bool call_off(int64_t proposal) {
  return run("UPDATE jobs SET step = 'cancelled', ended_ns = ? "
             "WHERE proposal = ? AND kind IN ('restore', 'hand_back') AND "
             "step = 'queued'",
             now(), proposal) != 0;
}

void left_out(const Job &job) {
  run("UPDATE job_parts SET undone = 1 WHERE job = ? AND part = ?", job.id,
      job.part);
}

void handed_back(Job &job) {
  {
    // Else it would look as if its new controllers had all of it
    job.note.clear();
    Query left("SELECT target FROM job_parts WHERE job = ? AND undone = 1 "
               "ORDER BY part",
               job.id);
    while (left.next())
      job.note += (job.note.empty() ? "not handed back, as the manager is no "
                                      "controller of it any more: "
                                    : ", ") +
                  left.text(0);
  }
  run("DELETE FROM deployments WHERE canister = ?", job.canister);
  // Also what is known of one that was part of another deployment before
  run("DELETE FROM parts WHERE deployment = ? OR (deployment = '' AND "
      "canister IN (SELECT target FROM job_parts WHERE job = ?))",
      job.canister, job.id);
  run("UPDATE jobs SET step = 'cancelled', ended_ns = ? WHERE canister = ? AND "
      "ended_ns = 0 AND (step IN ('queued', 'watch') OR aside = 1)",
      now(), job.canister);
  // Its snapshots are its controllers' now, and no restore finds them
  run("UPDATE job_parts SET delete_ns = 0, "
      "deleted = max(deleted, snapshot != ''), snapshot = '' WHERE job IN "
      "(SELECT id FROM jobs WHERE canister = ?) OR target IN "
      "(SELECT target FROM job_parts WHERE job = ?)",
      job.canister, job.id);
  rules::drop_proposals(job.canister);
  end(job, "done");
}

std::optional<Snapshot> old_snapshot() {
  const std::vector<Snapshot> found = snapshots_with("delete_ns <= ?", now());
  if (found.empty()) return std::nullopt;
  return found.front();
}

std::vector<Snapshot> kept_snapshots(const std::string &canister) {
  return snapshots_with("target = ?", canister);
}

std::vector<Snapshot> snapshots_of(int64_t job) {
  Query row("SELECT part, target, snapshot FROM job_parts WHERE job = ? AND "
            "snapshot != '' ORDER BY part",
            job);
  std::vector<Snapshot> found;
  while (row.next())
    found.push_back({job, row.integer(0), row.text(1), row.text(2)});
  return found;
}

void snapshot_deleted(const Snapshot &old) {
  run("UPDATE job_parts SET snapshot = '', delete_ns = 0, deleted = 1 "
      "WHERE job = ? AND part = ?",
      old.job, old.part);
  log("", "deleted the snapshot of job " + std::to_string(old.job) + " of " +
              old.canister);
}

void went_back(const Job &job) {
  keep_snapshot(job.id, job.part,
                static_cast<int64_t>(rules::present().keep_seconds));
  // The backend's snapshot can still be wanted, for its mail
  if (job.part != k_backend) left_out(job);
}

void keep_snapshot(int64_t job, int64_t part, int64_t seconds) {
  run("UPDATE job_parts SET delete_ns = ? WHERE job = ? AND part = ?",
      now() + seconds * k_second_ns, job, part);
}

std::optional<Reserve> lowered(int64_t settled_ns) {
  // Also of a deployment that ended, as the manager can lack only one part
  Query row("SELECT s.canister, reserve FROM parts s WHERE reserve != 0 "
            "AND reserve_next_ns <= ?1 AND NOT EXISTS "
            "(SELECT 1 FROM jobs j WHERE j.canister = s.deployment AND "
            "(j.ended_ns = 0 OR j.ended_ns > ?2)) AND NOT EXISTS "
            "(SELECT 1 FROM job_parts p JOIN jobs u ON u.id = p.job WHERE "
            "p.target = s.canister AND p.snapshot != '' AND "
            "u.kind = 'upgrade') "
            "ORDER BY reserve_next_ns LIMIT 1",
            now(), now() - settled_ns);
  if (!row.next()) return std::nullopt;
  return Reserve{row.text(0), row.integer(1)};
}

int64_t reserve_of(const std::string &canister) {
  return number("SELECT reserve FROM parts WHERE canister = ?", canister);
}

void set_reserve(const std::string &canister, int64_t seconds) {
  run("UPDATE parts SET reserve = ?, reserve_next_ns = 0 WHERE canister = ?",
      seconds, canister);
}

void keep_reserve(const std::string &canister, int64_t seconds) {
  run("UPDATE parts SET reserve_next_ns = ? WHERE canister = ?",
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
