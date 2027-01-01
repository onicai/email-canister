// Durable outgoing mail. A message moves through these states:
//
//   Queued -> Sending -> Sent | Rejected | Unknown
//
// Sending means a call may have reached the bridge. Retries reuse the same
// key, and the bridge reports the first outcome, so a retry never sends twice.
// For the same reason they go to the bridge that had the first call, also when
// the deployment has another one meanwhile. A bridge that cannot send the
// message yet says "later": it is then Queued again, and free to go to another
// bridge. Only the owner can start a new attempt, which gets a new key.
//
// A bridge may also report by itself: an outcome that it did not know when it
// was asked, and the addresses a sent message did not reach.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "allowlist.h"
#include "claim.h"

namespace store {

// Of a message, or a draft of one
const size_t k_max_recipients = 50;
const size_t k_max_subject = 998; // RFC 5322 line limit

enum OutboxState : int64_t {
  OutQueued = 0,
  OutSending = 1,
  OutSent = 2,
  OutRejected = 3,
  OutUnknown = 4
};

struct OutboxAttachment {
  std::string filename;
  std::vector<uint8_t> content;
};

struct NewOutbox {
  std::string sent_by; // the member's principal
  std::string client_id;
  std::vector<std::string> to;
  std::vector<std::string> cc;
  std::vector<std::string> bcc;
  std::string subject;
  std::string html_body;
  std::vector<OutboxAttachment> attachments;
};

// An address that a sent message did not reach, or whose owner marked it as
// spam
struct OutboxFailure {
  std::string address;
  std::string kind; // k_bounced or k_complained
  std::string reason;
  int64_t at_ns{0};
};

inline const char *const k_bounced = "bounced";
inline const char *const k_complained = "complained";

struct OutboxSummary {
  int64_t id{0};
  int64_t state{0};
  int64_t attempts{0};
  int64_t created_ns{0};
  std::vector<std::string> to;
  std::vector<std::string> cc;
  std::vector<std::string> bcc;
  std::string subject;
  int64_t attachments{0};
  int64_t bytes{0};
  std::string last_error;
  std::string sent_by;
  int64_t done_ns{0}; // when it was sent, rejected or became unknown
  bool kept{false};   // a member keeps it for ever
  // When it is tried again, of a message that a bridge said must wait
  std::optional<int64_t> retry_ns;
  std::vector<OutboxFailure> failures;
};

// Finds up to `limit` messages, neither queued nor being sent, written and
// done with before `before_ns`, and with `remove` deletes them in the
// caller's MailboxWrite and gives their bytes back to the quota. Returns how
// many, or -1.
int64_t outbox_expire(const Mailbox &box, int64_t before_ns, int64_t limit,
                      bool remove);
// How many such messages are from `from_ns` up to `before_ns`, or -1
int64_t outbox_count_expiring(const Mailbox &box, int64_t from_ns,
                              int64_t before_ns);

struct OutboxPage {
  std::vector<OutboxSummary> items;
  std::optional<int64_t> cursor;
};

// What the bridge needs for one attempt
struct OutboxRequest {
  int64_t mailbox{0};
  int64_t id{0};
  int64_t generation{0};
  int64_t attempts{0}; // this call's number in the generation
  std::string bridge;  // that gets the call, or empty when there is none
  bool first{false};   // no bridge can have it from an earlier call
  std::string key;
  std::string from_username;
  std::vector<std::string> to;
  std::vector<std::string> cc;
  std::vector<std::string> bcc;
  std::string subject;
  std::string html_body;
  std::vector<std::pair<std::string, std::string>> attachments; // base64
};

// What a message takes, with its attachments as they are
int64_t payload_bytes(const NewOutbox &m);

std::string bridge();
// Remembers the one before it, which may still have an outcome to tell
bool set_bridge(const std::string &principal);
// Whether the principal is the bridge, or the one before it
bool known_bridge(const std::string &principal);

// Why no message, or draft of one, can have these, or an empty string
std::string refuse_envelope(const std::vector<std::string> &to,
                            const std::vector<std::string> &cc,
                            const std::vector<std::string> &bcc,
                            const std::string &subject);

// The size of the request the bridge will receive and post: text as escaped
// in JSON, attachments in base64
size_t outbox_encoded_size(const NewOutbox &message);

// The message `principal` sent as `client_id` since `since_ns`: its mailbox,
// that mailbox's local part, and its id there
Lookup sent_from(const std::string &principal, const std::string &client_id,
                 int64_t since_ns, int64_t &mailbox, std::string &local,
                 int64_t &id);
// Records that send, and forgets some of those before `since_ns`
bool record_send(const std::string &principal, const std::string &client_id,
                 int64_t mailbox, int64_t id, int64_t now_ns, int64_t since_ns);

// The message in this mailbox that `principal` sent as `client_id`, however
// long ago: the file knows its own messages after the registry forgot them
Lookup outbox_find(const Mailbox &box, const std::string &principal,
                   const std::string &client_id, int64_t &id);

enum class Enqueue { Stored, OverQuota, Failed };
// Ids come from the registry and are never given out twice, not even after a
// purge, so neither is a bridge key. The caller must have looked for an earlier
// message with this client_id.
Enqueue outbox_enqueue(const Mailbox &box, const NewOutbox &message,
                       int64_t now_ns, int64_t &id);

// Picks the message due next, in the enabled mailbox due first, and leases it
// until now + lease. Again means the pump can go on at once: the mailbox had
// nothing due after all, or its message has been Sending for `abandon_ns`
// and becomes Unknown without a call, since the bridge may have forgotten its
// key by the time a retry would reach it, or it has waited for `give_up_ns`
// and becomes Rejected, or that the mailbox's file cannot be opened, which
// holds the mailbox until now + lease. On Failed,
// `request.mailbox` names the mailbox when one was picked.
Claim outbox_claim(int64_t now_ns, int64_t lease_ns, int64_t abandon_ns,
                   int64_t give_up_ns, OutboxRequest &request);

// Makes a mailbox's outbox due again only at `due_ns`, so that one whose claim
// failed holds up no other. Its next own write makes it due as before.
bool outbox_defer(int64_t mailbox, int64_t due_ns);

// The earliest time something is due, false when nothing is waiting or, with
// `failed` set, when that cannot be read
bool outbox_next_due(int64_t &at_ns, bool &failed);

// Sending: the bridge is still at it. Later: it sent nothing, and nothing
// is under way. Retry: no answer that can be read.
enum class Outcome { Sent, Rejected, Unknown, Sending, Later, Retry };

struct OutboxTiming {
  // Retries go on for so long; after that the message is Unknown, or while
  // the bridge says that it is still sending, asked for only this often
  int64_t deadline_ns;
  int64_t sending_ns; // then it is Unknown too
  // A message told to wait is tried after as long as it has waited so far,
  // but between these two, and given up as not sent after the third
  int64_t later_first_ns;
  int64_t later_most_ns;
  int64_t later_give_up_ns;
};

// Ignored when the owner has started a new attempt since this one, or deleted
// the message, or the mailbox is purged; Later also when another call is out
// since, which may have sent it.
void outbox_apply(const OutboxRequest &request, Outcome outcome,
                  const std::string &detail, int64_t now_ns,
                  const OutboxTiming &timing);

// What a bridge tells by itself about one attempt
struct OutboxReport {
  std::string key;
  std::string kind; // sent, rejected, k_bounced or k_complained
  std::vector<std::string> recipients;
  std::string reason;
  int64_t at_ns{0};
};
// Takes a report of `bridge`, once: the same one again changes nothing. One
// about a message that is gone, or was sent through another bridge, or of an
// unknown kind, is dealt with too. False when the mailbox cannot be written to
// now, so that the bridge has to bring it again.
bool outbox_report(const std::string &bridge, const OutboxReport &report,
                   int64_t now_ns);

OutboxPage outbox_list(const Mailbox &box, std::optional<int64_t> cursor,
                       int64_t limit);
bool outbox_get(const Mailbox &box, int64_t id, OutboxSummary &summary,
                std::string &html_body,
                std::vector<OutboxAttachment> &attachments);

// Return why it was refused, or an empty string
std::string outbox_resend(const Mailbox &box, int64_t id, int64_t now_ns);
std::string outbox_delete(const Mailbox &box, int64_t id);
// Keeps the message for ever, or no longer: the sent window then applies
std::string outbox_keep(const Mailbox &box, int64_t id, bool kept);
// Deletes the messages in one write, and fills `deleted` with their ids. One
// that is being sent, or is not there, is skipped. False when the write
// failed, when nothing changed.
bool outbox_delete_many(const Mailbox &box, const std::vector<uint64_t> &ids,
                        std::vector<uint64_t> &deleted);

// RFC 4648 4, with padding and without line ends
std::string base64(const void *data, size_t size);

} // namespace store
