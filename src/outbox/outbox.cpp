#include "outbox.h"

#include <optional>
#include <string>
#include <vector>

#include "allowlist.h"
#include "api.h"
#include "candid_decoder.h"
#include "candid_type_graph.h"
#include "candid_value.h"
#include "cycles_use.h"
#include "hold.h"
#include "ic_api.h"
#include "ic_async.h"
#include "ingest.h"
#include "mail_store.h"
#include "outbox_store.h"
#include "owner.h"

namespace {

// Retrying within the bridge's replay window is what makes a retry safe to
// call a retry; past it, the owner decides
uint64_t g_retry_ns = 60'000'000'000;
uint64_t g_deadline_ns = 900'000'000'000;
// Well inside the 7 days the bridge keeps a result
uint64_t g_abandon_ns = 86'400'000'000'000;
// How many deadlines a bridge may say that it is still sending
const int64_t k_sending_deadlines = 5;
// A message that a bridge cannot send yet: tried after 10 minutes at first,
// then after as long as it has waited so far but at most 4 hours, for 3 days
uint64_t g_later_first_ns = 600'000'000'000;
uint64_t g_later_most_ns = 14'400'000'000'000;
uint64_t g_later_give_up_ns = 259'200'000'000'000;

std::string g_self;
bool g_timer_set = false;
uint64_t g_timer_id = 0;
uint64_t g_timer_at = 0;

#ifdef EMAIL_CANISTER_TEST_HOOKS
std::string g_crash_point;
#endif

void arm_at(uint64_t at_ns);

// The pump is a call of its own rather than this callback: the watchdog has to
// be set, and stay set, when the pump traps
void on_timer() {
  g_timer_set = false;
  IC_CallResult<void> sent =
      IC_Call::bounded_wait(CandidTypePrincipal{g_self}, "outbox_pump")
          .oneway();
  (void)sent; // the watchdog below retries
  // A pump can trap or never run: without this, nothing would wake the queue.
  // One that finds nothing to send ends it.
  arm_at(IC_API::time() + g_retry_ns);
}

void arm_at(uint64_t at_ns) {
  if (hold::active()) return; // its end arms again
  if (g_timer_set) {
    if (g_timer_at <= at_ns) return;
    IC_API::cancel_timer(g_timer_id);
  }
  const uint64_t now = IC_API::time();
  // on_timer cannot trap, so it needs no call around the one it makes
  g_timer_id = IC_API::set_timer(at_ns > now ? at_ns - now : 0, on_timer,
                                 IC_API::TimerCallback::Inline);
  g_timer_at = at_ns;
  g_timer_set = true;
}

void disarm() {
  if (g_timer_set) IC_API::cancel_timer(g_timer_id);
  g_timer_set = false;
}

// Never traps: a reply that cannot be read counts as a retry
store::Outcome read_status(const VecBytes &reply, std::string &detail) {
  const auto field_id = CandidTypeGraph::idl_hash;
  const int text = CandidTypeGraph::prim(CandidKind::Text);
  CandidTypeGraph graph;
  const int later = graph.record({{field_id("reason"), text}});
  const std::vector<int> args{graph.variant(
      {{field_id("sending"), CandidTypeGraph::prim(CandidKind::Int)},
       {field_id("sent"), CandidTypeGraph::prim(CandidKind::Null)},
       {field_id("rejected"), text},
       {field_id("unknown"), text},
       {field_id("later"), later}})};
  std::vector<CandidValue> values;
  const std::vector<uint8_t> &bytes = reply.vec_uint8_t();
  if (!CandidDecoder::decode(bytes.data(), bytes.size(), graph, args, values,
                             detail)) {
    return store::Outcome::Retry;
  }
  const uint32_t label = values[0].ids[0];
  if (label == field_id("sending")) {
    detail = "the bridge is still sending";
    return store::Outcome::Sending;
  }
  if (label == field_id("later")) {
    detail = values[0].items[0].field(field_id("reason"))->text;
    return store::Outcome::Later;
  }
  detail = values[0].items[0].text;
  if (label == field_id("sent")) return store::Outcome::Sent;
  if (label == field_id("rejected")) return store::Outcome::Rejected;
  return store::Outcome::Unknown;
}

CandidType attachment_value(const std::string &filename,
                            const std::string &content) {
  CandidTypeRecord r;
  r.append("filename", CandidTypeText{filename});
  r.append("base64", CandidTypeText{content});
  return r;
}

size_t size_of(const store::OutboxRequest &request) {
  size_t bytes = request.subject.size() + request.html_body.size();
  for (const auto &[filename, content] : request.attachments)
    bytes += filename.size() + content.size();
  return bytes;
}

CandidType request_value(const store::OutboxRequest &request) {
  std::vector<CandidType> attachments;
  for (const auto &[filename, content] : request.attachments) {
    attachments.push_back(attachment_value(filename, content));
  }
  CandidTypeRecord r;
  r.append("outboxId", CandidTypeText{request.key});
  r.append("fromUsername", CandidTypeText{request.from_username});
  r.append("to", CandidTypeVecText{request.to});
  r.append("cc", CandidTypeVecText{request.cc});
  r.append("bcc", CandidTypeVecText{request.bcc});
  r.append("subject", CandidTypeText{request.subject});
  r.append("htmlBody", CandidTypeText{request.html_body});
  r.append("attachments",
           CandidTypeVecOf(attachment_value("", ""), attachments));
  // For a bridge that sends for several deployments. Null while no domain is
  // set, and nothing to a bridge that does not know the field.
  const std::string domain = store::domain();
  r.append("domain", CandidTypeOptText{
                         domain.empty() ? std::nullopt
                                        : std::optional<std::string>{domain}});
  // Its limit for a day can follow the number of people
  r.append("people", CandidTypeOptNat64{store::count_people()});
  return r;
}

IC_Async outbox_pump_async() {
  IC_API ic_api(CanisterUpdate{"outbox_pump"}, false);
  if (ic_api.get_caller().get_text() != g_self) {
    IC_API::trap("only this canister can call this method");
  }
  ic_api.from_wire();

  store::OutboxRequest request;
  // The last try of mail that waits comes as its time ends. One that is much
  // later, as after its mailbox was disabled, is not made any more.
  const store::Claim claim = store::outbox_claim(
      static_cast<int64_t>(IC_API::time()), static_cast<int64_t>(g_retry_ns),
      static_cast<int64_t>(g_abandon_ns),
      static_cast<int64_t>(g_later_give_up_ns + g_later_most_ns), request);
  if (claim != store::Claim::Claimed) {
    // Retried at once, a failure would repeat again and again. Deferring the
    // failed mailbox lets the others go first.
    const uint64_t retry_at = IC_API::time() + g_retry_ns;
    if (claim == store::Claim::Failed &&
        (request.mailbox == 0 ||
         !store::outbox_defer(request.mailbox,
                              static_cast<int64_t>(retry_at)))) {
      arm_at(retry_at);
    } else {
      if (claim == store::Claim::Empty) disarm(); // the watchdog
      outbox::arm();
    }
    ic_api.to_wire();
    co_return;
  }
  outbox::crash_at("before_call");

  // unbounded_wait: a subnet short of memory for best-effort messages drops
  // the largest first, so a large bounded call is the more likely to end in
  // SysUnknown, with no way to know whether it ran. The bridge is the
  // domain's own app, set by a controller, so it is trusted. The claim is
  // committed here: from now on the message counts as possibly sent.
  store::Outcome outcome = store::Outcome::Retry;
  std::string detail;
  uint64_t later_first_ns = g_later_first_ns;
  if (request.bridge.empty()) {
    detail = "no bridge is configured";
  } else {
    IC_CallResult<IC_CallReply> result =
        co_await IC_Call::unbounded_wait(CandidTypePrincipal{request.bridge},
                                         "relaySend", IC_TrustedCallee{})
            .with_arg(request_value(request));
    outbox::crash_at("after_call");
    if (result) {
      outcome = read_status(result->bytes, detail);
    } else {
      detail = result.error().to_string();
      // Certainly not sent, so it can go through another bridge once a
      // controller sets one
      const IC_CallError &error = result.error();
      if (request.first && (!ingest::may_have_run(error, true) ||
                            never_ran(error, "relaySend"))) {
        outcome = store::Outcome::Later;
        later_first_ns = g_retry_ns; // this may be over soon
      }
    }
  }
  const uint64_t now = IC_API::time();
  // An upgrade and its hold stopped the retries but not the clock: the messages
  // that waited get their whole time for retries after it
  const uint64_t since = hold::free_since_ns();
  const auto within = [&](int64_t limit_ns) {
    return since != 0 && static_cast<int64_t>(now - since) < limit_ns
               ? INT64_MAX
               : limit_ns;
  };
  const auto deadline = static_cast<int64_t>(g_deadline_ns);
  store::outbox_apply(
      request, outcome, detail, static_cast<int64_t>(now),
      {.deadline_ns = within(deadline),
       .sending_ns = within(k_sending_deadlines * deadline),
       .later_first_ns = static_cast<int64_t>(later_first_ns),
       .later_most_ns = static_cast<int64_t>(g_later_most_ns),
       .later_give_up_ns = static_cast<int64_t>(g_later_give_up_ns)});
  if (!request.bridge.empty())
    cycles::count_relayed(size_of(request), outcome == store::Outcome::Sent);
  outbox::arm();
  ic_api.to_wire();
}

} // namespace

void outbox_pump() { outbox_pump_async(); }

namespace outbox {

void start(const std::string &canister_self) {
  g_self = canister_self;
  arm();
}

void crash_at([[maybe_unused]] const char *point) {
#ifdef EMAIL_CANISTER_TEST_HOOKS
  if (g_crash_point == point) IC_API::trap("test hook: crash");
#endif
}

void arm() {
  int64_t due = 0;
  bool failed = false;
  if (store::outbox_next_due(due, failed)) arm_at(static_cast<uint64_t>(due));
  else if (failed) arm_at(IC_API::time() + g_retry_ns);
}

#ifdef EMAIL_CANISTER_TEST_HOOKS
void set_timing(uint64_t retry_ns, uint64_t deadline_ns, uint64_t abandon_ns) {
  g_retry_ns = retry_ns;
  g_deadline_ns = deadline_ns;
  g_abandon_ns = abandon_ns;
}

void set_later(uint64_t first_ns, uint64_t most_ns, uint64_t give_up_ns) {
  g_later_first_ns = first_ns;
  g_later_most_ns = most_ns;
  g_later_give_up_ns = give_up_ns;
}

void set_crash_point(const std::string &point) { g_crash_point = point; }
#endif

} // namespace outbox
