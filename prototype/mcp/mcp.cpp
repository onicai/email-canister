// MCP over HTTP: each POST gets one complete JSON answer. No session and no
// open stream. It speaks version 2026-07-28 and the ones before it, which
// start with "initialize".

#include "common.h"

#include <algorithm>
#include <array>

#include "cppcodec/base64_rfc4648.hpp"

std::map<std::string, std::vector<Draft>> g_drafts;

namespace {

constexpr const char *k_modern = "2026-07-28";
constexpr std::array<const char *, 3> k_legacy = {"2025-11-25", "2025-06-18",
                                                  "2025-03-26"};

struct Mail {
  std::string id, from, date, subject, body;
};

// Invented mails, no mailbox
const std::vector<Mail> &mails() {
  static const std::vector<Mail> all = [] {
    std::vector<Mail> m = {
        {"1", "Mia Example <mia@example.com>", "2026-12-01",
         "Offer for the garden shed",
         "Hello,\n\nThe shed costs 480 dollars, delivery included. The offer "
         "is good until January 15.\n\nMia"},
        {"2", "Noah Example <noah@example.org>", "2026-12-03",
         "Question about invoice 1042",
         "Hi,\n\nInvoice 1042 lists 12 chairs, but we got 10. Can you send a "
         "new one?\n\nNoah"},
        {"3", "Library <library@example.net>", "2026-12-05",
         "Your book is due on December 19",
         "The book \"Trees of the North\" is due on December 19."},
    };
    // To see what a large answer does
    for (const auto &[id, size] :
         {std::pair{"4", 100'000}, std::pair{"5", 1'500'000}}) {
      std::string body;
      for (int line = 1; static_cast<int>(body.size()) < size; ++line)
        body += "Line " + std::to_string(line) + " of a long report.\n";
      m.push_back({id, "Reports <reports@example.com>", "2026-12-07",
                   "A long report of " + std::to_string(size) + " bytes",
                   body});
    }
    return m;
  }();
  return all;
}

const json k_server = {{"name", "mcp-prototype"}, {"version", "0.1.0"}};

IC_HttpResponse rpc(uint16_t status, const json &id, const char *key,
                    const json &value) {
  return json_response(status, {{"jsonrpc", "2.0"}, {"id", id}, {key, value}});
}

IC_HttpResponse rpc_error(uint16_t status, const json &id, int code,
                          const std::string &message,
                          const json &data = nullptr) {
  json error = {{"code", code}, {"message", message}};
  if (!data.is_null()) error["data"] = data;
  return rpc(status, id, "error", error);
}

json tool(const char *name, const char *title, const char *description,
          const json &properties, const json &required, bool read_only) {
  return {{"name", name},
          {"title", title},
          {"description", description},
          {"inputSchema",
           {{"type", "object"},
            {"properties", properties},
            {"required", required},
            {"additionalProperties", false}}},
          {"annotations",
           {{"title", title},
            {"readOnlyHint", read_only},
            {"destructiveHint", false},
            {"openWorldHint", false}}}};
}

json tools(const Grant &grant) {
  const json text = {{"type", "string"}};
  json all = json::array(
      {tool("list_mails", "List mails",
            "Lists the mails in the mailbox: id, sender, date and subject.",
            json::object(), json::array(), true),
       tool("read_mail", "Read a mail", "Gives the text of one mail.",
            {{"id", text}}, json::array({"id"}), true)});
  if (grant.level == k_draft)
    all.push_back(
        tool("write_draft", "Write a draft",
             "Saves a draft for the person to check. It is not sent, and no "
             "tool can send it.",
             {{"to", text}, {"subject", text}, {"body", text}},
             json::array({"to", "subject", "body"}), false));
  return all;
}

json content(const std::string &text, bool error = false) {
  return {{"content", json::array({{{"type", "text"}, {"text", text}}})},
          {"isError", error}};
}

// The result of a tool, or null when there is no such tool
json call(const Grant &grant, const std::string &name, const json &arguments) {
  if (name == "list_mails") {
    json list = json::array();
    for (const Mail &m : mails())
      list.push_back({{"id", m.id},
                      {"from", m.from},
                      {"date", m.date},
                      {"subject", m.subject}});
    return content(list.dump());
  }
  if (name == "read_mail") {
    const std::string id = text_of(arguments, "id");
    for (const Mail &m : mails()) {
      if (m.id == id)
        return content("From: " + m.from + "\nDate: " + m.date +
                       "\nSubject: " + m.subject + "\n\n" + m.body);
    }
    return content("There is no mail with this id.", true);
  }
  if (name == "write_draft") {
    // Whatever tools/list showed: this is what enforces the level
    if (grant.level != k_draft)
      return content("Refused: this agent may only read. The person can allow "
                     "drafts by connecting it again.",
                     true);
    Draft draft{text_of(arguments, "to"), text_of(arguments, "subject"),
                text_of(arguments, "body"), grant.name};
    std::vector<Draft> &kept = g_drafts[grant.person];
    if (draft.body.empty() || draft.body.size() > 50'000 || kept.size() >= 20)
      return content("The draft is empty or too long, or there are too many.",
                     true);
    kept.push_back(draft);
    return content("The draft is saved. The person has to send it.");
  }
  return nullptr;
}

// Mcp-Name may come as =?base64?...?=
std::string decoded(const std::string &value) {
  if (!value.starts_with("=?base64?") || !value.ends_with("?=")) return value;
  const std::string inner = value.substr(9, value.size() - 11);
  const bool clean =
      inner.size() % 4 == 0 &&
      std::all_of(inner.begin(), inner.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=';
      });
  if (!clean) return "";
  std::string out(cppcodec::base64_rfc4648::decoded_max_size(inner.size()), 0);
  out.resize(cppcodec::base64_rfc4648::decode(out.data(), out.size(),
                                              inner.data(), inner.size()));
  return out;
}

// A web page of someone else has no business here; an AI app sends no Origin,
// or one of its own over https
bool origin_ok(const std::string &origin) {
  return origin.empty() || origin.starts_with("https://") ||
         origin.starts_with("http://localhost") ||
         origin.starts_with("http://127.0.0.1");
}

} // namespace

namespace mcp {

IC_HttpResponse answer(const Grant &grant,
                       const std::vector<IC_HeaderField> &headers,
                       const std::string &body) {
  if (!origin_ok(header(headers, "origin")))
    return rpc_error(403, nullptr, -32600, "this origin is not allowed");
  const json message = json::parse(body, nullptr, false);
  if (message.is_discarded())
    return rpc_error(400, nullptr, -32700, "no valid JSON");
  if (!message.is_object() || text_of(message, "jsonrpc") != "2.0" ||
      text_of(message, "method").empty())
    return rpc_error(400, nullptr, -32600, "no JSON-RPC request");
  const std::string method = text_of(message, "method");
  if (!message.contains("id")) return {202, {}, {}, {}}; // a notification
  const json id = message["id"];
  const json params =
      message.contains("params") && message["params"].is_object()
          ? message["params"]
          : json::object();
  const json meta = params.contains("_meta") && params["_meta"].is_object()
                        ? params["_meta"]
                        : json::object();
  const std::string in_header = header(headers, "mcp-protocol-version");
  const std::string in_meta =
      text_of(meta, "io.modelcontextprotocol/protocolVersion");
  const bool legacy =
      in_meta.empty() &&
      (in_header.empty() || std::find(k_legacy.begin(), k_legacy.end(),
                                      in_header) != k_legacy.end());

  if (!legacy) {
    if (in_header.empty() || header(headers, "mcp-method") != method)
      return rpc_error(400, id, -32020, "a header is missing or differs");
    if (in_meta.empty() ||
        !meta.contains("io.modelcontextprotocol/clientCapabilities"))
      return rpc_error(400, id, -32602, "_meta is incomplete");
    if (in_header != in_meta)
      return rpc_error(400, id, -32020, "the versions differ");
    if (in_meta != k_modern)
      return rpc_error(
          400, id, -32022, "unsupported version",
          {{"supported", json::array({k_modern})}, {"requested", in_meta}});
    if (method == "tools/call" &&
        decoded(header(headers, "mcp-name")) != text_of(params, "name"))
      return rpc_error(400, id, -32020, "Mcp-Name differs");
  }

  const json capabilities = {{"tools", json::object()}};
  const auto result = [&](json value) {
    if (!legacy) {
      value["resultType"] = "complete";
      value["_meta"] = {{"io.modelcontextprotocol/serverInfo", k_server}};
    }
    return rpc(200, id, "result", value);
  };
  // Each agent sees its own list, so no shared cache may keep it
  const auto cacheable = [&](json value) {
    if (!legacy) {
      value["ttlMs"] = 0;
      value["cacheScope"] = "private";
    }
    return result(value);
  };

  if (legacy && method == "initialize") {
    const std::string asked = text_of(params, "protocolVersion");
    const bool known =
        std::find(k_legacy.begin(), k_legacy.end(), asked) != k_legacy.end();
    return result({{"protocolVersion", known ? asked : k_legacy[0]},
                   {"capabilities", capabilities},
                   {"serverInfo", k_server}});
  }
  if (legacy && method == "ping") return result(json::object());
  if (!legacy && method == "server/discover")
    return cacheable({{"supportedVersions", json::array({k_modern})},
                      {"capabilities", capabilities}});
  if (method == "tools/list") return cacheable({{"tools", tools(grant)}});
  if (method == "tools/call") {
    const json arguments =
        params.contains("arguments") ? params["arguments"] : json::object();
    const json value = call(grant, text_of(params, "name"), arguments);
    if (value.is_null()) return rpc_error(200, id, -32602, "unknown tool");
    return result(value);
  }
  return rpc_error(legacy ? 200 : 404, id, -32601, "unknown method");
}

} // namespace mcp

void drafts_to_wire(IC_API &ic_api, const std::vector<Draft> &mine) {
  const auto value = [](const Draft &draft) -> CandidType {
    CandidTypeRecord r;
    r.append("to", CandidTypeText{draft.to});
    r.append("subject", CandidTypeText{draft.subject});
    r.append("body", CandidTypeText{draft.body});
    r.append("written_by", CandidTypeText{draft.written_by});
    return r;
  };
  std::vector<CandidType> elements;
  for (const Draft &draft : mine)
    elements.push_back(value(draft));
  ic_api.to_wire(CandidTypeVecOf(value(Draft{}), elements));
}
