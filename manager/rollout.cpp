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

// How the deployment stands with the release: by its newest upgrade to it, or
// by a restore after that, which took it away
struct Last {
  std::string kind; // empty when the release was never sent to it
  std::string step;
  int64_t ended_ns{0};
  int64_t next_ns{0};
};

Last last_of(int64_t proposal, const std::string &canister) {
  // Not what happened before it was handed back and added again
  Query row("SELECT kind, step, ended_ns, next_ns FROM jobs j "
            "WHERE canister = ?1 AND created_ns >= "
            "(SELECT added_ns FROM deployments WHERE canister = ?1) AND "
            "((kind = 'upgrade' AND proposal = ?2) OR "
            "(kind = 'restore' AND step != 'cancelled' AND EXISTS "
            "(SELECT 1 FROM jobs u WHERE u.canister = ?1 AND u.id < j.id AND "
            "u.kind = 'upgrade' AND u.proposal = ?2))) "
            "ORDER BY id DESC LIMIT 1",
            canister, proposal);
  if (!row.next()) return {};
  return {row.text(0), row.text(1), row.integer(2), row.integer(3)};
}

bool has_it(const Last &last) {
  return last.kind == jobs::k_upgrade && last.step == "done";
}

bool busy(const std::string &canister) {
  return number("SELECT count(*) FROM jobs WHERE canister = ? AND ended_ns = 0",
                canister) != 0;
}

// The deployments of the group that are still there, in the order they came
std::vector<std::string> members(const rules::Settings &settings,
                                 int64_t group) {
  std::vector<std::string> found;
  Query row("SELECT canister FROM deployments WHERE ended_ns = 0 "
            "ORDER BY added_ns, canister");
  while (row.next())
    if (rollout::group_of(settings, row.text(0)) == group)
      found.push_back(row.text(0));
  return found;
}

// A deployment of this group, or of one before it, that does not have the
// release, or empty
std::string without_it(const rollout::Release &release) {
  const rules::Settings settings = rules::present();
  for (int64_t group = 1; group <= release.group; ++group)
    for (const std::string &canister : members(settings, group))
      if (busy(canister) || !has_it(last_of(release.proposal, canister)))
        return canister;
  return "";
}

Job upgrade_of(const rollout::Release &release, const std::string &canister) {
  Job job;
  job.kind = jobs::k_upgrade;
  job.canister = canister;
  job.version = release.version;
  job.sha256 = release.sha256;
  job.proposal = release.proposal;
  return job;
}

void go_to(const rollout::Release &release, int64_t group) {
  run("UPDATE releases SET reached = ?, since_ns = ? WHERE proposal = ?", group,
      now(), release.proposal);
  log("", "release " + release.version + " goes out to group " +
              std::to_string(group));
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
  run("INSERT INTO state VALUES('rollout', ?1) ON CONFLICT(name) DO UPDATE SET "
      "value = ?1",
      std::to_string(proposal));
  go_to(release, 1);
}

std::optional<Release> present() {
  Query row(
      "SELECT proposal, version, sha256, reached, since_ns FROM releases "
      "WHERE approved_ns != 0 AND proposal = "
      "(SELECT CAST(value AS INTEGER) FROM state WHERE name = 'rollout')");
  if (!row.next()) return std::nullopt;
  Release release;
  release.proposal = row.integer(0);
  release.version = row.text(1);
  release.sha256 = row.text(2);
  release.group = row.integer(3);
  release.since_ns = row.integer(4);
  return release;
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
  const rules::Settings settings = rules::present();
  for (int64_t group = 1; group <= release->group; ++group) {
    for (const std::string &canister : members(settings, group)) {
      if (busy(canister)) continue;
      const Last last = last_of(release->proposal, canister);
      if (last.kind.empty() ||
          (last.step == "skipped" && last.next_ns <= now()))
        return upgrade_of(*release, canister);
    }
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
  if (busy(canister)) IC_API::trap("it is in the queue already");
  // Of a group that the release has not reached, this says the same
  const Last last = last_of(release->proposal, canister);
  if (last.kind.empty() ||
      group_of(rules::present(), canister) > release->group)
    IC_API::trap("the release was not sent to it yet");
  if (has_it(last)) IC_API::trap("it has the release already");
  jobs::add(upgrade_of(*release, canister));
  log(who,
      "asked to try release " + release->version + " again on " + canister);
}

void lost(const std::string &canister) {
  run("UPDATE deployments SET ended_ns = ? WHERE canister = ?", now(),
      canister);
  log("", canister + " has no program any more: it ended");
}

} // namespace rollout
