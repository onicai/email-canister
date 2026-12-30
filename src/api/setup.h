// The settings that a deployment gets with its installation and with an
// upgrade, from whoever installs it, a controller. So no method has to give
// them later, which another canister that installs deployments would need the
// right to call: above all, there is none that makes somebody an admin once the
// deployment has had one (claim_renew).

#pragma once

#include <cstdint>

#include "ic_api.h"

namespace setup {

// From init, once control.db is open: stores the settings in its argument, if
// it has one. Traps, which refuses the installation, on one that is not valid.
void install(IC_API &ic_api);

// The same from post_upgrade: what the argument leaves out stays as it is.
// Returns for how many seconds to hold the deployment (hold.h), 0 for not at
// all. Before the timers start, as they go by the settings.
uint64_t upgrade(IC_API &ic_api);

// Whether others install its releases, so that its admins need not hear of a
// newer one
bool managed();

} // namespace setup
