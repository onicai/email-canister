// The newest release of email-canister, asked of GitHub once a day for the
// webmail's notice. This canister asks, rather than each browser, so GitHub
// learns nothing of who reads mail here. Kept in the heap: an upgrade asks
// again.

#pragma once

#include <optional>
#include <string>

namespace release {

// Asks a little after now, then daily. Timers do not survive an upgrade: call
// from init and post_upgrade. A managed deployment never asks.
void start();

// Its version, such as 1.3.0, or nullopt until GitHub has answered. A check
// that fails keeps what the last one found. Nullopt in a managed deployment,
// whose admins install no release.
std::optional<std::string> latest();

} // namespace release
