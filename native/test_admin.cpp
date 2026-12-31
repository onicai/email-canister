// The admin methods: settings, entries, and what they refuse. Sets up the
// domain, the bridge and the mailboxes the later groups use.

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "api.h"
#include "reminder_store.h"
#include "support.h"

using namespace native;

namespace {

const std::string USER_D =
    "ny7xv-gaeaq-caiba-eaqca-ibaea-qcaib-aeaqc-aibae-aqcai-baeaq-cae";

// Every admin method, with an argument it takes for the mailbox "roles"
struct AdminCall {
  std::string method;
  Method fn;
  std::string args;
};
#define ADMIN_CALL(method, args)                                               \
  AdminCall { #method, method, args }

std::vector<AdminCall> admin_calls() {
  const std::string d = "principal \"" + USER_D + "\"";
  return {
      ADMIN_CALL(admin_set_domain, "(\"mail.example\")"),
      ADMIN_CALL(admin_set_bridge, "(principal \"" + USER_C + "\")"),
      ADMIN_CALL(admin_settings, "()"),
      ADMIN_CALL(admin_reminder_mailbox, "()"),
      ADMIN_CALL(admin_create_mailbox,
                 "(record { local = \"roles\"; quota_bytes = null; "
                 "first_member = null })"),
      ADMIN_CALL(admin_add_member, "(\"roles\", " + d + ", null)"),
      ADMIN_CALL(admin_remove_member, "(\"roles\", " + d + ")"),
      ADMIN_CALL(admin_set_name, "(" + d + ", \"Dora\")"),
      ADMIN_CALL(admin_people, "()"),
      ADMIN_CALL(admin_add_admin, "(" + d + ")"),
      ADMIN_CALL(admin_remove_admin, "(" + d + ")"),
      ADMIN_CALL(admin_set_quota, "(\"roles\", 2_147_483_648)"),
      ADMIN_CALL(admin_retry_moves, "(\"roles\")"),
      ADMIN_CALL(admin_check, "(\"roles\", null)"),
      ADMIN_CALL(admin_list_entries, "()"),
      ADMIN_CALL(admin_ingest_stats, "()"),
      ADMIN_CALL(admin_storage_totals, "()"),
      ADMIN_CALL(admin_meeting_rooms, "()"),
      ADMIN_CALL(admin_meeting_room_put,
                 "(record { id = 0; name = \"Roles\"; link = "
                 "\"https://oc.app/group/ryjl3-tyaaa-aaaaa-aaaba-cai\" })"),
      ADMIN_CALL(admin_meeting_room_delete, ""), // its id is in the put's reply
      ADMIN_CALL(admin_set_agents, "(false)"),   // as it was
      ADMIN_CALL(admin_agents, "()"),
      ADMIN_CALL(admin_set_disabled, "(\"roles\", true)"),
      ADMIN_CALL(admin_purge, "(\"roles\")"),
  };
}

// What the method answers whoever may not call it. An admin who is no
// controller may call every one but admin_set_bridge.
std::string refusal(const AdminCall &c) {
  return c.method == "admin_set_bridge" ? "controllers only" : "admins only";
}

// The record of `principal` in admin_people's reply
std::string person(const std::string &people, const std::string &principal) {
  const size_t at = people.find("\"" + principal + "\"");
  if (at == std::string::npos) return "";
  const size_t begin = people.rfind("record", at);
  return people.substr(begin, people.find('}', at) - begin);
}

uint64_t uidvalidity(const std::string &test, const std::string &caller) {
  const std::string value =
      field(CALL(test, mail_me, "()", caller), "uidvalidity");
  return value.empty() ? 0 : std::stoull(value);
}

} // namespace

void test_admin(MockIC &mock_ic) {
  {
    // All of stable memory, in pages of 64 KiB, as the file system reserved
    // it. Past 4 GiB, so a 32-bit size would not do.
    const std::string test = "stable memory is counted in bytes";
    mock_ic.set_stable_size(70000);
    const std::string totals =
        CALL(test, admin_storage_totals, "()", CONTROLLER);
    mock_ic.set_stable_size(0);
    expect_equal(test, field(totals, "stable_memory_bytes"), "4587520000");
  }
  {
    const std::string test = "the settings start empty";
    const std::string settings = CALL(test, admin_settings, "()", CONTROLLER);
    expect(test, settings, "domain = \"\"");
    expect(test, settings, "bridge = null");
  }
  {
    const std::string test = "the domain is stored in lower case";
    CALL(test, admin_set_domain, "(\"MAIL.Example\")", CONTROLLER);
    CALL(test, admin_set_bridge, "(principal \"" + USER_C + "\")", CONTROLLER);
    const std::string settings = CALL(test, admin_settings, "()", CONTROLLER);
    expect(test, settings, "domain = \"mail.example\"");
    expect(test, settings, "bridge = opt principal \"" + USER_C + "\"");
  }
  {
    const std::string test = "a mailbox's address is stored in lower case";
    add_mailbox(test, USER_A, "Alice");
    add_mailbox(test, USER_B, "bob", "opt 5_000_000");
    const std::string entries =
        CALL(test, admin_list_entries, "()", CONTROLLER);
    expect(test, entries, "local = \"alice\"");
    expect(test, entries, "quota_bytes = 2_147_483_648");
    expect(test, entries, "quota_bytes = 5_000_000");
    expect(test, entries, "\"principal\" = principal \"" + USER_A + "\"");
    expect(test, CALL(test, mail_me, "()", USER_A),
           "address = \"alice@mail.example\"");
  }
  TRAPS(
      "a mailbox is created once", admin_create_mailbox,
      "(record { local = \"alice\"; quota_bytes = null; first_member = null })",
      CONTROLLER, "alice already exists.");
  // Creating never gives anyone access to a mailbox that exists, and a
  // refused first member leaves no mailbox behind
  TRAPS("creating never adds a member to an existing mailbox",
        admin_create_mailbox,
        "(record { local = \"alice\"; quota_bytes = null; first_member = "
        "opt principal \"" +
            USER_B + "\" })",
        CONTROLLER, "alice already exists.");
  TRAPS("a refused first member creates no mailbox", admin_create_mailbox,
        "(record { local = \"lone\"; quota_bytes = null; first_member = "
        "opt principal \"" +
            ANONYMOUS + "\" })",
        CONTROLLER, "the anonymous principal cannot be a member");
  {
    const std::string test = "creating adds only to a new mailbox";
    const std::string entries =
        CALL(test, admin_list_entries, "()", CONTROLLER);
    expect(test, entries, "local = \"alice\"");
    expect_not(test, entries, "local = \"lone\"");
    const std::string me = CALL(test, mail_me, "()", USER_B);
    expect(test, me, "local = \"bob\"");
    expect_not(test, me, "local = \"alice\"");
  }
  {
    // A file larger than a schema step's index build fits in one call
    const std::string test = "a quota above 4 GiB is refused";
    const std::string too_large = "4_294_967_297";
    TRAPS(test, admin_create_mailbox,
          "(record { local = \"huge\"; quota_bytes = opt " + too_large +
              "; first_member = null })",
          CONTROLLER, "quota too large");
    expect_not(test, CALL(test, admin_list_entries, "()", CONTROLLER),
               "local = \"huge\"");
    TRAPS(test, admin_set_quota, "(\"alice\", " + too_large + ")", CONTROLLER,
          "quota too large");
    // One more than the store can hold, which it would keep as negative
    TRAPS(test, admin_set_quota, "(\"alice\", 9_223_372_036_854_775_808)",
          CONTROLLER, "quota too large");
    CALL(test, admin_set_quota, "(\"alice\", 4_294_967_296)", CONTROLLER);
    expect(test, CALL(test, admin_list_entries, "()", CONTROLLER),
           "quota_bytes = 4_294_967_296");
    CALL(test, admin_set_quota, "(\"alice\", 2_147_483_648)", CONTROLLER);
  }
  TRAPS("an invalid address is refused", admin_create_mailbox,
        "(record { local = \"a b\"; quota_bytes = null; first_member = null })",
        CONTROLLER, "invalid address");
  TRAPS("a member is added once", admin_add_member,
        "(\"alice\", principal \"" + USER_A + "\", null)", CONTROLLER,
        "already a member of this mailbox");
  TRAPS("the anonymous principal is no member", admin_add_member,
        "(\"alice\", principal \"" + ANONYMOUS + "\", null)", CONTROLLER,
        "the anonymous principal cannot be a member");
  TRAPS("a member needs a mailbox", admin_add_member,
        "(\"ghost\", principal \"" + USER_A + "\", null)", CONTROLLER,
        "no such mailbox");
  TRAPS("only a member is removed", admin_remove_member,
        "(\"alice\", principal \"" + USER_B + "\")", CONTROLLER,
        "not a member of this mailbox");
  {
    // The names members see: set, changed, removed
    const std::string test = "a principal's name";
    CALL(test, admin_set_name, "(principal \"" + USER_A + "\", \"Alice\")",
         CONTROLLER);
    CALL(test, admin_set_name, "(principal \"" + USER_A + "\", \"Alice A\")",
         CONTROLLER);
    expect(test, CALL(test, mail_me, "()", USER_A), "name = opt \"Alice A\"");
    expect(test, CALL(test, admin_list_entries, "()", CONTROLLER),
           "name = opt \"Alice A\"");
    CALL(test, admin_set_name, "(principal \"" + USER_B + "\", \"Bob\")",
         CONTROLLER);
    CALL(test, admin_set_name, "(principal \"" + USER_B + "\", \"\")",
         CONTROLLER);
    expect(test, CALL(test, mail_me, "()", USER_B), "name = null");
  }
  TRAPS("a name has no control characters", admin_set_name,
        "(principal \"" + USER_A + "\", \"a\\nb\")", CONTROLLER,
        "invalid name");
  TRAPS("a name is at most 64 bytes", admin_set_name,
        "(principal \"" + USER_A + "\", \"" + std::string(65, 'n') + "\")",
        CONTROLLER, "invalid name");
  {
    // Alice and bob share "team", and each keeps their own mailbox
    const std::string test = "a shared mailbox";
    add_mailbox(test, USER_A, "team");
    CALL(test, admin_add_member,
         "(\"team\", principal \"" + USER_B + "\", null)", CONTROLLER);
    const std::string alice = CALL(test, mail_me, "()", USER_A);
    expect(test, alice, "local = \"alice\"");
    expect(test, alice, "local = \"team\"");
    check(test,
          alice.find("local = \"alice\"") < alice.find("local = \"team\""),
          "not by address: " + alice);
    const std::string bob = CALL(test, mail_me, "()", USER_B);
    expect(test, bob, "local = \"bob\"");
    expect(test, bob, "local = \"team\"");
    expect(test, bob, "members = 2");
    CALL(test, mail_list, in("team", list_args("1")), USER_B);
  }
  {
    // A removed member loses the mailbox at once; the others keep it
    const std::string test = "a removed member";
    CALL(test, admin_remove_member, "(\"team\", principal \"" + USER_B + "\")",
         CONTROLLER);
    TRAPS("a removed member is refused", mail_list, in("team", list_args("1")),
          USER_B, "no such mailbox for this principal");
    expect_not(test, CALL(test, mail_me, "()", USER_B), "\"team\"");
    CALL(test, mail_list, in("team", list_args("1")), USER_A);
    CALL(test, admin_add_member,
         "(\"team\", principal \"" + USER_B + "\", null)", CONTROLLER);
  }

  for (const auto &[name, fn, method, args] :
       {std::tuple<std::string, Method, std::string, std::string>{
            "set_disabled", admin_set_disabled, "admin_set_disabled",
            "(\"ghost\", true)"},
        {"set_quota", admin_set_quota, "admin_set_quota", "(\"ghost\", 1)"},
        {"purge", admin_purge, "admin_purge", "(\"ghost\")"},
        {"retry_moves", admin_retry_moves, "admin_retry_moves",
         "(\"ghost\")"}}) {
    traps(name + " refuses an address that has no entry", fn, method, args,
          CONTROLLER, "no such entry");
  }
  TRAPS("an active entry is not purged", admin_purge, "(\"alice\")", CONTROLLER,
        "disable the entry before purging it");

  // A purge in steps: until it ends, the entry cannot be enabled again, and
  // the address can be given to someone else only after it
  {
    const std::string test = "a purge in steps";
    add_mailbox(test, USER_D, "dora");
    const uint64_t before = uidvalidity(test, USER_D);
    CALL(test, admin_set_disabled, "(\"dora\", true)", CONTROLLER);
    CALL(test, dev_set_budgets, "(3_000_000_000, 4096)", CONTROLLER);
    const std::string first = CALL(test, admin_purge, "(\"dora\")", CONTROLLER);
    expect_not(test, first, "remaining = 0 ");
    TRAPS("an entry being purged is not enabled", admin_set_disabled,
          "(\"dora\", false)", CONTROLLER,
          "the entry is being purged: finish the purge first");
    CALL(test, dev_set_budgets, "(3_000_000_000, 1_073_741_824)", CONTROLLER);
    expect(test, CALL(test, admin_purge, "(\"dora\")", CONTROLLER),
           "remaining = 0");
    // Its members went with it
    expect(test, CALL(test, mail_me, "()", USER_D), "mailboxes = vec {}");
    const std::string entries =
        CALL(test, admin_list_entries, "()", CONTROLLER);
    expect_not(test, entries, USER_D);
    expect(test, entries, "vacant = true"); // dora's, the only purged one
    TRAPS("a purged mailbox takes no member", admin_add_member,
          "(\"dora\", principal \"" + USER_D + "\", null)", CONTROLLER,
          "no such mailbox");

    // Given out again, the address tells a syncing client to start over
    add_mailbox(test, USER_D, "dora");
    const uint64_t after = uidvalidity(test, USER_D);
    check(test, before > 0 && after > before,
          "uidvalidity " + std::to_string(after) + " is not above " +
              std::to_string(before));

    // A member added from a list read before that goes to the old mailbox,
    // which is gone: the new one is someone else's
    const std::string to_dora = "(\"dora\", principal \"" + USER_A + "\", opt ";
    TRAPS("a member is added only to the mailbox as listed", admin_add_member,
          to_dora + std::to_string(before) + ")", CONTROLLER,
          "dora was created again since it was listed");
    expect(test, CALL(test, mail_me, "()", USER_A), "mailboxes = vec {");
    expect_not(test, CALL(test, mail_me, "()", USER_A), "local = \"dora\"");
    CALL(test, admin_add_member, to_dora + std::to_string(after) + ")",
         CONTROLLER);
    expect(test, CALL(test, mail_me, "()", USER_A), "local = \"dora\"");
    CALL(test, admin_remove_member, "(\"dora\", principal \"" + USER_A + "\")",
         CONTROLLER);
  }

  // The admin role: given and taken by its own methods only
  const std::string a = "(principal \"" + USER_A + "\")";
  const auto refused_all = [&](const std::string &test,
                               const std::string &caller) {
    for (const AdminCall &c : admin_calls())
      traps(test + ": " + c.method, c.fn, c.method,
            c.args.empty() ? "(1)" : c.args, caller, refusal(c));
    // Not in the list, as for an admin they go on to call another canister
    TRAPS(test, admin_website, "()", caller, "admins only");
    // An agent's id is in no reply here: native/test_agents.cpp
    TRAPS(test, admin_agent_remove, "(1)", caller, "admins only");
    TRAPS(test, admin_set_website, "(\"\")", caller, "admins only");
  };
  refused_all("a member is no admin", USER_A); // with a name, and in mailboxes
  refused_all("the anonymous caller is no admin", ANONYMOUS);
  {
    const std::string test = "who is an admin";
    const std::string me = CALL(test, mail_me, "()", USER_A);
    expect(test, me, "is_admin = false");
    const std::string controller = CALL(test, mail_me, "()", CONTROLLER);
    expect(test, controller, "is_admin = true");
    expect(test, controller, "is_controller = true");
    const std::string people = CALL(test, admin_people, "()", CONTROLLER);
    const std::string alice = person(people, USER_A);
    expect(test, alice, "name = opt \"Alice A\"");
    expect(test, alice, "is_controller = false");
    expect(test, alice, "admin_role = false");
    // A member without a name, and the caller, who is neither
    expect(test, person(people, USER_B), "name = null");
    expect(test, person(people, CONTROLLER), "is_controller = true");
    expect(test, person(people, CONTROLLER), "admin_role = false");
  }
  {
    const std::string test = "an admin who is no controller";
    CALL(test, admin_add_admin, a, CONTROLLER);
    const std::string me = CALL(test, mail_me, "()", USER_A);
    expect(test, me, "is_admin = true");
    expect(test, me, "is_controller = false");
    expect(test, person(CALL(test, admin_people, "()", CONTROLLER), USER_A),
           "admin_role = true");
    // Every admin method, the role's own included, but the bridge's
    std::string room;
    for (const AdminCall &c : admin_calls()) {
      if (c.method == "admin_set_bridge") continue;
      call(test, c.fn, c.method, c.args.empty() ? "(" + room + ")" : c.args,
           USER_A);
      if (c.method == "admin_meeting_room_put")
        room = std::to_string(control_integer(
            "SELECT id FROM meeting_rooms WHERE name = 'Roles'"));
    }
    // but nobody's mail, and not what only a controller may do
    TRAPS(test, mail_list, in("bob", list_args("1")), USER_A,
          "no such mailbox for this principal");
    TRAPS(test, dev_pause, "(true)", USER_A, "controllers only");
    TRAPS(test, admin_set_bridge, "(principal \"" + USER_A + "\")", USER_A,
          "controllers only");
    expect(test, CALL(test, admin_settings, "()", USER_A),
           "bridge = opt principal \"" + USER_C + "\"");
  }
  {
    const std::string test = "where an admin reads the reminders";
    const std::string admin = "rrkah-fqaaa-aaaaa-aaaaq-cai"; // in no mailbox
    const auto theirs = [&](const std::string &caller) {
      return CALL(test, admin_reminder_mailbox, "()", caller);
    };
    const auto create = [&](const std::string &local) {
      CALL(test, admin_create_mailbox,
           "(record { local = \"" + local +
               "\"; quota_bytes = null; first_member = opt principal \"" +
               admin + "\" })",
           CONTROLLER);
    };
    const auto add_to = [&](const std::string &local, const std::string &who) {
      CALL(test, admin_add_member,
           "(\"" + local + "\", principal \"" + who + "\", null)", CONTROLLER);
    };
    const std::string d = "(principal \"" + admin + "\")";
    CALL(test, admin_add_admin, d, CONTROLLER);
    create("shared-one");
    add_to("shared-one", USER_A);
    expect(test, theirs(admin), "\"shared-one\"");
    // One that only they are in goes before an older one that they share
    create("own-one");
    create("own-with-a-longer-name");
    expect(test, theirs(admin), "\"own-one\"");
    CALL(test, admin_set_reminder_mailbox, "(\"own-with-a-longer-name\")",
         admin);
    expect(test, theirs(admin), "\"own-with-a-longer-name\"");
    TRAPS(test, admin_set_reminder_mailbox, "(\"bob\")", admin,
          "no such mailbox for this principal");
    // Without the chosen one it is as before
    CALL(test, admin_set_disabled, "(\"own-with-a-longer-name\", true)",
         CONTROLLER);
    expect(test, theirs(admin), "\"own-one\"");
    // A controller may read all of this, but only an admin gets reminders
    add_to("shared-one", CONTROLLER);
    expect(test, theirs(CONTROLLER), "null");
    TRAPS(test, admin_set_reminder_mailbox, "(\"shared-one\")", CONTROLLER,
          "admins only");
    const auto all = store::reminder_mailboxes();
    check(test,
          std::count(all.begin(), all.end(), "own-one") == 1 &&
              std::count(all.begin(), all.end(), "shared-one") == 0,
          "not the admins' mailboxes");
    CALL(test, admin_remove_admin, d, CONTROLLER);
    const auto after = store::reminder_mailboxes();
    check(test, std::count(after.begin(), after.end(), "own-one") == 0,
          "one who is no admin gets reminders");
    for (const std::string local :
         {"shared-one", "own-one", "own-with-a-longer-name"}) {
      CALL(test, admin_set_disabled, "(\"" + local + "\", true)", CONTROLLER);
      CALL(test, admin_purge, "(\"" + local + "\")", CONTROLLER);
    }
  }
  TRAPS("an admin is added once", admin_add_admin, a, CONTROLLER,
        "already an admin");
  TRAPS("the anonymous principal is no admin", admin_add_admin,
        "(principal \"" + ANONYMOUS + "\")", CONTROLLER,
        "the anonymous principal cannot be an admin");
  TRAPS("only an admin is removed", admin_remove_admin,
        "(principal \"" + USER_B + "\")", CONTROLLER,
        "does not have the admin role");
  {
    // An admin may take their own role away, like anyone's
    const std::string test = "a removed admin";
    CALL(test, admin_remove_admin, a, USER_A);
    refused_all(test, USER_A);
    expect(test, CALL(test, mail_me, "()", USER_A), "is_admin = false");
    // It ends no membership
    expect(test, CALL(test, mail_me, "()", USER_A), "local = \"alice\"");
  }
  {
    // Given the role too, a controller stays an admin without it
    const std::string test = "a controller with the role";
    const std::string c = "(principal \"" + CONTROLLER + "\")";
    CALL(test, admin_add_admin, c, CONTROLLER);
    CALL(test, admin_remove_admin, c, CONTROLLER);
    CALL(test, admin_people, "()", CONTROLLER);
  }
  {
    // A name kept after its mailbox went is still listed, until it is removed
    const std::string test = "a person with a name only";
    const std::string d = "principal \"" + USER_D + "\"";
    CALL(test, admin_remove_member, "(\"dora\", " + d + ")", CONTROLLER);
    expect(test, person(CALL(test, admin_people, "()", CONTROLLER), USER_D),
           "name = opt \"Dora\"");
    CALL(test, admin_set_name, "(" + d + ", \"\")", CONTROLLER);
    expect_not(test, CALL(test, admin_people, "()", CONTROLLER), USER_D);
    CALL(test, admin_add_member, "(\"dora\", " + d + ", null)", CONTROLLER);
  }
}
