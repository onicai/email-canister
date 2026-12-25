// Carries out the orders: every call to another canister that the creator makes
// is in work.cpp.

#pragma once

namespace work {

// Sets the timer that looks for work each minute
void start();
// Looks for work at once
void wake();

} // namespace work
