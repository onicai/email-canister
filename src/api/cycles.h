// The cycles of a deployment that somebody else runs and tops up: how many
// came in officially, and what happens with the others.
//
// One canister, the payer, reports every official top-up to add_cycles, and
// calls it once a day without one. Cycles that came in another way are the
// excess: at the second report that sees them, 90% goes to the canister that
// the deployment's controllers named for it, and the rest stays and counts as
// official. A deployment without a payer, as every self-hosted one, counts
// nothing and gives nothing away.
//
// The network counts what a canister has used, exactly, but tells only its
// controllers: so the deployment has to be a controller of itself. From that:
//
//   excess = balance + reserved + used + given - official total - start
//
// where start makes the excess 0 at the first report: whatever a deployment
// holds then is official. What stays of an excess is added to it. given is what
// went to the webmail and the domain canister since.

#pragma once

#include <optional>
#include <string>

namespace cycles {

// From the argument of an installation or an upgrade: what is null stays as it
// is. False when it could not be stored.
bool keep(const std::optional<std::string> &payer,
          const std::optional<std::string> &excess_to);

// The deployment has no payer any more, and forgets the count: if it gets one
// again, what it holds then is official. False when it could not be stored.
bool end();

} // namespace cycles
