#include "mcp.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <utility>

#include "agent_tools.h"
#include "json.h"
#include "outbox_store.h"
#include "owner.h"
#include "readable.h"
#include "version.h"

namespace mcp {

namespace {

const std::string k_modern = "2026-07-28";
const std::array<std::string, 2> k_older = {"2025-11-25", "2025-06-18"};
const std::string k_meta = "io.modelcontextprotocol/";
const size_t k_max_id = 256;

// JSON-RPC's errors, and those of the protocol
enum Code {
  NoJson = -32700,
  NoRequest = -32600,
  NoMethod = -32601,
  WrongParams = -32602,
  WrongHeader = -32020,
  WrongVersion = -32022,
};

bool is_older(const std::string &version) {
  return std::find(k_older.begin(), k_older.end(), version) != k_older.end();
}

std::string supported() {
  return json::array_of_texts({k_modern, k_older[0], k_older[1]});
}

std::string server() {
  return json::object_of({{"name", json::quoted("email-canister")},
                          {"title", json::quoted("Mail")},
                          {"version", json::quoted(k_version)}});
}

IC_HttpResponse rpc_error(uint16_t status, const std::string &id, Code code,
                          const std::string &message,
                          const std::string &data = "") {
  json::Members error = {{"code", std::to_string(code)},
                         {"message", json::quoted(message)}};
  if (!data.empty()) error.push_back({"data", data});
  return json_response(status,
                       json::object_of({{"jsonrpc", "\"2.0\""},
                                        {"id", id},
                                        {"error", json::object_of(error)}}));
}

// The value of a header for `text`, which can be in base64 there
bool names(const std::string &value, const std::string &text) {
  return value == text ||
         value == "=?base64?" + store::base64(text.data(), text.size()) + "?=";
}

// What is wrong with a request that is not of the older versions
std::optional<IC_HttpResponse>
refuse_modern(const std::string &id, const std::string &method,
              const json::Object &params, const json::Object &meta,
              const std::vector<IC_HeaderField> &headers) {
  const std::string version = header(headers, "mcp-protocol-version");
  const std::optional<std::string> told =
      json::text_in(meta, k_meta + "protocolVersion");
  const std::string asked = told.value_or(version);
  if (asked != k_modern)
    return rpc_error(
        400, id, WrongVersion, "this version of the protocol is not supported",
        json::object_of(
            {{"supported", supported()},
             {"requested", json::quoted(ingest::read_line(asked, 50))}}));
  if (!told || !json::object_in(meta, k_meta + "clientCapabilities"))
    return rpc_error(400, id, WrongParams,
                     "_meta lacks the version or the client's capabilities");
  if (version != *told)
    return rpc_error(400, id, WrongHeader,
                     "MCP-Protocol-Version is missing or not as in _meta");
  if (!names(header(headers, "mcp-method"), method))
    return rpc_error(400, id, WrongHeader,
                     "Mcp-Method is missing or not the method");
  if (method == "tools/call" &&
      !names(header(headers, "mcp-name"),
             json::text_in(params, "name").value_or("")))
    return rpc_error(400, id, WrongHeader,
                     "Mcp-Name is missing or not the tool");
  return std::nullopt;
}

} // namespace

std::string header(const std::vector<IC_HeaderField> &headers,
                   const std::string &name) {
  for (const IC_HeaderField &field : headers)
    if (lower(field.name) == name) return field.value;
  return "";
}

IC_HttpResponse json_response(uint16_t status, const std::string &body) {
  IC_HttpResponse response;
  response.status_code = status;
  response.headers = {{"Content-Type", "application/json"},
                      {"Cache-Control", "no-store"}};
  response.body.assign(body.begin(), body.end());
  return response;
}

IC_HttpResponse answer(const store::AgentCaller &agent,
                       const std::string &domain,
                       const IC_HttpUpdateRequest &request) {
  const std::string no_id = "null";
  const std::optional<json::Object> message =
      json::object(std::string(request.body.begin(), request.body.end()));
  if (!message)
    return rpc_error(400, no_id, NoJson, "the body is not one JSON object");
  const std::string method = json::text_in(*message, "method").value_or("");
  if (json::text_in(*message, "jsonrpc") != "2.0" || method.empty())
    return rpc_error(400, no_id, NoRequest, "the body is no JSON-RPC request");
  const auto id_member = message->find("id");
  if (id_member == message->end()) { // a notification, of which none matters
    IC_HttpResponse accepted;
    accepted.status_code = 202;
    accepted.headers = {{"Cache-Control", "no-store"}};
    return accepted;
  }
  const json::Value &given = id_member->second;
  if ((given.type != "text" && given.type != "integer") ||
      given.text.size() > k_max_id)
    return rpc_error(400, no_id, NoRequest,
                     "the id is a text or a whole number");
  const std::string id =
      given.type == "text" ? json::quoted(given.text) : given.text;
  std::optional<json::Object> read = json::object_in(*message, "params");
  if (message->contains("params") && !read)
    return rpc_error(400, id, WrongParams, "the params are no object");
  const json::Object params = std::move(read).value_or(json::Object{});
  const json::Object meta =
      json::object_in(params, "_meta").value_or(json::Object{});

  const std::string version = header(request.headers, "mcp-protocol-version");
  const bool older = !meta.contains(k_meta + "protocolVersion") &&
                     (version.empty() || is_older(version));
  if (!older) {
    if (auto refused = refuse_modern(id, method, params, meta, request.headers))
      return *refused;
  }

  // listed: the same for every agent, which a client may keep for so long
  const auto result = [&](json::Members members, bool listed = false) {
    if (!older) {
      if (listed) {
        members.push_back({"ttlMs", "300000"});
        members.push_back({"cacheScope", "\"private\""});
      }
      members.push_back({"resultType", "\"complete\""});
      members.push_back(
          {"_meta", json::object_of({{k_meta + "serverInfo", server()}})});
    }
    return json_response(
        200, json::object_of({{"jsonrpc", "\"2.0\""},
                              {"id", id},
                              {"result", json::object_of(members)}}));
  };
  // The older versions tell an error of a method in a 200
  const auto refuse = [&](uint16_t status, Code code,
                          const std::string &message) {
    return rpc_error(older ? 200 : status, id, code, message);
  };
  const std::string capabilities = "{\"tools\":{}}";
  const std::string instructions = json::quoted(tools::k_instructions);

  if (older && method == "initialize") {
    const std::string asked =
        json::text_in(params, "protocolVersion").value_or("");
    return result({{"protocolVersion",
                    json::quoted(is_older(asked) ? asked : k_older[0])},
                   {"capabilities", capabilities},
                   {"instructions", instructions},
                   {"serverInfo", server()}});
  }
  if (older && method == "ping") return result({});
  if (!older && method == "server/discover")
    return result({{"supportedVersions", supported()},
                   {"capabilities", capabilities},
                   {"instructions", instructions}},
                  true);
  if (method == "tools/list") {
    // All tools are on the first page
    if (params.contains("cursor"))
      return refuse(400, WrongParams, "no such cursor");
    return result({{"tools", tools::list()}}, true);
  }
  if (method == "tools/call") {
    const auto arguments = json::object_in(params, "arguments");
    if (params.contains("arguments") && !arguments)
      return refuse(400, WrongParams, "the arguments are no object");
    const std::optional<tools::Answer> answer =
        tools::call(agent, domain, json::text_in(params, "name").value_or(""),
                    arguments.value_or(json::Object{}));
    if (!answer) return refuse(400, WrongParams, "no such tool");
    return result(
        {{"content",
          json::array_of({json::object_of(
              {{"type", "\"text\""}, {"text", json::quoted(answer->text)}})})},
         {"isError", answer->refused ? "true" : "false"}});
  }
  return refuse(404, NoMethod, "no such method");
}

} // namespace mcp
