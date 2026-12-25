// Carries out the orders: every call to another canister that the creator makes
// is in work.cpp.

#pragma once

namespace work {

// Sets the timer that looks for work each minute
void start();
// Looks for work at once
void wake();
// Whether the creator has the cycles for an order's first canister
bool can_pay(__uint128_t own_cycles);

} // namespace work
