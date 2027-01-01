// What an agent can ask of the mail server: to list, search and read the mail
// of its mailboxes, and to leave a draft. There is no tool to send, change or
// delete anything. Each looks the agent's rights up itself. Nothing traps.

#pragma once

#include <optional>
#include <string>

#include "agent_store.h"
#include "json.h"

namespace tools {

struct Answer {
  std::string text;     // one JSON object, or in words why it was refused
  bool refused = false; // the agent can read why, and try something else
};

// The tools as tools/list gives them, a JSON array: the same for every agent
const std::string &list();

// How to use them, for the agent
extern const char *const k_instructions;

// Runs the tool, or returns nullopt when there is none with this name. domain:
// that of the addresses.
std::optional<Answer> call(const store::AgentCaller &agent,
                           const std::string &domain, const std::string &name,
                           const json::Object &arguments);

} // namespace tools
