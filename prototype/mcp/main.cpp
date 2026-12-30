// The HTTP side: what is certified ahead and served by a query, and what goes
// through an update call, whose answer the whole subnet signs.

#include "api.h"
#include "common.h"

#include <algorithm>
#include <memory>
#include <set>

#include "certified_assets.h"
#include "ic_async.h"
#include "ic_management.h"

extern const std::span<const certified_assets::EmbeddedFile> page_files;
void drafts_to_wire(IC_API &ic_api, const std::vector<Draft> &mine);

namespace {

constexpr size_t k_max_request = 100'000;

std::unique_ptr<certified_assets::CertifiedAssets> g_assets;
uint64_t g_updates = 0, g_instructions = 0;
// Set in a canister that only passes requests on, as the canister of a website
// would to the one that has the mail and the agents' rights
std::string g_backend;
// Which apps call, and how: no address, token or content
std::set<std::string> g_seen;

using certified_assets::Headers;

Headers open_headers(const char *type) { // for any web page: no secrets
  return {{"Content-Type", type},
          {"Access-Control-Allow-Origin", "*"},
          {"Cache-Control", "no-store"},
          {"X-Content-Type-Options", "nosniff"}};
}

void certify(IC_API &ic_api) {
  const std::string &origin = oauth::g_origin;
  const std::string resource = origin + "/mcp";
  const json scopes = json::array({k_read, k_draft});
  g_assets = std::make_unique<certified_assets::CertifiedAssets>();
  g_assets->add(page_files, [](const certified_assets::EmbeddedFile &) {
    return Headers{
        {"Content-Security-Policy",
         "default-src 'none'; script-src 'self'; style-src 'self' "
         "'unsafe-inline'; connect-src 'self' https://icp0.io; base-uri "
         "'none'; form-action 'none'; frame-ancestors 'none'"},
        {"Cross-Origin-Opener-Policy", "same-origin-allow-popups"},
        {"Referrer-Policy", "no-referrer"},
        {"X-Content-Type-Options", "nosniff"},
        {"X-Frame-Options", "DENY"},
        {"Cache-Control", "no-cache"}};
  });
  const auto set = [&](const std::string &path, uint16_t status,
                       const json &body) {
    g_assets->set(path,
                  {status, open_headers("application/json"), body.dump()});
  };
  const json protected_resource = {
      {"resource", resource},
      {"authorization_servers", json::array({origin})},
      {"scopes_supported", scopes},
      {"bearer_methods_supported", json::array({"header"})}};
  // For the page: where to sign the person's call to
  set("/settings.json", 200,
      {{"canister", g_backend.empty() ? ic_api.get_canister_self().get_text()
                                      : g_backend}});
  set("/.well-known/oauth-protected-resource", 200, protected_resource);
  set("/.well-known/oauth-protected-resource/mcp", 200, protected_resource);
  json with_refresh = scopes;
  with_refresh.push_back("offline_access");
  set("/.well-known/oauth-authorization-server", 200,
      {{"issuer", origin},
       {"authorization_endpoint", origin + "/authorize.html"},
       {"token_endpoint", origin + "/oauth/token"},
       {"registration_endpoint", origin + "/oauth/register"},
       {"response_types_supported", json::array({"code"})},
       {"grant_types_supported",
        json::array({"authorization_code", "refresh_token"})},
       {"code_challenge_methods_supported", json::array({"S256"})},
       {"token_endpoint_auth_methods_supported", json::array({"none"})},
       {"scopes_supported", with_refresh},
       {"authorization_response_iss_parameter_supported", true}});
  // Refusals that are the same for everyone, so they cost no update call
  Headers sign_in = open_headers("application/json");
  sign_in.push_back({"Access-Control-Expose-Headers", "WWW-Authenticate"});
  sign_in.push_back(
      {"WWW-Authenticate",
       "Bearer resource_metadata=\"" + origin +
           "/.well-known/oauth-protected-resource/mcp\", scope=\"" + k_read +
           "\""});
  g_assets->set("/mcp",
                {401, sign_in, json{{"error", "invalid_token"}}.dump()});
  set("/oauth/token", 400, {{"error", "invalid_grant"}});
  set("/oauth/register", 400, {{"error", "invalid_client_metadata"}});
  g_assets->certify(ic_api);
}

std::string path_of(const std::string &url) {
  return url.substr(0, url.find_first_of("?#"));
}

// All that a canister without the tokens can check
bool looks_like_token(const std::vector<IC_HeaderField> &headers) {
  const std::string value = header(headers, "authorization");
  return value.size() == 7 + 5 + 64 && value.substr(7, 5) == "mcpa_";
}

IC_CallResult<IC_HttpResponse> decoded(IC_CallResult<IC_CallReply> reply) {
  if (!reply) return reply.error();
  IC_HttpResponse response;
  std::vector<std::string> names, values;
  CandidTypeRecord header;
  header.append(CandidTypeVecText{&names});
  header.append(CandidTypeVecText{&values});
  CandidTypeRecord r;
  r.append("status_code", CandidTypeNat16{&response.status_code});
  r.append("headers", CandidTypeVecRecord{&header});
  r.append("body", CandidTypeVecNat8{&response.body});
  reply->decode(r);
  for (size_t i = 0; i < names.size() && i < values.size(); ++i)
    response.headers.push_back({names[i], values[i]});
  return response;
}

std::string text(const std::vector<uint8_t> &bytes) {
  return {bytes.begin(), bytes.end()};
}

// Whether the request is worth an update call. The same check runs on the
// query, on the ingress message and in the call itself.
template <typename Request> bool needs_update(const Request &request) {
  const std::string path = path_of(request.url);
  const bool api =
      path == "/mcp" || path == "/oauth/token" || path == "/oauth/register";
  if (!api || request.body.size() > k_max_request) return false;
  if (request.method == "OPTIONS") return true;
  if (!g_backend.empty())
    return path == "/mcp" ? looks_like_token(request.headers)
                          : request.method == "POST";
  if (path == "/mcp") return oauth::authorized(request.headers) != nullptr;
  if (request.method != "POST") return false;
  const std::string body = text(request.body);
  return path == "/oauth/token" ? oauth::token_request_known(body)
                                : oauth::registration_plausible(body);
}

IC_Async update_async() {
  IC_API ic_api(CanisterUpdate{"http_request_update"}, false);
  const std::vector<uint8_t> argument = ic_api.get_B_in().vec_uint8_t();
  IC_HttpUpdateRequest request;
  ic_api.from_wire(request);
  ++g_updates;
  const std::string path = path_of(request.url);
  const std::string body = text(request.body);
  if (g_seen.size() < 60)
    g_seen.insert(
        request.method + " " + path + " | " +
        header(request.headers, "user-agent").substr(0, 80) + " | " +
        header(request.headers, "mcp-protocol-version").substr(0, 20) +
        " | origin " + header(request.headers, "origin").substr(0, 60));
  IC_HttpResponse response;
  if (request.method == "OPTIONS") {
    response.status_code = 204;
    response.headers = {
        {"Access-Control-Allow-Origin", "*"},
        {"Access-Control-Allow-Methods", "POST, GET, OPTIONS"},
        {"Access-Control-Allow-Headers",
         "Authorization, Content-Type, Accept, MCP-Protocol-Version, "
         "Mcp-Method, Mcp-Name"},
        {"Access-Control-Max-Age", "7200"}};
  } else if (!needs_update(request)) {
    // Its token ended between the query and this call, or nobody asked first
    if (path == "/mcp") {
      response = json_response(401, {{"error", "invalid_token"}});
      response.headers.push_back(
          {"WWW-Authenticate",
           "Bearer error=\"invalid_token\", resource_metadata=\"" +
               oauth::g_origin +
               "/.well-known/oauth-protected-resource/mcp\""});
    } else
      response = json_response(
          400, {{"error", path == "/oauth/token" ? "invalid_grant"
                                                 : "invalid_request"}});
  } else if (!g_backend.empty()) {
    auto answer =
        decoded(co_await IC_Call::bounded_wait(CandidTypePrincipal{g_backend},
                                               "http_request_update")
                    .with_raw_args(argument));
    if (answer) response = *answer;
    else response = json_response(503, {{"error", "try again"}});
  } else if (path == "/oauth/register") {
    response = oauth::register_client(body);
  } else if (path == "/oauth/token") {
    IC_CallResult<IC_Blob> random = co_await IC_Management::raw_rand();
    if (!random || random->size() < 32)
      response = json_response(503, {{"error", "temporarily_unavailable"}});
    else
      response =
          oauth::token(body, std::string(random->begin(), random->end()));
  } else if (request.method == "POST") {
    response =
        mcp::answer(*oauth::authorized(request.headers), request.headers, body);
  } else {
    response = json_response(405, {{"error", "POST only"}});
    response.headers.push_back({"Allow", "POST"});
  }
  g_instructions = IC_API::performance_counter();
  ic_api.to_wire(response);
}

} // namespace

std::string header(const std::vector<IC_HeaderField> &headers,
                   std::string_view lower_name) {
  for (const IC_HeaderField &field : headers) {
    std::string name = field.name;
    std::transform(name.begin(), name.end(), name.begin(),
                   [](char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; });
    if (name == lower_name) return field.value;
  }
  return "";
}

std::string text_of(const json &object, const char *key) {
  if (!object.is_object()) return "";
  const auto found = object.find(key);
  return found != object.end() && found->is_string() ? found->get<std::string>()
                                                     : "";
}

IC_HttpResponse json_response(uint16_t status, const json &body) {
  const std::string out =
      body.dump(-1, ' ', false, json::error_handler_t::replace);
  IC_HttpResponse response;
  response.status_code = status;
  response.headers = open_headers("application/json");
  response.body.assign(out.begin(), out.end());
  return response;
}

void canister_init() {
  IC_API ic_api(CanisterInit{std::string(__func__)}, false);
  oauth::g_origin =
      "https://" + ic_api.get_canister_self().get_text() + ".icp0.io";
  certify(ic_api);
}

void canister_inspect_message() {
  IC_API ic_api(CanisterInspectMessage{std::string(__func__)}, false);
  const std::string method = ic_api.get_msg_method_name();
  bool fine = ic_api.is_controller(ic_api.get_caller());
  if (method == "http_request_update" && ic_api.get_B_in().size() < 200'000) {
    IC_HttpUpdateRequest request;
    ic_api.from_wire(request);
    fine = needs_update(request);
  } else if (method == "allow" || method == "remove_agent") {
    fine = ic_api.get_caller().get_text() != "2vxsx-fae" &&
           ic_api.get_B_in().size() < 10'000;
  }
  if (!fine) IC_API::trap("refused");
  ic_api.accept_message();
}

void set_origin() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  if (!ic_api.is_controller(ic_api.get_caller()))
    IC_API::trap("controllers only");
  ic_api.from_wire(CandidTypeText{&oauth::g_origin});
  certify(ic_api);
  ic_api.to_wire();
}

void set_backend() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  if (!ic_api.is_controller(ic_api.get_caller()))
    IC_API::trap("controllers only");
  ic_api.from_wire(CandidTypePrincipal{&g_backend});
  certify(ic_api);
  ic_api.to_wire();
}

void seen() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  if (!ic_api.is_controller(ic_api.get_caller()))
    IC_API::trap("controllers only");
  ic_api.to_wire(CandidTypeVecText{
      std::vector<std::string>(g_seen.begin(), g_seen.end())});
}

void stats() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  CandidTypeRecord r;
  r.append("updates", CandidTypeNat64{g_updates});
  r.append("instructions", CandidTypeNat64{g_instructions});
  r.append("balance", CandidTypeNat64{static_cast<uint64_t>(
                          ic_api.get_canister_self_cycle_balance())});
  ic_api.to_wire(r);
}

void drafts() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  drafts_to_wire(ic_api, g_drafts[ic_api.get_caller().get_text()]);
}

void http_request() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  IC_HttpRequest request;
  ic_api.from_wire(request);
  if (needs_update(request)) {
    IC_HttpResponse response;
    response.upgrade = true;
    ic_api.to_wire(response);
    return;
  }
  ic_api.to_wire(g_assets->respond(ic_api, request));
}

void http_request_update() { update_async(); }
