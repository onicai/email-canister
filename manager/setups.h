// New deployments. The creator, a canister that the settings name, makes empty
// canisters that only the manager controls, and asks for a deployment in them.
// The manager looks at the history that the IC keeps of each: exactly one
// entry, its creation by the creator with the manager as the only controller,
// and no program. So nobody can have left anything in them, and no canister
// that ever held mail can get here. It then installs the newest release that
// people confirmed for everyone, with the settings as part of the installation.
//
// Nobody approves that: the creator can cause empty deployments only, and at
// most so many a day as the settings allow.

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
  std::string domain;  // the canister of the bare domain, or empty
  std::string website; // where that one sends browsers
  std::string mail_domain;
  std::vector<std::string> addresses; // of the webmail, under the mail domain
  std::vector<uint8_t> claim_hash;    // of the first admin's one-time link

  bool operator==(const Setup &) const = default;
};

// Asks for it, or how it goes when it was asked for already: queued, a step of
// steps.cpp, done, failed or cancelled. Traps when it is refused.
std::string request(const Setup &setup, const std::string &self, bool can_pay);

Setup of(int64_t id);

// Whether the canister is one of a setup that has not ended yet
bool holds(const std::string &canister);

// What the installation of this part gets: Candid
std::vector<uint8_t> argument(const Setup &setup, int64_t part);

} // namespace setups
