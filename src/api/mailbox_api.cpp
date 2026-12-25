// The owner's view of a mailbox (see owner.h)

#include <map>
#include <optional>
#include <string>
#include <vector>

#include "address_store.h"
#include "allowlist.h"
#include "api.h"
#include "dev_hooks.h"
#include "ic_api.h"
#include "ingest.h"
#include "mail_store.h"
#include "owner.h"
#include "release.h"
#include "version.h"

namespace {

const uint64_t k_max_page = 100;

// `retention` is the mailbox's windows, or nullopt when they cannot be read:
// then no message says when it expires
CandidType summary_value(const store::Summary &s,
                         const std::optional<store::Retention> &retention) {
  CandidTypeRecord r;
  r.append("uid", nat64(s.uid));
  r.append("state", nat64(s.state));
  r.append("flags", nat64(s.flags));
  r.append("modseq", nat64(s.modseq));
  r.append("received_ns", nat64(s.received_ns));
  r.append("sent_at", nat64(s.sent_at));
  r.append("envelope_from", CandidTypeText{s.envelope_from});
  r.append("subject", CandidTypeText{s.subject});
  r.append("sender", CandidTypeText{s.sender});
  r.append("attachments", nat64(s.attachments));
  r.append("preview", CandidTypeText{s.preview});
  r.append("raw_bytes", nat64(s.raw_bytes));
  r.append("folder", nat64(s.folder));
  r.append("sender_address", CandidTypeText{s.sender_address});
  r.append("kept", CandidTypeBool{s.kept});
  r.append("expires_ns", opt_time(retention ? store::expires_ns(*retention, s)
                                            : std::nullopt));
  return r;
}

void reply_page(IC_API &ic_api, const store::Mailbox &box,
                const store::Page &page) {
  const std::optional<store::Retention> retention = store::retention(box.id);
  std::vector<CandidType> elements;
  for (const store::Summary &s : page.items)
    elements.push_back(summary_value(s, retention));
  std::optional<uint64_t> cursor;
  if (page.cursor) cursor = static_cast<uint64_t>(*page.cursor);
  CandidTypeRecord r;
  r.append("items",
           CandidTypeVecOf(summary_value(store::Summary{}, {}), elements));
  r.append("cursor", CandidTypeOptNat64{cursor});
  ic_api.to_wire(r);
}

int64_t to_folder(uint64_t folder) {
  if (folder > static_cast<uint64_t>(store::k_last_folder))
    IC_API::trap("no such folder");
  return static_cast<int64_t>(folder);
}

// The address in lower case, as SQLite's lower() makes it; traps when it is
// not one
std::string address_arg(const std::string &address) {
  if (!store::valid_address(address)) IC_API::trap("not an email address");
  return lower(address);
}

std::optional<int64_t> to_cursor(const std::optional<uint64_t> &cursor) {
  if (!cursor) return std::nullopt;
  return static_cast<int64_t>(*cursor);
}

CandidType seen_value(const std::string &principal,
                      const std::optional<std::string> &name, int64_t at_ns) {
  CandidTypeRecord r;
  r.append("principal", CandidTypePrincipal{principal});
  r.append("name", CandidTypeOptText{name});
  r.append("at_ns", nat64(at_ns));
  return r;
}

CandidType mailbox_value(const store::Entry &e, const std::string &domain) {
  CandidTypeRecord r;
  r.append("local", CandidTypeText{e.local});
  r.append("address", CandidTypeText{e.local + "@" + domain});
  r.append("members", nat64(e.members));
  r.append("message_count", nat64(e.message_count));
  r.append("unseen", nat64(e.unseen));
  r.append("used_bytes", nat64(e.used_bytes));
  r.append("quota_bytes", nat64(e.quota_bytes));
  r.append("uidvalidity", nat64(e.uidvalidity));
  return r;
}

} // namespace

// Open to everyone: this is how a new user learns the principal to hand over,
// and a member which mailboxes they have
namespace {

CandidType address_news_value(bool told) {
  const auto value = [](const store::AddressNews &n) -> CandidType {
    CandidTypeRecord r;
    r.append("address", CandidTypeText{n.address});
    r.append("added_ns", CandidTypeNat64{static_cast<uint64_t>(n.added_ns)});
    std::optional<std::string> by;
    if (!n.added_by.empty())
      by = store::name_of(n.added_by).value_or(n.added_by);
    r.append("added_by", CandidTypeOptText{by});
    r.append("removed", CandidTypeBool{n.removed_ns.has_value()});
    return r;
  };
  std::vector<CandidType> all;
  if (told) {
    for (const store::AddressNews &n :
         store::address_news(static_cast<int64_t>(IC_API::time())))
      all.push_back(value(n));
  }
  const CandidType list = CandidTypeVecOf(value(store::AddressNews{}), all);
  return CandidTypeOptOf(list, list);
}

} // namespace

void mail_me() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  const std::string caller = ic_api.get_caller().get_text();
  const std::string domain = mail_domain(ic_api);
  std::vector<CandidType> mailboxes;
  for (const store::Entry &e : store::member_mailboxes(caller))
    mailboxes.push_back(mailbox_value(e, domain));
  CandidTypeRecord r;
  r.append("principal", CandidTypePrincipal{caller});
  r.append("name", CandidTypeOptText{store::name_of(caller)});
  r.append("is_controller",
           CandidTypeBool{ic_api.is_controller(ic_api.get_caller())});
  r.append("is_admin", CandidTypeBool{is_admin(ic_api)});
  r.append("mailboxes",
           CandidTypeVecOf(mailbox_value(store::Entry{}, ""), mailboxes));
  r.append("backend_version",
           CandidTypeOptText{std::optional<std::string>(k_version)});
  r.append("latest_release", CandidTypeOptText{release::latest()});
  // For those who sign in here, not for every stranger
  r.append("address_news",
           address_news_value(!mailboxes.empty() || is_admin(ic_api)));
  ic_api.to_wire(r);
}

namespace {

void reply_list(IC_API &ic_api) {
  uint64_t folder = 0;
  std::optional<uint64_t> cursor;
  uint64_t limit = 0;
  CandidTypeRecord in;
  in.append("folder", CandidTypeNat64{&folder});
  in.append("cursor", CandidTypeOptNat64{&cursor});
  in.append("limit", CandidTypeNat64{&limit});
  const store::Mailbox box = require_file(read_mailbox(ic_api, {in}));
  reply_page(ic_api, box,
             store::list_messages(box, to_folder(folder), to_cursor(cursor),
                                  page_limit(limit, k_max_page)));
}

void reply_message(IC_API &ic_api) {
  uint64_t uid = 0;
  const store::Mailbox box =
      require_file(read_mailbox(ic_api, {CandidTypeNat64{&uid}}));
  store::Summary summary;
  std::vector<uint8_t> raw;
  if (!store::get_message(box, static_cast<int64_t>(uid), summary, raw)) {
    IC_API::trap("no such message");
  }
  std::vector<CandidType> seen;
  for (const store::SeenBy &s : store::seen_by(box, static_cast<int64_t>(uid)))
    seen.push_back(
        seen_value(s.principal, store::name_of(s.principal), s.at_ns));
  CandidTypeRecord r;
  r.append("summary", summary_value(summary, store::retention(box.id)));
  r.append("raw", CandidTypeVecNat8{raw});
  r.append("seen_by", CandidTypeVecOf(seen_value("", std::nullopt, 0), seen));
  ic_api.to_wire(r);
}

} // namespace

void mail_list() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  reply_list(ic_api);
}

void mail_get() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  reply_message(ic_api);
}

#ifdef EMAIL_CANISTER_TEST_HOOKS
// Updates that do what the queries do, so that dev_last_cost keeps their count,
// the reply's included
void dev_cost_mail_list() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  reply_list(ic_api);
  dev_record_cost(__func__);
}

void dev_cost_mail_get() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  reply_message(ic_api);
  dev_record_cost(__func__);
}
#endif

void mail_search() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  std::string query;
  uint64_t folder = 0;
  std::optional<uint64_t> cursor;
  uint64_t limit = 0;
  CandidTypeRecord in;
  in.append("query", CandidTypeText{&query});
  in.append("folder", CandidTypeNat64{&folder});
  in.append("cursor", CandidTypeOptNat64{&cursor});
  in.append("limit", CandidTypeNat64{&limit});
  const store::Mailbox box = require_file(read_mailbox(ic_api, {in}));
  reply_page(ic_api, box,
             store::search(box, to_folder(folder), query, to_cursor(cursor),
                           page_limit(limit, k_max_page)));
}

// Sets the flags in `set` and clears those in `clear` on each message; a uid
// that does not exist is skipped. Setting the seen flag records that the
// caller opened the message, so a reader sets it on every open.
void mail_set_flags() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  std::vector<uint64_t> uids;
  uint64_t set = 0;
  uint64_t clear = 0;
  const store::Mailbox box = require_writable_file(
      read_mailbox(ic_api, {CandidTypeVecNat64{&uids}, CandidTypeNat64{&set},
                            CandidTypeNat64{&clear}}));
  require_batch(uids);
  if ((set | clear) & ~static_cast<uint64_t>(store::Seen | store::Flagged)) {
    IC_API::trap("unknown flag");
  }
  // Which one would win is not obvious, and a seen mark records who opened it
  if (set & clear) IC_API::trap("a flag both set and cleared");
  if (!store::set_flags(box, uids, static_cast<int64_t>(set),
                        static_cast<int64_t>(clear),
                        ic_api.get_caller().get_text(),
                        static_cast<int64_t>(IC_API::time()))) {
    IC_API::trap("the change failed");
  }
  ic_api.to_wire();
}

// Deletes the messages that are still in the folder, and returns how many.
// Deletion is permanent.
void mail_delete() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  std::vector<uint64_t> uids;
  uint64_t folder = 0;
  const store::Mailbox box = require_writable_file(read_mailbox(
      ic_api, {CandidTypeVecNat64{&uids}, CandidTypeNat64{&folder}}));
  require_batch(uids);
  const int64_t deleted = store::delete_messages(box, uids, to_folder(folder));
  if (deleted < 0) IC_API::trap("the delete failed");
  ic_api.to_wire(nat64(deleted));
}

// Moves messages between the Inbox, Trash and Spam, and returns how many
// moved, the uids moved, and the uids deleted; a uid that does not exist, or
// is in the folder already, is skipped. Mail that arrived longer ago than
// Spam keeps mail (see Retention) is not marked as Spam: it is
// deleted at once.
void mail_move() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  std::vector<uint64_t> uids;
  uint64_t folder = 0;
  const store::Mailbox box = require_writable_file(read_mailbox(
      ic_api, {CandidTypeVecNat64{&uids}, CandidTypeNat64{&folder}}));
  require_batch(uids);
  store::Moved done;
  if (!store::move_messages(box, uids, to_folder(folder),
                            static_cast<int64_t>(IC_API::time()), done))
    IC_API::trap("the move failed");
  ingest::arm(); // to clean out expired mail
  // A reply may carry more results than a caller reads, so a client that
  // reads the count alone still works
  CandidArgs results;
  results.append(nat64(static_cast<int64_t>(done.moved.size())));
  results.append(CandidTypeVecNat64{done.moved});
  results.append(CandidTypeVecNat64{done.deleted});
  results.append(CandidTypeVecNat64{done.unkept});
  ic_api.to_wire(results);
}

// Keeps Inbox messages for ever, past the Inbox's window, or no longer, and
// replies the uids it changed
void mail_keep() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  std::vector<uint64_t> uids;
  bool kept = false;
  const store::Mailbox box = require_writable_file(
      read_mailbox(ic_api, {CandidTypeVecNat64{&uids}, CandidTypeBool{&kept}}));
  require_batch(uids);
  std::vector<uint64_t> changed;
  if (!store::keep_messages(box, uids, kept, changed))
    IC_API::trap("the change failed");
  if (!kept) ingest::arm(); // to clean out expired mail
  ic_api.to_wire(CandidTypeVecNat64{changed});
}

// New mail from the address, as envelope sender or From, goes to Spam, for
// every member of the mailbox. Mail already received stays where it is.
// Replies whether this call blocked it: false when it was blocked already.
// At 1,000 addresses the oldest block makes room.
void mail_block() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  std::string address;
  const store::Mailbox box =
      require_writable_file(read_mailbox(ic_api, {CandidTypeText{&address}}));
  const std::optional<bool> added =
      store::block(box, address_arg(address), ic_api.get_caller().get_text(),
                   static_cast<int64_t>(IC_API::time()));
  if (!added) IC_API::trap("the block failed");
  ic_api.to_wire(CandidTypeBool{*added});
}

// Replies whether the address was blocked
void mail_unblock() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  std::string address;
  const store::Mailbox box =
      require_writable_file(read_mailbox(ic_api, {CandidTypeText{&address}}));
  const std::optional<bool> removed = store::unblock(box, address_arg(address));
  if (!removed) IC_API::trap("the unblock failed");
  ic_api.to_wire(CandidTypeBool{*removed});
}

void mail_blocked() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  const store::Mailbox box = require_file(read_mailbox(ic_api, {}));
  const auto value = [](const store::Blocked &b,
                        const std::optional<std::string> &name) {
    CandidTypeRecord r;
    r.append("address", CandidTypeText{b.address});
    r.append("blocked_by", CandidTypePrincipal{b.blocked_by});
    r.append("name", CandidTypeOptText{name});
    r.append("at_ns", nat64(b.at_ns));
    return r;
  };
  // An empty list would pass for a cleared one
  const auto list = store::blocked(box);
  if (!list) IC_API::trap("the blocked list cannot be read");
  std::vector<CandidType> items;
  // Few members block, so each name is looked up once
  std::map<std::string, std::optional<std::string>> names;
  for (const store::Blocked &b : *list) {
    auto name = names.find(b.blocked_by);
    if (name == names.end())
      name = names.emplace(b.blocked_by, store::name_of(b.blocked_by)).first;
    items.push_back(value(b, name->second));
  }
  ic_api.to_wire(CandidTypeVecOf(value(store::Blocked{}, std::nullopt), items));
}
