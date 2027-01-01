#include "agent_store.h"

#include <algorithm>
#include <set>
#include <string_view>
#include <utility>

#include "db.h"
#include "sha256.h"

namespace store {

namespace {

const char *const k_switch = "agents_on";
const size_t k_max_name = 64;
const size_t k_max_client = 4000; // an address, or what the app registered
const char *const k_no_agent = "no such agent";

// What each kind begins with, so that a leaked one is known for what it is
const std::string k_code = "ecc_";
const std::string k_access = "eca_";
const std::string k_refresh = "ecr_";
const size_t k_hex = 64; // of a SHA-256
// A refresh token is the agent's own part, the same in all of its refresh
// tokens, and a secret that changes. So an old one is known for one without
// keeping it.
const size_t k_own_part = 32;

// In the query that finds an agent, so that a switch that cannot be read is a
// fault and not a refusal
#define SWITCHED_ON                                                            \
  "EXISTS (SELECT 1 FROM settings WHERE key = 'agents_on' AND value != '')"

// A membership m of a mailbox b that its member can open
#define CAN_OPEN                                                               \
  "SELECT 1 FROM members m JOIN mailboxes b ON b.id = m.mailbox_id "           \
  "AND b.vacant = 0 AND b.disabled = 0 "

std::string hash_of(const std::string &text) {
  return sha256_hex(reinterpret_cast<const uint8_t *>(text.data()),
                    text.size());
}

// One of several secrets from the same random bytes: none tells another
std::string secret(const std::string &purpose, const Random &random) {
  return hash_of(purpose + std::string(random.begin(), random.end()));
}

bool shaped(const std::string &token, const std::string &prefix, size_t hex) {
  return token.size() == prefix.size() + hex &&
         token.compare(0, prefix.size(), prefix) == 0;
}

// RFC 7636, 4.1 and 4.2: letters, digits and these
bool in_alphabet(const std::string &text, std::string_view more) {
  return std::all_of(text.begin(), text.end(), [&](char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || more.find(c) != std::string_view::npos;
  });
}

bool valid_challenge(const std::string &challenge) {
  return challenge.size() == 43 && in_alphabet(challenge, "-_");
}

// BASE64URL(SHA256(verifier)), without padding
std::string challenge_of(const std::string &verifier) {
  static const char *const digits =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string out;
  uint32_t bits = 0;
  int count = 0;
  for (const uint8_t byte :
       sha256(reinterpret_cast<const uint8_t *>(verifier.data()),
              verifier.size())) {
    bits = (bits << 8) | byte;
    for (count += 8; count >= 6; count -= 6)
      out += digits[(bits >> (count - 6)) & 63];
  }
  out += digits[(bits << (6 - count)) & 63]; // 256 bits leave 4 over
  return out;
}

std::string refuse_name(const std::string &name) {
  return name.empty() || name.size() > k_max_name || has_control_character(name)
             ? "an agent's name has 1 to 64 bytes, without control characters"
             : "";
}

// Whether `person` has the connected agent `id`
bool has_agent(const std::string &person, int64_t id, int64_t now_ns) {
  db::Stmt select(db::control(),
                  "SELECT 1 FROM agents WHERE id = ? AND person = ? AND "
                  "connected_ns > 0 AND ends_ns > ?");
  return select &&
         select.integer(1, id).text(2, person).integer(3, now_ns).row();
}

// All of it or nothing, as not every caller traps when it fails
bool delete_agent(int64_t id) {
  db::Transaction write(db::control());
  db::Stmt mailboxes(db::control(),
                     "DELETE FROM agent_mailboxes WHERE agent_id = ?");
  db::Stmt agent(db::control(), "DELETE FROM agents WHERE id = ?");
  return write && mailboxes && agent && mailboxes.integer(1, id).done() &&
         agent.integer(1, id).done() && write.commit();
}

// An agent that somebody else may have the code or a token of
Grant end_misused(int64_t id) {
  return delete_agent(id) ? Grant::Refused : Grant::Failed;
}

bool give_mailbox(int64_t id, int64_t mailbox) {
  db::Stmt insert(db::control(), "INSERT OR IGNORE INTO agent_mailboxes("
                                 "agent_id, mailbox_id) VALUES(?, ?)");
  return insert && insert.integer(1, id).integer(2, mailbox).done();
}

} // namespace

std::optional<bool> agents_on() {
  db::Stmt select(db::control(), "SELECT " SWITCHED_ON);
  if (!select || !select.row()) return std::nullopt;
  return select.column_integer(0) != 0;
}

bool set_agents_on(bool on) {
  if (on) return db::set_setting(k_switch, "1");
  return db::set_setting(k_switch, "") &&
         db::exec(db::control(), "DELETE FROM agent_mailboxes") &&
         db::exec(db::control(), "DELETE FROM agents");
}

std::optional<std::vector<Agent>>
agents(const std::optional<std::string> &person, int64_t now_ns) {
  std::vector<Agent> found;
  db::Stmt select(
      db::control(),
      "SELECT a.id, a.person, a.name, a.connected_ns, a.ends_ns, b.local, "
      "p.name FROM agents a LEFT JOIN people p ON p.principal = a.person "
      "LEFT JOIN agent_mailboxes g ON g.agent_id = a.id "
      "LEFT JOIN mailboxes b ON b.id = g.mailbox_id "
      "WHERE a.connected_ns > 0 AND a.ends_ns > ?1 AND (?2 = '' OR "
      "a.person = ?2) ORDER BY a.id, b.local");
  if (!select) return std::nullopt;
  const std::string whose = person.value_or("");
  select.integer(1, now_ns).text(2, whose);
  while (select.row()) {
    const int64_t id = select.column_integer(0);
    if (found.empty() || found.back().id != id) {
      Agent agent;
      agent.id = id;
      agent.person = select.column_text(1);
      if (!select.column_is_null(6)) agent.person_name = select.column_text(6);
      agent.name = select.column_text(2);
      agent.connected_ns = select.column_integer(3);
      agent.ends_ns = select.column_integer(4);
      found.push_back(std::move(agent));
    }
    if (!select.column_is_null(5))
      found.back().mailboxes.push_back(select.column_text(5));
  }
  if (select.failed()) return std::nullopt;
  return found;
}

std::string rename_agent(const std::string &person, int64_t id,
                         const std::string &name, int64_t now_ns) {
  if (std::string refused = refuse_name(name); !refused.empty()) return refused;
  if (!has_agent(person, id, now_ns)) return k_no_agent;
  db::Stmt update(db::control(), "UPDATE agents SET name = ? WHERE id = ?");
  return update && update.text(1, name).integer(2, id).done()
             ? ""
             : "could not store the name";
}

std::string add_agent_mailbox(const std::string &person, int64_t id,
                              const std::string &local, int64_t now_ns) {
  if (!has_agent(person, id, now_ns)) return k_no_agent;
  Entry entry;
  if (!member_mailbox(person, local, entry))
    return "no such mailbox for this principal";
  db::Stmt count(db::control(), "SELECT count(*) FILTER (WHERE mailbox_id != "
                                "?2) FROM agent_mailboxes WHERE agent_id = ?1");
  if (!count || !count.integer(1, id).integer(2, entry.id).row())
    return "could not add the mailbox";
  if (count.column_integer(0) >= k_max_agent_mailboxes)
    return "an agent can use at most " + std::to_string(k_max_agent_mailboxes) +
           " mailboxes";
  return give_mailbox(id, entry.id) ? "" : "could not add the mailbox";
}

std::string remove_agent_mailbox(const std::string &person, int64_t id,
                                 const std::string &local, int64_t now_ns) {
  if (!has_agent(person, id, now_ns)) return k_no_agent;
  db::Stmt remove(db::control(),
                  "DELETE FROM agent_mailboxes WHERE agent_id = ? AND "
                  "mailbox_id = (SELECT id FROM mailboxes WHERE local = ?)");
  if (!remove || !remove.integer(1, id).text(2, local).done())
    return "could not remove the mailbox";
  return db::changes(db::control()) == 1 ? "" : "the agent has no such mailbox";
}

std::string remove_agent(const std::optional<std::string> &person, int64_t id) {
  // One whose time is over too, and one that waits for its app
  db::Stmt select(db::control(), "SELECT person FROM agents WHERE id = ?");
  if (!select) return "could not remove the agent";
  if (!select.integer(1, id).row())
    return select.failed() ? "could not remove the agent" : k_no_agent;
  if (person && select.column_text(0) != *person) return k_no_agent;
  select.reset(); // ends the read before the delete
  return delete_agent(id) ? "" : "could not remove the agent";
}

bool drop_orphan_agents() {
  return db::exec(db::control(),
                  "DELETE FROM agents WHERE NOT EXISTS (" CAN_OPEN
                  "WHERE m.principal = agents.person)") &&
         db::exec(db::control(),
                  "DELETE FROM agent_mailboxes WHERE NOT EXISTS (" CAN_OPEN
                  "JOIN agents a ON a.person = m.principal WHERE "
                  "a.id = agent_mailboxes.agent_id AND "
                  "m.mailbox_id = agent_mailboxes.mailbox_id)");
}

std::string connect_agent(const Connection &connection, const Random &random,
                          int64_t now_ns, std::string &code) {
  const std::optional<bool> on = agents_on();
  if (!on) return "the switch of AI agents could not be read";
  if (!*on) return "AI agents are turned off";
  if (std::string refused = refuse_name(connection.name); !refused.empty())
    return refused;
  if (connection.client_id.empty() ||
      connection.client_id.size() > k_max_client ||
      connection.redirect_uri.empty() ||
      connection.redirect_uri.size() > k_max_client)
    return "the app's id or address is missing or too long";
  if (!valid_challenge(connection.challenge))
    return "the app gave no PKCE challenge";
  std::set<int64_t> mailboxes;
  for (const std::string &local : connection.mailboxes) {
    Entry entry;
    if (!member_mailbox(connection.person, local, entry))
      return "no such mailbox for this principal";
    mailboxes.insert(entry.id);
  }
  if (mailboxes.empty()) return "choose a mailbox for the agent";
  if (static_cast<int64_t>(mailboxes.size()) > k_max_agent_mailboxes)
    return "an agent can use at most " + std::to_string(k_max_agent_mailboxes) +
           " mailboxes";

  const char *const failed = "could not connect the agent";
  db::Transaction write(db::control());
  if (!write) return failed;
  {
    // Those whose time is over make room
    db::Stmt expired(db::control(), "DELETE FROM agents WHERE ends_ns <= ?");
    if (!expired || !expired.integer(1, now_ns).done() || !drop_orphan_agents())
      return failed;
    db::Stmt count(db::control(), "SELECT count(*), count(*) FILTER (WHERE "
                                  "person = ?) FROM agents");
    if (!count || !count.text(1, connection.person).row()) return failed;
    if (count.column_integer(1) >= k_max_agents_each)
      return "you have the most agents one person can have, " +
             std::to_string(k_max_agents_each) + ": remove one first";
    if (count.column_integer(0) >= k_max_agents)
      return "there are as many agents as there can be: ask your administrator";
  }
  code = k_code + secret("code", random);
  const std::string code_hash = hash_of(code);
  {
    db::Stmt insert(db::control(),
                    "INSERT INTO agents(person, name, client_id, redirect_uri, "
                    "challenge, code_hash, code_until_ns, ends_ns) "
                    "VALUES(?, ?, ?, ?, ?, ?, ?7, ?7)");
    if (!insert || !insert.text(1, connection.person)
                        .text(2, connection.name)
                        .text(3, connection.client_id)
                        .text(4, connection.redirect_uri)
                        .text(5, connection.challenge)
                        .text(6, code_hash)
                        .integer(7, now_ns + k_code_ns)
                        .done())
      return failed;
  }
  const int64_t id = db::last_insert_id(db::control());
  for (const int64_t mailbox : mailboxes)
    if (!give_mailbox(id, mailbox)) return failed;
  return write.commit() ? "" : failed;
}

Grant redeem_code(const std::string &code, const std::string &client_id,
                  const std::string &redirect_uri, const std::string &verifier,
                  const Random &random, int64_t now_ns, Tokens &tokens) {
  if (!shaped(code, k_code, k_hex)) return Grant::Refused;
  const std::string code_hash = hash_of(code);
  int64_t id = 0;
  {
    db::Stmt select(db::control(),
                    "SELECT id, connected_ns, client_id, redirect_uri, "
                    "challenge FROM agents WHERE code_hash = ? AND "
                    "code_until_ns > ? AND " SWITCHED_ON);
    if (!select) return Grant::Failed;
    if (!select.text(1, code_hash).integer(2, now_ns).row())
      return select.failed() ? Grant::Failed : Grant::Refused;
    id = select.column_integer(0);
    const bool used = select.column_integer(1) > 0;
    if (!used &&
        (select.column_text(2) != client_id ||
         select.column_text(3) != redirect_uri || verifier.size() < 43 ||
         verifier.size() > 128 || !in_alphabet(verifier, "-._~") ||
         select.column_text(4) != challenge_of(verifier)))
      return Grant::Refused;
    select.reset(); // ends the read before a write
    if (used) return end_misused(id);
  }
  const std::string own = secret("own", random).substr(0, k_own_part);
  tokens.access = k_access + secret("access", random);
  tokens.refresh = k_refresh + own + secret("refresh", random);
  tokens.access_until_ns = now_ns + k_access_ns;
  const std::string access_hash = hash_of(tokens.access);
  const std::string own_hash = hash_of(own);
  const std::string refresh_hash = hash_of(tokens.refresh);
  db::Stmt update(db::control(),
                  "UPDATE agents SET connected_ns = ?1, ends_ns = ?2, "
                  "access_hash = ?3, access_until_ns = ?4, own_hash = ?5, "
                  "refresh_hash = ?6 WHERE id = ?7");
  return update && update.integer(1, now_ns)
                       .integer(2, now_ns + k_agent_ns)
                       .text(3, access_hash)
                       .integer(4, tokens.access_until_ns)
                       .text(5, own_hash)
                       .text(6, refresh_hash)
                       .integer(7, id)
                       .done()
             ? Grant::Given
             : Grant::Failed;
}

Grant refresh_agent(const std::string &refresh, const std::string &client_id,
                    const Random &random, int64_t now_ns, Tokens &tokens) {
  if (!shaped(refresh, k_refresh, k_own_part + k_hex)) return Grant::Refused;
  const std::string own = refresh.substr(k_refresh.size(), k_own_part);
  const std::string own_hash = hash_of(own);
  const std::string hash = hash_of(refresh);
  int64_t id = 0;
  int64_t ends_ns = 0;
  int64_t refreshed_ns = now_ns;
  {
    db::Stmt select(db::control(),
                    "SELECT id, ends_ns, client_id, refresh_hash, last_hash, "
                    "refreshed_ns FROM agents WHERE own_hash = ? AND "
                    "ends_ns > ? AND " SWITCHED_ON);
    if (!select) return Grant::Failed;
    if (!select.text(1, own_hash).integer(2, now_ns).row())
      return select.failed() ? Grant::Failed : Grant::Refused;
    id = select.column_integer(0);
    ends_ns = select.column_integer(1);
    if (select.column_text(2) != client_id) return Grant::Refused;
    if (select.column_text(3) != hash) {
      const bool lost_answer =
          select.column_text(4) == hash &&
          now_ns - select.column_integer(5) <= k_lost_answer_ns;
      select.reset(); // ends the read before a write
      if (!lost_answer) return end_misused(id);
      refreshed_ns = 0; // once only
    }
  }
  tokens.access = k_access + secret("access", random);
  tokens.refresh = k_refresh + own + secret("refresh", random);
  tokens.access_until_ns = std::min(now_ns + k_access_ns, ends_ns);
  const std::string access_hash = hash_of(tokens.access);
  const std::string refresh_hash = hash_of(tokens.refresh);
  db::Stmt update(db::control(),
                  "UPDATE agents SET access_hash = ?1, access_until_ns = ?2, "
                  "refresh_hash = ?3, last_hash = ?4, refreshed_ns = ?5 "
                  "WHERE id = ?6");
  return update && update.text(1, access_hash)
                       .integer(2, tokens.access_until_ns)
                       .text(3, refresh_hash)
                       .text(4, hash)
                       .integer(5, refreshed_ns)
                       .integer(6, id)
                       .done()
             ? Grant::Given
             : Grant::Failed;
}

Lookup grant_of(const std::string &secret, int64_t now_ns) {
  const bool code = shaped(secret, k_code, k_hex);
  if (!code && !shaped(secret, k_refresh, k_own_part + k_hex))
    return Lookup::Missing;
  const std::string hash =
      hash_of(code ? secret : secret.substr(k_refresh.size(), k_own_part));
  db::Stmt select(db::control(),
                  code ? "SELECT 1 FROM agents WHERE code_hash = ? AND "
                         "code_until_ns > ? AND " SWITCHED_ON
                       : "SELECT 1 FROM agents WHERE own_hash = ? AND "
                         "ends_ns > ? AND " SWITCHED_ON);
  if (!select) return Lookup::Failed;
  if (select.text(1, hash).integer(2, now_ns).row()) return Lookup::Found;
  return select.failed() ? Lookup::Failed : Lookup::Missing;
}

Lookup agent_of(const std::string &access, int64_t now_ns, AgentCaller &agent) {
  if (!shaped(access, k_access, k_hex)) return Lookup::Missing;
  const std::string hash = hash_of(access);
  db::Stmt select(db::control(),
                  "SELECT id, person, name FROM agents WHERE access_hash = ?1 "
                  "AND access_until_ns > ?2 AND ends_ns > ?2 AND " SWITCHED_ON);
  if (!select) return Lookup::Failed;
  if (!select.text(1, hash).integer(2, now_ns).row())
    return select.failed() ? Lookup::Failed : Lookup::Missing;
  agent = {select.column_integer(0), select.column_text(1),
           select.column_text(2)};
  return Lookup::Found;
}

bool agent_mailbox(const AgentCaller &agent, const std::string &local,
                   Entry &entry) {
  if (!member_mailbox(agent.person, local, entry)) return false;
  db::Stmt select(db::control(), "SELECT 1 FROM agent_mailboxes WHERE "
                                 "agent_id = ? AND mailbox_id = ?");
  return select && select.integer(1, agent.id).integer(2, entry.id).row();
}

std::optional<std::vector<std::string>>
agent_mailboxes(const AgentCaller &agent) {
  db::Stmt select(
      db::control(),
      "SELECT own.local FROM agent_mailboxes g "
      "JOIN mailboxes own ON own.id = g.mailbox_id "
      "WHERE g.agent_id = ?2 AND EXISTS (" CAN_OPEN
      "WHERE m.principal = ?1 AND m.mailbox_id = own.id) ORDER BY own.local");
  if (!select) return std::nullopt;
  select.text(1, agent.person).integer(2, agent.id);
  std::vector<std::string> found;
  while (select.row())
    found.push_back(select.column_text(0));
  if (select.failed()) return std::nullopt;
  return found;
}

} // namespace store
