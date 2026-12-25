#include "rollout.h"

#include <algorithm>
#include <vector>

#include "database.h"
#include "ic_api.h"
#include "uploads.h"

using database::log;
using database::now;
using database::number;
using database::Query;
using database::run;
using jobs::Job;

namespace {

// How the newest upgrade of the deployment to this release went. It says
// whether the release was sent to it, never whether it is well there: that is
// what passed() is for.
struct Last {
  std::string step; // empty when the release was never sent to it
  int64_t next_ns{0};
};

Last last_of(int64_t proposal, const std::string &canister) {
  // Not what happened before it was handed back and added again
  Query row("SELECT step, next_ns FROM jobs WHERE canister = ?1 AND "
            "created_ns >= (SELECT added_ns FROM deployments WHERE "
            "canister = ?1) AND kind = 'upgrade' AND proposal = ?2 "
            "ORDER BY id DESC LIMIT 1",
            canister, proposal);
  if (!row.next()) return {};
  return {row.text(0), row.integer(1)};
}

bool passed(const std::string &canister, const std::string &sha256) {
  return number("SELECT count(*) FROM deployments WHERE canister = ? AND "
                "passed = ?",
                canister, sha256) != 0;
}

bool wanted_again(const std::string &canister) {
  return number("SELECT again FROM deployments WHERE canister = ?", canister) !=
         0;
}

bool busy(const std::string &canister) {
  return number("SELECT count(*) FROM jobs WHERE canister = ? AND ended_ns = 0",
                canister) != 0;
}

// The deployments that the release may go to by now, group by group, and in
// each in the order they came
std::vector<std::string> reached(const rollout::Release &release) {
  const rules::Settings settings = rules::present();
  std::vector<std::string> found;
  for (int64_t group = 1; group <= release.group; ++group) {
    Query row("SELECT canister FROM deployments WHERE ended_ns = 0 "
              "ORDER BY added_ns, canister");
    while (row.next())
      if (rollout::group_of(settings, row.text(0)) == group)
        found.push_back(row.text(0));
  }
  return found;
}

// One of them that does not have the release, or empty
std::string without_it(const rollout::Release &release) {
  for (const std::string &canister : reached(release))
    if (busy(canister) || last_of(release.proposal, canister).step.empty() ||
        !passed(canister, release.sha256))
      return canister;
  return "";
}

Job upgrade_of(const rollout::Release &release, const std::string &canister) {
  Job job;
  job.kind = jobs::k_upgrade;
  job.canister = canister;
  job.version = release.version;
  job.sha256 = release.sha256;
  job.webmail_sha256 = release.webmail_sha256;
  job.proposal = release.proposal;
  return job;
}

void go_to(const rollout::Release &release, int64_t group) {
  run("UPDATE releases SET reached = ?, since_ns = ? WHERE proposal = ?", group,
      now(), release.proposal);
  if (group == rollout::k_last_group)
    run("UPDATE releases SET proven_ns = ? WHERE proposal = ?", now(),
        release.proposal);
  log("", "release " + release.version + " goes out to group " +
              std::to_string(group));
}

// The approved release for which this holds
std::optional<rollout::Release> release_where(const std::string &condition) {
  const std::string sql =
      "SELECT proposal, version, sha256, reached, since_ns, webmail_sha256 "
      "FROM releases WHERE approved_ns != 0 AND " +
      condition + " LIMIT 1";
  Query row(sql.c_str());
  if (!row.next()) return std::nullopt;
  rollout::Release release;
  release.proposal = row.integer(0);
  release.version = row.text(1);
  release.sha256 = row.text(2);
  release.group = row.integer(3);
  release.since_ns = row.integer(4);
  release.webmail_sha256 = row.text(5);
  return release;
}

} // namespace

namespace rollout {

void begin(int64_t proposal) {
  Query row("SELECT version FROM releases WHERE proposal = ?", proposal);
  if (!row.next()) IC_API::trap("no such release");
  Release release;
  release.proposal = proposal;
  release.version = row.text(0);
  const std::optional<Release> before = present();
  if (before &&
      uploads::order_of(before->version) > uploads::order_of(release.version)) {
    log("", "release " + release.version + " goes to no deployment, as " +
                before->version + " is newer");
    return;
  }
  run("UPDATE releases SET reached = 0");
  go_to(release, 1);
}

std::optional<Release> present() { return release_where("reached != 0"); }

std::optional<Release> proven() {
  return release_where("proven_ns != 0 ORDER BY proven_ns DESC");
}

int64_t group_of(const rules::Settings &settings, const std::string &canister) {
  const auto named = [&canister](const std::vector<std::string> &group) {
    return std::find(group.begin(), group.end(), canister) != group.end();
  };
  if (named(settings.first)) return 1;
  return named(settings.second) ? 2 : k_last_group;
}

std::optional<Job> due() {
  const std::optional<Release> release = present();
  if (!release) return std::nullopt;
  for (const std::string &canister : reached(*release)) {
    if (busy(canister)) continue;
    const Last last = last_of(release->proposal, canister);
    if (last.step.empty() || wanted_again(canister) ||
        (last.step == "skipped" && last.next_ns <= now()))
      return upgrade_of(*release, canister);
  }
  return std::nullopt;
}

int64_t waits_since(const Release &release) {
  if (release.group >= k_last_group || !without_it(release).empty()) return 0;
  return std::max(release.since_ns,
                  number("SELECT coalesce(max(ended_ns), 0) FROM jobs WHERE "
                         "kind = 'upgrade' AND proposal = ?",
                         release.proposal));
}

void confirm(const std::string &who, const std::string &version,
             int64_t group) {
  const std::optional<Release> release = present();
  if (!release || release->version != version)
    IC_API::trap("this is not the release that goes out");
  // Named, so that a second click for one group does not count for the next
  if (release->group != group || group >= k_last_group)
    IC_API::trap("the release waits for no check of this group");
  if (!rules::paused().empty())
    IC_API::trap("upgrades are paused: " + rules::paused());
  if (const std::string canister = without_it(*release); !canister.empty())
    IC_API::trap(canister + " does not have the release yet");
  log(who, "confirmed the check of release " + version + " on group " +
               std::to_string(group));
  go_to(*release, group + 1);
}

void try_again(const std::string &who, const std::string &canister) {
  if (!rules::paused().empty())
    IC_API::trap("upgrades are paused: " + rules::paused());
  const std::optional<Release> release = present();
  if (!release) IC_API::trap("no release goes out");
  if (number("SELECT count(*) FROM deployments WHERE canister = ? AND "
             "ended_ns = 0",
             canister) == 0)
    IC_API::trap("it is not one of the deployments");
  if (busy(canister) || wanted_again(canister))
    IC_API::trap("it is in the queue already");
  // Of a group that the release has not reached, this says the same
  const Last last = last_of(release->proposal, canister);
  if (last.step.empty() ||
      group_of(rules::present(), canister) > release->group)
    IC_API::trap("the release was not sent to it yet");
  if (passed(canister, release->sha256))
    IC_API::trap("it has the release already");
  run("UPDATE deployments SET again = 1 WHERE canister = ?", canister);
  log(who,
      "asked to try release " + release->version + " again on " + canister);
}

void begins(const std::string &canister) {
  run("UPDATE deployments SET again = 0 WHERE canister = ?", canister);
}

void changes(const std::string &canister) {
  run("UPDATE deployments SET passed = '' WHERE canister = ?", canister);
}

void goes_back(const std::string &canister) {
  changes(canister);
  begins(canister); // calls off the next try
  // Nor is it looked at again each day
  run("UPDATE jobs SET step = 'cancelled' WHERE canister = ? AND "
      "step = 'skipped'",
      canister);
}

void passes(const Job &job) {
  run("UPDATE deployments SET passed = ? WHERE canister = ?", job.sha256,
      job.canister);
}

void leave(const std::string &canister, const std::string &why) {
  run("UPDATE deployments SET ended_ns = ?, passed = '', again = 0 "
      "WHERE canister = ?",
      now(), canister);
  log("", canister + " gets no more releases: " + why);
}

} // namespace rollout
