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
// done, and with the daily ones of a hosted deployment. Timers do not survive an upgrade: call from init and post_upgrade.
void start(const std::string &self);

// From now on they run by themselves: often at first, then rarer, until every
// name works, for four weeks at most; in a hosted deployment then once a day. When the one-time link is used, and when
// the mail domain or the bridge changes.
void begin();

// The part of it that is stored, before start(). False when it could not be.
bool count_anew();

// Since when a check finds something wrong; none when the last one that got its
// answers found nothing. One check can be mistaken, as a website that is down
// for a moment counts: warn once a second one agrees.
std::optional<uint64_t> wrong_since();

} // namespace names
