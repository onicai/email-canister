// One order after the other gets its canisters, and then the manager is asked.
// The orders do not wait for each other: each has at most one call out.
//
// The creator never controls a canister that it makes, not even for a moment:
// the manager is the only controller from the start, and looks at each one's
// history before it installs anything.
//
// Whether a canister was made cannot be looked up later. The IC always answers
// that call, without a time limit, so the answer is only lost when the creator
// traps on it. The call is on record before it goes out: without an answer
// after an hour, the order fails, and no other canister is made for it unless
// people say so.

#include "work.h"

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include "api.h"
#include "database.h"
#include "ic_api.h"
#include "ic_async.h"
#include "ic_management.h"
#include "orders.h"
#include "texts.h"

using database::k_second_ns;
using database::now;
using orders::Order;

namespace {

const uint64_t k_every_ns = 60 * k_second_ns;
const __uint128_t k_trillion = 1'000'000'000'000;
// What each new canister starts with, on top of what making it costs: the setup
// uses some, and its first upgrade needs more than a trillion (docs/manager.md)
const __uint128_t k_backend_cycles = 3 * k_trillion;
const __uint128_t k_webmail_cycles = 3 * k_trillion / 2; // the domain's too
static_assert(k_webmail_cycles >= texts::k_new_cycles);
const __uint128_t k_own_cycles = k_trillion / 2; // that the creator keeps

__uint128_t first_cycles(const Order &order) {
  return order.step == "backend" ? k_backend_cycles : k_webmail_cycles;
}

int64_t g_lost_ns = 3600 * k_second_ns; // without an answer for so long

IC_Async run_order();
void on_timer() { run_order(); }

#ifdef CREATOR_TEST_HOOKS
std::string g_fail; // what becomes of the next calls, a word for each

bool injected(const char *how) {
  if (!g_fail.starts_with(how)) return false;
  const size_t next = g_fail.find(' ');
  g_fail = next == std::string::npos ? "" : g_fail.substr(next + 1);
  return true;
}
#endif

// Makes the call of a step. All of them go through here.
template <class T>
IC_Task<IC_CallResult<T>> made(IC_Task<IC_CallResult<T>> call) {
#ifdef CREATOR_TEST_HOOKS
  if (injected("ok")) co_return co_await std::move(call);
  if (injected("refuse")) {
    IC_CallError error;
    error.reject_code = IC_RejectCode::CanisterReject;
    error.reject_message = "injected by a test";
    co_return error;
  }
  const bool trap = injected("trap");
  IC_CallResult<T> result = co_await std::move(call);
  if (trap) IC_API::trap("injected by a test");
  co_return result;
#else
  co_return co_await std::move(call);
#endif
}

// Goes on with the order after so many seconds
void again(Order &order, int64_t seconds) {
  order.asked_ns = 0;
  order.next_ns = now() + seconds * k_second_ns;
  orders::save(order);
  if (seconds < 60)
    IC_API::set_timer(static_cast<uint64_t>(seconds * k_second_ns), on_timer);
}

// The call did not work: once more, later each time, up to an hour
void retry(Order &order, const IC_CallError &error) {
  order.note = texts::plain(order.step + ": " + error.to_string());
  const int64_t wait = 10LL << std::min<int64_t>(order.tries++, 9);
  again(order, std::min<int64_t>(wait, 3600));
}

IC_Task<void> make(Order order) {
  IC_CanisterSettings settings;
  settings.controllers = std::vector<std::string>{orders::manager()};
  settings.freezing_threshold = texts::k_new_reserve;
  IC_CallResult<CandidTypePrincipal> result = co_await made(
      IC_Management::create_canister(settings, first_cycles(order)));
  if (!orders::waits(order)) {
    // It ended meanwhile. The canister is the manager's, and nobody uses it.
    database::log("", "order " + std::to_string(order.id) +
                          " got an answer too late: " +
                          (result ? result->get_text() : "an error"));
    co_return;
  }
  if (!result) {
    retry(order, result.error());
    co_return;
  }
  const std::string id = result->get_text();
  database::log("", "order " + std::to_string(order.id) + ": made " + id +
                        " for its " + order.step);
  if (order.step == "backend") order.backend = id;
  else if (order.step == "webmail") order.webmail = id;
  else order.domain = id;
  order.step = orders::next_step(order);
  order.note = "";
  order.tries = 0;
  again(order, 0);
}

// The request of manager.did. The same again asks for nothing new.
IC_Task<IC_CallResult<IC_CallReply>> set_up_call(CandidTypeRecord wanted) {
  co_return co_await IC_Call::bounded_wait(
      CandidTypePrincipal{orders::manager()}, "set_up")
      .with_arg(wanted);
}

// Whether this call certainly changed nothing at the manager: it said no, or it
// is stopped
bool refused(const IC_CallError &error) {
  return error.kind == IC_CallError::Kind::CallRejected &&
         (error.reject_code == IC_RejectCode::CanisterReject ||
          error.reject_code == IC_RejectCode::CanisterError);
}

// `taken` is what was known before this call: a manager that took the attempt in
// can still refuse a later call, as while it is stopped
IC_Task<void> ask(Order order, int64_t taken) {
  CandidTypeRecord wanted;
  wanted.append("number", CandidTypeNat64{static_cast<uint64_t>(order.id)});
  wanted.append("attempt",
                CandidTypeNat64{static_cast<uint64_t>(order.attempt)});
  wanted.append("backend", CandidTypePrincipal{order.backend});
  wanted.append("webmail", CandidTypePrincipal{order.webmail});
  wanted.append("domain", CandidTypePrincipal{order.domain});
  wanted.append("mail_domain", CandidTypeText{order.mail_domain});
  IC_CallResult<IC_CallReply> result = co_await made(set_up_call(wanted));
  if (!orders::waits(order)) co_return;
  if (!result) {
    // Also when the manager refuses it for now, as at its limit for a day. The
    // creator never gives up here by itself.
    if (refused(result.error())) order.taken = taken;
    retry(order, result.error());
    co_return;
  }
  std::string how;
  result->decode(CandidTypeText{&how});
  order.tries = 0;
  if (how == "done") {
    order.note = "";
    orders::end(order, how);
    co_return;
  }
  if (how == "failed" || how == "cancelled") {
    order.note = how + " at the manager: its upgrades say why";
    orders::end(order, "failed");
    co_return;
  }
  order.note = "";
  again(order, 10); // however old it is: it may have waited for long before
}

void end_silent() {
  for (Order order : orders::silent_since(now() - g_lost_ns)) {
    if (order.step == "installing") {
      again(order, 0); // asking again makes nothing twice
      continue;
    }
    order.note = "the answer about its " + order.step +
                 " canister was lost, so no other is made";
    orders::end(order, "failed");
  }
}

// Whether the creator has the cycles for one more canister
bool can_pay(const Order &order, __uint128_t own_cycles) {
  return own_cycles >=
         IC_API::cost_create_canister() + first_cycles(order) + k_own_cycles;
}

IC_Async run_order() {
  IC_API ic_api(CanisterGlobalTimer{"run_order"}, false);
  end_silent();
  std::optional<Order> order = orders::due();
  if (!order) co_return;
  if (order->step != "installing" &&
      !can_pay(*order, ic_api.get_canister_liquid_cycle_balance())) {
    order->note = "the creator has too few cycles";
    again(*order, 60);
    work::wake(); // for the others
    co_return;
  }
  order->asked_ns = now();
  const int64_t taken = order->taken;
  // Before the answer: with none, it may have
  if (order->step == "installing") order->taken = 1;
  orders::save(*order);
  if (orders::due()) work::wake();
  if (order->step == "installing") co_await ask(*order, taken);
  else co_await make(*order);
}

// Only whoever ordered it, and only for a deployment that is done. The mail
// server itself refuses it once it has had an admin.
IC_Async new_link_async() {
  IC_API ic_api(CanisterUpdate{"new_link"}, false);
  std::string key;
  std::vector<uint8_t> claim_hash;
  CandidArgs args;
  args.append(CandidTypeText{&key});
  args.append(CandidTypeVecNat8{&claim_hash});
  ic_api.from_wire(args);
  const std::string wrong_hash = texts::wrong_hash(claim_hash);
  database::require(wrong_hash.empty(), wrong_hash);
  const std::optional<Order> order =
      orders::find(ic_api.get_caller().get_text(), key);
  if (!order) IC_API::trap("you have no order with this key");
  if (order->step != "done")
    IC_API::trap("the deployment is not set up: " + order->step);
  CandidArgs wanted;
  wanted.append(CandidTypeNat64{static_cast<uint64_t>(order->id)});
  wanted.append(CandidTypeVecNat8{claim_hash});
  IC_CallResult<IC_CallReply> reply =
      co_await IC_Call::bounded_wait(CandidTypePrincipal{orders::manager()},
                                     "new_link")
          .with_args(wanted);
  if (!reply) IC_API::trap(texts::plain(reply.error().to_string()));
  bool opened = false;
  reply->decode(CandidTypeBool{&opened});
  ic_api.to_wire(CandidTypeBool{opened});
}

} // namespace

void new_link() { new_link_async(); }

namespace work {

void start() { IC_API::set_timer_recurring(k_every_ns, on_timer); }

void wake() { IC_API::set_timer(0, on_timer); }

} // namespace work

#ifdef CREATOR_TEST_HOOKS
// What becomes of the next calls, a word for each: ok, refuse, or trap on the
// answer; and how many seconds the creator waits for an answer
void dev_fail() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  if (!ic_api.is_controller(ic_api.get_caller()))
    IC_API::trap("controllers only");
  uint64_t lost = 0;
  CandidArgs args;
  args.append(CandidTypeText{&g_fail});
  args.append(CandidTypeNat64{&lost});
  ic_api.from_wire(args);
  g_lost_ns = static_cast<int64_t>(lost) * k_second_ns;
  ic_api.to_wire();
}
#endif
