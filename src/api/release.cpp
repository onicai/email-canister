#include "release.h"

#include <cstdint>
#include <string_view>
#include <vector>

#include "api.h"
#include "hold.h"
#include "ic_api.h"
#include "ic_async.h"
#include "owner.h"

namespace {

// Of a response, its headers included
const uint64_t k_max_bytes = 4096;

std::string g_latest; // empty until known

// The version in the file, when it is a full release's, X.Y.Z, and nothing
// else; "" for anything else, a release candidate included
std::string version_in(std::string_view text) {
  if (text.ends_with('\n')) text.remove_suffix(1);
  int dots = 0;
  size_t digits = 0;
  for (const char c : text) {
    if (c == '.') {
      if (digits == 0 || ++dots > 2) return "";
      digits = 0;
    } else if (c < '0' || c > '9' || ++digits > 4) {
      return "";
    }
  }
  return dots == 2 && digits > 0 ? std::string(text) : "";
}

// The version at the url, or "" when it cannot be had
IC_Task<std::string> fetch(std::string url) {
  IC_HttpOutcallRequest request;
  request.url = std::move(url);
  request.max_response_bytes = k_max_bytes;
  request.transform_method = "release_transform";
  request.pricing_version = 2;
  IC_CallResult<IC_HttpOutcallResponse> result =
      co_await IC_Management::http_request(std::move(request));
  // release_transform has checked it
  if (!result || result->status != 200) co_return "";
  co_return std::string(result->body.begin(), result->body.end());
}

#ifndef EMAIL_CANISTER_TEST_HOOKS
// version.txt of the newest full release: the release workflow puts it on
// this branch once the release is published (scripts/announce-release.sh).
// This host answers over IPv6, and the file alone, not GitHub's API, which
// allows an address 60 requests an hour, shared by a node's canisters.
const char *const k_url =
    "https://raw.githubusercontent.com/onicai/email-canister/"
    "latest-release/version.txt";
const uint64_t k_first_ns = 60'000'000'000;
const uint64_t k_every_ns = 86'400'000'000'000;

IC_Async check() {
  if (hold::active()) { // asks nobody meanwhile
    IC_API::set_timer(k_first_ns, [] { check(); });
    co_return;
  }
  const std::string found = co_await fetch(k_url);
  if (!found.empty()) g_latest = found;
}
#endif

} // namespace

// The answer as every node agrees on it: 200 and the version, or 404
void release_transform() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  IC_HttpTransformArgs args;
  ic_api.from_wire(args);
  const std::string version =
      args.response.status == 200
          ? version_in(std::string(args.response.body.begin(),
                                   args.response.body.end()))
          : "";
  IC_HttpOutcallResponse out;
  out.status = version.empty() ? 404 : 200;
  out.body.assign(version.begin(), version.end());
  ic_api.to_wire(out);
}

namespace release {

void start() {
  // The test build asks only when a test does
#ifndef EMAIL_CANISTER_TEST_HOOKS
  IC_API::set_timer(k_first_ns, [] { check(); });
  IC_API::set_timer_recurring(k_every_ns, [] { check(); });
#endif
}

std::optional<std::string> latest() {
  if (g_latest.empty()) return std::nullopt;
  return g_latest;
}

} // namespace release

#ifdef EMAIL_CANISTER_TEST_HOOKS
namespace {
IC_Async dev_release_fetch_async() {
  IC_API ic_api(CanisterUpdate{"dev_release_fetch"}, false);
  require_controller(ic_api);
  std::string url;
  ic_api.from_wire(CandidTypeText{&url});
  const std::string found = co_await fetch(std::move(url));
  ic_api.to_wire(CandidTypeText{found});
}
} // namespace

// The version at the url, fetched as the daily check does; "" when there is
// none
void dev_release_fetch() { dev_release_fetch_async(); }

// Sets the newest release known, or none for ""
void dev_release_set() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_controller(ic_api);
  ic_api.from_wire(CandidTypeText{&g_latest});
  ic_api.to_wire();
}
#endif
