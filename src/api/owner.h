// A mailbox the caller is a member of. Every owner method names its mailbox
// by its local part, and an admin or a controller gets no override.

#pragma once

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <vector>

#include "agent_store.h"
#include "allowlist.h"
#include "draft_store.h"
#include "hold.h"
#include "ic_api.h"
#include "ic_async.h"
#include "mail_store.h"
#include "outbox_store.h"

// What a refused caller is told, by the methods and by the inspection of an
// update call before it is accepted (inspect.cpp)
inline const char *const k_controllers_only = "controllers only";
inline const char *const k_admins_only = "admins only";
inline const char *const k_webmail_only =
    "only the webmail's canister can call this method";
inline const char *const k_no_mailbox = "no such mailbox for this principal";

inline int64_t now_ns() { return static_cast<int64_t>(IC_API::time()); }

// Traps with why something was refused, unless that is empty
inline void trap_if(const std::string &refused) {
  if (!refused.empty()) IC_API::trap(refused);
}

// DFINITY's SMTP gateways, which deliver the mail
inline const char *const k_gateway =
    "ttvgm-eefjs-h2pqz-huxqk-ld2c3-rcwbm-a2tik-35hex-pm2jn-l6glo-oae";

// For the bridge, which sees all sent mail, and the test build's methods
inline void require_controller(IC_API &ic_api) {
  CandidTypePrincipal caller = ic_api.get_caller();
  if (!ic_api.is_controller(caller)) IC_API::trap(k_controllers_only);
}

// Whether the caller may use the admin methods: whoever was given the role,
// and every controller, who needs none
inline bool is_admin(IC_API &ic_api) {
  CandidTypePrincipal caller = ic_api.get_caller();
  return ic_api.is_controller(caller) ||
         store::has_admin_role(caller.get_text());
}

// For the admin methods. Read at every call, so a role taken away ends at once.
inline void require_admin(IC_API &ic_api) {
  if (!is_admin(ic_api)) IC_API::trap(k_admins_only);
  hold::refuse();
}

// A time in nanoseconds as an opt nat64, null when there is none
inline CandidTypeOptNat64 opt_time(const std::optional<int64_t> &ns) {
  std::optional<uint64_t> value;
  if (ns) value = static_cast<uint64_t>(std::max<int64_t>(*ns, 0));
  return CandidTypeOptNat64{value};
}

inline CandidTypeNat64 nat64(int64_t value) {
  return CandidTypeNat64{static_cast<uint64_t>(value)};
}

// A page's size as the caller asked, where 0 or too many means `max`
inline int64_t page_limit(uint64_t limit, uint64_t max) {
  return static_cast<int64_t>(limit == 0 || limit > max ? max : limit);
}

// The domain of this canister's addresses: the one an admin set, or else its
// own icp0.io name
inline std::string mail_domain(IC_API &ic_api) {
  std::string domain = store::domain();
  if (domain.empty())
    domain = ic_api.get_canister_self().get_text() + ".icp0.io";
  return domain;
}

// Whether the call certainly did not run, as the canister does not exist or has
// no such method. The IC's words for the latter name the method in quotes, which
// a canister's own message would not.
inline bool never_ran(const IC_CallError &error, const std::string &method) {
  return error.kind == IC_CallError::Kind::CallRejected &&
         (error.reject_code == IC_RejectCode::DestinationInvalid ||
          (error.reject_message.find("has no ") != std::string::npos &&
           error.reject_message.find("method '" + method + "'") !=
               std::string::npos));
}

inline std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return s;
}

// Another canister's text in one line of at most `bytes`, cut between two
// characters
inline std::string clip(std::string text, size_t bytes) {
  if (text.size() > bytes) {
    while (bytes > 0 &&
           (static_cast<unsigned char>(text[bytes]) & 0xC0) == 0x80)
      --bytes;
    text.resize(bytes);
  }
  std::replace_if(
      text.begin(), text.end(),
      [](unsigned char c) { return c < 0x20 || c == 0x7f; }, ' ');
  return text;
}

// An unknown address and a mailbox the caller is not a member of are refused
// alike, so that a stranger learns nothing about which addresses exist. Local
// parts are stored in lower case, so any case names the mailbox.
inline store::Entry require_mailbox(IC_API &ic_api, const std::string &local) {
  store::Entry entry;
  if (!store::member_mailbox(ic_api.get_caller().get_text(), lower(local),
                             entry)) {
    IC_API::trap(k_no_mailbox);
  }
  hold::refuse();
  return entry;
}

// The caller, for a setting of their own: only a member of a mailbox keeps
// one, and anyone else is told `refused`
inline std::string require_member(IC_API &ic_api, const char *refused) {
  const std::string caller = ic_api.get_caller().get_text();
  if (!store::is_member(caller)) IC_API::trap(refused);
  hold::refuse();
  return caller;
}

// Reads a mailbox method's arguments, the mailbox's local part and then
// `rest`, and returns the mailbox once the caller is a member of it
inline store::Entry read_mailbox(IC_API &ic_api,
                                 std::initializer_list<CandidType> rest) {
  std::string local;
  CandidArgs args;
  args.append(CandidTypeText{&local});
  for (const CandidType &arg : rest)
    args.append(arg);
  ic_api.from_wire(args);
  return require_mailbox(ic_api, local);
}

// Opens the file, or returns why it cannot be used now
inline std::string open_file(const store::Entry &entry, store::Mailbox &box) {
  if (std::string why = store::unusable(entry); !why.empty()) return why;
  box = {entry.id, db::mailbox(entry.id)};
  return box.file == nullptr ? "busy: the mailbox cannot be opened, try again"
                             : "";
}

// For a write: refused while a download holds the file. Unlike busy, it can
// last minutes, so the webmail does not retry it.
inline std::string open_writable_file(const store::Entry &entry,
                                      store::Mailbox &box) {
  if (store::frozen(entry.export_until_ns))
    return "downloading: the mailbox is being downloaded, try again once that "
           "ends";
  return open_file(entry, box);
}

inline store::Mailbox require_file(const store::Entry &entry) {
  store::Mailbox box{};
  trap_if(open_file(entry, box));
  return box;
}

inline store::Mailbox require_writable_file(const store::Entry &entry) {
  store::Mailbox box{};
  trap_if(open_writable_file(entry, box));
  return box;
}

const size_t k_max_batch = 200; // messages deleted, moved or flagged at once

inline void require_batch(const std::vector<uint64_t> &ids) {
  if (ids.size() > k_max_batch) IC_API::trap("too many messages at once");
}

// The id of the message that the member sent as this client_id before, to
// answer a retry: within the dedupe window, also when it was deleted since, but
// not while it still waited to be sent the first time, and later for as long as
// the mailbox has it. Traps when it went from another mailbox of theirs: the
// first try may have gone out, and a message cannot be recalled. Defined in
// outbox_api.cpp.
std::optional<int64_t> already_sent(const store::Mailbox &box,
                                    const store::NewOutbox &message);

// Queues the message from the mailbox, as the member `message.sent_by`, and
// replies its id, or the one of already_sent. Traps when it cannot be queued.
// Defined in outbox_api.cpp.
int64_t queue_message(const store::Mailbox &box,
                      const store::NewOutbox &message);

// Reads a SendRequest into `message`, with `attachment` for one at a time: both
// must outlive the reading. Defined in outbox_api.cpp.
CandidTypeRecord send_request(store::NewOutbox &message,
                              store::OutboxAttachment &attachment);

// Leaves the draft in the mailbox as the agent, and sets its id. Returns why it
// was refused, or an empty string; it does not trap for a refusal. This is all
// an agent can do to drafts. Defined in draft_api.cpp.
std::string draft_of_agent(const store::AgentCaller &agent,
                           const std::string &local, store::Draft &draft);

// A mail as an agent reads it. Everything but the times and numbers is the
// sender's word, cleaned of what no reader sees (readable.h).
struct AgentMail {
  struct Attachment {
    std::string name; // or empty
    std::string type;
    uint64_t bytes{0};
  };
  struct Invitation {
    bool canceled{false};
    std::string title;
    std::string place;
    std::string organizer; // the address
    std::string starts;    // as iCalendar has it, with its time zone
    std::string ends;
    std::string lasts; // or this, as in "PT3600S", when it has no end
    bool repeats{false};
    std::string date; // the one of a repeating event that it is about, or empty
    // Of one that is canceled: whether it is for all guests, or some of them
    // are no longer invited
    bool for_all{false};
  };
  store::Summary summary; // with the subject and sender as they were stored
  std::string from;
  std::string subject;
  std::vector<std::string> to, cc, reply_to;
  uint64_t more_addresses{0}; // in none of the three
  std::vector<Attachment> attachments;
  uint64_t more_attachments{0};
  std::optional<Invitation> invitation;
  std::string text; // one page of it
  uint64_t pages{1};
  int64_t hidden{0}; // the characters of the text that no reader sees
  bool cut{false};   // whether the text goes on where it could not be read
};

const size_t k_text_page_bytes = 40'000;

// Reads the page, from 1, of the message in the mailbox as the agent. Returns
// why it was refused, or an empty string; it does not trap for a refusal.
// Marks nothing as seen. Defined in agent_mail.cpp.
std::string mail_of_agent(const store::AgentCaller &agent,
                          const std::string &local, uint64_t uid, uint64_t page,
                          AgentMail &mail);

// Whether the URL is that of a mailbox's calendar feed. Defined in
// calendar_api.cpp.
bool is_feed(const std::string &url);
