// A deployment held after an upgrade: it refuses mail and every change until
// whoever upgraded it has checked it, so that the snapshot taken before the
// upgrade can be restored without losing anything.
//
// The argument of the upgrade asks for it, by how many seconds it may last.
// It then ends when a controller calls upgrade_finish, or by itself after that
// time, whatever became of the caller. It is on the heap: the next upgrade
// ends it too.

#pragma once

#include <cstdint>

#include "ic_api.h"

namespace hold {

// From post_upgrade, once control.db is open and before the timers start:
// holds the deployment for so many seconds, 0 for not at all. Traps, which
// refuses the upgrade, when they are too many.
void begin(uint64_t seconds);

bool active();

// Since when the deployment does its work: the end of the hold, or else the
// upgrade, which can have followed on another hold. 0 before any upgrade.
uint64_t free_since_ns();

// The mailbox was found sound or purged: what it needs from now on is a problem
// of the present release
void repaired(int64_t mailbox);

// Traps while the deployment is held, unless the call is a query, which can
// change nothing. For every method that changes something, once it knows that
// the caller may call it.
void refuse();

} // namespace hold
