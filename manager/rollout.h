// How a release reaches the deployments. The settings name those of group 1
// and of group 2, and all others are group 3. An approved release goes to
// group 1 by itself; to the next group only once every deployment of the
// groups before has it and an approver confirmed a check of them by hand. It
// always stops there, also at a group without deployments.
//
// The rest of a group is not queued ahead: which deployment comes next is
// worked out each time from the release, its group and how its jobs ended. So a
// newer release takes the place of the one on its way at once.

#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "jobs.h"
#include "rules.h"

namespace rollout {

const int64_t k_last_group = 3;

struct Release {
  int64_t proposal{0};
  std::string version;
  std::string sha256;
  int64_t group{0};    // the last one it may go to
  int64_t since_ns{0}; // since when
};

// The release took effect: it goes out in place of the present one, unless
// that is a newer version
void begin(int64_t proposal);

// The one on its way or through: none before the first, or once people
// withdrew it
std::optional<Release> present();

int64_t group_of(const rules::Settings &settings, const std::string &canister);

// The upgrade of the next deployment, not in the queue yet: none when all that
// may have the release were asked
std::optional<jobs::Job> due();

// Since when the release waits for its check, or 0 while it does not
int64_t waits_since(const Release &release);

// An approver looked at the deployments of this group by hand: the release may
// go to the next one
void confirm(const std::string &who, const std::string &version, int64_t group);

// Queues the present release once more for one deployment where it failed, was
// undone or was skipped
void try_again(const std::string &who, const std::string &canister);

// Whether the job's wasm was sent to its deployment before, also when either
// was withdrawn and added again since
bool tried(const jobs::Job &job);

// The deployment is out of the manager's hands, as its program or the manager's
// control of it is gone: it gets no release until people add it again
void leave(const std::string &canister, const std::string &why);

} // namespace rollout
