// The mail in a mailbox's file: parsing it, and the owner's view of it.
// Nothing here traps: failures are returned, so that the callers decide.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "allowlist.h"
#include "claim.h"
#include "dkim.h"
#include "outbox_store.h"

namespace store {

// Queued: moved into the file, waiting to be parsed
enum MessageState : int64_t { Queued = 0, Indexed = 1, Quarantined = 2 };

std::string domain();
bool set_domain(const std::string &domain);

// Picks the oldest message waiting to be parsed, in the mailbox after the one
// parsed last, and records the attempt in the registry. That has to be
// committed before the message is processed: the processing may trap. Again
// means it quarantined the message instead, or deferred the mailbox until
// now + `defer_ns` because its file cannot be opened.
Claim claim_parse(int64_t max_attempts, int64_t now_ns, int64_t defer_ns,
                  int64_t &mailbox, int64_t &id);

// A call that never ran gives back the attempt it claimed for message `id`.
// Changes nothing once another message is claimed.
void record_parse_failure(int64_t mailbox, int64_t id, const std::string &error,
                          bool attempted);

// Parses and indexes one message, of a mailbox whose address is in
// `mail_domain`. Returns false on a database failure, which makes the message
// retry. A message that cannot be parsed is quarantined.
bool process(int64_t mailbox, int64_t id, const std::string &mail_domain);

// Adds the invitation in a message to the calendar on a member's request, as
// for mail that arrived before invitations were added, or was in Spam.
// Whether the calendar changed: false when it has the invitation, and with a
// reason in `refused` when it cannot be added. nullopt on failure. When the
// message's signature needs a key that is not known yet, `wanted`, if given,
// is set to it and nothing is added: fetch it and ask again.
std::optional<bool> add_invitation(const Mailbox &box, int64_t uid,
                                   int64_t now_ns, std::string &refused,
                                   std::optional<dkim::KeyName> *wanted);

// Whether the mailbox's index is due a merge: one every `every` messages
bool merge_due(int64_t mailbox, int64_t every);

// One bounded step of FTS5 segment merging
bool merge_index(int64_t mailbox, int64_t pages);

struct IngestStats {
  int64_t queued{0};
  int64_t indexed{0};
  int64_t quarantined{0};       // in the mailboxes: they could not be parsed
  int64_t quarantined_moves{0}; // in the queue: they could not be moved
};
IngestStats ingest_stats();

// Message flags, which the mailbox owner can set
enum MessageFlag : int64_t { Seen = 1, Flagged = 2 };

// Where a message is
enum Folder : int64_t { Inbox = 0, Trash = 1, Spam = 2 };
const int64_t k_last_folder = Spam;

// The unseen count is of the unread mail in the Inbox
inline int64_t counts_unseen(int64_t flags, int64_t folder) {
  return folder == Inbox && (flags & Seen) == 0 ? 1 : 0;
}
#define COUNTS_UNSEEN "flags & 1 = 0 AND folder = 0"

struct Summary {
  int64_t uid{0};
  int64_t state{0};
  int64_t flags{0};
  int64_t modseq{0};
  int64_t received_ns{0};
  int64_t sent_at{0};
  std::string envelope_from;
  std::string subject;
  std::string sender;
  int64_t attachments{0};
  std::string preview;
  int64_t raw_bytes{0};
  int64_t folder{Inbox};
  int64_t folder_ns{0}; // when it left the Inbox, or a member put it back
  // The From address alone, as mail_block takes it. Empty when the message
  // is not parsed yet, or has no such address.
  std::string sender_address;
  bool kept{false}; // a member keeps it in the Inbox for ever
};

// One page, newest first. An absent cursor means there is nothing more.
struct Page {
  std::vector<Summary> items;
  std::optional<int64_t> cursor;
  bool failed = false; // a read went wrong, so mail may be missing
};

Page list_messages(const Mailbox &box, int64_t folder,
                   std::optional<int64_t> cursor, int64_t limit);
// list_messages' query of the Inbox, so that a test can check its plan
extern const char *const k_list_inbox;
// False when there is none or the read failed, which `failed` tells apart
bool get_message(const Mailbox &box, int64_t uid, Summary &summary,
                 std::vector<uint8_t> &raw, bool *failed = nullptr);
// Sets the flags in `set` and clears those in `clear` on each message, so
// that members who change different flags at once keep both changes. Setting
// the seen flag records that `principal` opened the message, at the first
// time they did. A uid that does not exist is skipped. False when the write
// failed.
bool set_flags(const Mailbox &box, const std::vector<uint64_t> &uids,
               int64_t set, int64_t clear, const std::string &principal,
               int64_t now_ns);
struct SeenBy {
  std::string principal;
  int64_t at_ns{0};
};
// Who opened the message, first first
std::vector<SeenBy> seen_by(const Mailbox &box, int64_t uid);

// Deletes the messages still in `folder`, and returns how many, or -1 on
// failure. One that left it meanwhile, as another member restored it, stays.
int64_t delete_messages(const Mailbox &box, const std::vector<uint64_t> &uids,
                        int64_t folder);

// What a move did: the uids it moved, and the ones it deleted instead. A uid
// in neither was not there, or was in the folder already.
struct Moved {
  std::vector<uint64_t> moved;
  std::vector<uint64_t> deleted;
  std::vector<uint64_t> unkept; // of `moved`, those the move kept no longer
};
// Moves the messages to `folder`, and marks the mailbox for a cleanup when it
// holds expired mail. Mail that arrived longer ago than Spam keeps mail is
// deleted instead of going to Spam, unless the Inbox keeps mail longer than
// Spam does: Spam's window then starts at the move. Fills `done`; false on
// failure, when nothing changed.
bool move_messages(const Mailbox &box, const std::vector<uint64_t> &uids,
                   int64_t folder, int64_t now_ns, Moved &done);
// Keeps the Inbox messages for ever, past the Inbox's window, or no longer;
// mail in Trash or Spam, or not parsed yet, is not kept, and a move to Trash
// or Spam ends the keeping. Mail no longer kept marks the mailbox for a
// cleanup. Adds the uids it changed to `changed`. False on failure.
bool keep_messages(const Mailbox &box, const std::vector<uint64_t> &uids,
                   bool kept, std::vector<uint64_t> &changed);

// How many days each box keeps mail, 0 for ever, as the mailbox's members set
// it. Inbox mail then moves to Trash, counted from its arrival or from when a
// member put it back there. Sent mail is deleted, counted from when it was
// written or last resent, or later when it was done with: sent, rejected
// or unknown; mail still queued or being sent stays. Spam mail is deleted,
// counted from its arrival, or from a member's move there where the Inbox keeps
// mail longer than Spam, and Trash mail, counted from when it left the
// Inbox. Inbox and sent mail expire no sooner than their windows after
// since_ns, the upgrade that brought the windows in, so that it moves or
// deletes no old mail at once. The ingest pump does it, in turns that are
// each a write of their own, so a message that cannot be moved or deleted
// never stops delivery.
const int64_t k_max_retention_days = 3650;
const int64_t k_day_ns = 86'400'000'000'000;
// The values here are a new mailbox's, which create_mailbox stores. They are
// not control.db's DEFAULT 30, which the mailboxes from before the windows got.
struct Retention {
  int64_t inbox_days{0};
  int64_t sent_days{0};
  int64_t spam_days{30};
  int64_t trash_days{30};
  int64_t since_ns{0};
};
// The mailbox's windows, from control.db; nullopt when they cannot be read
std::optional<Retention> retention(int64_t mailbox);
// Stores the windows, each 0 or 1 to k_max_retention_days as the caller
// checked, and marks the mailbox for a cleanup so that a shorter one applies
// soon. Keeps since_ns. False on failure.
bool set_retention(int64_t mailbox, const Retention &r);
// How many messages of each box the windows `asked` would move or delete now,
// beyond those past the mailbox's present windows, which go in any case.
// nullopt on failure.
struct Leaving {
  int64_t inbox{0};
  int64_t sent{0};
  int64_t spam{0};
  int64_t trash{0};
};
std::optional<Leaving> leaving(const Mailbox &box, const Retention &asked,
                               int64_t now_ns);
// When the message moves to Trash or is deleted, or nullopt when its box keeps
// it for ever or a member keeps it. The daily sweep may take up to a day
// longer.
std::optional<int64_t> expires_ns(const Retention &r, const Summary &s);
// The same for sent mail, by its state, when it was written or resent, when
// it was done with, and whether a member keeps it
std::optional<int64_t> sent_expires_ns(const Retention &r,
                                       const OutboxSummary &s);
// Marks every mailbox with a window for a cleanup: the daily sweep, which
// finds the mail that expired since the last. False on failure.
bool mark_retention_due();

// Marks the mailbox for a cleanup, as a delivery refused for its quota does.
// In control.db alone. False on failure.
bool clean_soon(int64_t mailbox);
// Marks the mailbox when its open file holds expired mail, or that cannot be
// read, in the caller's write: after new mail and a move. False on failure.
bool clean_if_expired(const Mailbox &box, int64_t now_ns);
// Ends the mailbox's cleanups until the next mark, as after one that failed,
// unless it was marked again since its claim read `due` marks
bool stop_cleaning(int64_t mailbox, int64_t due);
// Whether any mailbox is marked, or the registry cannot tell
bool clean_pending();
// Claims a marked mailbox, the one after the mailbox cleaned last, with its
// marks in `due`: Claimed, or Again when its file cannot be opened, as
// open_for_pump does
Claim claim_clean(int64_t now_ns, int64_t defer_ns, int64_t &mailbox,
                  int64_t &due);
// Moves or deletes up to 20 expired messages, and ends the mailbox's
// cleanups once none is left. Waits, still marked, while a download holds the
// file. False on failure.
bool clean_expired(int64_t mailbox, int64_t now_ns);

// Words in the query must all match, and are never read as FTS5 syntax. A page
// can be short, even empty, with a cursor: the instruction budget ran out.
Page search(const Mailbox &box, int64_t folder, const std::string &query,
            std::optional<int64_t> cursor, int64_t limit);
// Whether search() looks for all of the query: 16 words and 512 bytes at most
bool reads_whole_query(const std::string &query);

// Senders whose mail goes to Spam, by envelope sender or From address. The
// addresses are in lower case.
const int64_t k_max_blocked = 1000;
// True when this call blocked the address, false when it was blocked
// already, nullopt on failure. At k_max_blocked addresses the oldest block
// makes room, so that marking mail as Spam never fails for lack of it.
std::optional<bool> block(const Mailbox &box, const std::string &address,
                          const std::string &principal, int64_t now_ns);
// True when the address was blocked, nullopt on failure
std::optional<bool> unblock(const Mailbox &box, const std::string &address);
struct Blocked {
  std::string address;
  std::string blocked_by;
  int64_t at_ns{0};
};
// The list, newest first; nullopt when it cannot be read
std::optional<std::vector<Blocked>> blocked(const Mailbox &box);
// Whether mail from `address` goes to Spam; nullopt when that cannot be read
std::optional<bool> is_blocked(sqlite3 *file, const std::string &address);

// Empties a disabled mailbox. The first call clears what control.db holds for
// it and closes the file; every call then shortens the file by a step, and
// the last deletes it and frees the address. The registry row stays, with its
// uid and outbox counters. Returns the bytes left, or -1 on failure.
int64_t purge_step(int64_t mailbox);

#ifdef EMAIL_CANISTER_TEST_HOOKS
void set_budgets(uint64_t search, uint64_t purge_step_bytes);
#endif

} // namespace store
