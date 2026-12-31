// A person's AI agents (agent_store.h): the person lists, changes and removes
// their own, and an admin turns AI access on or off, sees everyone's agents
// and removes any. No method connects an agent, or answers one, yet.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "agent_store.h"
#include "allowlist.h"
#include "api.h"
#include "ic_api.h"
#include "owner.h"

namespace {

int64_t now_ns() { return static_cast<int64_t>(IC_API::time()); }

// An agent's id as stored: an id past INT64_MAX names none
int64_t agent_id(uint64_t id) {
  if (id > static_cast<uint64_t>(INT64_MAX)) IC_API::trap("no such agent");
  return static_cast<int64_t>(id);
}

CandidType agent_value(const store::Agent &agent) {
  CandidTypeRecord r;
  r.append("id", nat64(agent.id));
  r.append("name", CandidTypeText{agent.name});
  r.append("person", CandidTypePrincipal{agent.person});
  r.append("person_name", CandidTypeOptText{store::name_of(agent.person)});
  r.append("mailboxes", CandidTypeVecText{agent.mailboxes});
  r.append("connected_ns", nat64(agent.connected_ns));
  r.append("ends_ns", nat64(agent.ends_ns));
  return r;
}

// Of `person`, or of everyone. A failed read traps rather than answer none.
CandidTypeRecord agents_value(const std::optional<std::string> &person) {
  const auto agents = store::agents(person, now_ns());
  if (!agents) IC_API::trap("the agents could not be read");
  std::vector<CandidType> items;
  for (const store::Agent &agent : *agents)
    items.push_back(agent_value(agent));
  CandidTypeRecord r;
  r.append("on", CandidTypeBool{store::agents_on()});
  r.append("agents", CandidTypeVecOf(agent_value(store::Agent{}), items));
  return r;
}

void trap_if(const std::string &refused) {
  if (!refused.empty()) IC_API::trap(refused);
}

// Reads the arguments of a method that changes one of the caller's agents,
// its id and, with `text`, a text, and returns the caller
std::string read_change(IC_API &ic_api, int64_t &id,
                        std::string *text = nullptr) {
  uint64_t given = 0;
  CandidArgs args;
  args.append(CandidTypeNat64{&given});
  if (text != nullptr) args.append(CandidTypeText{text});
  ic_api.from_wire(args);
  id = agent_id(given);
  return require_member(ic_api, k_no_mailbox);
}

} // namespace

void mail_agents() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  ic_api.to_wire(agents_value(require_member(ic_api, k_no_mailbox)));
}

void mail_agent_rename() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  int64_t id = 0;
  std::string name;
  const std::string caller = read_change(ic_api, id, &name);
  trap_if(store::rename_agent(caller, id, name, now_ns()));
  ic_api.to_wire();
}

void mail_agent_add_mailbox() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  int64_t id = 0;
  std::string local;
  const std::string caller = read_change(ic_api, id, &local);
  trap_if(store::add_agent_mailbox(caller, id, lower(local), now_ns()));
  ic_api.to_wire();
}

void mail_agent_remove_mailbox() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  int64_t id = 0;
  std::string local;
  const std::string caller = read_change(ic_api, id, &local);
  trap_if(store::remove_agent_mailbox(caller, id, lower(local), now_ns()));
  ic_api.to_wire();
}

void mail_agent_remove() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  int64_t id = 0;
  const std::string caller = read_change(ic_api, id);
  trap_if(store::remove_agent(caller, id));
  ic_api.to_wire();
}

void admin_agents() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  require_admin(ic_api);
  ic_api.to_wire(agents_value(std::nullopt));
}

void admin_agent_remove() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_admin(ic_api);
  uint64_t id = 0;
  ic_api.from_wire(CandidTypeNat64{&id});
  trap_if(store::remove_agent(std::nullopt, agent_id(id)));
  ic_api.to_wire();
}

void admin_set_agents() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_admin(ic_api);
  bool on = false;
  ic_api.from_wire(CandidTypeBool{&on});
  if (!store::set_agents_on(on)) IC_API::trap("could not store the change");
  ic_api.to_wire();
}

#ifdef EMAIL_CANISTER_TEST_HOOKS
// Connects an agent of the caller to the mailboxes, as the app "app", and
// swaps the code: replies the access token and the refresh token. `seed`
// stands for the randomness.
void dev_agent_connect() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  store::Connection connection;
  uint64_t seed = 0;
  CandidArgs args;
  args.append(CandidTypeText{&connection.name});
  args.append(CandidTypeVecText{&connection.mailboxes});
  args.append(CandidTypeNat64{&seed});
  ic_api.from_wire(args);
  connection.person = ic_api.get_caller().get_text();
  connection.client_id = "app";
  connection.redirect_uri = "https://app.example/back";
  // RFC 7636, appendix B
  connection.challenge = "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM";
  const std::string verifier = "dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk";
  store::Random random{};
  for (size_t i = 0; i < 8; ++i)
    random[i] = static_cast<uint8_t>(seed >> (8 * i));
  std::string code;
  trap_if(store::connect_agent(connection, random, now_ns(), code));
  store::Tokens tokens;
  if (store::redeem_code(code, connection.client_id, connection.redirect_uri,
                         verifier, random, now_ns(),
                         tokens) != store::Grant::Given)
    IC_API::trap("the code was refused");
  CandidArgs out;
  out.append(CandidTypeText{tokens.access});
  out.append(CandidTypeText{tokens.refresh});
  ic_api.to_wire(out);
}

// What the access token opens: the agent's name, or null, and whether it may
// use the mailbox
void dev_agent_asks() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  std::string access;
  std::string local;
  CandidArgs args;
  args.append(CandidTypeText{&access});
  args.append(CandidTypeText{&local});
  ic_api.from_wire(args);
  store::AgentCaller agent;
  store::Entry entry;
  const bool known =
      store::agent_of(access, now_ns(), agent) == store::Lookup::Found;
  CandidArgs out;
  out.append(CandidTypeOptText{known ? std::optional<std::string>{agent.name}
                                     : std::nullopt});
  out.append(
      CandidTypeBool{known && store::agent_mailbox(agent, local, entry)});
  ic_api.to_wire(out);
}
#endif
