// Carries out the jobs: every call to another canister that the manager makes
// is in steps.cpp.

#pragma once

#include <string>

namespace steps {

// `self` is this canister. Sets the timer that looks for work each minute.
void start(const std::string &self);
// Looks for work at once, with a new timer
void wake();

} // namespace steps
