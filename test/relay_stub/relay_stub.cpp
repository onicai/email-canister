// Behaves like the relay bridge's relaySend: a repeated outboxId
// reports the first outcome and sends nothing. The modes add the failures the
// real bridge can only show by accident.

#include "relay_stub.h"

#include <map>
#include <optional>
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
std::string g_last_domain;
std::optional<uint64_t> g_last_people;
std::vector<std::string> g_last_to;

void reply_status(IC_API &ic_api, const Status &status) {
  if (status.kind == "sending") {
    ic_api.to_wire(CandidTypeVariant{"sending", CandidTypeInt{__int128_t{1}}});
  } else if (status.kind == "sent") {
    ic_api.to_wire(CandidTypeVariant{"sent"});
  } else if (status.kind == "later") {
    CandidTypeRecord why;
    why.append("reason", CandidTypeText{status.detail});
    ic_api.to_wire(CandidTypeVariant{"later", why});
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
  std::optional<std::string> domain;
  std::optional<uint64_t> people;
  in.append("domain", CandidTypeOptText{&domain});
  in.append("people", CandidTypeOptNat64{&people});
  ic_api.from_wire(in);

  if (g_mode == "trap") IC_API::trap("the bridge is out of cycles");

  ++g_calls;
  g_last_key = key;
  g_last_from = from;
  g_last_to = to;
  g_last_subject = subject;
  g_last_domain = domain.value_or("");
  g_last_people = people;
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

  if (g_mode == "slow later") {
    for (int round = 0; round < 3; ++round)
      (void)co_await IC_Management::raw_rand();
    reply_status(ic_api, {"later", "the domain is not ready"});
    co_return;
  }
  if (g_mode == "later") { // which it does not keep: the next call may send it
    reply_status(ic_api, {"later", "the domain is not ready"});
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

namespace {

struct Record {
  std::string name, kind, value;
  bool needed = false;
  bool found = false;
};
struct Domain {
  bool ready = true;
  std::string state = "ready";
  std::string problem;
  std::vector<Record> records;
};
Domain g_domain;

CandidType record_value(const Record &record) {
  CandidTypeRecord r;
  r.append("name", CandidTypeText{record.name});
  r.append("kind", CandidTypeText{record.kind});
  r.append("value", CandidTypeText{record.value});
  r.append("needed", CandidTypeBool{record.needed});
  r.append("found", CandidTypeBool{record.found});
  return r;
}

struct Report {
  std::string key, kind, reason;
  std::vector<std::string> recipients;
  uint64_t at_ns = 0;
};

CandidType report_value(const Report &report) {
  CandidTypeRecord r;
  r.append("outboxId", CandidTypeText{report.key});
  r.append("kind", CandidTypeText{report.kind});
  r.append("recipients", CandidTypeVecText{report.recipients});
  r.append("reason", CandidTypeText{report.reason});
  r.append("at_ns", CandidTypeNat64{report.at_ns});
  return r;
}

IC_Async stub_report_async() {
  IC_API ic_api(CanisterUpdate{"stub_report"}, false);
  std::string canister;
  Report report;
  std::vector<CandidType> reports;
  CandidArgs args;
  args.append(CandidTypePrincipal{&canister});
  args.append(CandidTypeVecOf(
      [&]() -> CandidType {
        report = {};
        CandidTypeRecord r;
        r.append("outboxId", CandidTypeText{&report.key});
        r.append("kind", CandidTypeText{&report.kind});
        r.append("recipients", CandidTypeVecText{&report.recipients});
        r.append("reason", CandidTypeText{&report.reason});
        r.append("at_ns", CandidTypeNat64{&report.at_ns});
        return r;
      },
      [&]() { reports.push_back(report_value(report)); }));
  ic_api.from_wire(args);
  IC_CallResult<IC_CallReply> result =
      co_await IC_Call::bounded_wait(CandidTypePrincipal{canister},
                                     "relay_report")
          .with_arg(CandidTypeVecOf(report_value(Report{}), reports));
  std::string answer;
  if (result) {
    std::vector<uint64_t> again;
    result->decode(CandidTypeVecNat64{&again});
    for (const uint64_t i : again)
      answer += (answer.empty() ? "" : " ") + std::to_string(i);
  } else {
    answer = result.error().to_string();
  }
  ic_api.to_wire(CandidTypeText{answer});
}

} // namespace

void stub_report() { stub_report_async(); }

void relayDomain() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  CandidTypeRecord in;
  in.append("domain", CandidTypeText{&g_last_domain});
  ic_api.from_wire(in);
  if (g_domain.state == "trap") IC_API::trap("the bridge has no cycles left");
  std::vector<CandidType> records;
  for (const Record &record : g_domain.records)
    records.push_back(record_value(record));
  CandidTypeRecord r;
  r.append("ready", CandidTypeBool{g_domain.ready});
  r.append("state", CandidTypeText{g_domain.state});
  r.append("problem", CandidTypeText{g_domain.problem});
  r.append("records", CandidTypeVecOf(record_value(Record{}), records));
  ic_api.to_wire(r);
}

void stub_set_domain() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  Domain domain;
  Record record;
  CandidTypeRecord in;
  in.append("ready", CandidTypeBool{&domain.ready});
  in.append("state", CandidTypeText{&domain.state});
  in.append("problem", CandidTypeText{&domain.problem});
  in.append("records", CandidTypeVecOf(
                           [&]() -> CandidType {
                             record = {};
                             CandidTypeRecord r;
                             r.append("name", CandidTypeText{&record.name});
                             r.append("kind", CandidTypeText{&record.kind});
                             r.append("value", CandidTypeText{&record.value});
                             r.append("needed", CandidTypeBool{&record.needed});
                             r.append("found", CandidTypeBool{&record.found});
                             return r;
                           },
                           [&]() { domain.records.push_back(record); }));
  ic_api.from_wire(in);
  g_domain = domain;
  ic_api.to_wire();
}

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
IC_Async stub_pay_async() {
  IC_API ic_api(CanisterUpdate{"stub_pay"}, false);
  std::string canister;
  __uint128_t total = 0, cycles = 0;
  CandidArgs args;
  args.append(CandidTypePrincipal{&canister});
  args.append(CandidTypeNat{&total});
  args.append(CandidTypeNat{&cycles});
  ic_api.from_wire(args);
  CandidTypeRecord report;
  report.append("total", CandidTypeNat{total});
  report.append("top_up_url", CandidTypeOptText{std::optional<std::string>{}});
  IC_CallResult<IC_CallReply> result =
      co_await IC_Call::bounded_wait(CandidTypePrincipal{canister},
                                     "add_cycles")
          .with_arg(report)
          .with_cycles(cycles);
  if (!result) {
    ic_api.to_wire(CandidTypeText{"error: " + result.error().to_string()});
    co_return;
  }
  std::optional<__uint128_t> excess;
  std::string problem;
  CandidTypeRecord status; // its other fields are skipped
  status.append("excess", CandidTypeOptNat{&excess});
  status.append("problem", CandidTypeText{&problem});
  result->decode(status);
  ic_api.to_wire(CandidTypeText{
      "back: " + IC_API::to_string_128(result->cycles_refunded) +
      "; excess: " + (excess ? IC_API::to_string_128(*excess) : "none") +
      "; problem: " + problem});
}
} // namespace

void stub_pay() { stub_pay_async(); }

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
  const __uint128_t cycles = wrong == "poor"        ? 400'000'000'000
                             : wrong == "3000_days" ? 3'000'000'000'000
                                                    : 2'000'000'000'000;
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

IC_Async stub_new_link_async() {
  IC_API ic_api(CanisterUpdate{"stub_new_link"}, false);
  IC_CallResult<IC_CallReply> result =
      co_await IC_Call::bounded_wait(CandidTypePrincipal{g_manager}, "new_link")
          .with_raw_args(ic_api.get_B_in().vec_uint8_t());
  std::string answer;
  if (result) {
    bool opened = false;
    result->decode(CandidTypeBool{&opened});
    answer = opened ? "true" : "false";
  } else {
    answer = "error: " + result.error().to_string();
  }
  ic_api.to_wire(CandidTypeText{answer});
}
} // namespace

void stub_new_link() { stub_new_link_async(); }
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
  g_last_domain = "";
  g_last_people.reset();
  g_domain = {};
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
  r.append("last_domain", CandidTypeText{g_last_domain});
  r.append("last_people", CandidTypeNat64{g_last_people.value_or(0)});
  ic_api.to_wire(r);
}
