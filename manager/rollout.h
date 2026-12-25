// How a release reaches the deployments. The settings name those of group 1
// and of group 2, and all others are group 3. An approved release goes to
// group 1 by itself; to the next group only once every deployment of the
// groups before has it and an approver confirmed a check of them by hand. It
// always stops there, also at a group without deployments.
//
// Two rules hold. A release goes on to the next group only when it passed at
// every deployment of the groups before and people confirmed that. And nothing
// counts as passed without a check of the program that runs there, made after
// the last install or restore: `deployments.passed` keeps that, and how a job
// ended is no proof of it. What happens to a group after it was confirmed, a
// restore there or a deployment that new settings move to it, does not hold up
// the group that was reached, but it does hold up the next confirmation.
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
  std::string sha256; // of its backend
  std::string webmail_sha256;
  int64_t group{0};    // the last one it may go to
  int64_t since_ns{0}; // since when
};

// The release took effect: it goes out in place of the present one, unless
// that is a newer version
void begin(int64_t proposal);

// The one on its way or through: none before the first, or once people
// withdrew it
std::optional<Release> present();

// The newest one that people confirmed for all groups, also while a newer one is
// on its way: a new deployment begins with it
std::optional<Release> proven();

int64_t group_of(const rules::Settings &settings, const std::string &canister);

// The upgrade of the next deployment, not in the queue yet: none when all that
// may have the release were asked
std::optional<jobs::Job> due();

// Since when the release waits for its check, or 0 while it does not
int64_t waits_since(const Release &release);

// An approver looked at the deployments of this group by hand: the release may
// go to the next one.
void confirm(const std::string &who, const std::string &version, int64_t group);

// Sends the present release once more to one deployment where it failed, was
// undone or was skipped
void try_again(const std::string &who, const std::string &canister);

// The upgrade that due() gave begins
void begins(const std::string &canister);

// The one place where a release passes at a deployment: the last look asked each
// of its parts, and the IC says that they run the release's wasms
void passes(const jobs::Job &job);

// A wasm is about to be installed on one of its parts: what passed before counts no more
void changes(const std::string &canister);

// A snapshot is about to be loaded on one of its parts: what passed counts no more, nor does
// it get the release again until people ask for that once more
void goes_back(const std::string &canister);

// The deployment is out of the manager's hands, as its program or the manager's
// control of it is gone: it gets no release until people add it again
void leave(const std::string &canister, const std::string &why);

} // namespace rollout
