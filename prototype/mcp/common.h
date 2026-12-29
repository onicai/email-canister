// What the parts of the prototype share
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ic_api.h"
#include "json.h"

using json = nlohmann::json;

extern const char *const k_read;  // mail.read
extern const char *const k_draft; // mail.draft

struct Draft {
  std::string to, subject, body, written_by;
};

// The access that one person gave to one AI app
struct Grant {
  uint64_t id = 0;
  std::string person; // principal
  std::string name;   // as the app gave it: not verified
  std::string client_id;
  std::string level;
  uint64_t expires = 0; // of the whole grant, refreshed or not
  // SHA-256 of the tokens. The tokens themselves are never stored.
  std::string access_hash;
  uint64_t access_expires = 0;
  std::string refresh_hash;
  std::vector<std::string> used_refresh_hashes;
};

namespace oauth {

extern std::string g_origin; // https://<host>, no slash at the end

std::string sha256_hex(std::string_view text);
// The grant that a request's bearer token opens, if it does right now
const Grant *authorized(const std::vector<IC_HeaderField> &headers);
// Whether an update call for this body can do anything: its code or refresh
// token is known. Anything else is answered by a query, at no cost.
bool token_request_known(const std::string &body);
bool registration_plausible(const std::string &body);
IC_HttpResponse register_client(const std::string &body);
// `random` are 32 bytes that nobody can predict
IC_HttpResponse token(const std::string &body, const std::string &random);

} // namespace oauth

namespace mcp {

// The answer to one POST of an agent whose token was checked
IC_HttpResponse answer(const Grant &grant,
                       const std::vector<IC_HeaderField> &headers,
                       const std::string &body);

} // namespace mcp

extern std::map<std::string, std::vector<Draft>> g_drafts; // by principal

std::string header(const std::vector<IC_HeaderField> &headers,
                   std::string_view lower_name);
std::string text_of(const json &object, const char *key);
IC_HttpResponse json_response(uint16_t status, const json &body);
