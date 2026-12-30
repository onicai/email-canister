// New deployments. The creator, a canister that the settings name, makes empty
// canisters that only the manager controls, and asks for a deployment in them.
// The manager looks at the history that the IC keeps of each: its creation by
// the creator with the manager as the only controller, and after that nothing
// but what the manager itself installed. So nobody can have left anything in
// them, and no canister that ever held mail can get here. It then installs the
// newest release that people confirmed for everyone, with the settings as part
// of the installation.
//
// Nobody approves that: the creator can cause empty deployments only, and at
// most so many a day as the settings allow. When one fails, it can ask for
// another attempt in the same canisters.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace setups {

struct Setup {
  std::string creator;
  int64_t number{0}; // the creator's own: the same request twice is one
  std::string backend;
  std::string webmail;
  std::string domain; // the canister of the bare domain
  std::string mail_domain;

  bool operator==(const Setup &) const = default;
};

// Asks for it, where a higher attempt tries again after a failure. Or how it
// goes when it was asked for already: queued, a step of steps.cpp, done, failed
// or cancelled. Traps when it is refused: then nothing was begun, and nothing of
// that attempt will be.
std::string request(const Setup &setup, int64_t attempt,
                    const std::string &self, bool can_pay);

// The backend of this creator's deployment, once it is set up and as long as it
// is under the manager. Traps otherwise.
std::string backend_of(const std::string &creator, int64_t number);

Setup of(int64_t id);

// Whether the canister is one of a setup that has not ended yet
bool holds(const std::string &canister);

// What the installation of this part gets: Candid
std::vector<uint8_t> argument(const Setup &setup, int64_t part);

} // namespace setups
