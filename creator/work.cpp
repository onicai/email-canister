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
// after an hour, the order ends, and no other canister is made for it.

#include "work.h"

#include <algorithm>
#include <optional>
#include <string>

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
const __uint128_t k_first_cycles = 3 * k_trillion;
static_assert(k_first_cycles >= texts::k_new_cycles);
const __uint128_t k_own_cycles = k_trillion / 2; // that the creator keeps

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
  IC_CallResult<CandidTypePrincipal> result =
      co_await made(IC_Management::create_canister(settings, k_first_cycles));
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
  if (order.step == "backend") {
    order.backend = id;
    order.step = "webmail";
  } else if (order.step == "webmail") {
    order.webmail = id;
    order.step = order.website.empty() ? "asking" : "domain";
  } else {
    order.domain = id;
    order.step = "asking";
  }
  order.note = "";
  order.tries = 0;
  again(order, 0);
}

// The request of manager.did. The same number with the same content is one.
IC_Task<IC_CallResult<IC_CallReply>> set_up_call(CandidTypeRecord wanted) {
  co_return co_await IC_Call::bounded_wait(
      CandidTypePrincipal{orders::manager()}, "set_up")
      .with_arg(wanted);
}

IC_Task<void> ask(Order order) {
  std::optional<std::string> domain;
  std::optional<std::string> website;
  if (!order.website.empty()) {
    domain = order.domain;
    website = order.website;
  }
  CandidTypeRecord wanted;
  wanted.append("number", CandidTypeNat64{static_cast<uint64_t>(order.id)});
  wanted.append("backend", CandidTypePrincipal{order.backend});
  wanted.append("webmail", CandidTypePrincipal{order.webmail});
  wanted.append("domain", CandidTypeOptPrincipal{domain});
  wanted.append("website", CandidTypeOptText{website});
  wanted.append("mail_domain", CandidTypeText{order.mail_domain});
  wanted.append("addresses", CandidTypeVecText{order.addresses});
  wanted.append("claim_hash", CandidTypeVecNat8{order.claim_hash});
  IC_CallResult<IC_CallReply> result = co_await made(set_up_call(wanted));
  if (!orders::waits(order)) co_return;
  if (!result) {
    // Also when the manager refuses it for now, as at its limit for a day. The
    // creator never gives up here, or the two could disagree about how it went.
    retry(order, result.error());
    co_return;
  }
  std::string how;
  result->decode(CandidTypeText{&how});
  order.tries = 0;
  if (how == "done" || how == "failed" || how == "cancelled") {
    order.note = how == "done" ? "" : "the manager's upgrades say why";
    orders::end(order, how);
    co_return;
  }
  order.note = "";
  // Often at first, and then less
  const int64_t age = (now() - order.created_ns) / k_second_ns;
  again(order, std::clamp<int64_t>(age / 20, 10, 3600));
}

void end_silent() {
  for (Order order : orders::silent_since(now() - g_lost_ns)) {
    if (order.step == "asking") {
      again(order, 0); // asking again makes nothing twice
      continue;
    }
    order.note = "the answer about its " + order.step +
                 " canister was lost, so no other is made";
    orders::end(order, "failed");
  }
}

// Whether the creator has the cycles for one more canister
bool can_pay(__uint128_t own_cycles) {
  return own_cycles >=
         IC_API::cost_create_canister() + k_first_cycles + k_own_cycles;
}

IC_Async run_order() {
  IC_API ic_api(CanisterGlobalTimer{"run_order"}, false);
  end_silent();
  std::optional<Order> order = orders::due();
  if (!order) co_return;
  if (order->step != "asking" &&
      !can_pay(ic_api.get_canister_liquid_cycle_balance())) {
    order->note = "the creator has too few cycles";
    again(*order, 60);
    work::wake(); // for the others
    co_return;
  }
  order->asked_ns = now();
  orders::save(*order);
  if (orders::due()) work::wake();
  if (order->step == "asking") co_await ask(*order);
  else co_await make(*order);
}

} // namespace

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
