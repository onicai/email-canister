// How long each box keeps mail: the members' settings, the Inbox's move to
// Trash, the deletes from Sent, Spam and Trash, the start of the windows at an
// upgrade, and the daily sweep. No timer runs natively: a test turns the
// cleanup itself.

#include <string>

#include "allowlist.h"
#include "api.h"
#include "db.h"
#include "ic0.h"
#include "ic_api.h"
#include "mail_store.h"
#include "support.h"

using namespace native;

namespace {

const int64_t k_day = store::k_day_ns;

void later_by_days(int days) {
  ic0mock_set_time_override(IC_API::time() + static_cast<uint64_t>(days) *
                                                 static_cast<uint64_t>(k_day));
}

std::string owl_id() {
  return std::to_string(
      control_integer("SELECT id FROM mailboxes WHERE local = 'owl'"));
}

// One integer from owl's file, or -1
int64_t owl_integer(const std::string &sql) {
  db::Stmt select(store::mailbox_file(std::stoll(owl_id())), sql.c_str());
  return select && select.row() ? select.column_integer(0) : -1;
}

int last_uid() {
  return static_cast<int>(owl_integer("SELECT max(uid) FROM messages"));
}

// 1 when a member keeps it, else 0
int64_t kept(int uid) {
  return owl_integer("SELECT kept FROM messages WHERE uid = " +
                     std::to_string(uid));
}

int64_t folder_of(int uid) {
  return owl_integer("SELECT folder FROM messages WHERE uid = " +
                     std::to_string(uid));
}

void exec(const std::string &test, const std::string &sql) {
  CALL(test, dev_file_exec, "(\"owl\", \"" + sql + "\")", CONTROLLER);
}

// Sets when the message arrived, `days` ago
void arrived(const std::string &test, int uid, int days) {
  const int64_t at = static_cast<int64_t>(IC_API::time()) - days * k_day;
  exec(test, "UPDATE messages SET received_ns = " + std::to_string(at) +
                 " WHERE uid = " + std::to_string(uid));
}

std::string windows(int inbox, int sent, int spam, int trash) {
  return "(\"owl\", record { inbox_days = " + std::to_string(inbox) +
         "; sent_days = " + std::to_string(sent) +
         "; spam_days = " + std::to_string(spam) +
         "; trash_days = " + std::to_string(trash) + " })";
}

void set_windows(const std::string &test, int inbox, int sent, int spam,
                 int trash) {
  CALL(test, mail_retention_set, windows(inbox, sent, spam, trash), USER_A);
}

void expect_new_windows(const std::string &test) {
  const std::string reply = CALL(test, mail_retention, "(\"owl\")", USER_A);
  expect(test, reply, "inbox_days = 0 : nat64");
  expect(test, reply, "sent_days = 0 : nat64");
  expect(test, reply, "spam_days = 30 : nat64");
  expect(test, reply, "trash_days = 30 : nat64");
}

bool clean_due() {
  const int64_t due =
      control_integer("SELECT clean_due FROM mailboxes WHERE local = 'owl'");
  // A read that failed must not pass for a cleared mark
  check("clean_due", due >= 0, "owl's mark cannot be read");
  return due > 0;
}

// A cleanup turn of the pump
void clean(const std::string &test) {
  CALL(test, ingest_clean, "(" + owl_id() + ")", SELF);
}

std::string move(const std::string &test, int uid, int to) {
  return CALL(test, mail_move,
              "(\"owl\", vec { " + std::to_string(uid) + " }, " +
                  std::to_string(to) + ")",
              USER_A);
}

void keep(const std::string &test, int uid, bool on) {
  CALL(test, mail_keep,
       "(\"owl\", vec { " + std::to_string(uid) + " }, " +
           (on ? "true" : "false") + ")",
       USER_A);
}

// Sends a message from owl, which stays queued natively, and returns its id
std::string send(const std::string &test, const std::string &client_id) {
  const std::string sent = CALL(
      test, mail_send, in("owl", Send{.client_id = client_id}.args()), USER_A);
  return sent.substr(1, sent.find_first_of(" :)") - 1);
}

void expect_leaving(const std::string &test, const std::string &asked,
                    int inbox, int sent, int spam, int trash) {
  const std::string reply = CALL(test, mail_retention_preview, asked, USER_A);
  expect(test, reply, "inbox = " + std::to_string(inbox) + " : nat64");
  expect(test, reply, "sent = " + std::to_string(sent) + " : nat64");
  expect(test, reply, "spam = " + std::to_string(spam) + " : nat64");
  expect(test, reply, "trash = " + std::to_string(trash) + " : nat64");
}

int64_t sent_count() { return owl_integer("SELECT count(*) FROM outbox"); }

} // namespace

void test_retention(MockIC &) {
  // The mock's clock starts at the machine's boot, which may be less than a
  // window ago: a window ends only once the clock is past its length
  later_by_days(365);
  check("a new canister starts the windows at the mail's own times",
        control_integer("SELECT count(*) FROM settings "
                        "WHERE key = 'retention_since_ns'") == 0,
        "init set the start of an upgrade");
  add_mailbox("owl's mailbox", USER_A, "owl");
  {
    const std::string test = "a new mailbox keeps Inbox and sent mail for "
                             "ever, and Spam and Trash mail 30 days";
    expect_new_windows(test);
  }
  {
    // Whatever its last members had set
    const std::string test = "a purged address created again is a new mailbox";
    set_windows(test, 7, 8, 9, 10);
    CALL(test, admin_set_disabled, "(\"owl\", true)", CONTROLLER);
    expect(test, CALL(test, admin_purge, "(\"owl\")", CONTROLLER),
           "remaining = 0");
    add_mailbox(test, USER_A, "owl");
    expect_new_windows(test);
  }
  TRAPS("a stranger cannot read the windows", mail_retention, "(\"owl\")",
        USER_B, "no such mailbox for this principal");
  TRAPS("a stranger cannot set the windows", mail_retention_set,
        windows(1, 1, 1, 1), USER_B, "no such mailbox for this principal");
  TRAPS("a window is at most 3650 days", mail_retention_set,
        windows(3651, 30, 30, 30), USER_A, "at most 3650 days");
  {
    const std::string test = "a member sets the windows, and a shorter one "
                             "marks a cleanup";
    set_windows(test, 7, 0, 3650, 1);
    const std::string reply = CALL(test, mail_retention, "(\"owl\")", USER_A);
    expect(test, reply, "inbox_days = 7 : nat64");
    expect(test, reply, "sent_days = 0 : nat64");
    expect(test, reply, "spam_days = 3_650 : nat64");
    expect(test, reply, "trash_days = 1 : nat64");
    check(test, clean_due(), "a shorter window waits for new mail");
    clean(test);
    check(test, !clean_due(), "a cleanup of nothing kept the mark");
  }

  CALL("seed owl's mailbox", dev_seed, "(\"owl\", 1, 6)", CONTROLLER);
  TRAPS("a stranger cannot ask what windows would delete",
        mail_retention_preview, windows(1, 1, 1, 1), USER_B,
        "no such mailbox for this principal");
  TRAPS("windows asked about are at most 3650 days", mail_retention_preview,
        windows(1, 1, 1, 3651), USER_A, "at most 3650 days");
  {
    const std::string test = "asked first, new windows say what mail they "
                             "would move or delete now, and take none";
    set_windows(test, 0, 0, 30, 30);
    arrived(test, 1, 40);
    arrived(test, 2, 10);
    arrived(test, 3, 40);
    keep(test, 3, true);
    expect(test, move(test, 4, 1), "(1 : nat64");
    expect(test, move(test, 5, 2), "(1 : nat64");
    const auto now = static_cast<int64_t>(IC_API::time());
    const std::string old = std::to_string(now - 5 * k_day);
    exec(test, "UPDATE messages SET folder_ns = " + old + " WHERE uid = 4");
    exec(test, "UPDATE messages SET folder_ns = " + old + " WHERE uid = 5");
    const std::string queued = send(test, "p1");
    const std::string accepted = send(test, "p2");
    exec(test, "UPDATE outbox SET created_ns = " + old);
    exec(test, "UPDATE outbox SET state = 2 WHERE id = " + accepted);

    expect_leaving(test, windows(7, 3, 3, 3), 2, 1, 1, 1);
    expect_leaving(test, windows(30, 6, 6, 6), 1, 0, 0, 0);
    expect_leaving(test, windows(0, 0, 0, 0), 0, 0, 0, 0);
    check(test, folder_of(1) == 0 && folder_of(4) == 1 && sent_count() == 2,
          "asking took mail");
    // What the present windows take goes in any case
    set_windows(test, 30, 4, 4, 30);
    expect_leaving(test, windows(7, 3, 3, 3), 1, 0, 0, 1);
    // Nothing goes at once where an upgrade has just started the windows
    CALL(test, dev_retention_since, "(" + std::to_string(now) + ")",
         CONTROLLER);
    expect_leaving(test, windows(7, 3, 3, 3), 0, 0, 0, 1);
    CALL(test, dev_retention_since, "(0)", CONTROLLER);

    set_windows(test, 0, 0, 30, 30);
    keep(test, 3, false);
    arrived(test, 3, 0);
    expect(test, move(test, 4, 0), "(1 : nat64");
    expect(test, move(test, 5, 0), "(1 : nat64");
    for (const std::string &id : {queued, accepted})
      CALL(test, mail_outbox_delete, "(\"owl\", " + id + ")", USER_A);
    clean(test);
  }
  {
    const std::string test = "Inbox mail past its window moves to Trash, "
                             "where Trash's window starts";
    set_windows(test, 7, 0, 30, 30);
    arrived(test, 1, 8);
    arrived(test, 2, 6);
    clean(test);
    check(test, folder_of(1) == 1, "the expired mail stayed in the Inbox");
    check(test, folder_of(2) == 0, "mail within its window moved");
    expect(test, me_of(test, USER_A, "owl"), "message_count = 6 : ");
    // Its body, after the columns the summary has
    expect(test, CALL(test, mail_get, "(\"owl\", 2)", USER_A), "seedcommon");
  }
  {
    const std::string test = "Inbox mail a member put back counts from then";
    expect(test, move(test, 1, 0), "(1 : nat64");
    clean(test);
    check(test, folder_of(1) == 0, "mail put back moved to Trash again");
  }
  {
    const std::string test = "a move goes on when the windows cannot be read, "
                             "and leaves the cleanup to find out";
    clean(test);
    CALL(test, dev_fail_statements, "(\"retention_since_ns\")", CONTROLLER);
    expect(test, move(test, 2, 1), "(1 : nat64");
    const std::string failed =
        CALL(test, dev_fail_statements, "(\"\")", CONTROLLER);
    expect_not(test, failed, "(0 : nat64)");
    check(test, clean_due(), "the move did not mark the mailbox");
    expect(test, move(test, 2, 0), "(1 : nat64");
    clean(test);
  }
  {
    const std::string test = "old mail marked as Spam while the windows cannot "
                             "be read is not deleted by the next cleanup";
    set_windows(test, 0, 0, 30, 30);
    arrived(test, 2, 40);
    CALL(test, dev_fail_statements, "(\"retention_since_ns\")", CONTROLLER);
    expect(test, move(test, 2, 2), "(1 : nat64");
    const std::string failed =
        CALL(test, dev_fail_statements, "(\"\")", CONTROLLER);
    expect_not(test, failed, "(0 : nat64)");
    clean(test);
    check(test, folder_of(2) == 2, "the cleanup deleted it");
    expect(test, move(test, 2, 0), "(1 : nat64");
    arrived(test, 2, 6);
    set_windows(test, 7, 0, 30, 30);
    clean(test);
  }
  {
    const std::string test = "the list says when each message goes";
    const std::string inbox =
        CALL(test, mail_list, in("owl", list_args("10")), USER_A);
    expect(test, inbox, "expires_ns = opt");
    set_windows(test, 0, 0, 30, 30);
    expect(test, CALL(test, mail_list, in("owl", list_args("10")), USER_A),
           "expires_ns = null");
  }
  {
    const std::string test = "an Inbox kept for ever keeps old mail";
    arrived(test, 3, 400);
    clean(test);
    check(test, folder_of(3) == 0, "a window of 0 moved mail");
  }
  {
    const std::string test = "an upgrade starts the Inbox's window: old mail "
                             "does not go at once";
    const auto now = static_cast<int64_t>(IC_API::time());
    CALL(test, dev_retention_since, "(" + std::to_string(now) + ")",
         CONTROLLER);
    set_windows(test, 7, 0, 30, 30);
    clean(test);
    check(test, folder_of(3) == 0, "old mail went at the upgrade");
    // As if the upgrade was 8 days ago
    CALL(test, dev_retention_since, "(" + std::to_string(now - 8 * k_day) + ")",
         CONTROLLER);
    clean(test);
    check(test, folder_of(3) == 1, "old mail stayed past the window");
    check(test, folder_of(2) == 0, "mail within its window moved");
    CALL(test, dev_retention_since, "(0)", CONTROLLER);
  }
  {
    const std::string test = "Trash and Spam keep mail for windows of their "
                             "own";
    set_windows(test, 0, 0, 7, 1);
    expect(test, move(test, 4, 2), "(1 : nat64");
    arrived(test, 4, 5);
    exec(test, "UPDATE messages SET folder_ns = received_ns WHERE uid = 4");
    // 3 went to Trash 2 days ago; 4 arrived 7 days ago, Spam's whole window
    later_by_days(2);
    clean(test);
    check(test, folder_of(3) == -1, "Trash kept mail past its day");
    check(test, folder_of(4) == 2, "Spam deleted mail within its window");
    later_by_days(2);
    clean(test);
    check(test, folder_of(4) == -1, "Spam kept mail past its window");
  }
  {
    const std::string test = "mail marked as Spam past Spam's window is "
                             "deleted at once, where the Inbox keeps it no "
                             "longer";
    set_windows(test, 7, 0, 7, 1);
    arrived(test, 5, 8);
    expect(test, move(test, 5, 2),
           "(0 : nat64, vec {}, vec { 5 : nat64 }, vec {})");
  }
  {
    const std::string test = "sent mail past its window is deleted, and gives "
                             "its bytes back; queued mail stays";
    set_windows(test, 0, 0, 30, 30);
    const std::string queued = send(test, "r1");
    const std::string accepted = send(test, "r2");
    const int64_t old = static_cast<int64_t>(IC_API::time()) - 3 * k_day;
    exec(test, "UPDATE outbox SET created_ns = " + std::to_string(old));
    exec(test, "UPDATE outbox SET state = 2 WHERE id = " + accepted);
    const std::string before = field(me_of(test, USER_A, "owl"), "used_bytes");
    set_windows(test, 0, 2, 30, 30);
    clean(test);
    check(test, sent_count() == 1, "the expired sent mail was not deleted");
    check(test,
          owl_integer("SELECT count(*) FROM outbox WHERE id = " + queued) == 1,
          "queued mail was deleted");
    check(test, field(me_of(test, USER_A, "owl"), "used_bytes") != before,
          "the quota kept the deleted mail's bytes");
    expect(test,
           CALL(test, mail_outbox_list,
                in("owl", "(record { cursor = null; limit = 10 })"), USER_A),
           "expires_ns = null");
  }
  {
    const std::string test = "sent mail done with late counts from then";
    const std::string late = send(test, "r4");
    const int64_t old = static_cast<int64_t>(IC_API::time()) - 3 * k_day;
    exec(test,
         "UPDATE outbox SET state = 4, created_ns = " + std::to_string(old) +
             ", done_ns = " + std::to_string(IC_API::time()) +
             " WHERE id = " + late);
    clean(test);
    check(test,
          owl_integer("SELECT count(*) FROM outbox WHERE id = " + late) == 1,
          "mail just found unknown was deleted before a resend");
  }
  {
    const std::string test = "a resend starts the sent window again";
    const std::string resent = send(test, "r3");
    const int64_t old = static_cast<int64_t>(IC_API::time()) - 3 * k_day;
    exec(test, "UPDATE outbox SET state = 3, created_ns = " +
                   std::to_string(old) + " WHERE id = " + resent);
    CALL(test, mail_outbox_resend, "(\"owl\", " + resent + ")", USER_A);
    exec(test, "UPDATE outbox SET state = 2 WHERE id = " + resent);
    clean(test);
    check(test,
          owl_integer("SELECT count(*) FROM outbox WHERE id = " + resent) == 1,
          "mail sent again just now was deleted");
  }
  {
    const std::string test = "the daily sweep marks the mailboxes with a "
                             "window, and only those";
    clean(test);
    check(test, !clean_due(), "a cleanup kept the mark");
    CALL(test, dev_retention_sweep, "()", CONTROLLER);
    check(test, clean_due(), "the sweep did not mark a mailbox with a window");
    clean(test);
    set_windows(test, 0, 0, 0, 0);
    clean(test);
    CALL(test, dev_retention_sweep, "()", CONTROLLER);
    check(test, !clean_due(), "the sweep marked a mailbox that keeps all");
  }
  {
    const std::string test = "a cleanup takes 20 at a time across the boxes";
    CALL(test, dev_seed, "(\"owl\", 100, 30)", CONTROLLER);
    exec(test, "UPDATE messages SET received_ns = 1 WHERE uid > 6");
    set_windows(test, 1, 0, 0, 0);
    clean(test);
    check(test,
          owl_integer("SELECT count(*) FROM messages WHERE folder = 1") == 20,
          "a cleanup moved other than 20");
    check(test, clean_due(), "a cleanup that found 20 ended the mark");
    clean(test);
    check(test, !clean_due(), "the last cleanup kept the mark");
  }
  {
    const std::string test = "kept Inbox mail stays past its window, and "
                             "says it goes no more";
    set_windows(test, 7, 1, 30, 30);
    for (int turn = 0; turn < 20 && clean_due(); ++turn)
      clean(test);
    const int uid = last_uid();
    exec(test, "UPDATE messages SET folder = 0, folder_ns = 0, kept = 0 "
               "WHERE uid = " +
                   std::to_string(uid));
    arrived(test, uid, 8);
    keep(test, uid, true);
    clean(test);
    check(test, folder_of(uid) == 0, "kept mail moved to Trash");
    const std::string got =
        CALL(test, mail_get, "(\"owl\", " + std::to_string(uid) + ")", USER_A);
    expect(test, got, "kept = true");
    expect(test, got, "expires_ns = null");
  }
  {
    const std::string test = "once no longer kept, mail past its window goes "
                             "at the next turn";
    const int uid = last_uid();
    keep(test, uid, false);
    check(test, clean_due(), "unkeeping did not mark the expired mail");
    clean(test);
    check(test, folder_of(uid) == 1, "the mail stayed in the Inbox");
  }
  {
    const std::string test = "mail in Trash is not kept, and a keep that "
                             "changes nothing is no change";
    const int uid = last_uid();
    const std::string modseq =
        "SELECT modseq FROM mailboxes WHERE local = 'owl'";
    const int64_t before = control_integer(modseq);
    expect_equal(test,
                 CALL(test, mail_keep,
                      "(\"owl\", vec { " + std::to_string(uid) + " }, true)",
                      USER_A),
                 "(vec {})");
    check(test, kept(uid) == 0, "mail in Trash was kept");
    check(test, control_integer(modseq) == before,
          "no change raised the change counter");
  }
  {
    const std::string test = "mail not parsed yet is not kept: its parse may "
                             "still file it in Spam";
    const int uid = last_uid();
    expect(test, move(test, uid, 0), "(1 : nat64");
    exec(test,
         "UPDATE messages SET state = 0 WHERE uid = " + std::to_string(uid));
    keep(test, uid, true);
    check(test, kept(uid) == 0, "mail not parsed yet was kept");
    exec(test,
         "UPDATE messages SET state = 1 WHERE uid = " + std::to_string(uid));
    expect(test, move(test, uid, 1), "(1 : nat64");
  }
  {
    const std::string test = "a move to Trash ends the keeping";
    const int uid = last_uid();
    expect(test, move(test, uid, 0), "(1 : nat64");
    keep(test, uid, true);
    check(test, kept(uid) == 1, "Inbox mail was not kept");
    // The reply names it, for an Undo to keep it again
    const std::string one = "vec { " + std::to_string(uid) + " : nat64 }";
    expect_equal(test, move(test, uid, 1),
                 "(1 : nat64, " + one + ", vec {}, " + one + ")");
    check(test, kept(uid) == 0, "mail in Trash is still kept");
  }
  {
    const std::string test = "kept mail moved into Spam long after it arrived "
                             "is not deleted at once, and Spam's window starts";
    const int uid = last_uid();
    expect(test, move(test, uid, 0), "(1 : nat64");
    arrived(test, uid, 40);
    keep(test, uid, true);
    const std::string one = "vec { " + std::to_string(uid) + " : nat64 }";
    expect_equal(test, move(test, uid, 2),
                 "(1 : nat64, " + one + ", vec {}, " + one + ")");
    check(test, folder_of(uid) == 2, "the move deleted kept mail");
    check(test, kept(uid) == 0, "mail in Spam is still kept");
    clean(test);
    check(test, folder_of(uid) == 2, "the cleanup deleted it at once");
  }
  {
    const std::string test = "kept sent mail stays past the Sent window, and "
                             "goes once no longer kept";
    const std::string id = send(test, "k1");
    const int64_t old = static_cast<int64_t>(IC_API::time()) - 3 * k_day;
    exec(test, "UPDATE outbox SET state = 2, created_ns = " +
                   std::to_string(old) + " WHERE id = " + id);
    CALL(test, mail_outbox_keep, "(\"owl\", " + id + ", true)", USER_A);
    clean(test);
    const std::string count = "SELECT count(*) FROM outbox WHERE id = " + id;
    check(test, owl_integer(count) == 1, "kept sent mail was deleted");
    const std::string got =
        CALL(test, mail_outbox_get, "(\"owl\", " + id + ")", USER_A);
    expect(test, got, "kept = true");
    expect(test, got, "expires_ns = null");
    CALL(test, mail_outbox_keep, "(\"owl\", " + id + ", false)", USER_A);
    check(test, clean_due(), "unkeeping did not mark the expired mail");
    clean(test);
    check(test, owl_integer(count) == 0, "the expired sent mail stayed");
  }
  TRAPS("a stranger cannot keep sent mail", mail_outbox_keep,
        "(\"owl\", 1, true)", USER_B, "no such mailbox for this principal");
  TRAPS("only sent mail that is there is kept", mail_outbox_keep,
        "(\"owl\", 999999, true)", USER_A, "no such message");
  {
    const std::string test = "a disabled mailbox keeps its mail as it was, "
                             "and is cleaned once enabled again";
    set_windows(test, 1, 1, 1, 1);
    check(test, clean_due(), "a shorter window did not mark the mailbox");
    exec(test,
         "UPDATE messages SET folder = 0, folder_ns = 0, received_ns = 0");
    const int64_t inbox = owl_integer("SELECT count(*) FROM messages");
    CALL(test, admin_set_disabled, "(\"owl\", true)", CONTROLLER);
    check(test, !clean_due(), "a disabled mailbox kept its mark");
    clean(test); // as a cleanup claimed before the disable
    check(test,
          owl_integer("SELECT count(*) FROM messages WHERE folder = 0") ==
              inbox,
          "a cleanup moved a disabled mailbox's mail");
    CALL(test, dev_retention_sweep, "()", CONTROLLER);
    check(test, !clean_due(), "the sweep marked a disabled mailbox");
    CALL(test, admin_set_disabled, "(\"owl\", false)", CONTROLLER);
    check(test, clean_due(), "enabling did not mark the mailbox");
    for (int turn = 0; turn < 20 && clean_due(); ++turn)
      clean(test);
    check(test, !clean_due(), "the cleanups kept the mark");
  }
  ic0mock_clear_time_override();
}
