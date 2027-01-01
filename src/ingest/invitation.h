// Reads a calendar invitation that came by mail, a text/calendar part (RFC
// 5545, RFC 5546). It is hostile input: of the sender's text only a fixed list
// of properties is kept, each written anew, so what the calendar stores has a
// known shape. Nothing here traps.

#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ingest {

const size_t k_max_guests = 50; // of one event

// A time zone the invitation's times are in, under a name of its own
struct InvitationZone {
  std::string tzid;
  std::vector<std::string> lines; // a VTIMEZONE's, unfolded
};

struct Invitation {
  bool cancel{false}; // METHOD:CANCEL, whose event has no more than its ids
  std::string sender; // the From address, in lower case
  std::string domain; // that vouches for it, in lower case: the envelope's, or
                      // the From domain when it signs it (vouched_by)
  std::string uid;    // the sender's own
  std::string organizer; // the address, in lower case, or empty
  int64_t sequence{0};
  int64_t stamp{0}; // DTSTAMP, in UTC seconds
  int64_t starts{0};
  int64_t ends{0}; // UTC seconds, widened when the times are in no known offset
  std::vector<std::string> lines; // the VEVENT's after its UID, unfolded
  std::vector<InvitationZone> zones;
  bool repeats{false};
  // The one date of a repeating event this is about, as what follows EXDATE
  // on the line that takes the date out of the repeat, or empty
  std::string date;
  std::vector<Invitation> dates; // of a repeat, the ones that differ
  // Of a CANCEL: whether it calls the event off for every guest
  // (STATUS:CANCELLED), and the guests it names, in lower case
  bool for_all{false};
  std::vector<std::string> attendees;
  std::vector<std::string> about; // its lines that tell which event it is
};

// A guest's answer to one of the mailbox's own events (RFC 5546 REPLY)
struct Reply {
  std::string uid;   // the event's, as the mailbox sent it
  std::string guest; // the sender, in lower case, who is the answering ATTENDEE
  std::string organizer; // the ORGANIZER it answers, in lower case, or empty
  std::string answer;    // ACCEPTED, DECLINED or TENTATIVE
  int64_t sequence{0};   // the SEQUENCE of the event it answers
  int64_t stamp{0};      // DTSTAMP, in UTC seconds
};

// What a calendar part from `sender`, delivered by `domain`, brings, read
// once: at most one of the two
struct CalendarPart {
  // The event a REQUEST or a CANCEL is about, unless its repeat could hang its
  // reader. An event that repeats comes with the dates of it that differ.
  std::optional<Invitation> invitation;
  // The answer in a REPLY for the whole of one event, from the guest's own
  // address, delivered by that address's own domain or signed by a domain
  // aligned with it; not one for one date of a repeat, or one in which the
  // sender answers for someone else
  std::optional<Reply> reply;
};

// `signed_by_own` tells, when it is asked about an answer its envelope domain
// does not vouch for, whether the message has a valid DKIM signature aligned
// with the sender's domain (RFC 6376; aligned as `dkim::aligned` says)
CalendarPart
read_calendar(const std::string &ics, const std::string &sender,
              const std::string &domain,
              const std::function<bool(const Reply &)> &signed_by_own);

// The domain of an address, in lower case
std::string domain_of(const std::string &address);

// Whether `domain`, which delivered the mail, is the address's own domain, in
// any case: the originator check of RFC 6047 3 by the envelope. A domain under
// it is not: it may be run by someone else (docs/protocols.md, D22).
bool delivered_by_own(const std::string &address, const std::string &domain);

// The invitation, and each date of it, as from `domain`, the From domain that
// a valid DKIM signature vouches for (docs/protocols.md, D34)
void vouched_by(Invitation &invitation, const std::string &domain);

// Whether the invitation is meant for the mailbox at `own`: anything but a
// CANCEL, or a CANCEL each of whose events, the whole one and each date, calls
// it off for every guest or names `own` as a guest (RFC 5546 3.2.5). A
// signature does not name the receiver, so a guest could pass on a CANCEL that
// uninvites them (docs/protocols.md, D39).
bool meant_for(const Invitation &invitation, const std::string &own);

// With a to z in upper case
std::string upper_ascii(std::string s);

// With A to Z in lower case
std::string lower_ascii(std::string s);

// A TEXT value unescaped (RFC 5545 3.3.11), on one line
std::string plain_text(std::string_view s);

// mailto:Someone@example.org as someone@example.org
std::string address_of(const std::string &value);

} // namespace ingest
