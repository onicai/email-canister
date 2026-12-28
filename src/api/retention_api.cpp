// How long each box of a mailbox keeps mail (see Retention in mail_store.h).
// Any member reads and sets it, as they read and delete the mail itself.

#include <cstdint>
#include <optional>
#include <string>

#include "allowlist.h"
#include "api.h"
#include "ic_api.h"
#include "ingest.h"
#include "mail_store.h"
#include "owner.h"

namespace {

// The four windows of the Candid record, in days, 0 for ever
struct Days {
  uint64_t inbox{0};
  uint64_t sent{0};
  uint64_t spam{0};
  uint64_t trash{0};
};

// The record to read the windows into `d`
CandidTypeRecord days_record(Days &d) {
  CandidTypeRecord r;
  r.append("inbox_days", CandidTypeNat64{&d.inbox});
  r.append("sent_days", CandidTypeNat64{&d.sent});
  r.append("spam_days", CandidTypeNat64{&d.spam});
  r.append("trash_days", CandidTypeNat64{&d.trash});
  return r;
}

int64_t window(uint64_t days) {
  if (days > static_cast<uint64_t>(store::k_max_retention_days))
    IC_API::trap("a box keeps mail at most " +
                 std::to_string(store::k_max_retention_days) +
                 " days, or 0 for ever");
  return static_cast<int64_t>(days);
}

store::Retention windows(const Days &d) {
  store::Retention r;
  r.inbox_days = window(d.inbox);
  r.sent_days = window(d.sent);
  r.spam_days = window(d.spam);
  r.trash_days = window(d.trash);
  return r;
}

} // namespace

void mail_retention() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  const store::Entry entry = read_mailbox(ic_api, {});
  const std::optional<store::Retention> r = store::retention(entry.id);
  if (!r) IC_API::trap("the windows cannot be read");
  CandidTypeRecord out;
  out.append("inbox_days", nat64(r->inbox_days));
  out.append("sent_days", nat64(r->sent_days));
  out.append("spam_days", nat64(r->spam_days));
  out.append("trash_days", nat64(r->trash_days));
  ic_api.to_wire(out);
}

// What mail_retention_set would move or delete now, for the webmail to ask
// first
void mail_retention_preview() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  Days d;
  const store::Entry entry = read_mailbox(ic_api, {days_record(d)});
  const std::optional<store::Leaving> l = store::leaving(
      require_file(entry), windows(d), static_cast<int64_t>(IC_API::time()));
  if (!l) IC_API::trap("the mail past the windows cannot be counted");
  CandidTypeRecord out;
  out.append("inbox", nat64(l->inbox));
  out.append("sent", nat64(l->sent));
  out.append("spam", nat64(l->spam));
  out.append("trash", nat64(l->trash));
  ic_api.to_wire(out);
}

// A shorter window applies at the next turn of the pump: the mail past it
// moves to Trash or is deleted then
void mail_retention_set() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  Days d;
  const store::Entry entry = read_mailbox(ic_api, {days_record(d)});
  require_writable_file(entry); // as every member's change is
  if (!store::set_retention(entry.id, windows(d)))
    IC_API::trap("the windows could not be stored");
  ingest::arm();
  ic_api.to_wire();
}
