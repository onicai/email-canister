// Drafts: what members do with them, what an agent may, and what is sent.

#include <cstdint>
#include <string>
#include <vector>

#include "api.h"
#include "db.h"
#include "owner.h"
#include "support.h"

using namespace native;

namespace {

int64_t used() {
  return control_integer("SELECT used_bytes FROM mailboxes WHERE local = "
                         "'dunlin'");
}

struct Put {
  std::string id = "null";
  std::string revision = "0";
  std::string to = "\"a@b.example\"";
  std::string subject = "hi";
  std::string body = "text";
  std::string cc;
  std::string bcc;

  std::string args() const {
    return in("dunlin", "(record { id = " + id + "; revision = " + revision +
                            "; to = vec { " + to + " }; cc = vec { " + cc +
                            " }; bcc = vec { " + bcc + " }; subject = \"" +
                            subject + "\"; body = \"" + body + "\" })");
  }
};

// Puts it as USER_C and returns its id
std::string put(const std::string &test, const Put &p = {}) {
  return field(CALL(test, mail_draft_put, p.args(), USER_C), "id");
}

std::string get(const std::string &test, const std::string &id,
                const std::string &who = USER_C) {
  return CALL(test, mail_draft_get, in("dunlin", "(" + id + ")"), who);
}

std::string list(const std::string &test) {
  return CALL(test, mail_drafts, in("dunlin", "()"), USER_C);
}

void remove_draft(const std::string &test, const std::string &id,
                  const std::string &revision = "1") {
  CALL(test, mail_draft_delete, in("dunlin", "(" + id + ", " + revision + ")"),
       USER_C);
}

// mail_draft_send's arguments
std::string sending(const std::string &id, const std::string &revision,
                    const Send &send) {
  return in("dunlin",
            "(" + id + ", " + revision + ", " + send.args().substr(1));
}

void member(const std::string &test, const std::string &who, bool add) {
  const std::string args = "\"dunlin\", principal \"" + who + "\"";
  if (add) CALL(test, admin_add_member, "(" + args + ", null)", CONTROLLER);
  else CALL(test, admin_remove_member, "(" + args + ")", CONTROLLER);
}

void test_members() {
  {
    const std::string test = "a member writes and changes a draft";
    expect(test, list(test), "(vec {})");
    const int64_t before = used();
    Put p;
    p.cc = "\"c@b.example\"; \"d@b.example\"";
    p.bcc = "\"e@b.example\"";
    p.body = "one\\ntwo";
    const std::string id = put(test, p);
    // Each text, and the line end between the two in cc
    check(test, used() - before == 11 + 23 + 11 + 2 + 7, "another size");
    const std::string first = get(test, id, USER_B);
    expect(test, first, "to = vec { \"a@b.example\" }");
    expect(test, first, "\"d@b.example\"");
    expect(test, first, "bcc = vec { \"e@b.example\" }");
    expect(test, first, "one\\ntwo");
    expect(test, first, "agent = null");
    expect(test, first, "written_by = principal \"" + USER_C + "\"");
    expect(test, first, "changed_by = null");
    const std::string listed = list(test);
    expect(test, listed, "recipients = 4");
    expect_not(test, listed, "e@b.example"); // the fourth
    expect(test, listed, "preview = \"one two\"");

    // Another member changes it, and the first has the old one on screen
    p = {};
    p.id = "opt " + id;
    p.revision = "1";
    p.to = "";
    p.body = "three";
    const std::string changed = CALL(test, mail_draft_put, p.args(), USER_B);
    expect_equal(test, field(changed, "id"), id);
    expect_equal(test, field(changed, "revision"), "2");
    check(test, used() - before == 2 + 5, "the old size counts still");
    TRAPS(test, mail_draft_put, p.args(), USER_C, "was changed meanwhile");
    const std::string second = get(test, id);
    expect(test, second, "three");
    expect(test, second, "to = vec {}");
    expect(test, second, "written_by = principal \"" + USER_C + "\"");
    expect(test, second, "changed_by = opt principal \"" + USER_B + "\"");
    // Nobody deletes a text they did not see
    TRAPS(test, mail_draft_delete, in("dunlin", "(" + id + ", 1)"), USER_C,
          "was changed meanwhile");
    get(test, id);
    remove_draft(test, id, "2");
    check(test, used() == before, "a deleted draft counts still");
    for (const std::string &gone : {id, std::string("999")}) {
      TRAPS(test, mail_draft_get, in("dunlin", "(" + gone + ")"), USER_C,
            "no such draft");
      TRAPS(test, mail_draft_delete, in("dunlin", "(" + gone + ", 1)"), USER_C,
            "no such draft");
    }
    p.revision = "2";
    TRAPS(test, mail_draft_put, p.args(), USER_C, "no such draft");
  }
  {
    const std::string test = "what a draft may have";
    const auto refused = [&](const Put &p, const std::string &why) {
      TRAPS(test, mail_draft_put, p.args(), USER_C, why);
    };
    Put p;
    p.to = "\"nobody\"";
    refused(p, "invalid address: nobody");
    p = {};
    p.bcc = "\"a@b.example\\nc@b.example\"";
    refused(p, "invalid address");
    p = {};
    p.subject = "a\\r\\nBcc: x@b.example";
    refused(p, "invalid subject");
    p.subject = std::string(999, 's');
    refused(p, "invalid subject");
    p = {};
    p.cc = p.to;
    for (int i = 0; i < 49; ++i)
      p.to += "; \"a@b.example\"";
    refused(p, "too many recipients");
    p = {};
    p.body = std::string(100'001, 'b');
    refused(p, "at most 100,000 bytes");
    p.body.pop_back();
    remove_draft(test, put(test, p));
  }
  {
    const std::string test = "drafts count in the quota";
    add_mailbox(test, USER_C, "sanderling", "opt 1_048_576");
    const std::string fill =
        "UPDATE mailboxes SET used_bytes = quota_bytes - 20 "
        "WHERE local = 'sanderling'";
    check(test, db::exec(db::control(), fill.c_str()), "cannot fill");
    const auto args = [](Put p) {
      return in("sanderling", "(" + p.args().substr(p.args().find("record")));
    };
    Put p; // 11 and 2 and
    p.body = "12345678";
    TRAPS(test, mail_draft_put, args(p), USER_C, "this mailbox is full");
    p.body = "1234567";
    p.id = "opt " + field(CALL(test, mail_draft_put, args(p), USER_C), "id");
    p.revision = "1";
    p.body = "12345678";
    TRAPS(test, mail_draft_put, args(p), USER_C, "this mailbox is full");
    p.body = "123456"; // a smaller one fits, also while it is full
    CALL(test, mail_draft_put, args(p), USER_C);
  }
  {
    const std::string test = "a fault changes nothing";
    const std::string id = put(test);
    const int64_t before = used();
    for (const std::string sql :
         {"INSERT INTO drafts", "count(*) FROM drafts"}) {
      db::fail_statements(sql);
      TRAPS(test, mail_draft_put, Put{}.args(), USER_C, "could not be stored");
    }
    db::fail_statements("FROM drafts ORDER BY");
    TRAPS(test, mail_drafts, in("dunlin", "()"), USER_C, "could not be read");
    db::fail_statements("");
    check(test, used() == before, "the size changed");
    remove_draft(test, id);
  }
}

void test_sending() {
  {
    const std::string test = "a sent draft is gone, and sent once";
    const std::string id = put(test);
    const int64_t before = used();
    Send send;
    send.client_id = "draft-1";
    send.subject = "as shown";
    TRAPS(test, mail_draft_send, sending(id, "2", send), USER_C,
          "was changed meanwhile");
    get(test, id);
    const std::string sent =
        CALL(test, mail_draft_send, sending(id, "1", send), USER_C);
    TRAPS(test, mail_draft_get, in("dunlin", "(" + id + ")"), USER_C,
          "no such draft");
    check(test, used() == before - 17 + 11 + 8 + 8 + 7, "another size");
    // The page lost the reply
    expect_equal(test,
                 CALL(test, mail_draft_send, sending(id, "1", send), USER_C),
                 sent);
    // Another member has it on screen still
    TRAPS(test, mail_draft_send, sending(id, "1", send), USER_B,
          "no such draft");
    const std::string outbox =
        CALL(test, mail_outbox_list,
             in("dunlin", "(record { cursor = null; limit = 10 })"), USER_C);
    check(test, count(outbox, "as shown") == 1, "not sent once");
    expect(test, outbox, "sent_by = principal \"" + USER_C + "\"");

    // The first message is not the text of this other draft
    const std::string other = put(test);
    TRAPS(test, mail_draft_send, sending(other, "1", send), USER_C,
          "another message was sent with this client_id");
    // Nor long after, when only the mailbox's file still knows the message
    check(test,
          db::exec(db::control(), "DELETE FROM sends WHERE client_id = "
                                  "'draft-1'"),
          "cannot forget it");
    TRAPS(test, mail_draft_send, sending(other, "1", send), USER_C,
          "another message was sent with this client_id");
    get(test, other);
    remove_draft(test, other);
  }
  {
    // On the network the trap also brings the draft back: test_agents.py
    const std::string test = "a draft is checked like any message";
    Send send;
    send.client_id = "draft-2";
    send.to = "";
    TRAPS(test, mail_draft_send, sending(put(test), "1", send), USER_C,
          "no recipients");
  }
  {
    const std::string test = "a full mailbox sends its draft";
    Put p;
    p.body = std::string(200, 'b');
    const std::string id = put(test, p);
    const auto quota = [&](const std::string &bytes) {
      const std::string sql = "UPDATE mailboxes SET quota_bytes = " + bytes +
                              " WHERE local = 'dunlin'";
      check(test, db::exec(db::control(), sql.c_str()), "no other quota");
    };
    const int64_t before =
        control_integer("SELECT quota_bytes FROM mailboxes WHERE local = "
                        "'dunlin'");
    quota("used_bytes");
    Send send;
    send.client_id = "draft-4";
    CALL(test, mail_draft_send, sending(id, "1", send), USER_C);
    quota(std::to_string(before));
  }
}

void test_agent_drafts() {
  const std::string on = "an agent leaves a draft";
  CALL(on, admin_set_agents, "(true)", CONTROLLER);
  const auto connect = [&](const std::string &who, const std::string &seed) {
    const std::string tokens =
        CALL(on, dev_agent_connect,
             "(\"Helper\", vec { \"dunlin\" }, " + seed + ")", who);
    return tokens.substr(tokens.find("eca_"), 68);
  };
  const std::string access = connect(USER_C, "901");
  const auto args = [](const std::string &token, const std::string &local,
                       const std::string &to = "\"a@b.example\"") {
    return "(\"" + token + "\", \"" + local + "\", vec { " + to +
           " }, \"From the agent\", \"Dear a\")";
  };
  {
    CALL(on, dev_agent_draft, args(access, "Dunlin"), ANONYMOUS);
    const std::string listed = list(on);
    expect(on, listed, "agent = opt \"Helper\"");
    expect(on, listed, "written_by = principal \"" + USER_C + "\"");
    // It waits for a person
    expect_not(on,
               CALL(on, mail_outbox_list,
                    in("dunlin", "(record { cursor = null; limit = 100 })"),
                    USER_C),
               "From the agent");
  }
  {
    const std::string test = "every member decides about an agent's draft";
    const std::string id = field(list(test), "id");
    Put p;
    p.id = "opt " + id;
    p.revision = "1";
    CALL(test, mail_draft_put, p.args(), USER_B);
    const std::string changed = get(test, id);
    expect(test, changed, "agent = opt \"Helper\""); // it is known for one
    expect(test, changed, "changed_by = opt principal \"" + USER_B + "\"");
    Send send;
    send.client_id = "draft-3";
    CALL(test, mail_draft_send, sending(id, "2", send), USER_B);
  }
  {
    const std::string test = "where an agent leaves no draft";
    const auto refused = [&](const std::string &args, const std::string &why) {
      TRAPS(test, dev_agent_draft, args, ANONYMOUS, why);
    };
    refused(args(access, "alice"), "no such mailbox for this agent");
    refused(args(access, "sanderling"), "no such mailbox for this agent");
    refused(args(access, "dunlin", "\"nobody\""), "invalid address");
    refused(args("eca_" + std::string(64, '0'), "dunlin"), "no such agent");
    // While a member downloads the file
    const std::string freeze =
        CALL(test, mail_export_freeze, in("dunlin", "(null)"), USER_C);
    refused(args(access, "dunlin"), "is being downloaded");
    CALL(test, mail_export_thaw,
         in("dunlin", "(" + field(freeze, "started_ns") + ")"), USER_C);
    expect(test, list(test), "(vec {})");
  }
  {
    // Neither takes the other's room
    const std::string test = "how many drafts there can be";
    for (int i = 0; i < 100; ++i)
      CALL(test, dev_agent_draft, args(access, "dunlin"), ANONYMOUS);
    TRAPS(test, dev_agent_draft, args(access, "dunlin"), ANONYMOUS,
          "the most drafts that AI agents can leave");
    for (int i = 0; i < 100; ++i)
      put(test);
    TRAPS(test, mail_draft_put, Put{}.args(), USER_C, "the most drafts");
    // Each with 3 of its recipients, all of them are listed
    check(test, count(list(test), "revision = ") == 200, "not all listed");
  }
  {
    const std::string test = "an agent of a removed member leaves no draft";
    const std::string gone = connect(USER_B, "902");
    remove_draft(test, field(list(test), "id")); // room for one of either
    member(test, USER_B, false);
    TRAPS(test, dev_agent_draft, args(gone, "dunlin"), ANONYMOUS, "no such");
    TRAPS(test, mail_drafts, in("dunlin", "()"), USER_B, "no such mailbox");
  }
  CALL(on, admin_set_agents, "(false)", CONTROLLER);
  // What an agent left stays, for its members to decide
  expect(on, list(on), "agent = opt \"Helper\"");
}

} // namespace

void test_drafts(MockIC &mock_ic) {
  (void)mock_ic;
  add_mailbox("the drafts' mailbox", USER_C, "dunlin");
  member("the drafts' mailbox", USER_B, true);
  test_members();
  test_sending();
  test_agent_drafts();
  const std::string test = "a purge takes the drafts";
  for (const std::string local : {"dunlin", "sanderling"}) {
    CALL(test, admin_set_disabled, "(\"" + local + "\", true)", CONTROLLER);
    expect(test, CALL(test, admin_purge, "(\"" + local + "\")", CONTROLLER),
           "remaining = 0");
  }
  {
    // A page may show the old mailbox's drafts still
    const std::string test = "a mailbox made again reuses no draft's id";
    const int64_t next = control_integer(
        "SELECT next_draft_id FROM mailboxes WHERE local = 'dunlin'");
    check(test, next > 200, "it started again");
    add_mailbox(test, USER_C, "dunlin");
    expect_equal(test, put(test), std::to_string(next));
    CALL(test, admin_set_disabled, "(\"dunlin\", true)", CONTROLLER);
    expect(test, CALL(test, admin_purge, "(\"dunlin\")", CONTROLLER),
           "remaining = 0");
  }
}
