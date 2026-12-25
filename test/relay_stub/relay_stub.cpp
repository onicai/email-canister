// Behaves like the relay bridge's relaySend: a repeated outboxId
// reports the first outcome and sends nothing. The modes add the failures the
// real bridge can only show by accident.

#include "relay_stub.h"

#include <map>
#include <string>
#include <vector>

#include "ic_api.h"
#include "ic_async.h"
#include "ic_management.h"

namespace {

struct Attachment {
  std::string filename;
  std::string base64;
};

struct Status {
  std::string kind;
  std::string detail;
};

std::string g_mode = "sent";
std::map<std::string, Status> g_results;
std::map<std::string, uint64_t> g_sends;
uint64_t g_calls = 0;
uint64_t g_total_sends = 0;
std::string g_last_from, g_last_key, g_last_subject, g_last_attachment;
std::vector<std::string> g_last_to;

void reply_status(IC_API &ic_api, const Status &status) {
  if (status.kind == "sending") {
    ic_api.to_wire(CandidTypeVariant{"sending", CandidTypeInt{__int128_t{1}}});
  } else if (status.kind == "sent") {
    ic_api.to_wire(CandidTypeVariant{"sent"});
  } else {
    ic_api.to_wire(
        CandidTypeVariant{status.kind, CandidTypeText{status.detail}});
  }
}

void count_send(const std::string &key) {
  ++g_sends[key];
  ++g_total_sends;
}

IC_Async relay_send_async() {
  IC_API ic_api(CanisterUpdate{"relaySend"}, false);
  std::string key, from, subject, html;
  std::vector<std::string> to, cc, bcc;
  std::vector<Attachment> attachments;
  Attachment attachment;
  CandidTypeRecord in;
  in.append("outboxId", CandidTypeText{&key});
  in.append("fromUsername", CandidTypeText{&from});
  in.append("to", CandidTypeVecText{&to});
  in.append("cc", CandidTypeVecText{&cc});
  in.append("bcc", CandidTypeVecText{&bcc});
  in.append("subject", CandidTypeText{&subject});
  in.append("htmlBody", CandidTypeText{&html});
  in.append("attachments",
            CandidTypeVecOf(
                [&]() -> CandidType {
                  attachment = {};
                  CandidTypeRecord r;
                  r.append("filename", CandidTypeText{&attachment.filename});
                  r.append("base64", CandidTypeText{&attachment.base64});
                  return r;
                },
                [&]() { attachments.push_back(attachment); }));
  ic_api.from_wire(in);

  if (g_mode == "trap") IC_API::trap("the bridge is out of cycles");

  ++g_calls;
  g_last_key = key;
  g_last_from = from;
  g_last_to = to;
  g_last_subject = subject;
  g_last_attachment = attachments.empty() ? "" : attachments[0].base64;

  if (g_mode == "garbage") {
    // A reply that is not a RelayStatus; nothing was sent
    ic_api.to_wire(CandidTypeText{std::string("not a RelayStatus")});
    co_return;
  }

  const auto seen = g_results.find(key);
  if (seen != g_results.end()) {
    reply_status(ic_api, seen->second);
    co_return;
  }

  if (g_mode == "rejected") {
    g_results[key] = {"rejected", "HTTP 400: bad request"};
  } else if (g_mode == "unknown") {
    count_send(key);
    g_results[key] = {"unknown", "HTTP 500"};
  } else if (g_mode == "sending") {
    count_send(key);
    g_results[key] = {"sending", ""};
  } else {
    count_send(key);
    g_results[key] = {"sent", ""};
  }

  if (g_mode == "drop") {
    // The mail went out, and the caller never learns: the state above commits
    // at this await, and the trap below turns the reply into a reject
    IC_CallResult<IC_CallReply> committed = co_await IC_Call::unbounded_wait(
        ic_api.get_canister_self(), "stub_commit", IC_TrustedCallee{});
    (void)committed;
    IC_API::trap("the reply was lost");
  }
  reply_status(ic_api, g_results[key]);
}

} // namespace

void relaySend() { relay_send_async(); }

void stub_commit() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  ic_api.from_wire();
  ic_api.to_wire();
}

void stub_set_mode() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  ic_api.from_wire(CandidTypeText{&g_mode});
  ic_api.to_wire();
}

void stub_finish() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  std::string kind;
  ic_api.from_wire(CandidTypeText{&kind});
  for (auto &[key, status] : g_results) {
    if (status.kind == "sending") status = {kind, "finished by the test"};
  }
  ic_api.to_wire();
}

namespace {
IC_Async stub_forward_async() {
  IC_API ic_api(CanisterUpdate{"stub_forward"}, false);
  std::string canister, method;
  CandidArgs args;
  args.append(CandidTypePrincipal{&canister});
  args.append(CandidTypeText{&method});
  ic_api.from_wire(args);
  IC_CallResult<IC_CallReply> result =
      co_await IC_Call::bounded_wait(CandidTypePrincipal{canister}, method);
  ic_api.to_wire(CandidTypeText{result ? "" : result.error().to_string()});
}
} // namespace

void stub_forward() { stub_forward_async(); }

namespace {
std::string g_manager;

IC_Async stub_create_async() {
  IC_API ic_api(CanisterUpdate{"stub_create"}, false);
  std::string controller, wrong;
  CandidArgs args;
  args.append(CandidTypePrincipal{&controller});
  args.append(CandidTypeText{&wrong});
  ic_api.from_wire(args);
  const std::string self = ic_api.get_canister_self().get_text();
  IC_Visibility open;
  open.kind = IC_Visibility::Kind::Public;
  IC_CanisterSettings settings;
  settings.controllers = std::vector<std::string>{controller};
  if (wrong == "shared" || wrong == "touched")
    settings.controllers->push_back(self);
  settings.freezing_threshold = (wrong == "30_days"     ? 30
                                 : wrong == "3000_days" ? 3000
                                                        : 90) *
                                86'400;
  if (wrong == "public_status") settings.status_visibility = open;
  if (wrong == "public_snapshots") settings.snapshot_visibility = open;
  if (wrong == "public_log") settings.log_visibility = open;
  if (wrong == "small") settings.wasm_memory_limit = 64 << 20;
  if (wrong == "costly_calls")
    settings.minimum_incoming_canister_call_cycles = 1'000'000'000;
  if (wrong == "variable")
    settings.environment_variables =
        std::vector<IC_EnvironmentVariable>{{"name", "value"}};
  const __uint128_t cycles =
      wrong == "poor" ? 400'000'000'000 : 3'000'000'000'000;
  auto created = co_await IC_Management::create_canister(settings, cycles);
  if (!created) {
    ic_api.to_wire(CandidTypeText{"error: " + created.error().to_string()});
    co_return;
  }
  const std::string id = created->get_text();
  if (wrong == "touched") {
    IC_CanisterSettings only;
    only.controllers = std::vector<std::string>{controller};
    auto updated =
        co_await IC_Management::update_settings(CandidTypePrincipal{id}, only);
    if (!updated) {
      ic_api.to_wire(CandidTypeText{"error: " + updated.error().to_string()});
      co_return;
    }
  }
  ic_api.to_wire(CandidTypeText{id});
}

IC_Async stub_set_up_async() {
  IC_API ic_api(CanisterUpdate{"stub_set_up"}, false);
  IC_CallResult<IC_CallReply> result =
      co_await IC_Call::bounded_wait(CandidTypePrincipal{g_manager}, "set_up")
          .with_raw_args(ic_api.get_B_in().vec_uint8_t());
  std::string answer;
  if (result) result->decode(CandidTypeText{&answer});
  else answer = "error: " + result.error().to_string();
  ic_api.to_wire(CandidTypeText{answer});
}
} // namespace

void stub_create() { stub_create_async(); }
void stub_set_up() { stub_set_up_async(); }

void stub_set_manager() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  ic_api.from_wire(CandidTypePrincipal{&g_manager});
  ic_api.to_wire();
}

namespace {
bool g_wake = false;

IC_Async stub_sleep_async() {
  IC_API ic_api(CanisterUpdate{"stub_sleep"}, false);
  ic_api.from_wire();
  while (!g_wake) {
    if (!co_await ic_api.yield_fresh_budget()) break;
  }
  ic_api.to_wire();
}
} // namespace

void stub_sleep() { stub_sleep_async(); }

void stub_wake() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  ic_api.from_wire();
  g_wake = true;
  ic_api.to_wire();
}

void stub_reset() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  ic_api.from_wire();
  g_mode = "sent";
  g_results.clear();
  g_sends.clear();
  g_calls = 0;
  g_total_sends = 0;
  g_last_from = g_last_key = g_last_subject = g_last_attachment = "";
  g_last_to.clear();
  ic_api.to_wire();
}

void stub_stats() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  uint64_t max_sends = 0;
  for (const auto &[key, sends] : g_sends) {
    if (sends > max_sends) max_sends = sends;
  }
  CandidTypeRecord r;
  r.append("calls", CandidTypeNat64{g_calls});
  r.append("sends", CandidTypeNat64{g_total_sends});
  r.append("max_sends_per_key", CandidTypeNat64{max_sends});
  r.append("last_from", CandidTypeText{g_last_from});
  r.append("last_key", CandidTypeText{g_last_key});
  r.append("last_to", CandidTypeVecText{g_last_to});
  r.append("last_subject", CandidTypeText{g_last_subject});
  r.append("last_attachment", CandidTypeText{g_last_attachment});
  ic_api.to_wire(r);
}
