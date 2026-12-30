// The sign-in for AI apps: OAuth 2.1 for public clients, with PKCE. A person
// allows an app by a call signed with their Internet Identity; the app gets
// tokens of its own, which are stored as hashes.

#include "api.h"
#include "common.h"

#include <algorithm>

#include "certified_assets_tree.h"
#include "cppcodec/base64_url_unpadded.hpp"
#include "ic_async.h"
#include "ic_management.h"

const char *const k_read = "mail.read";
const char *const k_draft = "mail.draft";

namespace {

constexpr uint64_t k_second = 1'000'000'000;
constexpr size_t k_max_grants = 50;
constexpr size_t k_max_registration = 2'000;
constexpr const char *k_client_prefix = "c1.";

struct Code {
  Grant grant;
  std::string redirect_uri, challenge;
  uint64_t expires = 0;
  uint64_t used_by = 0; // the grant that it made
};

std::map<std::string, Code> g_codes; // by hash
std::map<uint64_t, Grant> g_grants;
uint64_t g_next_id = 1;
uint64_t g_code_seconds = 120, g_access_seconds = 3600,
         g_grant_seconds = 90 * 24 * 3600;

uint64_t now() { return static_cast<uint64_t>(IC_API::time()); }

std::optional<std::string> base64url_decode(std::string_view in) {
  std::string out;
  uint32_t bits = 0;
  int count = 0;
  for (const char c : in) {
    uint32_t v = 0;
    if (c >= 'A' && c <= 'Z') v = c - 'A';
    else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
    else if (c >= '0' && c <= '9') v = c - '0' + 52;
    else if (c == '-') v = 62;
    else if (c == '_') v = 63;
    else return std::nullopt;
    bits = bits << 6 | v;
    count += 6;
    if (count >= 8) {
      count -= 8;
      out.push_back(static_cast<char>(bits >> count & 255));
    }
  }
  return out;
}

std::string base64url(std::string_view in) {
  return cppcodec::base64_url_unpadded::encode(in.data(), in.size());
}

std::map<std::string, std::string> form(const std::string &body) {
  std::map<std::string, std::string> out;
  std::string name, value;
  bool in_value = false;
  const auto digit = [](char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (size_t i = 0; i <= body.size(); ++i) {
    if (i == body.size() || body[i] == '&') {
      if (!name.empty()) out[name] = value;
      name.clear();
      value.clear();
      in_value = false;
      continue;
    }
    char c = body[i];
    if (c == '=' && !in_value) {
      in_value = true;
      continue;
    }
    if (c == '+') c = ' ';
    if (c == '%' && i + 2 < body.size() && digit(body[i + 1]) >= 0 &&
        digit(body[i + 2]) >= 0) {
      c = static_cast<char>(digit(body[i + 1]) << 4 | digit(body[i + 2]));
      i += 2;
    }
    (in_value ? value : name).push_back(c);
  }
  return out;
}

// "http://127.0.0.1:1234/x" as "http://127.0.0.1/x", or "" when it is no
// address on this machine: a desktop app may listen on any port (RFC 8252)
std::string loopback_without_port(const std::string &uri) {
  for (const char *host :
       {"http://127.0.0.1", "http://localhost", "http://[::1]"}) {
    if (!uri.starts_with(host)) continue;
    size_t at = std::string(host).size();
    if (at < uri.size() && uri[at] == ':') {
      ++at;
      while (at < uri.size() && uri[at] >= '0' && uri[at] <= '9')
        ++at;
    }
    if (at == uri.size() || uri[at] == '/')
      return std::string(host) + uri.substr(at);
  }
  return "";
}

bool redirect_acceptable(const std::string &uri) {
  const bool clean = std::all_of(uri.begin(), uri.end(), [](char c) {
    return c > 0x20 && c < 0x7f && c != '#' && c != '"' && c != '\\';
  });
  return clean &&
         (uri.starts_with("https://") || !loopback_without_port(uri).empty());
}

// A client id carries what the app registered, so nothing is stored for a
// registration, which anyone may ask for. Nothing in it is a secret or proof.
std::optional<json> client_of(const std::string &client_id) {
  if (!client_id.starts_with(k_client_prefix) || client_id.size() > 4'000)
    return std::nullopt;
  const auto text = base64url_decode(client_id.substr(3));
  if (!text) return std::nullopt;
  json client = json::parse(*text, nullptr, false);
  if (!client.is_object() || !client.contains("redirect_uris") ||
      !client["redirect_uris"].is_array())
    return std::nullopt;
  return client;
}

bool redirect_registered(const json &client, const std::string &uri) {
  if (!redirect_acceptable(uri)) return false;
  const std::string loopback = loopback_without_port(uri);
  for (const json &item : client["redirect_uris"]) {
    if (!item.is_string()) continue;
    const std::string registered = item.get<std::string>();
    if (registered == uri) return true;
    if (!loopback.empty() && loopback_without_port(registered) == loopback)
      return true;
  }
  return false;
}

IC_HttpResponse refused(const char *error, const char *why) {
  return json_response(400, {{"error", error}, {"error_description", why}});
}

IC_HttpResponse issue(Grant &grant, const std::string &random) {
  const std::string access = "mcpa_" + oauth::sha256_hex("access" + random);
  const std::string refresh = "mcpr_" + oauth::sha256_hex("refresh" + random);
  grant.access_hash = oauth::sha256_hex(access);
  grant.access_expires =
      std::min(now() + g_access_seconds * k_second, grant.expires);
  grant.refresh_hash = oauth::sha256_hex(refresh);
  return json_response(200, {{"access_token", access},
                             {"token_type", "Bearer"},
                             {"expires_in", g_access_seconds},
                             {"refresh_token", refresh},
                             {"scope", grant.level}});
}

Grant *grant_of_refresh(const std::string &hash, bool &used) {
  for (auto &[id, grant] : g_grants) {
    used = std::find(grant.used_refresh_hashes.begin(),
                     grant.used_refresh_hashes.end(),
                     hash) != grant.used_refresh_hashes.end();
    if (used || grant.refresh_hash == hash) return &grant;
  }
  return nullptr;
}

void forget_expired() {
  std::erase_if(g_codes,
                [](const auto &c) { return c.second.expires < now(); });
  std::erase_if(g_grants,
                [](const auto &g) { return g.second.expires < now(); });
}

std::string signed_in(IC_API &ic_api) {
  const std::string caller = ic_api.get_caller().get_text();
  if (caller == "2vxsx-fae") IC_API::trap("sign in first");
  return caller;
}

IC_Async allow_async() {
  IC_API ic_api(CanisterUpdate{"allow"}, false);
  std::string client_id, redirect_uri, challenge, resource, level;
  CandidArgs args;
  for (std::string *text :
       {&client_id, &redirect_uri, &challenge, &resource, &level})
    args.append(CandidTypeText{text});
  ic_api.from_wire(args);
  Code code;
  code.grant.person = signed_in(ic_api);
  const auto client = client_of(client_id);
  if (!client) IC_API::trap("this app is not registered");
  if (!redirect_registered(*client, redirect_uri))
    IC_API::trap("the app gave another address than it registered");
  if (challenge.size() != 43 || !base64url_decode(challenge))
    IC_API::trap("the app gave no PKCE challenge");
  if (resource != oauth::g_origin + "/mcp")
    IC_API::trap("the app asks for another server");
  if (level != k_read && level != k_draft) IC_API::trap("no such level");
  forget_expired();
  if (g_grants.size() + g_codes.size() >= k_max_grants)
    IC_API::trap("too many agents: remove one first");
  IC_CallResult<IC_Blob> random = co_await IC_Management::raw_rand();
  if (!random || random->size() < 32) IC_API::trap("no randomness, try again");
  const std::string secret =
      "mcpc_" +
      oauth::sha256_hex("code" + std::string(random->begin(), random->end()));
  code.grant.name = text_of(*client, "client_name").substr(0, 80);
  code.grant.client_id = client_id;
  code.grant.level = level;
  code.redirect_uri = redirect_uri;
  code.challenge = challenge;
  code.expires = now() + g_code_seconds * k_second;
  g_codes[oauth::sha256_hex(secret)] = code;
  ic_api.to_wire(CandidTypeText{secret});
}

} // namespace

namespace oauth {

std::string g_origin;

std::string sha256_hex(std::string_view text) {
  static const char *const digits = "0123456789abcdef";
  std::string out;
  for (const uint8_t byte : certified_assets::sha256({text})) {
    out += digits[byte >> 4];
    out += digits[byte & 15];
  }
  return out;
}

const Grant *authorized(const std::vector<IC_HeaderField> &headers) {
  const std::string value = header(headers, "authorization");
  if (value.size() < 8 || value.size() > 200) return nullptr;
  std::string scheme = value.substr(0, 7);
  std::transform(scheme.begin(), scheme.end(), scheme.begin(),
                 [](char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; });
  if (scheme != "bearer ") return nullptr;
  const std::string hash = sha256_hex(std::string_view(value).substr(7));
  for (const auto &[id, grant] : g_grants) {
    if (grant.access_hash == hash)
      return grant.access_expires > now() && grant.expires > now() ? &grant
                                                                   : nullptr;
  }
  return nullptr;
}

bool token_request_known(const std::string &body) {
  if (body.size() > 10'000) return false;
  auto fields = form(body);
  bool used = false;
  if (fields["grant_type"] == "authorization_code")
    return g_codes.contains(sha256_hex(fields["code"]));
  if (fields["grant_type"] == "refresh_token")
    return grant_of_refresh(sha256_hex(fields["refresh_token"]), used);
  return false;
}

bool registration_plausible(const std::string &body) {
  return body.size() <= k_max_registration && body.starts_with("{");
}

IC_HttpResponse register_client(const std::string &body) {
  const json asked = json::parse(body, nullptr, false);
  if (!asked.is_object() || !asked.contains("redirect_uris") ||
      !asked["redirect_uris"].is_array() || asked["redirect_uris"].empty())
    return refused("invalid_client_metadata", "redirect_uris is missing");
  for (const json &uri : asked["redirect_uris"]) {
    if (!uri.is_string() || !redirect_acceptable(uri.get<std::string>()))
      return refused("invalid_redirect_uri", "https or this machine only");
  }
  std::string name = text_of(asked, "client_name").substr(0, 80);
  if (name.empty()) name = "An app without a name";
  const json kept = {{"client_name", name},
                     {"redirect_uris", asked["redirect_uris"]}};
  const std::string id =
      k_client_prefix +
      base64url(kept.dump(-1, ' ', true, json::error_handler_t::replace));
  return json_response(
      201,
      {{"client_id", id},
       {"client_name", name},
       {"redirect_uris", asked["redirect_uris"]},
       {"token_endpoint_auth_method", "none"},
       {"grant_types", json::array({"authorization_code", "refresh_token"})},
       {"response_types", json::array({"code"})}});
}

IC_HttpResponse token(const std::string &body, const std::string &random) {
  auto fields = form(body);
  // Optional here for clients of before RFC 8707, but never another server
  if (!fields["resource"].empty() && fields["resource"] != g_origin + "/mcp")
    return refused("invalid_target", "another server");
  if (fields["grant_type"] == "authorization_code") {
    const auto found = g_codes.find(sha256_hex(fields["code"]));
    if (found == g_codes.end()) return refused("invalid_grant", "no such code");
    Code &code = found->second;
    if (code.used_by) { // someone else has it too: end what it gave
      g_grants.erase(code.used_by);
      return refused("invalid_grant", "the code was used before");
    }
    if (code.expires < now()) return refused("invalid_grant", "expired");
    if (code.grant.client_id != fields["client_id"] ||
        code.redirect_uri != fields["redirect_uri"])
      return refused("invalid_grant", "the code is of another app");
    const auto hash = certified_assets::sha256({fields["code_verifier"]});
    if (base64url(certified_assets::as_bytes(hash)) != code.challenge)
      return refused("invalid_grant", "the PKCE check failed");
    Grant grant = code.grant;
    grant.id = code.used_by = g_next_id++;
    grant.expires = now() + g_grant_seconds * k_second;
    return issue(g_grants[grant.id] = grant, random);
  }
  if (fields["grant_type"] != "refresh_token")
    return refused("unsupported_grant_type", "");
  const std::string hash = sha256_hex(fields["refresh_token"]);
  bool used = false;
  Grant *grant = grant_of_refresh(hash, used);
  if (!grant || grant->expires < now())
    return refused("invalid_grant", "no such token");
  if (used) { // stolen, or the app lost an answer: end it (OAuth 2.1, 4.3.1)
    g_grants.erase(grant->id);
    return refused("invalid_grant", "the token was used before");
  }
  if (grant->client_id != fields["client_id"])
    return refused("invalid_grant", "the token is of another app");
  grant->used_refresh_hashes.push_back(hash);
  return issue(*grant, random);
}

} // namespace oauth

void allow() { allow_async(); }

void set_lifetimes() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  if (!ic_api.is_controller(ic_api.get_caller()))
    IC_API::trap("controllers only");
  CandidArgs args;
  args.append(CandidTypeNat64{&g_code_seconds});
  args.append(CandidTypeNat64{&g_access_seconds});
  args.append(CandidTypeNat64{&g_grant_seconds});
  ic_api.from_wire(args);
  ic_api.to_wire();
}

// Ends every agent's access, to see what the apps then do
void end_all() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  if (!ic_api.is_controller(ic_api.get_caller()))
    IC_API::trap("controllers only");
  g_grants.clear();
  g_codes.clear();
  ic_api.to_wire();
}

void agents() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  const std::string caller = ic_api.get_caller().get_text();
  std::vector<Grant> mine;
  for (const auto &[id, grant] : g_grants)
    if (grant.person == caller && grant.expires > now()) mine.push_back(grant);
  const auto value = [](const Grant &grant) -> CandidType {
    CandidTypeRecord r;
    r.append("id", CandidTypeNat64{grant.id});
    r.append("name", CandidTypeText{grant.name});
    r.append("level", CandidTypeText{grant.level});
    r.append("expires_ns", CandidTypeNat64{grant.expires});
    return r;
  };
  std::vector<CandidType> elements;
  for (const Grant &grant : mine)
    elements.push_back(value(grant));
  ic_api.to_wire(CandidTypeVecOf(value(Grant{}), elements));
}

void remove_agent() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  const std::string caller = signed_in(ic_api);
  uint64_t id = 0;
  ic_api.from_wire(CandidTypeNat64{&id});
  const auto found = g_grants.find(id);
  if (found == g_grants.end() || found->second.person != caller)
    IC_API::trap("no such agent");
  g_grants.erase(found);
  ic_api.to_wire();
}
