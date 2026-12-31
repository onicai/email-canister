// The cycles of a deployment that somebody else runs and tops up: how many the
// payer sent, how many went back to it, and how many came in another way.
//
// One canister, the payer, reports every top-up to add_cycles, and calls it
// once a day without one. With return_cycles it asks for cycles back, which go
// to the payer alone, and never the ones the deployment needs. What came in
// another way is only counted and told. A deployment without a payer, as every
// self-hosted one, counts nothing and gives nothing back.
//
// The network counts what a canister has used, exactly, but tells only its
// controllers: so the deployment has to be a controller of itself. From that:
//
//   came in = balance + reserved + used + given + returned - total - start
//
// where start makes it 0 at the first report, and never changes after that.
// given is what went to the webmail and the domain canister since.

#pragma once

#include <optional>
#include <string>

namespace cycles {

// From the argument of an installation or an upgrade: what is null stays as it
// is. False when it could not be stored.
bool keep(const std::optional<std::string> &payer);

// The deployment has no payer any more, and forgets the count: if it gets one
// again, what it holds then is where the count starts. False when it could not be stored.
bool end();

} // namespace cycles
