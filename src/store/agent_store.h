// AI agents: programs that a member of a mailbox lets use some of their
// mailboxes. An agent belongs to one person and never has more than they have.
// It is no principal: it signs in with tokens of its own, so it is no member,
// no admin and no sender.
//
// Everything here lives in control.db, so a downloaded mailbox file names no
// agent's access. Of codes and tokens only the SHA-256 is stored.
//
// An agent is connected in two steps, as OAuth 2.1 does it: its person names
// it and its mailboxes, which gives a one-time code (connect_agent), and the
// agent's app swaps the code for tokens (redeem_code). No method of the
// canister leads to the first yet.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "allowlist.h"

namespace store {

const int64_t k_second_ns = 1'000'000'000;
// A code is swapped at once, by the app that the browser goes back to
const int64_t k_code_ns = 120 * k_second_ns;
const int64_t k_access_ns = 3600 * k_second_ns;
// Then the person has to connect the agent again
const int64_t k_agent_ns = 90LL * 24 * 3600 * k_second_ns;
// For so long, an app that lost the answer to a refresh may ask again, once
const int64_t k_lost_answer_ns = 60 * k_second_ns;

// Connections that wait for their app count too. An agent has one access token
// and one refresh token, so these bound the live tokens as well.
const int64_t k_max_agents_each = 20; // of one person
const int64_t k_max_agents = 1000;    // of the deployment
const int64_t k_max_agent_mailboxes = 20;

// Whether the deployment takes agents: only once an admin turned it on; nullopt
// when that cannot be read
std::optional<bool> agents_on();
// Off ends every agent: turning it on again brings none back
bool set_agents_on(bool on);

struct Agent {
  int64_t id{0};
  std::string person;                     // the principal it belongs to
  std::optional<std::string> person_name; // what an admin calls them
  std::string name;                       // as its person named it
  int64_t connected_ns{0};
  int64_t ends_ns{0};
  std::vector<std::string> mailboxes; // the local parts, by address
};

// The connected agents of `person`, or of everyone, oldest first; nullopt when
// they cannot be read
std::optional<std::vector<Agent>>
agents(const std::optional<std::string> &person, int64_t now_ns);

// These change the agent `id` of `person` and return why they were refused, or
// an empty string. Another person's agent is refused like one that is not
// there. Only add_agent_mailbox gives access, to the one mailbox it names,
// which `person` must be a member of.
std::string rename_agent(const std::string &person, int64_t id,
                         const std::string &name, int64_t now_ns);
std::string add_agent_mailbox(const std::string &person, int64_t id,
                              const std::string &local, int64_t now_ns);
std::string remove_agent_mailbox(const std::string &person, int64_t id,
                                 const std::string &local, int64_t now_ns);
// Without a person, whoever's it is
std::string remove_agent(const std::optional<std::string> &person, int64_t id);

// Takes from the agents each mailbox that their person can no longer open, and
// deletes the agents of who can open none. For whatever ends a membership or
// disables a mailbox, as only a disabled one is purged. These ends are for
// good: adding the person again, or enabling the mailbox, gives no agent
// anything.
bool drop_orphan_agents();

// 32 bytes that nobody can predict, for one call only
using Random = std::array<uint8_t, 32>;

struct Connection {
  std::string person;
  std::string name;
  std::string client_id;    // the app's
  std::string redirect_uri; // where the browser takes the code
  std::string challenge;    // PKCE, S256 (RFC 7636)
  std::vector<std::string> mailboxes;
};

// Lets the app connect as an agent of the person, for the code in `code`.
// Returns why it was refused, or an empty string: one mailbox that the person
// is not a member of refuses it all. The caller must have checked that the
// redirect_uri is the app's.
std::string connect_agent(const Connection &connection, const Random &random,
                          int64_t now_ns, std::string &code);

struct Tokens {
  std::string access;
  std::string refresh;
  int64_t access_until_ns{0};
};

// Refused: the code or token is no good, which OAuth calls invalid_grant, and
// may have ended the agent, so the caller must not trap. Failed: nothing
// changed, and the app may ask again with the same one.
enum class Grant { Given, Refused, Failed };

// Swaps a code for the first tokens, once. A code used again within its
// k_code_ns ends the agent it connected: somebody else has it too. Later it is
// only refused, as the browser's history keeps it.
Grant redeem_code(const std::string &code, const std::string &client_id,
                  const std::string &redirect_uri, const std::string &verifier,
                  const Random &random, int64_t now_ns, Tokens &tokens);

// Swaps a refresh token for new tokens, which end the ones before. A token
// used before ends the agent, as somebody else has it too, but for the last
// one, once more within k_lost_answer_ns: its tokens are replaced then, so
// whoever got those, a thief or the app, ends the agent with their next
// refresh.
Grant refresh_agent(const std::string &refresh, const std::string &client_id,
                    const Random &random, int64_t now_ns, Tokens &tokens);

// Whether an agent has the code, or may have the refresh token, now. It changes
// nothing, so a stranger's guess can be refused before random bytes are paid
// for; redeem_code and refresh_agent still decide.
Lookup grant_of(const std::string &secret, int64_t now_ns);

struct AgentCaller {
  int64_t id{0};
  std::string person;
  std::string name;
};

// The agent that the access token is of, now. To be asked at every call of an
// agent: its person, an admin or time can have ended it since the last one.
Lookup agent_of(const std::string &access, int64_t now_ns, AgentCaller &agent);

// The mailbox `local`, when the agent may use it: its person gave it, and is a
// member of it, and it is enabled. An agent's access to mail goes through this
// only. It may read the mailbox and leave drafts there, as every member can do
// both; a right of members to read only has to be checked here.
bool agent_mailbox(const AgentCaller &agent, const std::string &local,
                   Entry &entry);

// The local parts of the mailboxes that agent_mailbox finds for the agent, by
// address; nullopt when they cannot be read
std::optional<std::vector<std::string>>
agent_mailboxes(const AgentCaller &agent);

} // namespace store
