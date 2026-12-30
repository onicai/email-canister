// The deployment's own names, and whether the internet knows them: the mail
// domain, whose website tells the mail gateway where the mail goes, the
// webmail's addresses, the MX records, and those that the bridge needs to send
// the domain's mail, when it is one that says so. Asks the IC's custom-domain
// service, registers a name there once its DNS records are right, and shows
// the admins what is still missing.
//
// Only in a deployment that was told the ids of its webmail and of its domain
// canister, by whoever installs it (setup.h). The results are on the heap: an
// upgrade asks again.

#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace names {

// Goes on with the checks that began with the one-time link, if they are not
// done, and with the daily ones of a hosted deployment. Timers do not survive
// an upgrade: call from init and post_upgrade.
void start(const std::string &self);

// From now on they run by themselves: often at first, then rarer, until every
// name works, for four weeks at most; in a hosted deployment then once a day.
// When the one-time link is used, and when the mail domain or the bridge
// changes. Since when something is wrong is forgotten then; with another
// bridge, only of what the bridge said.
void begin(bool other_bridge = false);

// The part of it that is stored, before start(). False when it could not be.
bool count_anew(bool other_bridge);

// Since when a check finds something wrong, the oldest of it; none when nothing
// is. The date is that of the first check that found it, and one check can be
// mistaken, as a website that is down for a moment counts: warn once the next
// day's report still has it.
std::optional<uint64_t> wrong_since();

} // namespace names
