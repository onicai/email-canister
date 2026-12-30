#include "setup.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "allowlist.h"
#include "api.h"
#include "cycles.h"
#include "db.h"
#include "domain_names.h"
#include "mail_store.h"
#include "outbox_store.h"
#include "owner.h"

namespace {

const int64_t k_claim_ns = 7LL * 24 * 3600 * 1'000'000'000;
// A later one is made when the customer is about to use it
const int64_t k_renewed_ns = 3600LL * 1'000'000'000;
const char *const k_hash_size =
    "claim_hash is the SHA-256 of the link's code, 32 bytes";

// A call without an argument sends no bytes, or an empty Candid message
bool no_argument(IC_API &ic_api) {
  const std::vector<uint8_t> &bytes = ic_api.get_B_in().vec_uint8_t();
  return bytes.empty() ||
         bytes == std::vector<uint8_t>{'D', 'I', 'D', 'L', 0, 0};
}

// Two or more labels of lower-case letters, digits and inner hyphens, as DNS
// has them: a domain with other letters comes in its xn-- form
bool valid_domain(const std::string &domain) {
  const size_t k_max_domain = 253;
  const size_t k_max_label = 63;
  if (domain.size() > k_max_domain) return false;
  size_t labels = 0;
  size_t begin = 0;
  while (begin <= domain.size()) {
    const size_t end = std::min(domain.find('.', begin), domain.size());
    const std::string label = domain.substr(begin, end - begin);
    if (label.empty() || label.size() > k_max_label || label.front() == '-' ||
        label.back() == '-' ||
        label.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") !=
            std::string::npos)
      return false;
    ++labels;
    begin = end + 1;
  }
  return labels >= 2;
}

std::string hex(const std::vector<uint8_t> &bytes) {
  const char *const digits = "0123456789abcdef";
  std::string text;
  for (const uint8_t byte : bytes) {
    text += digits[byte >> 4];
    text += digits[byte & 15];
  }
  return text;
}

// What both arguments can set; what is null or left out stays as it is, but
// for a domain_canister that is left out beside a webmail
struct Common {
  std::optional<bool> managed;
  // The canister that sends the mail; the webmail; and the one that answers
  // on the bare mail domain, if there is one
  std::optional<std::string> bridge, webmail, domain_canister;
  // Who tops the deployment up, and who gets what comes in another way
  // (cycles.h)
  std::optional<std::string> payer, excess_to;

  void append_to(CandidTypeRecord &in) {
    in.append("managed", CandidTypeOptBool{&managed});
    in.append("bridge", CandidTypeOptPrincipal{&bridge});
    in.append("webmail", CandidTypeOptPrincipal{&webmail});
    in.append("domain_canister", CandidTypeOptPrincipal{&domain_canister});
    in.append("payer", CandidTypeOptPrincipal{&payer});
    in.append("excess_to", CandidTypeOptPrincipal{&excess_to});
  }

  void keep() const {
    if ((managed && !db::set_setting("managed", *managed ? "1" : "")) ||
        (bridge && !store::set_bridge(*bridge)) ||
        !cycles::keep(payer, excess_to) ||
        (managed && !*managed && !cycles::end()) ||
        (webmail && !db::set_setting("webmail", *webmail)) ||
        // The two are told together, so none here is none there
        ((webmail || domain_canister) &&
         !db::set_setting("domain_canister", domain_canister.value_or(""))))
      IC_API::trap("could not store the settings");
  }
};

} // namespace

namespace setup {

void install(IC_API &ic_api) {
  if (no_argument(ic_api)) return;
  std::string domain;
  std::vector<uint8_t> claim_hash;
  Common common;
  CandidTypeRecord in;
  in.append("domain", CandidTypeText{&domain});
  in.append("claim_hash", CandidTypeVecNat8{&claim_hash});
  common.append_to(in);
  ic_api.from_wire(in);
  domain = lower(domain);
  if (!valid_domain(domain)) IC_API::trap("not a domain");
  // Empty: no link yet, see claim_renew
  if (!claim_hash.empty() && claim_hash.size() != 32) IC_API::trap(k_hash_size);
  common.keep();
  if (!store::set_domain(domain) || !store::wait_for_first_admin() ||
      (!claim_hash.empty() &&
       !store::set_claim(hex(claim_hash),
                         static_cast<int64_t>(IC_API::time()) + k_claim_ns)))
    IC_API::trap("could not store the settings");
}

uint64_t upgrade(IC_API &ic_api) {
  if (no_argument(ic_api)) return 0;
  uint64_t hold_seconds = 0;
  Common common;
  CandidTypeRecord in;
  in.append("hold_seconds", CandidTypeNat64{&hold_seconds});
  common.append_to(in);
  ic_api.from_wire(in);
  const std::string before = store::bridge();
  common.keep();
  // Another bridge may need records of its own: names::start goes on from here
  if (store::bridge() != before && !db::setting("webmail").empty() &&
      !db::set_setting("names_since_ns", std::to_string(IC_API::time())))
    IC_API::trap("could not store the settings");
  return hold_seconds;
}

bool managed() { return !db::setting("managed").empty(); }

} // namespace setup

// Makes the caller an admin for the code of the one-time link. Anyone who is
// signed in may call it: only the customer has the code.
void claim_admin() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  std::string code;
  ic_api.from_wire(CandidTypeText{&code});
  const int64_t now_ns = static_cast<int64_t>(IC_API::time());
  if (!store::claim_open(code, now_ns)) IC_API::trap(store::k_claim_refused);
  hold::refuse();
  const std::string refused =
      store::claim_admin(ic_api.get_caller().get_text(), code, now_ns);
  if (!refused.empty()) IC_API::trap(refused);
  names::begin();
  ic_api.to_wire();
}

// Puts a new link in the place of the last one, for whoever installed the
// deployment for somebody else. Only before it has its first admin: from then
// on, no method lets anyone in but an admin's own.
void claim_renew() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_controller(ic_api);
  std::vector<uint8_t> claim_hash;
  ic_api.from_wire(CandidTypeVecNat8{&claim_hash});
  if (claim_hash.size() != 32) IC_API::trap(k_hash_size);
  hold::refuse();
  const bool waits = store::waits_for_first_admin();
  if (waits && !store::set_claim(
                   hex(claim_hash),
                   static_cast<int64_t>(IC_API::time()) + k_renewed_ns, true))
    IC_API::trap("could not store the link");
  ic_api.to_wire(CandidTypeBool{waits});
}
