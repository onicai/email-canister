// The inspection of an update call from outside, before the canister accepts
// it. The IC runs it on one node, and neither for a query nor for a call from
// another canister, so it stands in for no check: every method keeps its own.
// It refuses the callers that the method refuses, with the message most of
// them give. Anyone may fetch a calendar feed, so that call is refused for
// what it asks: a feed that does not exist, or with too large an argument. So
// is the use of a new deployment's one-time link, by anyone who has its code.
//
// A query method can be sent as an update call too, so those have a rule here
// as well, though no client needs to.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "allowlist.h"
#include "api.h"
#include "db.h"
#include "ic_api.h"
#include "owner.h"

namespace {

// One of the two methods that anyone may call: HTTP gateways fetch the
// calendar feeds anonymously
constexpr std::string_view k_feed = "http_request_update";
// Past the headers of any calendar app's request
const size_t k_max_feed_bytes = 16 * 1024;
// The other: whoever has the code of the one-time link, a short text
constexpr std::string_view k_claim = "claim_admin";
const size_t k_max_claim_bytes = 256;

// The canister's own calls to itself, which are never inspected
constexpr std::array<std::string_view, 7> k_internal = {
    "ingest_clean", "ingest_merge", "ingest_move",        "ingest_process",
    "ingest_pump",  "outbox_pump",  "ingest_upgrade_file"};

// Why the caller is refused the method, or "" when they may call it. `bytes`
// is the argument's size: the argument is not decoded here.
std::string refusal(IC_API &ic_api, CandidTypePrincipal principal,
                    std::string_view method, size_t bytes) {
  // First, and without the registry: no state of it locks a controller out
  if (ic_api.is_controller(principal)) return "";
  if (method == k_feed)
    return bytes <= k_max_feed_bytes ? "" : "the request is too large";
  if (method == k_claim)
    return bytes <= k_max_claim_bytes ? "" : "the request is too large";
  if (std::find(k_internal.begin(), k_internal.end(), method) !=
      k_internal.end())
    return "only this canister can call this method";

#ifdef EMAIL_CANISTER_TEST_HOOKS
  // Some are called as a member, and each checks its own caller
  if (method.starts_with("dev_")) return "";
#endif

  const std::string caller = principal.get_text();
  if (method == "smtp_request" || method == "smtp_request_validate")
    return caller == k_gateway ? "" : "unauthorized";
  if (method.starts_with("admin_") && method != "admin_set_bridge")
    return store::has_admin_role(caller) ? "" : k_admins_only;
  if (method.starts_with("mail_"))
    return store::is_member(caller) ? "" : k_no_mailbox;
  // A canister's call is not inspected
  if (method == "agent_request")
    return caller == db::setting("webmail") ? "" : k_webmail_only;
  // admin_set_bridge, relay_report, which the bridge calls from its canister,
  // upgrade_health, upgrade_finish, http_request, which gateways send as
  // a query, the *_transform methods, which only the management canister
  // calls, and any method without a rule above
  return k_controllers_only;
}

} // namespace

void canister_inspect_message() {
  IC_API ic_api(CanisterInspectMessage{std::string(__func__)}, false);
  const std::string method = ic_api.get_msg_method_name();
  std::string refused = refusal(ic_api, ic_api.get_caller(), method,
                                static_cast<size_t>(ic_api.get_B_in().size()));
  if (refused.empty() && method == k_feed &&
      !ic_api.is_controller(ic_api.get_caller())) {
    // Small, as checked above, so it is cheap to decode
    IC_HttpUpdateRequest request;
    ic_api.from_wire(request);
    if (!is_feed(request.url)) refused = "no such calendar feed";
  }
  if (refused.empty() && method == k_claim) {
    std::string code;
    ic_api.from_wire(CandidTypeText{&code});
    if (!store::claim_open(code, static_cast<int64_t>(IC_API::time())))
      refused = store::k_claim_refused;
  }
  // A trap tells the caller why, which a call left unaccepted does not
  if (!refused.empty()) IC_API::trap(refused);
  ic_api.accept_message();
}

#ifdef EMAIL_CANISTER_TEST_HOOKS
// What the inspection tells `principal` for each method, with an argument as
// long as the blob, and the instructions it uses: those of receiving this
// call's argument, and of the last method's rule
void dev_inspect() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  const uint64_t received = IC_API::performance_counter();
  require_controller(ic_api);
  std::string principal;
  std::vector<std::string> methods;
  std::vector<uint8_t> argument;
  CandidArgs args;
  args.append(CandidTypePrincipal{&principal});
  args.append(CandidTypeVecText{&methods});
  args.append(CandidTypeVecNat8{&argument});
  ic_api.from_wire(args);
  const CandidTypePrincipal caller{principal};
  std::vector<std::string> refusals;
  uint64_t instructions = 0;
  for (const std::string &method : methods) {
    const uint64_t before = IC_API::performance_counter();
    refusals.push_back(refusal(ic_api, caller, method, argument.size()));
    instructions = received + IC_API::performance_counter() - before;
  }
  CandidTypeRecord r;
  r.append("refusals", CandidTypeVecText{refusals});
  r.append("instructions", CandidTypeNat64{instructions});
  ic_api.to_wire(r);
}

// Adds disabled mailboxes that have no file, with the principal a member of
// each: the most that the inspection of a member's call has to read
void dev_seed_registry() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_controller(ic_api);
  std::string principal;
  uint64_t count = 0;
  CandidArgs args;
  args.append(CandidTypePrincipal{&principal});
  args.append(CandidTypeNat64{&count});
  ic_api.from_wire(args);
  db::Transaction write(db::control());
  {
    db::Stmt mailbox(db::control(),
                     "INSERT INTO mailboxes(local, disabled, quota_bytes, "
                     "uidvalidity, schema) VALUES('seeded-' || ?, 1, 1, 1, ?)");
    db::Stmt member(db::control(), "INSERT INTO members(mailbox_id, principal, "
                                   "added_ns) VALUES(?, ?, 0)");
    if (!write || !mailbox || !member) IC_API::trap("seed failed");
    for (uint64_t i = 0; i < count; ++i) {
      mailbox.reset();
      member.reset();
      if (!mailbox.integer(1, static_cast<int64_t>(i))
               .integer(2, db::mailbox_version())
               .done() ||
          !member.integer(1, db::last_insert_id(db::control()))
               .text(2, principal)
               .done())
        IC_API::trap("seed failed");
    }
  }
  if (!write.commit()) IC_API::trap("seed failed");
  ic_api.to_wire();
}
#endif
