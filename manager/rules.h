// Who may decide what: the settings, and the proposals that change anything.
// A proposal takes effect once enough of the present approvers approved it and
// its waiting time is over; settle() is what carries it out.
//
// Every refusal traps, so that nothing of the call stays.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace rules {

struct Level {
  uint64_t approvals{0};
  uint64_t wait_seconds{0};
};

struct Settings {
  std::vector<std::string> approvers;
  Level routine;
  Level release;
  Level urgent;
  Level settings;
  uint64_t expire_seconds{0};
};

// The first settings, those of the installation. `self` is this canister.
void begin(const Settings &settings, const std::string &self);
Settings present();
bool is_approver(const std::string &principal);

// Each replies the new proposal's id
int64_t propose_deployment(const std::string &who, const std::string &self,
                           const std::string &canister);
int64_t propose_resume(const std::string &who, const std::string &self);
int64_t propose_release(const std::string &who, const std::string &self,
                        const std::string &version, const std::string &sha256,
                        bool urgent);
int64_t propose_settings(const std::string &who, const std::string &self,
                         const Settings &settings);

void approve(const std::string &who, int64_t id, const std::string &hash);
void cancel(const std::string &who, int64_t id);
void pause(const std::string &who, const std::string &why);
std::string paused(); // why, or empty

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
