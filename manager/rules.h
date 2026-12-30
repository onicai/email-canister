// Who may decide what: the settings, and the proposals that change anything.
// A proposal takes effect once enough of the present approvers approved it and
// its waiting time is over; settle() is what carries it out.
//
// Every refusal traps, so that nothing of the call stays.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace rules {

struct Level {
  uint64_t approvals{0};
  uint64_t wait_seconds{0};
};

struct Settings {
  std::vector<std::string> approvers;
  // The deployments that get a release first, and those after them: rollout.h
  std::vector<std::string> first;
  std::vector<std::string> second;
  Level routine;
  Level release;
  Level urgent;
  Level restore;
  Level settings;
  uint64_t expire_seconds{0};
  uint64_t hold_seconds{0};       // how long a new version refuses mail at most
  uint64_t look_again_seconds{0}; // from letting mail in to the last look
  uint64_t keep_seconds{0};       // a snapshot, after its upgrade
  // They upload, propose and ask for another try, and decide nothing
  std::vector<std::string> operators;
  std::optional<std::string> creator; // asks for new deployments: setups.h
  uint64_t new_per_day{0};            // at most so many of them
  // Every deployment sends its mail through it: given to new ones, and with
  // each upgrade. Without one, each keeps the bridge it has.
  std::optional<std::string> sender;
};

// The first settings, those of the installation. `self` is this canister.
void begin(const Settings &settings, const std::string &self);
Settings present();
bool is_approver(const std::string &principal);
// Or an operator: they prepare, and see everything
bool is_member(const std::string &principal);
extern const char *const k_members_only; // what others are told

// The canisters of a deployment to add; `domain` is empty without one
struct Deployment {
  std::string backend;
  std::string webmail;
  std::string domain;
};

// Whether the canister is part of another deployment than this one. A webmail
// can go to another backend once its own deployment ended and no job of that
// can touch it any more, but a backend names its deployment until it is handed
// back. One that is being handed back by itself is taken too.
bool taken(const std::string &canister, const std::string &deployment);

// Adds one that the manager installed itself, without a proposal: setups.h.
// Replies false when it cannot.
bool enroll(const Deployment &deployment);

// Each replies the new proposal's id
int64_t propose_deployment(const std::string &who, const std::string &self,
                           const Deployment &deployment);
int64_t propose_resume(const std::string &who, const std::string &self);
int64_t propose_release(const std::string &who, const std::string &self,
                        const std::string &version, const std::string &sha256,
                        const std::string &webmail_sha256, bool urgent);
int64_t propose_restore(const std::string &who, const std::string &self,
                        int64_t upgrade);
int64_t propose_hand_back(const std::string &who, const std::string &self,
                          const std::string &canister,
                          const std::vector<std::string> &controllers);
int64_t propose_settings(const std::string &who, const std::string &self,
                         const Settings &settings);

void approve(const std::string &who, int64_t id, const std::string &hash);
void cancel(const std::string &who, int64_t id);
void pause(const std::string &who, const std::string &why);
// The manager's own pause, after a failure, also when there is one already
void halt(const std::string &why);
std::string paused(); // why, or empty

// Ends the open proposals about a deployment that was handed back
void drop_proposals(const std::string &canister);

// Carries out what is due, and ends what expired. Every method that decides
// something calls it first, before it looks who the approvers are, so that it
// decides on what holds now.
void settle();

// The approvals a proposal of this kind needs and its wait, by `settings`
const Level &level_of(const Settings &settings, const std::string &kind);

// When the open proposal takes effect, or 0 without enough approvals: the wait
// starts with the last approval it needs, and again when the settings change
int64_t due_ns(int64_t proposal, const Level &level);

} // namespace rules
