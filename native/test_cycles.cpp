// Official cycles and the others, and the ones that go back to the payer
// (src/api/cycles.h), against a network that these tests play: the balance, the
// counters of what was used, and where cycles go.

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "api.h"
#include "cycles_use.h"
#include "db.h"
#include "ic0.h"
#include "ic_api.h"
#include "lines.h"
#include "support.h"

using namespace native;

namespace {

using Cycles = __uint128_t;

const Cycles k_t = 1'000'000'000'000;
const Cycles k_free = k_t / 4; // let through once, see count_came_in
const std::string k_management = "aaaaa-aa";
const std::string PAYER = USER_A;
const uint64_t k_hour_ns = 3'600'000'000'000;

MockIC *g_ic = nullptr;
Cycles g_used = 0;
Cycles g_outcalls = 0;
Cycles g_more_outcalls = 0; // at each reading
Cycles g_idle = 0;          // what a day costs without any use
uint64_t g_freezing_days = 30;

std::string hex(const CandidTypeRecord &r) {
  CandidArgs args;
  args.append(r);
  return CandidSerialize(args).get_B().as_hex_string();
}

CandidTypeNat nat(Cycles n) { return CandidTypeNat{n}; }

// What the network now says of the canister
void tell() {
  CandidTypeRecord consumed;
  for (const char *kind : {"memory", "compute_allocation", "ingress_induction",
                           "request_and_response_transmission", "uninstall",
                           "canister_creation", "burned_cycles"})
    consumed.append(kind, nat(0));
  consumed.append("instructions", nat(g_used));
  // It grows by more than was charged, and must not count
  g_outcalls += g_more_outcalls;
  consumed.append("http_outcalls", nat(g_outcalls));
  CandidTypeRecord metrics;
  metrics.append("cycles_consumed", consumed);
  g_ic->expect_call(k_management, "canister_metrics",
                    MockIC::MockResponse::reply(hex(metrics)));

  CandidTypeRecord settings;
  settings.append("controllers",
                  CandidTypeVecPrincipal{std::vector<std::string>{SELF}});
  settings.append("freezing_threshold", nat(g_freezing_days * 86'400));
  CandidTypeRecord status;
  status.append("status", CandidTypeVariant{"running"});
  status.append("settings", settings);
  status.append("module_hash",
                CandidTypeOptVec{CandidTypeVecNat8{IC_Blob(32, 0xab)}});
  status.append("memory_size", nat(1));
  status.append("cycles", nat(0));
  status.append("reserved_cycles", nat(0));
  status.append("idle_cycles_burned_per_day", nat(g_idle));
  g_ic->expect_call(k_management, "canister_status",
                    MockIC::MockResponse::reply(hex(status)));
}

void use(Cycles amount) {
  g_ic->sub_cycles_balance(amount);
  g_used += amount;
  tell();
}

// What anyone can do, without telling the canister
void deposit(Cycles amount) { g_ic->add_cycles_balance(amount); }

void later(uint64_t ns = k_hour_ns) {
  ic0mock_set_time_override(IC_API::time() + ns);
}

std::string report_args(Cycles total, const std::string &url = "null",
                        const std::string &returned = "null") {
  return "(record { total = " + IC_API::to_string_128(total) +
         "; returned = " + returned + "; top_up_url = " + url + " })";
}

std::string report(const std::string &test, Cycles total) {
  return CALL(test, add_cycles, report_args(total), PAYER);
}

// One that ends only when the test drains the calls
MockIC::CallHandle start_report(const std::string &name, Cycles total = 0) {
  CandidTypeRecord in;
  in.append("total", nat(total));
  in.append("top_up_url", CandidTypeOptText{std::optional<std::string>{}});
  return g_ic->start_call(name, add_cycles, hex(in), PAYER);
}

// The same with cycles; returns those that went back
Cycles pay(const std::string &test, Cycles total, Cycles sent) {
  g_ic->set_msg_cycles_available(sent);
  report(test, total);
  const Cycles back = g_ic->get_msg_cycles_available();
  g_ic->set_msg_cycles_available(0);
  return back;
}

void expect_came_in(const std::string &test, const std::string &reply,
                    Cycles wanted) {
  expect_equal(test, field(reply, "came_in"), IC_API::to_string_128(wanted));
  expect(test, reply, "problem = \"\"");
}

Cycles sent_on() {
  return g_ic->last_call_cycles(k_management, "deposit_cycles");
}

void expect_sent_on(const std::string &test, Cycles wanted) {
  check(test, sent_on() == wanted,
        "sent on " + IC_API::to_string_128(sent_on()) + ", not " +
            IC_API::to_string_128(wanted));
}

// Three more reports see that this came in, and nothing goes
void expect_stays(const std::string &test, Cycles total, Cycles came_in) {
  for (int i = 0; i < 3; ++i) {
    later();
    expect_came_in(test, report(test, total), came_in);
    expect_sent_on(test, 0);
  }
}

std::string return_args(uint64_t id, Cycles cycles) {
  return "(record { id = " + std::to_string(id) +
         "; cycles = " + IC_API::to_string_128(cycles) + " })";
}

std::string give_back(const std::string &test, uint64_t id, Cycles cycles,
                      const std::string &payer = PAYER) {
  return CALL(test, return_cycles, return_args(id, cycles), payer);
}

MockIC::CallHandle start_return(const std::string &name, uint64_t id,
                                Cycles cycles) {
  CandidTypeRecord in;
  in.append("id", CandidTypeNat64{id});
  in.append("cycles", nat(cycles));
  return g_ic->start_call(name, return_cycles, hex(in), PAYER);
}

// What the reply says that went, and what did go now
void expect_sent(const std::string &test, const std::string &reply, Cycles told,
                 Cycles now) {
  // Its last field: the status before it has one of this name too
  expect_equal(test, field(reply, "sent", reply.rfind("sent = ")),
               IC_API::to_string_128(told));
  expect_sent_on(test, now);
}

void expect_sent(const std::string &test, const std::string &reply,
                 Cycles wanted) {
  expect_sent(test, reply, wanted, wanted);
}

void expect_number(const std::string &test, const std::string &reply,
                   const std::string &name, Cycles wanted) {
  expect_equal(test, field(reply, name), IC_API::to_string_128(wanted));
}

void refuse_to_store(const std::string &test, const std::string &key) {
  check(test,
        db::exec(db::control(),
                 ("CREATE TRIGGER no_write BEFORE INSERT ON settings "
                  "WHEN new.key = '" +
                  key + "' BEGIN SELECT RAISE(ABORT, 'damaged'); END")
                     .c_str()),
        "no trigger");
}

void store_again(const std::string &test) {
  check(test, db::exec(db::control(), "DROP TRIGGER no_write"),
        "the trigger stays");
}

void network_takes() {
  g_ic->expect_call(k_management, "deposit_cycles",
                    MockIC::MockResponse::reply("4449444c0000", 1000 * k_t));
}

void network_refuses() {
  g_ic->expect_call(k_management, "deposit_cycles",
                    MockIC::MockResponse::reject(3, "no such canister"));
}

void set_payer_to(const std::string &test, const std::string &payer) {
  CALL(test, set_payer,
       "(record { payer = " +
           (payer.empty() ? "null" : "opt principal \"" + payer + "\"") + " })",
       CONTROLLER);
}

void restart(const std::string &test) {
  set_payer_to(test, "");
  set_payer_to(test, PAYER);
}

// A count that begins now, with 20T that are official. The official total is
// 0, and what is let through once is used up.
void begin(const std::string &test) {
  g_idle = k_t / 1000;
  g_more_outcalls = 1000 * k_t;
  g_ic->sub_cycles_balance(g_ic->get_canister_self_cycle_balance());
  deposit(20 * k_t);
  tell();
  network_takes();
  restart(test);
  expect_came_in(test, report(test, 0), 0);
  deposit(k_free);
  later();
  expect_came_in(test, report(test, 0), 0);
}

void test_who_may() {
  const std::string test = "who may report cycles, and name the payer";
  const std::string named =
      "(record { payer = opt principal \"" + PAYER + "\" })";
  const std::string only = "only the canister that pays for this deployment";
  TRAPS(test, set_payer, named, CONTROLLER,
        "only a managed deployment has a payer");
  TRAPS(test, add_cycles, report_args(0), PAYER, only);
  TRAPS(test, add_cycles, report_args(0), CONTROLLER, only);
  check(test, db::set_setting("managed", "1"), "not stored");
  TRAPS(test, add_cycles, report_args(0), PAYER, only);
  TRAPS(test, set_payer, named, USER_B, "controllers only");
  begin(test);
  for (const std::string &caller : {CONTROLLER, USER_B, ANONYMOUS}) {
    TRAPS(test, add_cycles, report_args(0), caller, only);
    TRAPS(test, return_cycles, return_args(1, k_t), caller, only);
  }
  // An argument of an earlier caller may have more in it
  CALL(test, set_payer,
       "(record { payer = opt principal \"" + PAYER +
           "\"; other = opt principal \"" + USER_B + "\" })",
       CONTROLLER, true);
  report(test, 0);
  // No longer managed: its releases are its own, and so are its cycles
  check(test, db::set_setting("managed", ""), "not stored");
  TRAPS(test, add_cycles, report_args(0), PAYER, only);
  TRAPS(test, return_cycles, return_args(1, k_t), PAYER, only);
  check(test, db::set_setting("managed", "1"), "not stored");
  // Hosted by oneself: no payer, whoever asks
  set_payer_to(test, "");
  TRAPS(test, return_cycles, return_args(1, k_t), PAYER, only);
}

void test_what_came_in() {
  {
    const std::string test = "what came in another way is only counted";
    begin(test);
    deposit(5 * k_t);
    use(2 * k_t);
    expect_stays(test, 0, 5 * k_t);
    // 20 + the 0.25 let through + 5 - 2
    expect_number(test, report(test, 0), "balance", k_t * 2325 / 100);
    // It is one sum, and never starts over
    deposit(3 * k_t);
    expect_stays(test, 0, 8 * k_t);
  }
  {
    // The use of a day never hides what came in on that day
    const std::string test = "a little each day adds up";
    begin(test);
    std::string reply;
    for (int day = 0; day < 20; ++day) {
      deposit(k_t / 20);
      use(k_t / 20);
      later(24 * k_hour_ns);
      reply = report(test, 0);
    }
    expect_came_in(test, reply, k_t);
  }
}

// Of the 20.25T after begin() all but the reserve of 0.09T and 0.1T can go
const Cycles k_can_go = k_t * 2006 / 100;

void test_returns() {
  {
    const std::string test = "cycles go back to the payer";
    begin(test);
    check(test, pay(test, 10 * k_t, 10 * k_t) == 0, "not all were taken");
    std::string reply = give_back(test, 7, 5 * k_t);
    expect_sent(test, reply, 5 * k_t);
    CandidTypeRecord to;
    to.append("canister_id", CandidTypePrincipal{PAYER});
    expect_equal(test, g_ic->last_call_arg_hex(k_management, "deposit_cycles"),
                 hex(to));
    expect_equal(test, field(reply, "id"), "7");
    expect_number(test, reply, "returned", 5 * k_t);
    expect_number(test, reply, "cycles", 5 * k_t);
    expect_number(test, reply, "total", 10 * k_t);
    expect_number(test, reply, "balance", 25 * k_t + k_free);
    expect_came_in(test, reply, 0);

    // The same number again, whatever it asks for
    reply = give_back(test, 7, 6 * k_t);
    expect_sent(test, reply, 5 * k_t, 0);
    expect_number(test, reply, "returned", 5 * k_t);
    TRAPS(test, return_cycles, return_args(6, k_t), PAYER,
          "the id is lower than the one before");

    reply = give_back(test, 8, k_t);
    expect_sent(test, reply, k_t);
    expect_number(test, reply, "returned", 6 * k_t);
    check(test, count(reply, "cycles = ") == 2, reply);
    // It came in no other way, and the total does not go down
    later();
    expect_came_in(test, report(test, 10 * k_t), 0);
    TRAPS(test, add_cycles, report_args(4 * k_t), PAYER,
          "the total is lower than the one before");
  }
  {
    const std::string test = "one return at a time";
    begin(test);
    g_ic->set_auto_drain(false);
    const MockIC::CallHandle first = start_return("first", 1, 5 * k_t);
    const auto expect_busy = [&](uint64_t id) {
      const MockIC::CallHandle next = start_return("next", id, 5 * k_t);
      check(test, g_ic->was_rejected(next), "not refused");
      expect(test, g_ic->reject_message(next), "busy: another return");
    };
    expect_busy(1);
    expect_busy(2);
    // Two readings: the cycles are on their way
    for (int i = 0; i < 4; ++i)
      g_ic->drain_one();
    expect_sent_on(test, 5 * k_t);
    expect_busy(1);
    expect_busy(2);
    g_ic->drain();
    g_ic->set_auto_drain(true);
    check(test, g_ic->call_done(first) && !g_ic->was_rejected(first),
          "the first one failed");
    expect_sent(test, give_back(test, 1, 5 * k_t), 5 * k_t, 0);
    expect_sent(test, give_back(test, 2, 5 * k_t), 5 * k_t);
  }
  {
    const std::string test = "the reserve stays";
    begin(test);
    std::string reply = give_back(test, 1, 100 * k_t);
    expect_sent(test, reply, k_can_go);
    expect(test, reply, "problem = \"\"");
    expect_sent(test, give_back(test, 2, k_t), 0);
    // That one was answered too: its number is used up
    deposit(5 * k_t);
    expect_sent(test, give_back(test, 2, k_t), 0);
    expect_sent(test, give_back(test, 3, k_t), k_t);
  }
  {
    const std::string test = "the reserve of a longer freezing threshold stays";
    begin(test);
    g_idle = k_t / 10; // 12T for 120 days
    g_freezing_days = 120;
    tell();
    expect_sent(test, give_back(test, 1, 100 * k_t), k_t * 815 / 100);
    g_freezing_days = 30;
    g_idle = k_t; // more than there is
    tell();
    expect_sent(test, give_back(test, 2, 100 * k_t), 0);
  }
  {
    const std::string test = "what is used during the reading is not there";
    begin(test);
    g_ic->set_auto_drain(false);
    start_return("one", 1, 100 * k_t);
    g_ic->sub_cycles_balance(3 * k_t);
    g_ic->drain();
    g_ic->set_auto_drain(true);
    g_used += 3 * k_t;
    tell();
    expect_sent(test, give_back(test, 1, k_t), k_can_go - 3 * k_t, 0);
  }
  {
    const std::string test = "at most 75T in 24 hours";
    begin(test);
    pay(test, 200 * k_t, 200 * k_t);
    expect_sent(test, give_back(test, 1, 50 * k_t), 50 * k_t);
    later();
    expect_sent(test, give_back(test, 2, 50 * k_t), 25 * k_t);
    later(23 * k_hour_ns - 1);
    expect_sent(test, give_back(test, 3, k_t), 0);
    // The first one is a day old now
    later(1);
    expect_sent(test, give_back(test, 4, 90 * k_t), 50 * k_t);
    expect_sent(test, give_back(test, 5, k_t), 0);
  }
  {
    // Else small ones would push a large one off the list, and out of the sum
    const std::string test = "at most 20 returns in 24 hours";
    begin(test);
    pay(test, 200 * k_t, 200 * k_t);
    uint64_t id = 1;
    expect_sent(test, give_back(test, id, 70 * k_t), 70 * k_t);
    later();
    while (++id <= 20)
      expect_sent(test, give_back(test, id, 1), 1);
    std::string reply = give_back(test, 21, k_t);
    expect_sent(test, reply, 0);
    check(test, count(reply, "cycles = ") == 20, reply);
    later(23 * k_hour_ns);
    reply = give_back(test, 22, k_t);
    expect_sent(test, reply, k_t);
    // The last 20 are kept, the oldest first
    check(test, count(reply, "cycles = ") == 20, reply);
    expect_number(test, reply, "cycles", 1);
    expect_number(test, reply, "returned", 71 * k_t + 19);
  }
  {
    const std::string test = "no cycles go back during a hold";
    begin(test);
    CALL(test, dev_hold, "(600)", CONTROLLER);
    TRAPS(test, return_cycles, return_args(1, k_t), PAYER, "busy: the mail");
    CALL(test, upgrade_finish, "()", CONTROLLER);
    // Also when it begins while the network is read
    g_ic->set_auto_drain(false);
    const MockIC::CallHandle pending = start_return("pending", 1, k_t);
    CALL(test, dev_hold, "(600)", CONTROLLER);
    g_ic->drain();
    g_ic->set_auto_drain(true);
    check(test, g_ic->was_rejected(pending), "not refused");
    expect(test, g_ic->reject_message(pending), "busy: the mail");
    CALL(test, upgrade_finish, "()", CONTROLLER);
    expect_sent(test, give_back(test, 1, k_t), k_t);
    // One that was dealt with, too: a snapshot may take it back
    CALL(test, dev_hold, "(600)", CONTROLLER);
    TRAPS(test, return_cycles, return_args(1, k_t), PAYER, "busy: the mail");
    CALL(test, upgrade_finish, "()", CONTROLLER);
  }
  {
    const std::string test = "no cycles go back without a reading";
    begin(test);
    g_ic->expect_call(k_management, "canister_metrics",
                      MockIC::MockResponse::reject(5, "Only the controllers"));
    std::string reply = give_back(test, 1, k_t);
    expect_sent(test, reply, 0);
    expect(test, reply, "Only the controllers");
    tell();
    expect_sent(test, give_back(test, 1, k_t), 0);
    expect_sent(test, give_back(test, 2, k_t), k_t);
  }
  {
    const std::string test = "cycles that the network sends back";
    begin(test);
    expect_sent(test, give_back(test, 1, 2 * k_t), 2 * k_t);
    network_refuses();
    std::string reply = give_back(test, 2, 5 * k_t);
    expect_sent(test, reply, 0, 5 * k_t);
    expect(test, reply, "no such canister");
    // Only the one before it is left
    expect_number(test, reply, "returned", 2 * k_t);
    expect_number(test, reply, "cycles", 2 * k_t);
    check(test, count(reply, "cycles = ") == 1, reply);
    expect_number(test, reply, "balance", 18 * k_t + k_free);
    expect(test, CALL(test, admin_cycles, "()", CONTROLLER),
           "no such canister");
    network_takes();
    reply = give_back(test, 2, 5 * k_t);
    expect_sent(test, reply, 0);
    expect(test, reply, "no such canister");
    expect_sent(test, give_back(test, 3, 5 * k_t), 5 * k_t);
    later();
    expect_came_in(test, report(test, 0), 0);
  }
  {
    const std::string test = "a transfer that cannot begin";
    begin(test);
    g_ic->set_auto_drain(false);
    start_return("one", 1, 5 * k_t);
    for (int i = 0; i < 3; ++i)
      g_ic->drain_one();
    g_ic->set_next_call_perform_rc(2);
    g_ic->drain();
    g_ic->set_auto_drain(true);
    std::string reply = give_back(test, 1, 5 * k_t);
    expect_sent(test, reply, 0);
    expect_number(test, reply, "returned", 0);
    expect_number(test, reply, "balance", 20 * k_t + k_free);
    expect_sent(test, give_back(test, 2, 5 * k_t), 5 * k_t);
  }
  for (const std::string key : {"cycles_count", "cycles_returns",
                                "cycles_last_return", "cycles_status"}) {
    const std::string test = key + " that cannot be stored: no cycles go";
    begin(test);
    refuse_to_store(test, key);
    std::string reply = give_back(test, 1, k_t);
    expect_sent(test, reply, 0);
    expect(test, reply, "could not store the ");
    expect_number(test, reply, "returned", 0);
    check(test, count(reply, "cycles = ") == 0, reply);
    store_again(test);
    expect_sent(test, give_back(test, 2, k_t), k_t);
  }
  {
    const std::string test = "another payer while the network is read";
    begin(test);
    g_ic->set_auto_drain(false);
    const MockIC::CallHandle pending = start_return("pending", 9, 5 * k_t);
    set_payer_to(test, USER_B);
    g_ic->drain();
    g_ic->set_auto_drain(true);
    check(test, g_ic->was_rejected(pending), "not refused");
    expect(test, g_ic->reject_message(pending), "has another payer since");
    // Nothing went, it is under way no more, and the new one has numbers of its
    // own
    std::string reply = give_back(test, 1, k_t, USER_B);
    expect_sent(test, reply, k_t);
    expect_number(test, reply, "returned", k_t);
    TRAPS(test, return_cycles, return_args(10, k_t), PAYER,
          "only the canister that pays for this deployment");
  }
  {
    // It goes on with the count, so what came back is not left in it
    const std::string test = "another payer while cycles come back";
    begin(test);
    network_refuses();
    g_ic->set_auto_drain(false);
    start_return("pending", 9, 5 * k_t);
    for (int i = 0; i < 4; ++i)
      g_ic->drain_one();
    set_payer_to(test, USER_B);
    g_ic->drain();
    g_ic->set_auto_drain(true);
    network_takes();
    const std::string reply = give_back(test, 1, k_t, USER_B);
    expect_sent(test, reply, k_t);
    expect_number(test, reply, "returned", k_t);
    expect_came_in(test, reply, 0);
  }
  // The new count waits for no return of the one before, and the answer to that
  // one changes nothing in it, whether it comes later or first
  for (const bool at_once : {true, false}) {
    const std::string test = "a new count while cycles come back, " +
                             std::string(at_once ? "at once" : "after them");
    begin(test);
    network_refuses();
    g_ic->set_auto_drain(false);
    start_return("pending", 9, 5 * k_t);
    // Two readings, and the network has refused the transfer
    for (int i = 0; i < 5; ++i)
      g_ic->drain_one();
    network_takes();
    // As after the first report of the new count
    const std::string counted = line_of(0, 0, 0, 20 * k_t);
    restart(test);
    check(test, db::set_setting("cycles_count", counted), "not stored");
    if (!at_once) g_ic->drain();
    start_return("new", 1, 2 * k_t);
    g_ic->drain();
    g_ic->set_auto_drain(true);
    const std::string reply = give_back(test, 1, 2 * k_t);
    expect_sent(test, reply, 2 * k_t, 0);
    expect_number(test, reply, "returned", 2 * k_t);
    check(test, count(reply, "cycles = ") == 1, reply);
  }
  {
    const std::string test = "a snapshot that does not know of a return";
    begin(test);
    const std::string before = db::setting("cycles_count");
    expect_sent(test, give_back(test, 1, 5 * k_t), 5 * k_t);
    deposit(3 * k_t);
    check(test,
          db::set_setting("cycles_count", before) &&
              db::set_setting("cycles_returns", "") &&
              db::set_setting("cycles_last_return", ""),
          "not stored");
    const std::string told = "opt " + IC_API::to_string_128(5 * k_t);
    std::string reply =
        CALL(test, add_cycles, report_args(0, "null", told), PAYER);
    expect_number(test, reply, "returned", 5 * k_t);
    expect_came_in(test, reply, 3 * k_t);
    // The higher number counts
    for (const std::string less : {"null", "opt 1"}) {
      reply = CALL(test, add_cycles, report_args(0, "null", less), PAYER);
      expect_number(test, reply, "returned", 5 * k_t);
      expect_came_in(test, reply, 3 * k_t);
    }
    TRAPS(test, add_cycles,
          report_args(0, "null", "opt " + IC_API::to_string_128(k_t * k_t + 1)),
          PAYER, "the total is too large");
  }
  {
    const std::string test = "what came in stays in the sum after a return";
    begin(test);
    deposit(5 * k_t);
    later();
    expect_came_in(test, report(test, 0), 5 * k_t);
    expect_sent(test, give_back(test, 1, k_t), k_t);
    expect_stays(test, 0, 5 * k_t);
  }
  {
    // Its numbers are from before this count, and are no part of it
    const std::string test = "a payer that was there before";
    begin(test);
    restart(test);
    TRAPS(test, return_cycles, return_args(1, k_t), PAYER,
          "no report could count the cycles yet");
    const std::string args =
        report_args(10 * k_t, "null", "opt " + IC_API::to_string_128(5 * k_t));
    expect_came_in(test, CALL(test, add_cycles, args, PAYER), 0);
    const std::string reply = give_back(test, 1, k_t);
    expect_sent(test, reply, k_t);
    expect_number(test, reply, "returned", 6 * k_t);
    expect_stays(test, 10 * k_t, 0);
    deposit(k_free + k_t);
    expect_stays(test, 10 * k_t, k_t);
  }
  {
    const std::string test = "cycles that went back are not used";
    begin(test);
    g_more_outcalls = 0;
    std::string reply;
    for (int day = 0; day < 10; ++day) {
      use(k_t / 2);
      later(24 * k_hour_ns);
      reply = report(test, 0);
    }
    expect_equal(test, field(reply, "days_left"), "23");
    // 10.16T above the reserve are left: 20 days, and a week less
    reply = give_back(test, 1, 5 * k_t);
    expect_number(test, reply, "per_day", k_t / 2);
    expect_equal(test, field(reply, "days_left"), "13");
  }
}

void test_official() {
  {
    const std::string test = "official cycles are not counted as others";
    begin(test);
    check(test, pay(test, 10 * k_t, 10 * k_t) == 0, "not all were taken");
    for (Cycles total = 10; total < 40; total += 10) {
      later();
      expect_came_in(test, report(test, total * k_t), 0);
      expect_sent_on(test, 0);
      use(3 * k_t);
      check(test, pay(test, (total + 10) * k_t, 10 * k_t) == 0,
            "not all were taken");
    }
  }
  {
    const std::string test = "the same report again takes nothing";
    begin(test);
    check(test, pay(test, 10 * k_t, 10 * k_t) == 0, "not all were taken");
    check(test, pay(test, 10 * k_t, 10 * k_t) == 10 * k_t, "taken twice");
    check(test, pay(test, 11 * k_t, 10 * k_t) == 9 * k_t,
          "more than the total grew by");
  }
  {
    // As for a deployment that had stopped
    const std::string test = "cycles that were deposited first";
    begin(test);
    use(k_t);
    deposit(10 * k_t);
    later();
    expect_came_in(test, report(test, 10 * k_t), 0);
    later();
    expect_came_in(test, report(test, 10 * k_t), 0);
    expect_sent_on(test, 0);
  }
  {
    // The next report brings the total that a restored snapshot has not
    const std::string test = "a total that a snapshot took back";
    begin(test);
    const std::string before = db::setting("cycles_count");
    pay(test, 10 * k_t, 10 * k_t);
    later();
    report(test, 10 * k_t);
    check(test, db::set_setting("cycles_count", before), "not stored");
    later();
    expect_came_in(test, report(test, 10 * k_t), 0);
    expect_sent_on(test, 0);
  }
  {
    const std::string test = "a total that cannot be right";
    begin(test);
    pay(test, 10 * k_t, 10 * k_t);
    TRAPS(test, add_cycles, report_args(10 * k_t - 1), PAYER,
          "the total is lower than the one before");
    TRAPS(test, add_cycles, report_args(k_t * k_t + 1), PAYER,
          "the total is too large");
  }
  {
    const std::string test = "what a deployment has when it joins is the start";
    begin(test);
    deposit(5 * k_t);
    restart(test);
    expect_stays(test, 7 * k_t, 0);
  }
  {
    // The network was asked before it was used, and the balance read after
    const std::string test = "what is used during the first report";
    begin(test);
    restart(test);
    g_ic->set_auto_drain(false);
    start_report("first");
    g_ic->sub_cycles_balance(3 * k_t);
    // Which a payment that comes meanwhile must not hide
    g_ic->set_msg_cycles_available(10 * k_t);
    start_report("second", 10 * k_t);
    g_ic->set_msg_cycles_available(0);
    g_ic->drain();
    g_ic->set_auto_drain(true);
    g_used += 3 * k_t;
    tell();
    expect_stays(test, 10 * k_t, 0);
  }
  {
    // Else it would look as if it came in, for good
    const std::string test = "a call that was open at the first report";
    begin(test);
    restart(test);
    g_ic->sub_cycles_balance(k_t / 5);
    report(test, 0);
    deposit(k_t / 5);
    later();
    expect_came_in(test, report(test, 0), 0);
  }
}

void test_what_cannot_be_read() {
  const std::string test = "a deployment that is no controller of itself";
  begin(test);
  deposit(5 * k_t);
  g_ic->expect_call(k_management, "canister_metrics",
                    MockIC::MockResponse::reject(5, "Only the controllers"));
  for (int i = 0; i < 3; ++i) {
    later();
    const std::string reply = report(test, k_t);
    expect(test, reply, "Only the controllers");
    // As the last one found it that could count
    expect_equal(test, field(reply, "came_in"), "0");
    expect_sent_on(test, 0);
  }
  // The total was kept meanwhile
  tell();
  expect_came_in(test, report(test, k_t), 4 * k_t);
}

const uint64_t k_day = 24 * k_hour_ns;

void test_time_left() {
  const std::string test = "how long the cycles last";
  begin(test);
  g_more_outcalls = 0;
  std::string reply = report(test, 0);
  expect(test, reply, "days_left = null");
  // Ten days of 0.5T: 15.25T are left, less a reserve of 0.09T
  for (int day = 0; day < 10; ++day) {
    use(k_t / 2);
    later(k_day);
    reply = report(test, 0);
  }
  // 30 days, and a week less
  expect_equal(test, field(reply, "days_left"), "23");
  // The last week counts when it used more: 1T a day, and 8.25T are left
  for (int day = 0; day < 7; ++day) {
    use(k_t);
    later(k_day);
    reply = report(test, 0);
  }
  expect_equal(test, field(reply, "per_day"), IC_API::to_string_128(k_t));
  expect_equal(test, field(reply, "days_left"), "1");
  // What came in another way counts too: 58.16T are left
  deposit(50 * k_t);
  later(k_hour_ns / 2);
  expect_equal(test, field(report(test, 0), "days_left"), "46");
  use(57 * k_t);
  later(k_hour_ns / 4);
  expect_equal(test, field(report(test, 0), "days_left"), "0");

  // The admins see the same, and nobody else sees any of it
  reply = CALL(test, admin_cycles, "()", CONTROLLER);
  expect_equal(test, field(reply, "days_left"), "0");
  TRAPS(test, admin_cycles, "()", USER_B, "admins only");
  // A report that cannot count leaves what the last one found
  g_ic->expect_call(k_management, "canister_metrics",
                    MockIC::MockResponse::reject(5, "no metrics"));
  reply = report(test, 0);
  expect(test, reply, "no metrics");
  expect_equal(test, field(reply, "came_in"), IC_API::to_string_128(50 * k_t));
  expect_equal(test, field(reply, "days_left"), "0");
  tell();
  set_payer_to(test, "");
  expect(test, CALL(test, admin_cycles, "()", CONTROLLER), "(null)");
}

void test_what_it_went_to() {
  const std::string test = "what the cycles went to";
  begin(test);
  // The network's price for a mail of 1 MB, without the work
  const Cycles price = 2'006'200'000;
  cycles::count_received(1'000'000, false);
  cycles::count_received(1'000'000, true);
  later(k_day);
  std::string reply = report(test, 0);
  const auto number = [&](const std::string &name) {
    return *IC_API::string_to_int128_t(field(reply, name));
  };
  const auto near = [&](const std::string &name, Cycles wanted) {
    const auto n = static_cast<Cycles>(number(name));
    check(test, n >= wanted && n < wanted + wanted / 5,
          name + " is " + IC_API::to_string_128(n));
  };
  expect_equal(test, field(reply, "received"), "1");
  near("receiving", price);
  near("sending", price);
  // The day's reading is 22 hours old, so it goes by the one before it
  cycles::count_received(1'000'000, false);
  later(22 * k_hour_ns);
  reply = report(test, 0);
  near("receiving", 2 * price);
  near("receiving_last_day", 2 * price * 24 / 47);
}

void test_a_change_meanwhile() {
  const std::string test = "another payer while the network is read";
  begin(test);
  g_ic->set_auto_drain(false);
  const MockIC::CallHandle pending = start_report("pending");
  restart(test);
  g_ic->drain();
  g_ic->set_auto_drain(true);
  // An error would make the payer send its cycles again
  check(test, g_ic->call_done(pending) && !g_ic->was_rejected(pending),
        "the report failed");
}

void test_a_quiet_week() {
  const std::string test = "a quiet week after a busy day";
  begin(test);
  g_more_outcalls = 0;
  use(10 * k_t);
  // One hour says nothing about a day
  std::string reply = report(test, 0);
  expect(test, reply, "days_left = null");
  for (int day = 0; day < 9; ++day) {
    later(k_day);
    reply = report(test, 0);
  }
  // Over the 217 hours since the first report
  expect_equal(test, field(reply, "per_day"),
               IC_API::to_string_128(10 * k_t * 24 / 217));
}

void has(const std::string &canister, Cycles balance, Cycles frozen) {
  CandidTypeRecord r;
  r.append("balance", nat(balance));
  r.append("liquid", nat(balance - frozen));
  g_ic->expect_call(canister, "cycles", MockIC::MockResponse::reply(hex(r)));
}

void test_older_numbers_come_last() {
  const std::string test = "the network's older numbers come last";
  check(test, cycles::forget_use(), "not stored");
  const uint64_t now = IC_API::time();
  check(test, cycles::keep_reading(now, 110, 11).has_value(), "not stored");
  check(test, cycles::keep_reading(now + 1, 100, 10).has_value(), "not stored");
  const cycles::Used used = cycles::use(0);
  expect_equal(test, IC_API::to_string_128(used.total), "0");
  expect_equal(test, IC_API::to_string_128(used.storage), "0");
  check(test, cycles::forget_use(), "not stored");
}

void test_the_other_canisters() {
  const std::string webmail = "rrkah-fqaaa-aaaaa-aaaaq-cai";
  const std::string domain = "ryjl3-tyaaa-aaaaa-aaaba-cai";
  // Known after the first report, which would ask it already
  const auto begin_with = [&](const std::string &test) {
    check(test, db::set_setting("webmail", ""), "not stored");
    begin(test);
    check(test, db::set_setting("webmail", webmail), "not stored");
  };
  {
    const std::string test = "the webmail gets cycles, with a limit";
    begin_with(test);
    // Enough: twice 0.2T, and 1.25T
    has(webmail, k_t * 165 / 100, k_t / 5);
    later(k_day);
    expect_came_in(test, report(test, 0), 0);
    expect_sent_on(test, 0);
    // To three times 0.2T, and 1.5T
    has(webmail, k_t * 3 / 2, k_t / 5);
    later(k_day);
    std::string reply = report(test, 0);
    expect_sent_on(test, k_t * 6 / 10);
    expect_came_in(test, reply, 0);
    expect_equal(test, field(reply, "amount"),
                 IC_API::to_string_128(k_t * 6 / 10));
    // Only 0.4T are left of its 1T for 30 days
    later(k_day);
    reply = report(test, 0);
    expect_sent_on(test, k_t * 4 / 10);
    for (int day = 0; day < 3; ++day) {
      later(k_day);
      expect_came_in(test, report(test, 0), 0);
      expect_sent_on(test, 0);
    }
    later(27 * k_day);
    expect_came_in(test, report(test, 0), 0);
    expect_sent_on(test, k_t * 6 / 10);
  }
  {
    // A forecast from 1T a day would warn for no reason
    const std::string test = "what the webmail gets counts over 30 days";
    begin_with(test);
    g_more_outcalls = 0;
    has(webmail, k_t, k_t / 5);
    use(k_t / 50);
    later(k_day);
    const std::string reply = report(test, 0);
    expect_sent_on(test, k_t);
    // The first reading is 25 hours old
    expect_equal(test, field(reply, "per_day"),
                 IC_API::to_string_128(k_t / 50 * 24 / 25 + k_t / 30));
    expect_equal(test, field(reply, "days_left"), "291");
  }
  {
    const std::string test = "a webmail that ran out of cycles";
    begin_with(test);
    g_ic->expect_call(webmail, "cycles",
                      MockIC::MockResponse::reject(2, "out of cycles"));
    later(k_day);
    expect_came_in(test, report(test, 0), 0);
    expect_sent_on(test, k_t);
  }
  {
    // It may have enough, and then would miss its share when it runs low
    const std::string test = "a webmail that cannot be reached";
    begin_with(test);
    g_ic->expect_call(webmail, "cycles",
                      MockIC::MockResponse::reject(2, "the queue is full"));
    later(k_day);
    expect_came_in(test, report(test, 0), 0);
    expect_sent_on(test, 0);
  }
  {
    const std::string test = "a report that ends after a newer one";
    begin_with(test);
    has(webmail, 10 * k_t, k_t / 5);
    later(k_day);
    g_ic->set_auto_drain(false);
    start_report("older");
    start_report("newer");
    // The older one has seen nothing come in, and now asks the webmail
    for (int i = 0; i < 7; ++i)
      g_ic->drain_one();
    deposit(5 * k_t);
    g_ic->drain();
    g_ic->set_auto_drain(true);
    expect_equal(test,
                 field(CALL(test, admin_cycles, "()", CONTROLLER), "came_in"),
                 IC_API::to_string_128(5 * k_t));
  }
  for (const std::string key : {"cycles_status", "cycles_days"}) {
    const std::string test = key + " that cannot be stored";
    begin_with(test);
    has(webmail, k_t, k_t / 5);
    later(k_day);
    refuse_to_store(test, key);
    expect(test, report(test, 0), "could not store the ");
    expect_sent_on(test, 0);
    store_again(test);
  }
  {
    // Of its own it has 1.25T, too little to give any
    const std::string test = "cycles that came in are there for the webmail";
    begin_with(test);
    use(19 * k_t);
    deposit(5 * k_t);
    has(webmail, k_t, k_t / 5);
    later(k_day);
    expect_came_in(test, report(test, 0), 5 * k_t);
    expect_sent_on(test, k_t);
  }
  {
    const std::string test = "a return leaves the day's top-up to the report";
    begin_with(test);
    has(webmail, k_t, k_t / 5);
    later(k_day);
    expect_sent(test, give_back(test, 1, 2 * k_t), 2 * k_t);
    report(test, 0);
    expect_sent_on(test, k_t);
  }
  {
    const std::string test = "cycles that are used while the webmail is asked";
    begin_with(test);
    use(15 * k_t);
    has(webmail, k_t, k_t / 5);
    later(k_day);
    g_ic->set_auto_drain(false);
    start_report("the only one");
    for (int i = 0; i < 4; ++i)
      g_ic->drain_one();
    // 5.25T were enough, 1.25T are not
    use(4 * k_t);
    g_ic->drain();
    g_ic->set_auto_drain(true);
    expect_sent_on(test, 0);
  }
  {
    // A third of the 3.05T that are left, without the 0.09T of the reserve
    const std::string test = "the reserve comes before the webmail";
    begin_with(test);
    use(17 * k_t + k_t / 5);
    has(webmail, k_t, k_t / 5);
    later(k_day);
    report(test, 0);
    expect_sent_on(test, k_t * 296 / 300);
  }
  {
    // Two thirds of the reserve and 1.25T: 1.31T of the 1.6T that are left
    const std::string test = "this canister can still be upgraded itself";
    begin_with(test);
    use(18 * k_t + k_t * 65 / 100);
    has(webmail, k_t, k_t / 5);
    later(k_day);
    report(test, 0);
    expect_sent_on(test, k_t * 29 / 100);
  }
  {
    // A reserve of 4.5T, and 10.25T of its own
    const std::string test = "a deployment with much mail gives cycles too";
    begin_with(test);
    const Cycles idle = g_idle;
    g_idle = k_t / 20;
    use(10 * k_t);
    has(webmail, k_t, k_t / 5);
    later(k_day);
    report(test, 0);
    expect_sent_on(test, k_t);
    g_idle = idle;
    tell();
  }
  {
    // 1T of the 3.75T, and then a third of what is above the reserve
    const std::string test =
        "the second canister gets what the first one leaves";
    begin_with(test);
    use(16 * k_t + k_t / 2);
    has(webmail, k_t, k_t / 5);
    check(test, db::set_setting("domain_canister", domain), "not stored");
    has(domain, k_t, k_t / 5);
    later(k_day);
    expect_came_in(test, report(test, 0), 0);
    expect_sent_on(test, k_t * 266 / 300);
    check(test, db::set_setting("domain_canister", ""), "not stored");
  }
  {
    const std::string test =
        "the second canister gets what the first one could "
        "not take";
    begin_with(test);
    use(16 * k_t + k_t / 2);
    has(webmail, k_t, k_t / 5);
    check(test, db::set_setting("domain_canister", domain), "not stored");
    has(domain, k_t, k_t / 5);
    network_refuses();
    later(k_day);
    g_ic->set_auto_drain(false);
    start_report("one");
    // Two readings, the webmail's balance and the transfer to it
    for (int i = 0; i < 7; ++i)
      g_ic->drain_one();
    network_takes();
    g_ic->drain();
    g_ic->set_auto_drain(true);
    const std::string reply = CALL(test, admin_cycles, "()", CONTROLLER);
    expect(test, reply, domain);
    expect_not(test, reply, webmail);
    expect_equal(test, field(reply, "amount"), IC_API::to_string_128(k_t));
    check(test, db::set_setting("domain_canister", ""), "not stored");
  }
  {
    const std::string test = "a webmail that answers nonsense";
    begin_with(test);
    g_ic->expect_call(webmail, "cycles",
                      MockIC::MockResponse::reply("4449444c0000"));
    later(k_day);
    expect_came_in(test, report(test, 0), 0);
    expect_sent_on(test, 0);
    has(webmail, k_t, k_t / 5);
  }
  {
    const std::string test = "the webmail is asked once a day";
    begin_with(test);
    has(webmail, k_t, k_t / 5);
    later();
    report(test, 0);
    expect_sent_on(test, 0);
    later(k_day);
    report(test, 0);
    expect_sent_on(test, k_t);
    // Which hides nothing that comes in later
    deposit(5 * k_t);
    later();
    expect_came_in(test, report(test, 0), 5 * k_t);
  }
  {
    const std::string test = "this canister keeps enough for itself";
    begin_with(test);
    use(k_t * 1885 / 100); // 1.4T are left, of which it keeps 1.31T
    later(k_day);
    report(test, 0);
    expect_sent_on(test, 0);
  }
  {
    const std::string test = "cycles for the webmail that come back";
    begin_with(test);
    network_refuses();
    later(k_day);
    const std::string reply = report(test, 0);
    expect(test, reply, "given = vec {}");
    expect_equal(test, field(reply, "balance"),
                 IC_API::to_string_128(20 * k_t + k_free));
    network_takes();
    later();
    expect_came_in(test, report(test, 0), 0);
  }
  {
    const std::string test = "a webmail that has no such method";
    begin_with(test);
    g_ic->expect_call(webmail, "cycles",
                      MockIC::MockResponse::reject(5, "no such method"));
    later(k_day);
    expect_came_in(test, report(test, 0), 0);
    expect_sent_on(test, 0);
  }
  check("the webmail goes", db::set_setting("webmail", ""), "not stored");
}

void test_what_to_tell_the_admins() {
  const std::string test = "what the payer can tell the admins";
  const std::string admin = "(principal \"rrkah-fqaaa-aaaaa-aaaaq-cai\")";
  begin(test);
  expect(test, report(test, 0), "dns_wrong_since_ns = null");
  check(test, db::set_setting("names_wrong_since_ns", "5 MX records"),
        "not stored");
  CALL(test, admin_add_admin, admin, CONTROLLER);
  CALL(test, admin_create_mailbox,
       "(record { local = \"told\"; quota_bytes = null; first_member = opt " +
           admin.substr(1, admin.size() - 2) + " })",
       CONTROLLER);
  const std::string reply = report(test, 0);
  expect(test, reply, "dns_wrong_since_ns = opt (5 : nat64)");
  expect(test, reply, "\"told@");
  CALL(test, admin_remove_admin, admin, CONTROLLER);
  CALL(test, admin_set_disabled, "(\"told\", true)", CONTROLLER);
  CALL(test, admin_purge, "(\"told\")", CONTROLLER);
  check(test, db::set_setting("names_wrong_since_ns", ""), "not stored");
}

void test_the_address() {
  const std::string test = "the address of the top-up page";
  begin(test);
  for (const std::string &url :
       {"http://pay.example/x", "javascript:alert(1)", "https://pay.example/ x",
        "https://pay.example/<b>"})
    TRAPS(test, add_cycles, report_args(0, "opt \"" + url + "\""), PAYER,
          "top_up_url is no https:// address");
  CALL(test, add_cycles, report_args(0, "opt \"https://pay.example/x?c=1\""),
       PAYER);
  report(test, 0);
  expect_equal(test, db::setting("top_up_url"), "https://pay.example/x?c=1");
  CALL(test, add_cycles, report_args(0, "opt \"\""), PAYER);
  check(test, db::setting("top_up_url").empty(), "still there");
}

} // namespace

void test_cycles(MockIC &mock_ic) {
  g_ic = &mock_ic;
  const Cycles balance = mock_ic.get_canister_self_cycle_balance();
  test_who_may();
  test_what_came_in();
  test_returns();
  test_official();
  test_what_cannot_be_read();
  test_the_address();
  test_what_to_tell_the_admins();
  test_time_left();
  test_a_quiet_week();
  test_what_it_went_to();
  test_a_change_meanwhile();
  test_the_other_canisters();
  test_older_numbers_come_last();
  set_payer_to("the payer goes", "");
  check("the payer goes", db::set_setting("managed", ""), "not stored");
  mock_ic.sub_cycles_balance(mock_ic.get_canister_self_cycle_balance());
  mock_ic.add_cycles_balance(balance);
  mock_ic.clear_expected_calls();
  ic0mock_clear_time_override();
}
