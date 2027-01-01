// The HTTP requests of agents, which the webmail's canister passes on from its
// own address: POST /mcp, and POST /oauth/token, where an agent's app swaps a
// code or a refresh token for new ones. All that decides what an agent may do
// is here and in the store; the webmail's canister decides nothing.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "agent_store.h"
#include "api.h"
#include "db.h"
#include "dev_hooks.h"
#include "ic_api.h"
#include "ic_async.h"
#include "ic_management.h"
#include "json.h"
#include "mcp.h"
#include "owner.h"

namespace {

// A draft of 100,000 bytes, each written as six (\u00e9), and what is around it
const size_t k_max_request = 700'000;
const size_t k_max_form = 20'000;

// What the calls of one agent may use in an hour. A page of an ordinary mail
// takes well under 0.1 billion instructions.
const uint64_t k_max_work = 60'000'000'000;
const int64_t k_hour_ns = 3600 * store::k_second_ns;

struct Work {
  int64_t since_ns{0};
  uint64_t instructions{0};
};
// By the agent's id. On the heap: an upgrade starts it anew.
std::map<int64_t, Work> g_work;

// How many seconds the agent has to wait, 0 for none
int64_t wait_of(int64_t agent, int64_t now) {
  // The hours that are over, so that agents that are gone leave nothing
  std::erase_if(g_work, [now](const auto &one) {
    return one.second.since_ns + k_hour_ns <= now;
  });
  const auto found = g_work.find(agent);
  if (found == g_work.end() || found->second.instructions < k_max_work)
    return 0;
  return (found->second.since_ns + k_hour_ns - now) / store::k_second_ns + 1;
}

void count_work(int64_t agent, int64_t now) {
  Work &work = g_work.try_emplace(agent, Work{now, 0}).first->second;
  work.instructions += IC_API::performance_counter();
}

// The path of the URL, which can come with a query
std::string path_of(const std::string &url) {
  return url.substr(0, url.find('?'));
}

IC_HttpResponse with_header(IC_HttpResponse response, const std::string &name,
                            const std::string &value) {
  response.headers.push_back({name, value});
  return response;
}

// An error as OAuth 2.0 tells it (RFC 6749 5.2)
IC_HttpResponse oauth_error(uint16_t status, const std::string &error,
                            const std::string &description) {
  return mcp::json_response(
      status,
      json::object_of({{"error", json::quoted(error)},
                       {"error_description", json::quoted(description)}}));
}

IC_HttpResponse oauth_later(const std::string &seconds) {
  return with_header(
      oauth_error(503, "temporarily_unavailable", "try again later"),
      "Retry-After", seconds);
}

IC_HttpResponse no_grant() {
  return oauth_error(400, "invalid_grant",
                     "the code or token is not valid any more: connect the "
                     "agent again");
}

// An error outside OAuth and the protocol
IC_HttpResponse plain_error(uint16_t status, const std::string &error) {
  return mcp::json_response(status,
                            json::object_of({{"error", json::quoted(error)}}));
}

// A web page of someone else has no business here. An app sends no Origin, or
// that of its own https page, or of one on the person's computer.
bool origin_allowed(const std::string &origin) {
  for (const std::string_view local :
       {"http://localhost", "http://127.0.0.1", "http://[::1]"}) {
    if (origin.starts_with(local) &&
        (origin.size() == local.size() || origin[local.size()] == ':'))
      return true;
  }
  return origin.empty() || origin.starts_with("https://");
}

// --- /mcp ---

IC_HttpResponse later() {
  return with_header(plain_error(503, "try again later"), "Retry-After", "10");
}

IC_HttpResponse answer_mcp(const IC_HttpUpdateRequest &request,
                           const std::string &origin,
                           const std::string &domain) {
  const std::optional<bool> on = store::agents_on();
  if (!on) return later();
  if (!*on) return plain_error(404, "not found");
  if (request.method != "POST")
    return with_header(plain_error(405, "only POST is answered"), "Allow",
                       "POST");
  if (!origin_allowed(mcp::header(request.headers, "origin")))
    return plain_error(403, "this origin is refused");
  if (request.body.size() > k_max_request)
    return plain_error(413, "the request is too large");

  const std::string authorization =
      mcp::header(request.headers, "authorization");
  const std::string scheme = "bearer ";
  store::AgentCaller agent;
  const int64_t now = now_ns();
  const store::Lookup found =
      lower(authorization.substr(0, scheme.size())) == scheme
          ? store::agent_of(authorization.substr(scheme.size()), now, agent)
          : store::Lookup::Missing;
  if (found == store::Lookup::Failed) return later();
  if (found == store::Lookup::Missing) {
    std::string challenge = "Bearer resource_metadata=\"" + origin +
                            "/.well-known/oauth-protected-resource/mcp\"";
    if (!authorization.empty()) challenge += ", error=\"invalid_token\"";
    return with_header(plain_error(401, "no agent has this token"),
                       "WWW-Authenticate", challenge);
  }
  if (const int64_t seconds = wait_of(agent.id, now); seconds > 0)
    return with_header(
        plain_error(429, "this agent asked for too much in an hour"),
        "Retry-After", std::to_string(seconds));
  IC_HttpResponse response = mcp::answer(agent, domain, request);
  count_work(agent.id, now);
  return response;
}

// --- /oauth/token ---

int hex_digit(char c) {
  return c >= '0' && c <= '9'   ? c - '0'
         : c >= 'a' && c <= 'f' ? c - 'a' + 10
         : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                : -1;
}

std::optional<std::string> form_decoded(std::string_view text) {
  std::string out;
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '%') {
      if (i + 2 >= text.size()) return std::nullopt;
      const int high = hex_digit(text[i + 1]);
      const int low = hex_digit(text[i + 2]);
      if (high < 0 || low < 0) return std::nullopt;
      out += static_cast<char>(high * 16 + low);
      i += 2;
    } else {
      out += text[i] == '+' ? ' ' : text[i];
    }
  }
  return out;
}

using Form = std::map<std::string, std::string>;

// application/x-www-form-urlencoded; nullopt when it is malformed or names a
// field twice (RFC 6749 3.2)
std::optional<Form> form_of(const std::vector<uint8_t> &body) {
  const std::string text(body.begin(), body.end());
  Form form;
  for (size_t at = 0; at < text.size();) {
    const size_t end = std::min(text.find('&', at), text.size());
    const std::string_view field(text.data() + at, end - at);
    at = end + 1;
    if (field.empty()) continue;
    const size_t equals = std::min(field.find('='), field.size());
    const auto name = form_decoded(field.substr(0, equals));
    const auto value =
        form_decoded(field.substr(std::min(equals + 1, field.size())));
    if (!name || !value || !form.emplace(*name, *value).second)
      return std::nullopt;
  }
  return form;
}

// What is wrong with the request for tokens, before anything is looked up
std::optional<IC_HttpResponse> refuse_form(const IC_HttpUpdateRequest &request,
                                           const std::string &origin,
                                           Form &form) {
  if (request.method != "POST")
    return with_header(oauth_error(405, "invalid_request", "POST only"),
                       "Allow", "POST");
  if (!origin_allowed(mcp::header(request.headers, "origin")))
    return oauth_error(403, "invalid_request", "this origin is refused");
  const std::string type = lower(mcp::header(request.headers, "content-type"));
  if (!type.starts_with("application/x-www-form-urlencoded"))
    return oauth_error(400, "invalid_request", "send a form");
  if (request.body.size() > k_max_form)
    return oauth_error(413, "invalid_request", "the request is too large");
  std::optional<Form> read = form_of(request.body);
  if (!read)
    return oauth_error(400, "invalid_request", "the form is malformed");
  form = std::move(*read);
  const std::string grant = form["grant_type"];
  if (grant != "authorization_code" && grant != "refresh_token")
    return oauth_error(
        400, grant.empty() ? "invalid_request" : "unsupported_grant_type",
        "grant_type is authorization_code or refresh_token");
  if (form["client_id"].empty())
    return oauth_error(400, "invalid_request", "client_id is missing");
  const std::string secret =
      form[grant == "refresh_token" ? "refresh_token" : "code"];
  if (secret.empty())
    return oauth_error(400, "invalid_request", "the code or token is missing");
  // RFC 8707: the token is for this server only
  if (const auto resource = form.find("resource");
      resource != form.end() && resource->second != origin + "/mcp")
    return oauth_error(400, "invalid_target", "there is no such resource");
  // An app keeps its token through this, as nothing is wrong with it
  if (hold::active()) return oauth_later("60");
  // A fault is no refusal, for which an app throws its token away
  const std::optional<bool> on = store::agents_on();
  const store::Lookup found = store::grant_of(secret, now_ns());
  if (!on || found == store::Lookup::Failed) return oauth_later("10");
  // Turning AI access off ended every agent
  if (!*on)
    return oauth_error(400, "invalid_grant", "AI agents are turned off");
  if (found == store::Lookup::Missing) return no_grant();
  return std::nullopt;
}

IC_HttpResponse give_tokens(Form &form, const store::Random &random) {
  const int64_t now = now_ns();
  store::Tokens tokens;
  const store::Grant grant =
      form["grant_type"] == "refresh_token"
          ? store::refresh_agent(form["refresh_token"], form["client_id"],
                                 random, now, tokens)
          : store::redeem_code(form["code"], form["client_id"],
                               form["redirect_uri"], form["code_verifier"],
                               random, now, tokens);
  // No trap: a code or token that was used twice has ended the agent
  if (grant == store::Grant::Refused) return no_grant();
  if (grant == store::Grant::Failed) return oauth_later("10");
  return mcp::json_response(
      200, json::object_of(
               {{"access_token", json::quoted(tokens.access)},
                {"token_type", "\"Bearer\""},
                {"expires_in", std::to_string((tokens.access_until_ns - now) /
                                              store::k_second_ns)},
                {"refresh_token", json::quoted(tokens.refresh)}}));
}

// --- The method ---

// Whether the caller is the webmail's canister. Asked before the argument is
// read, and not of controllers: what comes through here is a stranger's.
void require_webmail(IC_API &ic_api) {
  const std::string webmail = db::setting("webmail");
  if (webmail.empty() || ic_api.get_caller().get_text() != webmail)
    IC_API::trap(k_webmail_only);
}

IC_Async agent_request_async() {
  IC_API ic_api(CanisterUpdate{"agent_request"}, false);
  require_webmail(ic_api);
  IC_HttpUpdateRequest request;
  std::string origin;
  std::vector<std::string> names;
  std::vector<std::string> values;
  {
    CandidTypeRecord header;
    header.append(CandidTypeVecText{&names});
    header.append(CandidTypeVecText{&values});
    CandidTypeRecord in;
    in.append("url", CandidTypeText{&request.url});
    in.append("method", CandidTypeText{&request.method});
    in.append("body", CandidTypeVecNat8{&request.body});
    in.append("headers", CandidTypeVecRecord{&header});
    CandidArgs args;
    args.append(in);
    args.append(CandidTypeText{&origin});
    ic_api.from_wire(args);
  }
  for (size_t i = 0; i < names.size() && i < values.size(); ++i)
    request.headers.push_back({names[i], values[i]});

  const std::string path = path_of(request.url);
  if (path == "/mcp") {
    ic_api.to_wire(answer_mcp(request, origin, mail_domain(ic_api)));
    dev_record_cost("agent_request");
    co_return;
  }
  if (path != "/oauth/token") {
    ic_api.to_wire(plain_error(404, "not found"));
    co_return;
  }
  Form form;
  if (const auto refused = refuse_form(request, origin, form)) {
    ic_api.to_wire(*refused);
    co_return;
  }
  IC_CallResult<IC_Blob> bytes = co_await IC_Management::raw_rand();
  store::Random random{};
  // The call let others run: what was looked up before it, the store asks again
  if (!bytes || bytes->size() < random.size() || hold::active()) {
    ic_api.to_wire(oauth_later("10"));
    co_return;
  }
  std::copy_n(bytes->begin(), random.size(), random.begin());
  ic_api.to_wire(give_tokens(form, random));
}

} // namespace

void agent_request() { agent_request_async(); }
