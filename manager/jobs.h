// What the manager has to do on the deployments: upgrades, restores of a
// snapshot, handing a deployment back and setting a new one up. One job at a time, one step after
// the other, each written down before it is asked for.
//
// A deployment has two or three canisters, its parts, always in this order: the
// backend, whose id names the deployment, the webmail, and the canister of the
// bare domain when it has one. That one runs the webmail's wasm too. A job has
// one of them in hand at a time.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace jobs {

const char *const k_upgrade = "upgrade";
const char *const k_restore = "restore";
const char *const k_hand_back = "hand_back";
const char *const k_setup = "setup"; // of a new deployment: setups.h

const int64_t k_backend = 0;
const int64_t k_webmail = 1;
const int64_t k_domain = 2;
const char *name_of_part(int64_t part);
// Which of a release's two wasms it runs: backend or webmail
const char *program_of(int64_t part);

struct Job {
  int64_t id{0};
  std::string kind;
  std::string canister;       // the deployment: its backend, as principal text
  std::string step{"queued"}; // queued, a step of steps.cpp, or how it ended
  std::string note;           // what went wrong
  std::string version;
  std::string sha256;         // of the release's backend
  std::string webmail_sha256; // and of its webmail
  // The part in hand
  int64_t part{0};
  std::string on;               // the canister
  std::string old_sha256;       // of the wasm that ran before; empty when it
                                // ran the release already
  std::string snapshot;         // its id in hex, taken before the install
  std::string snapshots_before; // ids, each followed by a space
  int64_t proposal{0};          // of the release, or of this very job
  int64_t of{0};                // the upgrade that a restore undoes,
                                // or the setup's request
  int64_t sent{0};              // pieces in the deployment's store
  int64_t held_until_ns{0};     // the backend said it refuses mail until then
  int64_t asked_ns{0};   // when the step's command went out, 0 before that
  int64_t asked_at{0};   // the canister's version number then
  int64_t next_ns{0};    // when to look at it again
  int64_t tries{0};      // of this step
  int64_t unseen{0};     // how often in a row its status could not be had
  int64_t trouble_ns{0}; // since when it cannot be reached or started
  int64_t aside{0};      // 1 while the others go on without it
  int64_t created_ns{0};
  int64_t ended_ns{0};

  // The hash of the wasm that the part in hand gets
  const std::string &wanted() const {
    return part == k_backend ? sha256 : webmail_sha256;
  }
};

// Queues the job, and replies it with its id and its first part in hand. A
// hand-back begins with the last part, so that the backend, whose id names the
// deployment, is the last one.
Job add(const Job &job);
// Takes the job from the queue to its first step
void begin(Job &job);
// A proposal that took effect
void add_restore(int64_t proposal, int64_t upgrade);
void add_hand_back(int64_t proposal, const std::string &canister);
// The canister of an upgrade that can be undone; traps when it cannot
std::string restorable(int64_t upgrade);
// Why it cannot be undone, or empty
std::string not_restorable(int64_t upgrade);

// The job in hand, or the one to begin, by one order that is worked out anew
// each time: those that wait for their time, once it has come; what people
// decided for one deployment, a restore or a hand-back; an urgent release; new
// deployments; other releases. An upgrade that is due and not in the queue yet
// has the id 0. Otherwise one that waits for its time, if there is one; nothing
// when all is done or paused.
std::optional<Job> next();
// Whether the job only waits for its time, so that other things can be done
bool waits(const Job &job);
// Whether it may have changed something. A setup has not until it installs the
// first program: before that, it holds nothing up and can begin anew.
bool begun(const Job &job);
// No job is in hand, those aside not counted
bool idle();

void save(const Job &job);
// To the job's next step, with nothing asked for yet
void go(Job &job, const std::string &step);
// The part of the job after or before the one in hand, or -1. Among those that
// an upgrade changes, or that it took a snapshot of.
enum class Among { All, Changed, Kept };
int64_t part_after(const Job &job, int64_t part, Among among);
int64_t part_before(const Job &job, int64_t part, Among among);
// Takes that part in hand, at that step
void turn_to(Job &job, int64_t part, const std::string &step);
// Looks again after so many seconds
void again(Job &job, int64_t seconds);
// `how` is done, restored, cancelled, skipped or failed. A failure pauses the
// queue, but not that of a setup, which is nobody's deployment yet.
void end(Job &job, const std::string &how);
// Before the last look at its upgrade: people decided to go back
void end_watch(const std::string &canister);
// Takes the restore or hand-back that this proposal queued out of the queue.
// False when it began already.
bool call_off(int64_t proposal);
// The part in hand is not the manager's any more, so its hand-back goes on
// without it
void left_out(const Job &job);
// The deployment is no longer the manager's: the end of its hand-back
void handed_back(Job &job);

// A snapshot whose time is over
struct Snapshot {
  int64_t job{0};
  int64_t part{0};
  std::string canister;
  std::string id;
};
std::optional<Snapshot> old_snapshot();
// Those of this canister that are kept for some more time
std::vector<Snapshot> kept_snapshots(const std::string &canister);
// What a job knows of the snapshots that it took, to show them
std::vector<Snapshot> snapshots_of(int64_t job);
void snapshot_deleted(const Snapshot &old);
void keep_snapshot(int64_t job, int64_t part, int64_t seconds);
// The part in hand runs again what it ran before the upgrade: its snapshot is
// past its use after a while, and a restore of the upgrade does without it
void went_back(const Job &job);

// A canister's own freezing threshold, while the manager lowered it
struct Reserve {
  std::string canister;
  int64_t seconds{0};
};
// One that can be put back: no snapshot is left, and its last job ended
// `settled_ns` ago or longer
std::optional<Reserve> lowered(int64_t settled_ns);
int64_t reserve_of(const std::string &canister); // 0 when it is not lowered
void set_reserve(const std::string &canister, int64_t seconds);
// Tries to put it back again after so many seconds
void keep_reserve(const std::string &canister, int64_t seconds);

// The jobs older than `before`, newest first
std::vector<Job> list(int64_t before, int64_t limit);

} // namespace jobs
