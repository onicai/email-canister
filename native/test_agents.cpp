// The AI agents of the members: who lets one use what, how its tokens change
// and end, and what ends its access. The time is given, so no test waits.

#include <cstdint>
#include <string>
#include <tuple>
#include <vector>

#include "agent_store.h"
#include "api.h"
#include "db.h"
#include "support.h"

using namespace native;

namespace {

const std::string APP = "https://app.example/client";
const std::string BACK = "https://app.example/back";
// RFC 7636, appendix B
const std::string VERIFIER = "dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk";
const std::string CHALLENGE = "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM";
const int64_t SECOND = 1'000'000'000;
// In no mailbox but the one a test gives it
const std::string LONER = "rrkah-fqaaa-aaaaa-aaaaq-cai";
const std::string NO_MAILBOX = "no such mailbox for this principal";

int64_t now() { return static_cast<int64_t>(IC_API::time()); }

// Other bytes at each call
store::Random random_bytes() {
  static uint8_t calls = 0;
  static uint8_t rounds = 0;
  if (++calls == 0) ++rounds;
  store::Random random{};
  random[0] = calls;
  random[1] = rounds;
  return random;
}

store::Connection connection(const std::string &person,
                             const std::vector<std::string> &mailboxes) {
  return {person, "Helper", APP, BACK, CHALLENGE, mailboxes};
}

std::string code_for(const std::string &test, const store::Connection &c,
                     int64_t at) {
  std::string code;
  const std::string refused = store::connect_agent(c, random_bytes(), at, code);
  check(test, refused.empty(), "refused: " + refused);
  return code;
}

void refuses(const std::string &test, const store::Connection &c,
             const std::string &why) {
  std::string code;
  expect(test, store::connect_agent(c, random_bytes(), now(), code), why);
  check(test, code.empty(), "a code came with the refusal");
}

store::Grant redeem(const std::string &code, int64_t at, store::Tokens &tokens,
                    const std::string &verifier = VERIFIER,
                    const std::string &app = APP,
                    const std::string &back = BACK) {
  return store::redeem_code(code, app, back, verifier, random_bytes(), at,
                            tokens);
}

store::Grant refresh(const std::string &token, int64_t at,
                     store::Tokens &tokens, const std::string &app = APP) {
  return store::refresh_agent(token, app, random_bytes(), at, tokens);
}

// An agent of the person, connected at `at`
store::Tokens agent(const std::string &test, const std::string &person,
                    const std::vector<std::string> &mailboxes, int64_t at) {
  store::Tokens tokens;
  const std::string code = code_for(test, connection(person, mailboxes), at);
  check(test, redeem(code, at, tokens) == store::Grant::Given, "no tokens");
  return tokens;
}

bool known(const std::string &access, int64_t at) {
  store::AgentCaller caller;
  return store::agent_of(access, at, caller) == store::Lookup::Found;
}

// Whether the access token opens the mailbox
bool opens(const std::string &access, const std::string &local, int64_t at) {
  store::AgentCaller caller;
  store::Entry entry;
  return store::agent_of(access, at, caller) == store::Lookup::Found &&
         store::agent_mailbox(caller, local, entry) && entry.local == local;
}

int64_t agents_kept() { return control_integer("SELECT count(*) FROM agents"); }

std::string newest() {
  return std::to_string(control_integer("SELECT max(id) FROM agents"));
}

void turn(const std::string &test, bool on) {
  CALL(test, admin_set_agents, on ? "(true)" : "(false)", CONTROLLER);
}

void member(const std::string &test, const std::string &local,
            const std::string &who, bool add) {
  const std::string args = "\"" + local + "\", principal \"" + who + "\"";
  if (add) CALL(test, admin_add_member, "(" + args + ", null)", CONTROLLER);
  else CALL(test, admin_remove_member, "(" + args + ")", CONTROLLER);
}

void disable(const std::string &test, const std::string &local, bool disabled) {
  CALL(test, admin_set_disabled,
       "(\"" + local + "\", " + (disabled ? "true" : "false") + ")",
       CONTROLLER);
}

void test_connecting() {
  {
    const std::string test = "AI access is off until an admin turns it on";
    expect(test, CALL(test, mail_agents, "()", USER_C), "on = false");
    refuses(test, connection(USER_C, {"linnet"}), "AI agents are turned off");
    turn(test, true);
    expect(test, CALL(test, mail_agents, "()", USER_C), "on = true");
    expect(test, CALL(test, admin_agents, "()", CONTROLLER), "on = true");
  }
  {
    const std::string test = "only a member has agents";
    TRAPS(test, mail_agents, "()", ANONYMOUS, NO_MAILBOX);
    TRAPS(test, mail_agent_remove, "(1)", ANONYMOUS, NO_MAILBOX);
  }
  {
    // One mailbox of somebody else refuses it all, not only that one
    const std::string test = "a person connects only their own mailboxes";
    refuses(test, connection(USER_C, {"linnet", "alice"}), NO_MAILBOX);
    refuses(test, connection(USER_C, {"nobody"}), NO_MAILBOX);
    refuses(test, connection(USER_C, {}), "choose a mailbox");
    refuses(test, connection(ANONYMOUS, {"linnet"}), NO_MAILBOX);
    check(test, agents_kept() == 0, "a refused connection left an agent");
  }
  {
    const std::string test = "what a connection must have";
    store::Connection c = connection(USER_C, {"linnet"});
    for (const std::string &name :
         {std::string(), std::string("a\nb"), std::string(65, 'n')}) {
      c.name = name;
      refuses(test, c, "an agent's name");
    }
    c = connection(USER_C, {"linnet"});
    // A plain verifier, one with padding, and one of another alphabet
    for (const std::string &challenge :
         {std::string(), std::string("plain"), CHALLENGE + "=",
          std::string(42, 'a') + "+"}) {
      c.challenge = challenge;
      refuses(test, c, "PKCE");
    }
    c = connection(USER_C, {"linnet"});
    c.client_id = "";
    refuses(test, c, "the app's id");
    c.client_id = std::string(4001, 'x');
    refuses(test, c, "the app's id");
    c = connection(USER_C, {"linnet"});
    c.redirect_uri = "";
    refuses(test, c, "the app's id or address");
  }
  {
    const std::string test = "a code gives tokens, once, with its proof";
    const int64_t at = now();
    const std::string code =
        code_for(test, connection(USER_C, {"linnet", "crake"}), at);
    // Not an agent yet, for its person either
    expect(test, CALL(test, mail_agents, "()", USER_C), "agents = vec {}");
    store::Tokens tokens;
    const auto refused = [&](store::Grant grant) {
      check(test, grant == store::Grant::Refused && tokens.access.empty(),
            "a wrong request got tokens");
    };
    refused(redeem(code + "0", at, tokens));
    refused(redeem("", at, tokens));
    refused(redeem(code, at, tokens, std::string(43, 'a')));
    refused(redeem(code, at, tokens, CHALLENGE));
    refused(redeem(code, at, tokens, "short"));
    refused(redeem(code, at, tokens, VERIFIER, "https://other.example"));
    refused(redeem(code, at, tokens, VERIFIER, APP, "https://other.example/"));
    refused(redeem(code, at + 120 * SECOND, tokens)); // too late
    // A code is no token
    check(test, !known(code, at), "a code opened something");
    check(test, redeem(code, at + 119 * SECOND, tokens) == store::Grant::Given,
          "the right request got no tokens");
    check(test, opens(tokens.access, "linnet", at + 120 * SECOND),
          "not linnet");
    check(test, opens(tokens.access, "crake", at + 120 * SECOND), "not crake");
    // The person's other mailboxes stay closed
    check(test, !opens(tokens.access, "ruff", at + 120 * SECOND), "ruff");
    check(test, !opens(tokens.access, "alice", at + 120 * SECOND), "alice");
    const std::string listed = CALL(test, mail_agents, "()", USER_C);
    expect(test, listed, "name = \"Helper\"");
    expect(test, listed, "person = principal \"" + USER_C + "\"");
    check(test, listed.find("\"crake\"") < listed.find("\"linnet\""),
          "the mailboxes are not listed by address: " + listed);
    CALL(test, mail_agent_remove, "(" + newest() + ")", USER_C);
  }
  {
    // Somebody else has it too, whoever came first
    const std::string test = "a code used twice ends its agent";
    const int64_t at = now();
    const std::string code = code_for(test, connection(USER_C, {"linnet"}), at);
    store::Tokens first;
    store::Tokens second;
    check(test, redeem(code, at, first) == store::Grant::Given, "no tokens");
    check(test, redeem(code, at + SECOND, second, "x") == store::Grant::Refused,
          "the code gave tokens twice");
    check(test, !known(first.access, at + SECOND), "the agent goes on");
    check(test, agents_kept() == 0, "the agent was kept");
    // A browser that opens the old address again, much later, ends nothing
    const std::string old = code_for(test, connection(USER_C, {"linnet"}), at);
    check(test, redeem(old, at, first) == store::Grant::Given, "no tokens");
    check(test, redeem(old, at + 121 * SECOND, second) == store::Grant::Refused,
          "an old code gave tokens");
    check(test, known(first.access, at + 121 * SECOND), "the agent ended");
    CALL(test, mail_agent_remove, "(" + newest() + ")", USER_C);
  }
  {
    const std::string test = "no code or token is stored";
    const int64_t at = now();
    const std::string code = code_for(test, connection(USER_C, {"linnet"}), at);
    store::Tokens tokens;
    check(test, redeem(code, at, tokens) == store::Grant::Given, "no tokens");
    // Without its prefix, and the refresh token in its two parts
    for (const std::string &part :
         {code.substr(4), tokens.access.substr(4), tokens.refresh.substr(4, 32),
          tokens.refresh.substr(36)})
      for (const std::string column : {"code_hash", "access_hash", "own_hash",
                                       "refresh_hash", "last_hash"})
        check(test,
              part.size() >= 32 &&
                  control_integer("SELECT count(*) FROM agents WHERE instr(" +
                                  column + ", '" + part + "') > 0") == 0,
              column + " holds a secret");
    CALL(test, mail_agent_remove, "(" + newest() + ")", USER_C);
  }
}

void test_tokens() {
  {
    const std::string test = "an access token ends after an hour";
    const int64_t at = now();
    const store::Tokens t = agent(test, USER_C, {"linnet"}, at);
    check(test, t.access_until_ns == at + 3600 * SECOND, "another time");
    check(test, known(t.access, at + 3599 * SECOND), "ended early");
    check(test, !known(t.access, at + 3600 * SECOND), "goes on");
    check(test, !known(t.refresh, at), "a refresh token opened something");
    std::string other = t.access;
    other.back() = other.back() == '0' ? '1' : '0';
    check(test, !known(other, at) && !known("", at) && !known("eca_", at),
          "a made-up token opened something");
    CALL(test, mail_agent_remove, "(" + newest() + ")", USER_C);
  }
  {
    const std::string test = "a refresh replaces both tokens";
    const int64_t at = now();
    const store::Tokens first = agent(test, USER_C, {"linnet"}, at);
    store::Tokens second;
    // Neither of these is a use of the token
    check(test,
          refresh(first.refresh, at, second, "https://other.example") ==
              store::Grant::Refused,
          "another app got tokens");
    check(test, refresh(first.access, at, second) == store::Grant::Refused,
          "an access token got tokens");
    check(test, refresh("ecr_", at, second) == store::Grant::Refused,
          "a made-up token got tokens");
    check(test, second.access.empty(), "a refusal gave tokens");
    check(test, known(first.access, at), "a refusal ended the agent");
    check(test, refresh(first.refresh, at, second) == store::Grant::Given,
          "no new tokens");
    check(test, !known(first.access, at), "the old access token goes on");
    check(test, opens(second.access, "linnet", at),
          "the new one opens nothing");
    // Much later, so nobody lost an answer: somebody else has it too
    store::Tokens third;
    check(test,
          refresh(first.refresh, at + 61 * SECOND, third) ==
              store::Grant::Refused,
          "a used token got tokens");
    check(test, !known(second.access, at + 61 * SECOND), "the agent goes on");
    check(test,
          refresh(second.refresh, at + 61 * SECOND, third) ==
              store::Grant::Refused,
          "the agent goes on with its newest token");
    check(test, agents_kept() == 0, "the agent was kept");
  }
  {
    // The app never saw the second pair, and asks for it again
    const std::string test = "an app that lost the answer asks once more";
    const int64_t at = now();
    const store::Tokens first = agent(test, USER_C, {"linnet"}, at);
    store::Tokens lost;
    store::Tokens second;
    check(test, refresh(first.refresh, at, lost) == store::Grant::Given, "1");
    check(test,
          refresh(first.refresh, at + 60 * SECOND, second) ==
              store::Grant::Given,
          "the app was refused");
    check(test, !known(lost.access, at + 60 * SECOND), "both pairs work");
    check(test, known(second.access, at + 60 * SECOND), "no pair works");
    // Once: it saw this answer, or somebody else asks
    store::Tokens third;
    check(test,
          refresh(first.refresh, at + 60 * SECOND, third) ==
              store::Grant::Refused,
          "the same token worked three times");
    check(test, !known(second.access, at + 60 * SECOND), "the agent goes on");
  }
  {
    const std::string test = "each refresh can lose its answer";
    const int64_t at = now();
    store::Tokens tokens = agent(test, USER_C, {"linnet"}, at);
    for (int i = 0; i < 2; ++i) {
      const std::string token = tokens.refresh;
      for (int asked = 0; asked < 2; ++asked)
        check(test, refresh(token, at, tokens) == store::Grant::Given,
              "the app was refused");
    }
    CALL(test, mail_agent_remove, "(" + newest() + ")", USER_C);
  }
  {
    // A thief is quick with a used token: the app's own next refresh ends both
    const std::string test = "a thief within the minute is found out";
    const int64_t at = now();
    const store::Tokens first = agent(test, USER_C, {"linnet"}, at);
    store::Tokens app;
    store::Tokens thief;
    store::Tokens none;
    check(test, refresh(first.refresh, at, app) == store::Grant::Given, "1");
    check(test,
          refresh(first.refresh, at + SECOND, thief) == store::Grant::Given,
          "2");
    check(test,
          refresh(app.refresh, at + 2 * SECOND, none) == store::Grant::Refused,
          "the app and the thief go on");
    check(test, !known(thief.access, at + 2 * SECOND), "the thief goes on");
  }
  {
    // Once the app used the new one, it had the answer
    const std::string test = "an older token than the last one ends the agent";
    const int64_t at = now();
    const store::Tokens first = agent(test, USER_C, {"linnet"}, at);
    store::Tokens second;
    store::Tokens third;
    store::Tokens none;
    check(test, refresh(first.refresh, at, second) == store::Grant::Given, "1");
    check(test, refresh(second.refresh, at, third) == store::Grant::Given, "2");
    check(test, refresh(first.refresh, at, none) == store::Grant::Refused, "3");
    check(test, !known(third.access, at), "the agent goes on");
  }
  {
    const std::string test = "an agent ends after 90 days, refreshed or not";
    const int64_t at = now();
    const int64_t end = at + 90LL * 24 * 3600 * SECOND;
    const store::Tokens first = agent(test, USER_C, {"linnet"}, at);
    store::Tokens last;
    store::Tokens none;
    check(test,
          refresh(first.refresh, end - 60 * SECOND, last) ==
              store::Grant::Given,
          "ended early");
    check(test, last.access_until_ns == end, "outlives its agent");
    check(test, known(last.access, end - SECOND), "ended early");
    check(test, !known(last.access, end), "goes on");
    check(test, refresh(last.refresh, end, none) == store::Grant::Refused,
          "refreshed after its end");
    const auto listed = store::agents(USER_C, end);
    check(test, listed && listed->empty(), "listed after its end");
    expect(test, store::rename_agent(USER_C, std::stoll(newest()), "x", end),
           "no such agent");
    // The next connection clears it away
    check(test, agents_kept() == 1, "not there");
    agent(test, USER_C, {"linnet"}, end);
    check(test, agents_kept() == 1, "the ended agent was kept");
    CALL(test, mail_agent_remove, "(" + newest() + ")", USER_C);
  }
  {
    // The app must be able to tell this from a token that is no good, which it
    // would throw away
    const std::string test = "a fault is no refusal";
    const int64_t at = now();
    const store::Tokens t = agent(test, USER_C, {"linnet"}, at);
    store::Tokens none;
    store::AgentCaller caller;
    check(test,
          store::grant_of(t.refresh, at) == store::Lookup::Found &&
              store::grant_of("ecr_" + std::string(96, '0'), at) ==
                  store::Lookup::Missing &&
              store::grant_of(t.access, at) == store::Lookup::Missing,
          "what is known of a token");
    db::fail_statements("UPDATE agents SET access_hash");
    check(test, refresh(t.refresh, at, none) == store::Grant::Failed, "write");
    db::fail_statements("FROM agents WHERE own_hash");
    check(test, refresh(t.refresh, at, none) == store::Grant::Failed, "read");
    check(test, store::grant_of(t.refresh, at) == store::Lookup::Failed,
          "read, before");
    db::fail_statements("FROM agents WHERE access_hash");
    check(test, store::agent_of(t.access, at, caller) == store::Lookup::Failed,
          "lookup");
    // Nor is a switch that cannot be read
    db::fail_statements("FROM settings WHERE key = 'agents_on'");
    check(test, refresh(t.refresh, at, none) == store::Grant::Failed, "switch");
    check(test, !store::agents_on(), "the switch alone");
    TRAPS(test, mail_agents, "()", USER_C, "the switch of AI agents");
    check(test, store::agent_of(t.access, at, caller) == store::Lookup::Failed,
          "switch, lookup");
    db::fail_statements("");
    const std::string code = code_for(test, connection(USER_C, {"linnet"}), at);
    db::fail_statements("FROM settings WHERE key = 'agents_on'");
    check(test, redeem(code, at, none) == store::Grant::Failed, "switch, code");
    check(test, store::grant_of(code, at) == store::Lookup::Failed,
          "switch, code, before");
    db::fail_statements("FROM agents a LEFT JOIN");
    TRAPS(test, mail_agents, "()", USER_C, "the agents could not be read");
    db::fail_statements("");
    check(test, store::grant_of(code, at) == store::Lookup::Found,
          "the code is not known");
    check(test, refresh(t.refresh, at, none) == store::Grant::Given,
          "the same token no longer works");
    check(test, redeem(code, at, none) == store::Grant::Given,
          "the same code no longer works");
    turn(test, false);
    turn(test, true);
  }
}

void test_changes() {
  const int64_t at = now();
  const std::string whose = "each person has their own agents only";
  const std::string c = agent(whose, USER_C, {"linnet"}, at).access;
  const std::string id = newest();
  const std::string b = agent(whose, USER_B, {"crake"}, at).access;
  {
    expect_not(whose, CALL(whose, mail_agents, "()", USER_C), "\"crake\"");
    expect_not(whose, CALL(whose, mail_agents, "()", USER_B), "\"linnet\"");
    for (const auto &[method, name, args] :
         std::vector<std::tuple<Method, std::string, std::string>>{
             {mail_agent_rename, "mail_agent_rename", ", \"Mine\")"},
             {mail_agent_add_mailbox, "mail_agent_add_mailbox", ", \"crake\")"},
             {mail_agent_remove_mailbox, "mail_agent_remove_mailbox",
              ", \"linnet\")"},
             {mail_agent_remove, "mail_agent_remove", ")"}}) {
      traps(whose + ": " + name, method, name, "(" + id + args, USER_B,
            "no such agent");
      traps(whose + ": no id", method, name,
            "(18_446_744_073_709_551_615" + args, USER_C, "no such agent");
    }
    // An admin sees and ends them, and changes none
    TRAPS(whose, mail_agent_rename, "(" + id + ", \"Mine\")", CONTROLLER,
          NO_MAILBOX);
    const std::string all = CALL(whose, admin_agents, "()", CONTROLLER);
    expect(whose, all, "principal \"" + USER_B + "\"");
    expect(whose, all, "principal \"" + USER_C + "\"");
    check(whose, opens(c, "linnet", at) && opens(b, "crake", at), "one ended");
  }
  {
    const std::string test = "a person renames their agent";
    CALL(test, mail_agent_rename, "(" + id + ", \"Sorter\")", USER_C);
    expect(test, CALL(test, mail_agents, "()", USER_C), "name = \"Sorter\"");
    TRAPS(test, mail_agent_rename, "(" + id + ", \"\")", USER_C,
          "an agent's name");
  }
  {
    const std::string test = "a person gives and takes a mailbox";
    TRAPS(test, mail_agent_add_mailbox, "(" + id + ", \"alice\")", USER_C,
          NO_MAILBOX);
    check(test, !opens(c, "crake", at), "crake before");
    CALL(test, mail_agent_add_mailbox, "(" + id + ", \"Crake\")", USER_C);
    CALL(test, mail_agent_add_mailbox, "(" + id + ", \"crake\")", USER_C);
    check(test, opens(c, "crake", at), "not crake");
    CALL(test, mail_agent_remove_mailbox, "(" + id + ", \"crake\")", USER_C);
    check(test, !opens(c, "crake", at), "crake after");
    check(test, opens(c, "linnet", at), "linnet went with it");
    TRAPS(test, mail_agent_remove_mailbox, "(" + id + ", \"crake\")", USER_C,
          "the agent has no such mailbox");
  }
  {
    // Added first, an agent of another person in the same mailbox stays
    const std::string test = "an admin ends one agent";
    CALL(test, admin_agent_remove, "(" + id + ")", CONTROLLER);
    check(test, !known(c, at), "it goes on");
    check(test, opens(b, "crake", at), "the other one ended");
    TRAPS(test, admin_agent_remove, "(" + id + ")", CONTROLLER,
          "no such agent");
  }
  {
    // Turning it on is no way back in
    const std::string test = "AI access turned off ends every agent for good";
    const std::string waiting =
        code_for(test, connection(USER_C, {"linnet"}), at);
    turn(test, false);
    check(test, !known(b, at), "one goes on");
    expect(test, CALL(test, admin_agents, "()", CONTROLLER), "on = false");
    turn(test, true);
    check(test, !known(b, at), "one came back");
    store::Tokens none;
    check(test, redeem(waiting, at, none) == store::Grant::Refused,
          "a code from before works");
    check(test, control_integer("SELECT count(*) FROM agent_mailboxes") == 0,
          "what they could use was kept");
  }
}

void test_ends() {
  const int64_t at = now();
  {
    const std::string test = "an agent loses a mailbox with its person";
    const std::string access =
        agent(test, USER_C, {"linnet", "crake"}, at).access;
    const std::string other = agent(test, USER_B, {"crake"}, at).access;
    member(test, "crake", USER_C, false);
    check(test, !opens(access, "crake", at), "it still has crake");
    check(test, opens(access, "linnet", at), "it lost linnet too");
    check(test, opens(other, "crake", at), "another person's agent lost it");
    member(test, "crake", USER_C, true);
    check(test, !opens(access, "crake", at), "adding the person gave it back");
    CALL(test, admin_agent_remove, "(" + newest() + ")", CONTROLLER);
    CALL(test, mail_agent_remove, "(" + newest() + ")", USER_C);
  }
  {
    // The rows that say what an agent may use are not enough by themselves
    const std::string test = "the person's right counts at each question";
    const std::string access = agent(test, USER_C, {"crake"}, at).access;
    const auto rename = [&](const std::string &from, const std::string &to) {
      return db::exec(db::control(),
                      ("UPDATE members SET principal = '" + to +
                       "' WHERE principal = '" + from +
                       "' AND mailbox_id = (SELECT id FROM mailboxes WHERE "
                       "local = 'crake')")
                          .c_str());
    };
    check(test, opens(access, "crake", at), "not crake");
    check(test, rename(USER_C, LONER), "the fault failed");
    check(test, !opens(access, "crake", at), "without its person");
    check(test, rename(LONER, USER_C), "the repair failed");
    const auto disable = [&](const std::string &disabled) {
      return db::exec(db::control(), ("UPDATE mailboxes SET disabled = " +
                                      disabled + " WHERE local = 'crake'")
                                         .c_str());
    };
    check(test, disable("1"), "the fault failed");
    check(test, !opens(access, "crake", at), "in a disabled mailbox");
    check(test, disable("0"), "the repair failed");
    check(test, opens(access, "crake", at), "not crake again");
    CALL(test, mail_agent_remove, "(" + newest() + ")", USER_C);
  }
  {
    const std::string test = "a disabled mailbox is closed to agents for good";
    const std::string access =
        agent(test, USER_C, {"linnet", "ruff"}, at).access;
    disable(test, "ruff", true);
    check(test, !opens(access, "ruff", at), "open while disabled");
    disable(test, "ruff", false);
    check(test, !opens(access, "ruff", at), "open again by itself");
    check(test, opens(access, "linnet", at), "linnet went with it");
    CALL(test, mail_agent_add_mailbox, "(" + newest() + ", \"ruff\")", USER_C);
    check(test, opens(access, "ruff", at), "its person can't add it");
  }
  {
    // The same row of the registry, a new mailbox
    const std::string test = "an address created again is closed to agents";
    const std::string access = agent(test, USER_C, {"ruff"}, at).access;
    disable(test, "ruff", true);
    expect(test, CALL(test, admin_purge, "(\"ruff\")", CONTROLLER),
           "remaining = 0");
    add_mailbox(test, USER_C, "ruff");
    check(test, !opens(access, "ruff", at), "open");
  }
  {
    const std::string test = "a removed person's agents end";
    turn(test, false);
    turn(test, true);
    add_mailbox(test, LONER, "smew");
    const store::Tokens t = agent(test, LONER, {"smew"}, at);
    const std::string code = code_for(test, connection(LONER, {"smew"}), at);
    member(test, "smew", LONER, false);
    store::Tokens none;
    check(test, !known(t.access, at), "it goes on");
    check(test, refresh(t.refresh, at, none) == store::Grant::Refused,
          "it refreshes");
    check(test, redeem(code, at, none) == store::Grant::Refused,
          "one that was being connected still connects");
    TRAPS(test, mail_agents, "()", LONER, NO_MAILBOX);
    member(test, "smew", LONER, true);
    check(test, !known(t.access, at), "it came back with its person");
    check(test, agents_kept() == 0, "an agent was kept");
  }
}

void test_limits() {
  const int64_t at = now();
  const std::string test = "how many agents there can be";
  const std::string places = field(me_of(test, USER_C, "linnet"), "members");
  for (int i = 0; i < 19; ++i)
    agent(test, USER_C, {"linnet"}, at);
  // One that waits for its app takes a place too, until its time is over
  code_for(test, connection(USER_C, {"linnet"}), at);
  std::string code;
  expect(test,
         store::connect_agent(connection(USER_C, {"linnet"}), random_bytes(),
                              at + 119 * SECOND, code),
         "the most agents one person can have, 20");
  agent(test, USER_B, {"crake"}, at); // another person still can
  agent(test, USER_C, {"linnet"}, at + 120 * SECOND);
  // They take no member's place
  expect_equal(test, field(me_of(test, USER_C, "linnet"), "members"), places);

  check(test,
        db::exec(db::control(),
                 ("WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 "
                  "FROM n WHERE i < 979) INSERT INTO agents(person, name, "
                  "client_id, redirect_uri, challenge, code_hash, "
                  "code_until_ns, ends_ns) SELECT '" +
                  USER_A + "', 'x', 'x', 'x', 'x', 'x' || i, 0, " +
                  std::to_string(INT64_MAX) + " FROM n")
                     .c_str()),
        "cannot fill");
  check(test, agents_kept() == 1000, "not 1,000");
  expect(test,
         store::connect_agent(connection(USER_B, {"crake"}), random_bytes(), at,
                              code),
         "as many agents as there can be");

  const std::string wide = "an agent has at most 20 mailboxes";
  turn(wide, false);
  turn(wide, true);
  std::vector<std::string> locals;
  for (int i = 0; i < 21; ++i) {
    locals.push_back("coot" + std::to_string(i));
    add_mailbox(wide, USER_C, locals.back());
  }
  refuses(wide, connection(USER_C, locals), "at most 20 mailboxes");
  const std::string last = locals.back();
  locals.pop_back();
  const std::string access = agent(wide, USER_C, locals, at).access;
  TRAPS(wide, mail_agent_add_mailbox, "(" + newest() + ", \"" + last + "\")",
        USER_C, "at most 20 mailboxes");
  // One it has already is no other one
  CALL(wide, mail_agent_add_mailbox,
       "(" + newest() + ", \"" + locals.front() + "\")", USER_C);
  check(wide, opens(access, locals.front(), at), "not the first");
  locals.push_back(last);
  for (const std::string &local : locals) {
    disable(wide, local, true);
    CALL(wide, admin_purge, "(\"" + local + "\")", CONTROLLER);
  }
}

} // namespace

void test_agents(MockIC &mock_ic) {
  (void)mock_ic;
  const std::string setup = "the agents' mailboxes";
  add_mailbox(setup, USER_C, "linnet");
  add_mailbox(setup, USER_C, "ruff");
  add_mailbox(setup, USER_B, "crake");
  member(setup, "crake", USER_C, true);
  test_connecting();
  test_tokens();
  test_changes();
  test_ends();
  test_limits();
  // The later groups find none of it
  turn(setup, false);
  for (const std::string local : {"linnet", "ruff", "crake", "smew"}) {
    disable(setup, local, true);
    CALL(setup, admin_purge, "(\"" + local + "\")", CONTROLLER);
  }
}
