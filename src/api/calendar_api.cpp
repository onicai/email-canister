// A mailbox's calendar (see calendar_store.h), and its feed over HTTP: an
// iCalendar file at /cal/<token>.ics that calendar apps subscribe to. The
// token is the only secret, so anyone who has the address reads the calendar.

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "allowlist.h"
#include "api.h"
#include "calendar_store.h"
#include "ic_api.h"
#include "ic_async.h"
#include "ic_management.h"
#include "ingest.h"
#include "mail_store.h"
#include "owner.h"
#include "sha256.h"

namespace {

const uint64_t k_max_page = 200;
const size_t k_page_bytes = 1'500'000; // under the 2 MB reply of a query
const size_t k_token_bytes = 16;
const size_t k_max_answer_subject = 200; // bytes: a title may be longer

CandidType zone_value(const store::TimeZone &zone) {
  CandidTypeRecord r;
  r.append("tzid", CandidTypeText{zone.tzid});
  r.append("block", CandidTypeText{zone.block});
  return r;
}

CandidType invitation_value(const store::InvitationInfo &info) {
  std::vector<CandidType> zones;
  for (const store::TimeZone &zone : info.zones)
    zones.push_back(zone_value(zone));
  CandidTypeRecord r;
  r.append("sender", CandidTypeText{info.sender});
  r.append("accepted", CandidTypeBool{info.accepted});
  r.append("vtimezones", CandidTypeVecOf(zone_value(store::TimeZone{}), zones));
  std::optional<std::string> organizer;
  if (!info.organizer.empty()) organizer = info.organizer;
  r.append("organizer", CandidTypeOptText{organizer});
  return r;
}

CandidType event_value(const store::Event &e) {
  CandidTypeRecord r;
  r.append("uid", CandidTypeText{e.uid});
  r.append("vevent", CandidTypeText{e.vevent});
  r.append("starts", nat64(e.starts));
  r.append("ends", nat64(e.ends));
  r.append("modified_ns", nat64(e.modified_ns));
  const CandidType none = invitation_value(store::InvitationInfo{});
  r.append("invitation",
           e.invitation ? CandidTypeOptOf(none, invitation_value(*e.invitation))
                        : CandidTypeOptOf(none));
  return r;
}

int64_t seconds(uint64_t value) {
  // Keeps a far-ahead end inside SQLite's integers
  const uint64_t max = static_cast<uint64_t>(INT64_MAX);
  return static_cast<int64_t>(value > max ? max : value);
}

// The token in "/cal/<token>.ics", where a token is lower-case hex, or empty
std::string token_of(const std::string &url) {
  std::string_view path(url);
  path = path.substr(0, path.find('?'));
  const std::string_view prefix = "/cal/";
  const std::string_view suffix = ".ics";
  if (path.size() != prefix.size() + 2 * k_token_bytes + suffix.size() ||
      path.substr(0, prefix.size()) != prefix ||
      path.substr(path.size() - suffix.size()) != suffix) {
    return "";
  }
  const std::string_view token = path.substr(prefix.size(), 2 * k_token_bytes);
  for (char c : token) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return "";
  }
  return std::string(token);
}

// Within a header's line, cut inside no character
std::string subject_of(std::string subject) {
  size_t cut = std::min(subject.size(), k_max_answer_subject);
  while (cut < subject.size() &&
         (static_cast<unsigned char>(subject[cut]) & 0xC0) == 0x80)
    --cut;
  subject.resize(cut);
  return subject;
}

// Text as HTML shows it
std::string html_text(const std::string &text) {
  std::string out;
  for (char c : text) {
    if (c == '&') out += "&amp;";
    else if (c == '<') out += "&lt;";
    else if (c == '>') out += "&gt;";
    else if (c == '"') out += "&quot;";
    else out.push_back(c);
  }
  return out;
}

// A client id that differs for each event, kind and moment, so that the
// outbox's dedupe never takes a later click for a retry: each sends again
std::string client_id(const std::string &kind, const std::string &event,
                      int64_t now) {
  const std::string key = event + "\n" + std::to_string(now);
  return kind + "-" +
         sha256_hex(reinterpret_cast<const uint8_t *>(key.data()), key.size())
             .substr(0, 32);
}

// Sends a member's event to guests, as an invitation, or a cancellation,
// in the mailbox's sent mail. Replies the message's id. By mail (RFC 6047),
// as the attachment invite.ics: the relay names no `method=` for it (2.4).
void send_to_guests(const char *method, bool cancel) {
  IC_API ic_api(CanisterUpdate{method}, false);
  std::string uid;
  std::vector<std::string> guests;
  const store::Entry entry =
      read_mailbox(ic_api, {CandidTypeText{&uid}, CandidTypeVecText{&guests}});
  const store::Mailbox box = require_writable_file(entry);
  const auto now = static_cast<int64_t>(IC_API::time());
  const std::string address = entry.local + "@" + mail_domain(ic_api);
  store::Invite invite;
  const std::optional<std::string> refused = store::invite_of(
      box, uid, address, guests, cancel, now / 1'000'000'000, invite);
  if (!refused) IC_API::trap("the event could not be read");
  if (!refused->empty()) IC_API::trap(*refused);

  const std::string title = invite.title.empty() ? "(no title)" : invite.title;
  store::NewOutbox message;
  message.sent_by = ic_api.get_caller().get_text();
  message.client_id = client_id(cancel ? "cancel" : "invite", uid, now);
  message.to = guests;
  // The same for a change: a guest's calendar tells it by its SEQUENCE
  message.subject =
      subject_of((cancel ? "Cancelled: " : "Invitation: ") + title);
  message.html_body =
      "<p>" + html_text(address) +
      (cancel ? " cancelled this event: " : " invites you to this event: ") +
      "<b>" + html_text(title) + "</b></p>" +
      (cancel ? "" : "<p>Open the attached invitation to answer it.</p>");
  message.attachments = {
      {"invite.ics",
       std::vector<uint8_t>(invite.ics.begin(), invite.ics.end())}};
  ic_api.to_wire(nat64(queue_message(box, message)));
}

IC_HttpResponse plain(uint16_t status, const std::string &text) {
  IC_HttpResponse response;
  response.status_code = status;
  response.headers = {{"Content-Type", "text/plain; charset=utf-8"}};
  response.body.assign(text.begin(), text.end());
  return response;
}

std::string hex(const std::vector<uint8_t> &bytes, size_t count) {
  static const char digits[] = "0123456789abcdef";
  std::string out;
  for (size_t i = 0; i < count && i < bytes.size(); ++i) {
    out.push_back(digits[bytes[i] >> 4]);
    out.push_back(digits[bytes[i] & 15]);
  }
  return out;
}

// Gives the calendar a new secret address; any earlier one stops working
IC_Async feed_reset_async() {
  IC_API ic_api(CanisterUpdate{"mail_cal_feed_reset"}, false);
  std::string local;
  ic_api.from_wire(CandidTypeText{&local});
  require_writable_file(require_mailbox(ic_api, local));
  IC_CallResult<IC_Blob> random = co_await IC_Management::raw_rand();
  if (!random || random->size() < k_token_bytes)
    IC_API::trap("no randomness for the address, try again");
  // The call above let other calls run: the caller's membership and the file
  // are read again
  const store::Mailbox box =
      require_writable_file(require_mailbox(ic_api, local));
  const std::string token = hex(*random, k_token_bytes);
  if (!store::set_feed_token(box.id, token))
    IC_API::trap("the address could not be stored");
  ic_api.to_wire(CandidTypeText{token});
}

// mail_cal_add. A message whose signature needs a key not known yet, as after
// an upgrade emptied the keys, waits for it to be fetched once
// (docs/protocols.md, D34).
IC_Async add_async() {
  IC_API ic_api(CanisterUpdate{"mail_cal_add"}, false);
  std::string local;
  uint64_t uid = 0;
  CandidArgs args;
  args.append(CandidTypeText{&local});
  args.append(CandidTypeNat64{&uid});
  ic_api.from_wire(args);
  std::optional<bool> added;
  std::string refused;
  for (int round = 0; round < 2; ++round) {
    // Read again after the fetch, which let other calls run
    const store::Mailbox box =
        require_writable_file(require_mailbox(ic_api, local));
    std::optional<dkim::KeyName> wanted;
    added = store::add_invitation(box, static_cast<int64_t>(uid),
                                  static_cast<int64_t>(IC_API::time()), refused,
                                  round == 0 ? &wanted : nullptr);
    if (!wanted) break;
    co_await ingest::fetch_dkim_key(*wanted);
  }
  if (!added) IC_API::trap("the invitation could not be added");
  if (!refused.empty()) IC_API::trap(refused);
  ic_api.to_wire(CandidTypeBool{*added});
}

} // namespace

// The events overlapping a window, in UTC seconds: [from, to)
void mail_cal_list() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  uint64_t from = 0;
  uint64_t to = 0;
  std::optional<uint64_t> cursor;
  uint64_t limit = 0;
  CandidTypeRecord in;
  in.append("from", CandidTypeNat64{&from});
  in.append("to", CandidTypeNat64{&to});
  in.append("cursor", CandidTypeOptNat64{&cursor});
  in.append("limit", CandidTypeNat64{&limit});
  const store::Mailbox box = require_file(read_mailbox(ic_api, {in}));
  std::optional<int64_t> after;
  if (cursor) after = seconds(*cursor);
  const auto page =
      store::list_events(box, seconds(from), seconds(to), after,
                         page_limit(limit, k_max_page), k_page_bytes);
  if (!page) IC_API::trap("the calendar cannot be read");
  std::vector<CandidType> items;
  for (const store::Event &e : page->items)
    items.push_back(event_value(e));
  std::optional<uint64_t> next;
  if (page->cursor) next = static_cast<uint64_t>(*page->cursor);
  CandidTypeRecord r;
  r.append("items", CandidTypeVecOf(event_value(store::Event{}), items));
  r.append("cursor", CandidTypeOptNat64{next});
  ic_api.to_wire(r);
}

// Adds or replaces an event, by its uid
void mail_cal_put() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  store::Event event;
  uint64_t starts = 0;
  uint64_t ends = 0;
  store::TimeZone zone;
  std::vector<store::TimeZone> zones;
  CandidTypeRecord in;
  in.append("uid", CandidTypeText{&event.uid});
  in.append("vevent", CandidTypeText{&event.vevent});
  in.append("starts", CandidTypeNat64{&starts});
  in.append("ends", CandidTypeNat64{&ends});
  in.append("vtimezones", CandidTypeVecOf(
                              [&]() -> CandidType {
                                zone = {};
                                CandidTypeRecord r;
                                r.append("tzid", CandidTypeText{&zone.tzid});
                                r.append("block", CandidTypeText{&zone.block});
                                return r;
                              },
                              [&]() { zones.push_back(zone); }));
  const store::Mailbox box = require_writable_file(read_mailbox(ic_api, {in}));
  event.starts = seconds(starts);
  event.ends = seconds(ends);
  event.modified_ns = static_cast<int64_t>(IC_API::time());
  const std::optional<std::string> refused =
      store::put_event(box, event, zones);
  if (!refused) IC_API::trap("the event could not be stored");
  if (!refused->empty()) IC_API::trap(*refused);
  ic_api.to_wire();
}

// Replies whether there was such an event
void mail_cal_delete() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  std::string uid;
  const store::Mailbox box =
      require_writable_file(read_mailbox(ic_api, {CandidTypeText{&uid}}));
  const std::optional<bool> deleted = store::delete_event(box, uid);
  if (!deleted) IC_API::trap("the delete failed");
  ic_api.to_wire(CandidTypeBool{*deleted});
}

// Accepts an invitation, which puts it in the feed; nothing is sent. Replies
// whether it was not answered yet.
void mail_cal_accept() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  std::string uid;
  const store::Mailbox box =
      require_writable_file(read_mailbox(ic_api, {CandidTypeText{&uid}}));
  const std::optional<bool> accepted = store::accept_invitation(box, uid);
  if (!accepted) IC_API::trap("the invitation could not be accepted");
  ic_api.to_wire(CandidTypeBool{*accepted});
}

// Accepts or declines an invitation, and sends the answer to its organizer as
// a calendar reply (RFC 5546), in the mailbox's sent mail. For one date of a
// repeat both are for the whole event. Declining deletes the event, which then
// stays deleted, as mail_cal_delete. Replies the message's id.
void mail_cal_answer() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  std::string uid;
  bool accept = false;
  const store::Entry entry =
      read_mailbox(ic_api, {CandidTypeText{&uid}, CandidTypeBool{&accept}});
  const store::Mailbox box = require_writable_file(entry);
  const auto now = static_cast<int64_t>(IC_API::time());
  const std::string address = entry.local + "@" + mail_domain(ic_api);
  store::Answer answer;
  const std::optional<std::string> refused =
      store::answer_of(box, uid, accept, address, now / 1'000'000'000, answer);
  if (!refused) IC_API::trap("the invitation could not be read");
  if (!refused->empty()) IC_API::trap(*refused);

  store::NewOutbox message;
  message.sent_by = ic_api.get_caller().get_text();
  message.client_id =
      client_id(accept ? "accept" : "decline", answer.event, now);
  message.to = {answer.organizer};
  message.subject =
      subject_of(std::string(accept ? "Accepted: " : "Declined: ") +
                 (answer.title.empty() ? "(no title)" : answer.title));
  message.html_body = "<p>" + address + (accept ? " accepted" : " declined") +
                      " this invitation.</p>";
  message.attachments = {
      {"invite.ics",
       std::vector<uint8_t>(answer.ics.begin(), answer.ics.end())}};
  const int64_t id = queue_message(box, message);
  // A trap from here on takes the message back too
  const std::optional<bool> done =
      accept ? store::accept_invitation(box, answer.event)
             : store::delete_event(box, answer.event);
  if (!done) IC_API::trap("the invitation could not be answered");
  ic_api.to_wire(nat64(id));
}

// Sends the event to these guests, each an ATTENDEE of it, as an invitation
// (RFC 5546 REQUEST) from the mailbox, its ORGANIZER. Replies the message's
// id.
void mail_cal_invite() { send_to_guests(__func__, false); }

// Tells these guests that the event is cancelled for them: all its guests
// before it is deleted, or those taken off it. Replies the message's id.
void mail_cal_uninvite() { send_to_guests(__func__, true); }

// Adds the invitation in a message, also one a member deleted. Replies
// whether the calendar changed: false when it had it already.
void mail_cal_add() { add_async(); }

// The token of the calendar's secret address, or null while it is not shared
void mail_cal_feed() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  const store::Entry entry = read_mailbox(ic_api, {});
  const std::optional<std::string> token = store::feed_token(entry.id);
  if (!token) IC_API::trap("the calendar cannot be read");
  std::optional<std::string> shared;
  if (!token->empty()) shared = *token;
  ic_api.to_wire(CandidTypeOptText{shared});
}

void mail_cal_feed_reset() { feed_reset_async(); }

// Stops sharing the calendar: its address stops working
void mail_cal_feed_stop() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  const store::Mailbox box = require_writable_file(read_mailbox(ic_api, {}));
  if (!store::set_feed_token(box.id, ""))
    IC_API::trap("the address could not be removed");
  ic_api.to_wire();
}

bool is_feed(const std::string &url) {
  const std::string token = token_of(url);
  int64_t id = 0;
  std::string local;
  return !token.empty() &&
         store::feed_mailbox(token, id, local) == store::Lookup::Found;
}

// A query reply is not certified, so the feed is served by the update call
// the gateway makes when it is told to upgrade. Only a known address is
// upgraded, so that a stranger's guesses cost no update calls: the inspection
// refuses those sent without asking here first (inspect.cpp).
void http_request() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  IC_HttpRequest request;
  ic_api.from_wire(request);
  if (!is_feed(request.url)) {
    ic_api.to_wire(plain(404, "Not found\n"));
    return;
  }
  if (request.method != "GET" && request.method != "HEAD") {
    IC_HttpResponse response = plain(405, "Method not allowed\n");
    response.headers.push_back({"Allow", "GET, HEAD"});
    ic_api.to_wire(response);
    return;
  }
  IC_HttpResponse response;
  response.upgrade = true;
  ic_api.to_wire(response);
}

void http_request_update() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  IC_HttpUpdateRequest request;
  ic_api.from_wire(request);
  const std::string token = token_of(request.url);
  int64_t id = 0;
  std::string local;
  const store::Lookup found = token.empty()
                                  ? store::Lookup::Missing
                                  : store::feed_mailbox(token, id, local);
  if (found == store::Lookup::Missing) {
    ic_api.to_wire(plain(404, "Not found\n"));
    return;
  }
  std::optional<std::string> body;
  if (found == store::Lookup::Found) {
    if (sqlite3 *file = store::mailbox_file(id))
      body = store::feed(file, local + "@" + mail_domain(ic_api),
                         static_cast<int64_t>(IC_API::time() / 1'000'000'000));
  }
  if (!body) {
    IC_HttpResponse response = plain(503, "Try again later\n");
    response.headers.push_back({"Retry-After", "60"});
    ic_api.to_wire(response);
    return;
  }
  IC_HttpResponse response;
  // The media type of RFC 5545 8.1
  response.headers = {
      {"Content-Type", "text/calendar; charset=utf-8"},
      {"Cache-Control", "no-cache"},
      // Another deployment's webmail reads it from the browser
      {"Access-Control-Allow-Origin", "*"},
  };
  if (request.method != "HEAD")
    response.body.assign(body->begin(), body->end());
  ic_api.to_wire(response);
}
