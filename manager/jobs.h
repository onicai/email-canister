// What the manager has to do on the deployments: upgrades, restores of a
// snapshot and handing a deployment back. One job at a time, one step after
// the other, each written down before it is asked for.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace jobs {

const char *const k_upgrade = "upgrade";
const char *const k_restore = "restore";
const char *const k_hand_back = "hand_back";

struct Job {
  int64_t id{0};
  std::string kind;
  std::string canister; // principal text
  std::string step;     // queued, a step of steps.cpp, or how it ended
  std::string note;     // what went wrong
  std::string version;
  std::string sha256;           // of the release's wasm
  std::string old_sha256;       // of the wasm that ran before
  std::string snapshot;         // its id in hex, taken before the install
  std::string snapshots_before; // ids, each followed by a space
  int64_t proposal{0};          // of the release, or of this very job
  int64_t of{0};                // the upgrade that a restore undoes
  int64_t sent{0};              // pieces in the deployment's store
  int64_t held_until_ns{0};     // the backend said it refuses mail until then
  int64_t asked_ns{0}; // when the step's command went out, 0 before that
  int64_t asked_at{0}; // the canister's version number then
  int64_t next_ns{0};  // when to look at it again
  int64_t tries{0};    // of this step
  int64_t unseen{0};   // how often in a row its status could not be had
  int64_t created_ns{0};
  int64_t ended_ns{0};
};

// Queues an upgrade of each of the canisters
void start_upgrades(const std::string &who, const std::string &version,
                    const std::vector<std::string> &canisters);
// A proposal that took effect
void add_restore(int64_t proposal, int64_t upgrade);
void add_hand_back(int64_t proposal, const std::string &canister);
// The canister of an upgrade that can be undone; traps when it cannot
std::string restorable(int64_t upgrade);

// The job in hand, or the one to begin: nothing when all is done or paused
std::optional<Job> next();
bool idle(); // no job is in hand

void save(const Job &job);
// To the job's next step, with nothing asked for yet
void go(Job &job, const std::string &step);
// Looks again after so many seconds
void again(Job &job, int64_t seconds);
// `how` is done, restored, cancelled or failed. A failure pauses the queue.
void end(Job &job, const std::string &how);
// Before the last look at its upgrade: people decided to go back
void end_watch(const std::string &canister);
// Takes the restore or hand-back that this proposal queued out of the queue.
// False when it began already.
bool call_off(int64_t proposal);
// The deployment is no longer the manager's: the end of its hand-back
void handed_back(Job &job);

// A snapshot whose time is over
struct Snapshot {
  int64_t job{0};
  std::string canister;
  std::string id;
};
std::optional<Snapshot> old_snapshot();
void snapshot_deleted(int64_t job);
void keep_snapshot(int64_t job, int64_t seconds);

// The jobs older than `before`, newest first
std::vector<Job> list(int64_t before, int64_t limit);

} // namespace jobs
