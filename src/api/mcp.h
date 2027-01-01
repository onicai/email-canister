// The Model Context Protocol over HTTP: one POST, one JSON answer, and nothing
// kept between two of them. It speaks 2026-07-28, in which each request tells
// all about itself, and the two versions before it that start with
// "initialize", 2025-11-25 and 2025-06-18. Nothing traps.

#pragma once

#include <string>
#include <vector>

#include "agent_store.h"
#include "ic_http.h"

namespace mcp {

// The first header of this name in any case, or an empty text
std::string header(const std::vector<IC_HeaderField> &headers,
                   const std::string &name);

// A response with a JSON body, that no cache keeps
IC_HttpResponse json_response(uint16_t status, const std::string &body);

// Answers a request of the agent, whose token was checked. domain: that of the
// mail addresses.
IC_HttpResponse answer(const store::AgentCaller &agent,
                       const std::string &domain,
                       const IC_HttpUpdateRequest &request);

} // namespace mcp
