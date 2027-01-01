// The agents' endpoint, agent_request: who may call it, the protocol, the
// tools and what they refuse, and the swapping of codes and tokens
// (src/api/agent_request.cpp, mcp.cpp, agent_tools.cpp, json.cpp).

#include <array>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "agent_store.h"
#include "api.h"
#include "db.h"
#include "ic_api.h"
#include "json.h"
#include "support.h"

using namespace native;

namespace {

const std::string k_webmail = USER_A; // stands for the webmail's canister
const std::string k_origin = "https://mail.example";

using Headers = std::vector<std::pair<std::string, std::string>>;

// The text between the quotes of a Candid text
std::string escaped(const std::string &text) {
  std::string out;
  for (const char c : text) {
    if (c == '"' || c == '\\') out += '\\';
    if (c == '\n') out += "\\n";
    else out += c;
  }
  return out;
}

std::string request(const std::string &path, const std::string &body,
                    const Headers &headers, const std::string &method) {
  std::string fields;
  for (const auto &[name, value] : headers)
    fields +=
        "record { \"" + escaped(name) + "\"; \"" + escaped(value) + "\" }; ";
  return "(record { method = \"" + method + "\"; url = \"" + path +
         "\"; headers = vec { " + fields + "}; body = blob \"" + escaped(body) +
         "\" }, \"" + k_origin + "\")";
}

// The reply as it reads: the bytes that didc writes as \22 or \0a undone, and
// then the backslashes before quotes, of the headers and of JSON in JSON
std::string plain(const std::string &reply) {
  const auto digit = [](char c) {
    return std::string("0123456789abcdef").find(c);
  };
  std::string bytes;
  for (size_t i = 0; i < reply.size(); ++i) {
    if (reply[i] == '\\' && i + 2 < reply.size() && digit(reply[i + 1]) < 16 &&
        digit(reply[i + 2]) < 16) {
      bytes +=
          static_cast<char>(digit(reply[i + 1]) * 16 + digit(reply[i + 2]));
      i += 2;
    } else {
      bytes += reply[i];
    }
  }
  std::string out;
  for (size_t i = 0; i < bytes.size(); ++i) {
    if (bytes[i] == '\\' && i + 1 < bytes.size() &&
        (bytes[i + 1] == '"' || bytes[i + 1] == '\\'))
      ++i;
    out += bytes[i];
  }
  return out;
}

std::string post(const std::string &test, const std::string &path,
                 const std::string &body, const Headers &headers,
                 const std::string &method = "POST") {
  return plain(CALL(test, agent_request, request(path, body, headers, method),
                    k_webmail));
}

struct Agent {
  std::string access;
  std::string refresh;
};

Agent connect(const std::string &test, const std::string &mailboxes,
              const std::string &seed) {
  const std::string tokens =
      CALL(test, dev_agent_connect,
           "(\"Helper\", vec { " + mailboxes + " }, " + seed + ")", USER_C);
  return {tokens.substr(tokens.find("eca_"), 68),
          tokens.substr(tokens.find("ecr_"), 100)};
}

// A request of the older versions, which needs the token only
std::string older(const std::string &test, const std::string &access,
                  const std::string &method, const std::string &params = "{}") {
  return post(test, "/mcp",
              R"({"jsonrpc":"2.0","id":7,"method":")" + method +
                  R"(","params":)" + params + "}",
              {{"Authorization", "Bearer " + access}});
}

std::string tool(const std::string &test, const std::string &access,
                 const std::string &name, const std::string &arguments) {
  return older(test, access, "tools/call",
               R"({"name":")" + name + R"(","arguments":)" + arguments + "}");
}

void test_json() {
  const std::string test = "JSON is read strictly";
  for (const std::string bad : {"",
                                "[]",
                                "1",
                                "{",
                                "{a:1}",
                                "{'a':1}",
                                R"({"a":1,})",
                                R"({"a":1,"a":2})",
                                R"({"a":1,"\u0061":2})",
                                R"({"a":"\ud800"})",
                                R"({"\ud800":1})",
                                "{\"a\":\"\xFF\"}",
                                "{\"a\":\"\xC0\x80\"}",
                                "{\"a\":\"\xED\xA0\x80\"}",
                                "{\"\xFF\":1}",
                                "{\"a\":[\"\xFF\"]}",
                                R"({"a\u0000x":1,"a":2})",
                                R"({"a":1} x)",
                                R"({"a":0x10})",
                                R"({"a":/**/1})"})
    check(test, !json::object(bad), "taken: " + bad);
  std::string many = "{";
  for (int i = 0; i < 101; ++i)
    many += (i > 0 ? ",\"" : "\"") + std::to_string(i) + "\":1";
  check(test, !json::object(many + "}"), "too many members are taken");
  std::string deep;
  for (int i = 0; i < 100'000; ++i)
    deep += "{\"a\":";
  check(test, !json::object(deep), "taken without an end");

  const auto good = json::object(
      R"({"n":12345678901234567890123,"t":"a\"\n\u00e9","o":{"x":[1]},"l":["a","b"]})");
  check(test, good.has_value(), "an object is refused");
  expect_equal(test, good->at("n").text, "12345678901234567890123");
  expect_equal(test, json::text_in(*good, "t").value_or(""), "a\"\n\u00e9");
  check(test, json::object_in(*good, "o").has_value(), "no object in it");
  check(test, !json::object_in(*good, "l") && !json::text_in(*good, "o"),
        "a member is taken for another kind");
  check(test, !json::object(std::string("{\"a\":1}\0x", 9)),
        "what comes after a NUL is not looked at");
  const auto nul = json::object(R"({"t":"a\u0000b"})");
  check(test, nul && json::text_in(*nul, "t") == std::string("a\0b", 3),
        "a NUL in a text is refused");
  check(test, json::texts(good->at("l").text, 2)->size() == 2, "no two texts");
  check(test, !json::texts(good->at("l").text, 1), "more texts than the most");
  check(test, !json::texts("[1]", 2), "a number is taken for a text");
  expect_equal(test, json::quoted("a\"\\\n\x01\x7F\u00e9\xFFz"),
               "\"a\\\"\\\\\\n\\u0001\\u007f\u00e9\uFFFDz\"");
}

void test_callers() {
  const std::string test = "only the webmail's canister passes requests on";
  const std::string any = request("/mcp", "", {}, "POST");
  const std::string why = "only the webmail's canister";
  // No setting: nobody, whatever a caller without a name would match
  check(test, db::set_setting("webmail", ""), "not stored");
  for (const std::string &caller : {CONTROLLER, USER_A, ANONYMOUS, SELF})
    TRAPS(test, agent_request, any, caller, why);
  check(test, db::set_setting("webmail", k_webmail), "not stored");
  for (const std::string &caller : {CONTROLLER, USER_B, USER_C, ANONYMOUS})
    TRAPS(test, agent_request, any, caller, why);
}

void test_protocol(const std::string &access) {
  const std::string modern =
      R"("_meta":{"io.modelcontextprotocol/)"
      R"(protocolVersion":"2026-07-28",)"
      R"("io.modelcontextprotocol/clientCapabilities":{}})";
  const auto body = [](const std::string &method, const std::string &params) {
    return R"({"jsonrpc":"2.0","id":"a","method":")" + method +
           R"(","params":{)" + params + "}}";
  };
  const auto headers = [&](const std::string &method,
                           const std::string &name = "") {
    Headers all = {{"authorization", "bearer " + access},
                   {"MCP-PROTOCOL-VERSION", "2026-07-28"},
                   {"mcp-method", method}};
    if (!name.empty()) all.push_back({"Mcp-Name", name});
    return all;
  };
  {
    const std::string test = "the version in which each request stands alone";
    std::string got = post(test, "/mcp", body("server/discover", modern),
                           headers("server/discover"));
    expect(test, got, "status_code = 200");
    expect(test, got, R"("supportedVersions":["2026-07-28","2025-11-25")");
    expect(test, got, R"("resultType":"complete")");
    expect(test, got, R"("ttlMs":)");
    expect(test, got, R"("id":"a")");
    expect(test, got, "no-store");
    got = post(test, "/mcp", body("tools/list", modern), headers("tools/list"));
    for (const std::string name :
         {"list_mails", "search_mails", "read_mail", "write_draft"})
      expect(test, got, R"("name":")" + name + "\"");
    expect(test, got, R"("cacheScope":"private")");
    const std::string call =
        body("tools/call", R"("name":"list_mails","arguments":{},)" + modern);
    got = post(test, "/mcp", call, headers("tools/call", "list_mails"));
    expect(test, got, R"("isError":false)");
    expect_not(test, got, "ttlMs");
    got = post(test, "/mcp", call,
               headers("tools/call", "=?base64?bGlzdF9tYWlscw==?="));
    expect(test, got, R"("isError":false)");

    got = post(test, "/mcp", call, headers("tools/call", "read_mail"));
    expect(test, got, "status_code = 400");
    expect(test, got, "-32020");
    expect(test, post(test, "/mcp", call, headers("tools/call")), "-32020");
    expect(test, post(test, "/mcp", call, headers("tools/list", "list_mails")),
           "-32020");
    got = post(test, "/mcp", body("ping", modern), headers("ping"));
    expect(test, got, "status_code = 404");
    expect(test, got, "-32601");
    // A version in the header alone, in _meta alone, and one from the future
    expect(test,
           post(test, "/mcp", body("tools/list", ""), headers("tools/list")),
           "-32602");
    expect(test,
           post(test, "/mcp", body("tools/list", modern),
                {{"Authorization", "Bearer " + access},
                 {"Mcp-Method", "tools/list"}}),
           "-32020");
    Headers future = headers("tools/list");
    future[1].second = "2099-01-01";
    got = post(test, "/mcp", body("tools/list", ""), future);
    expect(test, got, "status_code = 400");
    expect(test, got, "-32022");
    expect(test, got, R"("requested":"2099-01-01")");
  }
  {
    const std::string test = "the versions that begin with initialize";
    for (const auto &[asked, given] :
         std::vector<std::pair<std::string, std::string>>{
             {"2025-11-25", "2025-11-25"},
             {"2025-06-18", "2025-06-18"},
             {"2024-11-05", "2025-11-25"}}) {
      const std::string got = older(test, access, "initialize",
                                    R"({"protocolVersion":")" + asked + "\"}");
      expect(test, got, R"("protocolVersion":")" + given + "\"");
      expect(test, got, R"("id":7)");
      expect_not(test, got, "resultType");
    }
    expect(test, older(test, access, "ping"), R"("result":{})");
    expect(test, older(test, access, "tools/list"), "read_mail");
    expect(test, older(test, access, "tools/list", R"({"cursor":"x"})"),
           "-32602");
    expect(test, older(test, access, "resources/list"), "-32601");
    expect(test, tool(test, access, "send_mail", "{}"), "-32602");
    expect(test, tool(test, access, "read_mail", "[]"), "-32602");
    const Headers token = {{"Authorization", "Bearer " + access}};
    expect(test,
           post(test, "/mcp",
                R"({"jsonrpc":"2.0","method":"notifications/initialized"})",
                token),
           "status_code = 202");
    for (const std::string bad :
         {"", "{", "[{}]", R"([{"jsonrpc":"2.0","id":1,"method":"ping"}])",
          R"({"id":1,"method":"ping"})", R"({"jsonrpc":"2.0","id":1})",
          R"({"jsonrpc":"2.0","id":null,"method":"ping"})",
          R"({"jsonrpc":"2.0","id":1.5,"method":"ping"})",
          R"({"jsonrpc":"2.0","id":{},"method":"ping"})",
          R"({"jsonrpc":"2.0","id":1,"method":"ping","params":[]})"})
      expect(test, post(test, "/mcp", bad, token), "status_code = 400");
  }
  {
    const std::string test = "what is refused before the request is read";
    const std::string ping = body("ping", "");
    const Headers token = {{"Authorization", "Bearer " + access}};
    expect(test, post(test, "/mcp", ping, token, "GET"), "status_code = 405");
    expect(test, post(test, "/other", ping, token), "status_code = 404");
    expect(test, post(test, "/mcp?x=1", ping, token), "status_code = 200");
    expect(test, post(test, "/mcp", std::string(700'001, ' '), token),
           "status_code = 413");
    for (const auto &[origin, status] :
         std::vector<std::pair<std::string, std::string>>{
             {"https://app.example", "200"},
             {"http://localhost:3000", "200"},
             {"http://localhost.evil.example", "403"},
             {"http://app.example", "403"},
             {"null", "403"}})
      expect(test,
             post(test, "/mcp", ping,
                  {{"Authorization", "Bearer " + access}, {"Origin", origin}}),
             "status_code = " + status);
    for (const Headers &none :
         {Headers{}, Headers{{"Authorization", access}},
          Headers{{"Authorization", "Bearer eca_" + std::string(64, '0')}},
          Headers{{"Authorization", "Bearer "}}}) {
      const std::string got = post(test, "/mcp", ping, none);
      expect(test, got, "status_code = 401");
      expect(test, got,
             "resource_metadata=\"" + k_origin +
                 "/.well-known/oauth-protected-resource/mcp\"");
    }
    // In no other place than the header
    expect(test, post(test, "/mcp?access_token=" + access, ping, {}),
           "status_code = 401");
  }
}

void test_tools(const std::string &access) {
  {
    const std::string test = "an agent names its mailbox";
    const std::string got = tool(test, access, "list_mails", "{}");
    expect(test, got, R"("isError":true)");
    expect(test, got, "dowitcher@mail.example, godwit@mail.example");
    expect_not(test, got, "phalarope");
    for (const std::string name : {"godwit", "Godwit@Mail.example"})
      expect(test,
             tool(test, access, "list_mails", R"({"mailbox":")" + name + "\"}"),
             R"("mailbox":"godwit@mail.example")");
    // One that was not given, one of somebody else, and none at all: alike
    std::string first;
    for (const std::string name :
         {"phalarope", "gadwall", "nobody", "godwit@other.example"}) {
      const std::string refused =
          tool(test, access, "list_mails", R"({"mailbox":")" + name + "\"}");
      expect(test, refused, "no such mailbox for this agent");
      if (first.empty()) first = refused;
      expect_equal(test, refused, first);
    }
  }
  {
    const std::string test = "wrong arguments are told to the agent";
    for (const auto &[name, arguments, why] :
         std::vector<std::array<std::string, 3>>{
             {"list_mails", R"("folder":"sent")", "inbox, trash or spam"},
             {"list_mails", R"("limit":0)", "1 to 50"},
             {"list_mails", R"("limit":51)", "1 to 50"},
             {"list_mails", R"("limit":-1)", "whole number"},
             {"list_mails", R"("cursor":1.5)", "whole number"},
             {"list_mails", R"("limit":1e1)", "whole number"},
             {"list_mails", R"("limit":51.0)", "1 to 50"},
             {"list_mails", R"("query":"x")", "there is no argument"},
             {"search_mails", R"("limit":5)", "query is missing"},
             {"search_mails", R"("query":7)", "query is a text"},
             {"search_mails", R"("query":"a b c d e f g h i j k l m n o p q")",
              "16 words"},
             {"search_mails", R"("query":"a)" + std::string(511, ' ') + R"(b")",
              "512 bytes"},
             {"read_mail", R"("page":1)", "id is missing"},
             {"read_mail", R"("id":99999)", "no such message"},
             {"read_mail", R"("id":"x")", "whole number"},
             {"read_mail", R"("id":99999999999999999999)", "whole number"},
             {"write_draft", R"("to":"a@b.example","subject":"s","body":"b")",
              "list of at most 50 texts"},
             {"write_draft", R"("to":["a@b.example"],"subject":"s")",
              "body is missing"},
             {"write_draft",
              R"("to":["a@b.example"],"bcc":[],"subject":"s","body":"b")",
              "there is no argument"},
         }) {
      const std::string got =
          tool(test, access, name, R"({"mailbox":"godwit",)" + arguments + "}");
      expect(test, got, R"("isError":true)");
      expect(test, got, why);
    }
    expect(test,
           tool(test, access, "list_mails",
                R"({"mailbox":"godwit","limit":20.0})"),
           R"("isError":false)");
    // At the limits it searches
    for (const std::string query :
         {std::string("a b c d e f g h i j k l m n o p"),
          "a" + std::string(510, ' ') + "b"})
      expect(test,
             tool(test, access, "search_mails",
                  R"({"mailbox":"godwit","query":")" + query + "\"}"),
             R"("isError":false)");
  }
  {
    const std::string test = "a fault is not told as a mailbox without mail";
    for (const auto &[name, query, read] :
         std::vector<std::array<std::string, 3>>{
             {"list_mails", "", "FROM messages WHERE folder = 0"},
             {"search_mails", R"(,"query":"x")", "FROM fts WHERE fts MATCH"},
             {"search_mails", R"(,"query":"x")", "FROM messages WHERE id"}}) {
      const std::string arguments = R"({"mailbox":"godwit")" + query + "}";
      db::fail_statements(read);
      const std::string got = tool(test, access, name, arguments);
      check(test, db::fail_statements("") > 0, "the read was not tried");
      expect(test, got, R"("isError":true)");
      expect(test, got, "try again");
      expect(test, tool(test, access, name, arguments), R"("isError":false)");
    }
  }
  {
    const std::string test = "an agent leaves a draft, and sends nothing";
    const std::string got = tool(
        test, access, "write_draft",
        R"({"mailbox":"godwit","to":["ann@sender.example"],"cc":["c@d.example"],"subject":"Re: x","body":"Dear Ann,\nyes"})");
    expect(test, got, R"("isError":false)");
    expect(test, got, "not sent");
    const std::string drafts = CALL(test, mail_drafts, "(\"godwit\")", USER_C);
    expect(test, drafts, "agent = opt \"Helper\"");
    expect(test, drafts, "Re: x");
    expect(test, CALL(test, mail_drafts, "(\"dowitcher\")", USER_C), "vec {}");
  }
}

void test_tokens() {
  const std::string test = "codes and tokens are swapped at /oauth/token";
  const Headers form = {
      {"Content-Type", "application/x-www-form-urlencoded; charset=UTF-8"}};
  const auto ask = [&](const std::string &body) {
    return post(test, "/oauth/token", body, form);
  };
  const auto token_in = [](const std::string &reply, const std::string &kind,
                           size_t size) {
    const size_t at = reply.find(kind);
    return at == std::string::npos ? "" : reply.substr(at, size);
  };
  const auto works = [&](const std::string &access) {
    return older(test, access, "ping").find("status_code = 200") !=
           std::string::npos;
  };

  store::Connection connection;
  connection.person = USER_C;
  connection.name = "Coder";
  connection.client_id = "https://app.example/client";
  connection.redirect_uri = "https://app.example/back?x=1";
  connection.challenge = "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM";
  connection.mailboxes = {"godwit"};
  store::Random random{};
  random[0] = 77;
  std::string code;
  const std::string why = store::connect_agent(
      connection, random, static_cast<int64_t>(IC_API::time()), code);
  check(test, why.empty(), why);
  const std::string swap =
      "grant_type=authorization_code&client_id=https%3A%2F%2Fapp.example%2f"
      "client&redirect_uri=https%3A%2F%2Fapp.example%2Fback%3Fx%3D1&"
      "code_verifier=dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk&resource="
      "https%3A%2F%2Fmail.example%2Fmcp&code=";
  // Refused for what is asked, which leaves the code as it is
  expect(test, ask("grant_type=password&client_id=a"),
         "unsupported_grant_type");
  for (const std::string bad :
       {"", "x", "grant_type=refresh_token&client_id=app",
        "grant_type=refresh_token&refresh_token=x",
        "grant_type=refresh_token&client_id=%zz&refresh_token=x",
        "grant_type=refresh_token&client_id=%4&refresh_token=x"})
    expect(test, ask(bad), "invalid_request");
  expect(test, ask(swap + code + "&code=" + code), "invalid_request");
  expect(test, ask(swap + code + "&resource=x"), "invalid_request");
  expect(test,
         post(test, "/oauth/token", swap + code,
              {{"Content-Type", "application/json"}}),
         "invalid_request");
  expect(test, post(test, "/oauth/token", "", form, "GET"),
         "status_code = 405");
  expect(test,
         ask("grant_type=authorization_code&client_id=a&code=" + code +
             "&resource=https://other.example/mcp"),
         "invalid_target");
  expect(test, ask(std::string(20'001, 'a')), "status_code = 413");
  expect(test, ask(swap + "ecc_" + std::string(64, '0')), "invalid_grant");

  const std::string given = ask(swap + code);
  expect(test, given, "status_code = 200");
  expect(test, given, R"("token_type":"Bearer")");
  expect(test, given, R"("expires_in":3600)");
  expect(test, given, "no-store");
  const std::string access = token_in(given, "eca_", 68);
  const std::string refresh = token_in(given, "ecr_", 100);
  check(test, works(access), "the token does not work");

  const std::string renew = "grant_type=refresh_token&client_id=" +
                            std::string("https%3A%2F%2Fapp.example%2F") +
                            "client&refresh_token=" + refresh;
  // A fault is no refusal, for which an app throws its token away
  for (const char *const read : {"FROM settings WHERE key = 'agents_on'",
                                 "FROM agents WHERE own_hash"}) {
    db::fail_statements(read);
    expect(test, ask(renew), "status_code = 503");
  }
  db::fail_statements("FROM settings WHERE key = 'agents_on'");
  expect(test, older(test, access, "ping"), "status_code = 503");
  db::fail_statements("");
  const std::string again = ask(renew);
  const std::string second = token_in(again, "eca_", 68);
  check(test, works(second) && !works(access) && second != access,
        "a refresh does not replace the token");
  expect(test,
         ask("grant_type=refresh_token&client_id=other&refresh_token=" +
             token_in(again, "ecr_", 100)),
         "invalid_grant");
  // The same code once more: the agent ends, and the answer is no trap, which
  // would undo that
  expect(test, ask(swap + code), "invalid_grant");
  check(test, !works(second), "a code used twice left the agent");
}

void test_ends() {
  const std::string test = "an agent's requests end with its rights";
  const auto status = [&](const std::string &access) {
    const std::string got = older(test, access, "ping");
    return got.substr(got.find("status_code = ") + 14, 3);
  };
  const Agent removed = connect(test, "\"godwit\"", "931");
  expect_equal(test, status(removed.access), "200");
  CALL(test, admin_agent_remove,
       "(" + std::to_string(control_integer("SELECT max(id) FROM agents")) +
           ")",
       CONTROLLER);
  expect_equal(test, status(removed.access), "401");

  // Its person lost the one mailbox: it is still there, for the other
  const Agent both = connect(test, "\"godwit\"; \"dowitcher\"", "932");
  CALL(test, admin_remove_member, "(\"godwit\", principal \"" + USER_C + "\")",
       CONTROLLER);
  const std::string left = tool(test, both.access, "list_mails", "{}");
  expect(test, left, R"("mailbox":"dowitcher@mail.example")");
  CALL(test, admin_set_disabled, "(\"dowitcher\", true)", CONTROLLER);
  expect(test, tool(test, both.access, "list_mails", "{}"),
         "this agent has no mailbox now");
  CALL(test, admin_set_disabled, "(\"dowitcher\", false)", CONTROLLER);

  const Agent last = connect(test, "\"dowitcher\"", "933");
  CALL(test, admin_set_agents, "(false)", CONTROLLER);
  expect_equal(test, status(last.access), "404");
  expect(test,
         post(test, "/oauth/token",
              "grant_type=refresh_token&client_id=app&refresh_token=" +
                  last.refresh,
              {{"Content-Type", "application/x-www-form-urlencoded"}}),
         "invalid_grant");
  CALL(test, admin_set_agents, "(true)", CONTROLLER);
  expect_equal(test, status(last.access), "401");
  CALL(test, admin_set_agents, "(false)", CONTROLLER);
}

void test_work(MockIC &mock_ic) {
  const std::string test = "an agent's work in an hour has an end";
  const Agent one = connect(test, "\"godwit\"", "921");
  const Agent other = connect(test, "\"godwit\"", "922");
  mock_ic.set_performance_counter(
      [](uint32_t) { return uint64_t{20'000'000'000}; });
  for (int i = 0; i < 3; ++i)
    expect(test, older(test, one.access, "ping"), "status_code = 200");
  const std::string refused = older(test, one.access, "ping");
  expect(test, refused, "status_code = 429");
  expect(test, refused, "Retry-After");
  expect(test, older(test, other.access, "ping"), "status_code = 200");
  mock_ic.set_performance_counter([](uint32_t) { return uint64_t{0}; });
}

} // namespace

void test_agent_request(MockIC &mock_ic) {
  const std::string on = "agents connect";
  const std::string before = db::setting("webmail");
  test_json();
  test_callers();
  for (const std::string local : {"godwit", "dowitcher", "phalarope"})
    add_mailbox(on, USER_C, local);
  add_mailbox(on, USER_B, "gadwall");
  CALL(on, admin_set_agents, "(true)", CONTROLLER);
  test_protocol(connect(on, "\"godwit\"", "919").access);
  test_tools(connect(on, "\"godwit\"; \"dowitcher\"", "920").access);
  test_tokens();
  test_work(mock_ic);
  test_ends();
  check(on, db::set_setting("webmail", before), "not stored");
}
