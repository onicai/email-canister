#include "cycles.h"

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

#include "api.h"
#include "candid_decoder.h"
#include "candid_type_graph.h"
#include "candid_value.h"
#include "cycles_use.h"
#include "db.h"
#include "domain_names.h"
#include "hold.h"
#include "ic_api.h"
#include "ic_async.h"
#include "lines.h"
#include "owner.h"
#include "reminder_store.h"
#include "setup.h"

namespace {

using cycles::Cycles;
using cycles::Used;

const Cycles k_trillion = 1'000'000'000'000;
// Less than this waits, and adds up. Far above what calls that are still open
// and rounding can make of it.
const Cycles k_least = k_trillion / 10;
// No real total comes near it, and sums of a few such fit in 128 bits
const Cycles k_most = k_trillion * k_trillion;
const Cycles k_day_s = 86'400;
const Cycles k_reserve_s = 90 * k_day_s;
const size_t k_max_url = 500;
const size_t k_kept_penalties = 20;
const size_t k_max_problem = 300;

// Between the two reports that see an excess: one alone could come between the
// payer's own cycles and the total that tells of them
uint64_t g_apart_ns = 3'600'000'000'000;

const char *const k_payer = "payer";
const char *const k_excess_to = "excess_to";
const char *const k_count = "cycles_count";
const char *const k_penalties = "cycles_penalties";
const char *const k_url = "top_up_url";
const char *const k_given = "cycles_given";
const char *const k_status = "cycles_status";
const char *const k_problem = "cycles_problem";

// The webmail and the domain canister get cycles from here, once a day. A
// canister that has less than k_low above twice what it has to keep gets
// k_full above three times that. An upgrade needs 1T above twice it.
const Cycles k_low = k_trillion * 5 / 4;
const Cycles k_full = k_trillion * 3 / 2;
// The most for each of them in k_given_ns, so that a fault there cannot drain
// this canister
const Cycles k_most_given = k_trillion;
const uint64_t k_given_ns = cycles::k_month_ns;

// What the excess is worked out from. Stored as one text, so that a part of it
// can never be missing.
struct Count {
  Cycles total = 0; // what the payer says it sent, in all
  // What there was without it at the first reading, none until then. What stays
  // of an excess is added.
  std::optional<__int128_t> start;
  Cycles given = 0; // to the webmail and the domain canister since: use, too
};

Count read_count() {
  const auto n = numbers_of(db::setting(k_count));
  Count out;
  if (!n.empty()) out.total = static_cast<Cycles>(n[0]);
  if (n.size() > 1) out.start = n[1];
  if (n.size() > 2) out.given = static_cast<Cycles>(n[2]);
  return out;
}

bool keep_count(const Count &c) {
  return db::set_setting(k_count, c.start ? line_of(c.total, *c.start, c.given)
                                          : line_of(c.total));
}

struct Penalty {
  uint64_t at_ns = 0;
  Cycles came_in = 0;
  Cycles taken = 0;

  __int128_t stays() const { return static_cast<__int128_t>(came_in - taken); }
};

// The oldest first
std::vector<Penalty> read_penalties() {
  std::vector<Penalty> out;
  for (const std::string &line : split_lines(db::setting(k_penalties))) {
    const auto n = numbers_of(line);
    if (n.size() == 3)
      out.push_back({static_cast<uint64_t>(n[0]), static_cast<Cycles>(n[1]),
                     static_cast<Cycles>(n[2])});
  }
  return out;
}

bool keep_penalties(std::vector<Penalty> all) {
  if (all.size() > k_kept_penalties)
    all.erase(all.begin(), all.end() - k_kept_penalties);
  std::vector<std::string> lines;
  for (const Penalty &p : all)
    lines.push_back(line_of(p.at_ns, p.came_in, p.taken));
  return db::set_setting(k_penalties, join_lines(lines));
}

// Cycles that went to the webmail or the domain canister
struct Given {
  uint64_t at_ns = 0;
  Cycles amount = 0;
  std::string canister;
};

// Those of the last k_given_ns, the oldest first
std::vector<Given> read_given() {
  std::vector<Given> out;
  const uint64_t now = IC_API::time();
  for (const std::string &line : split_lines(db::setting(k_given))) {
    const size_t space = line.find(' ');
    if (space == std::string::npos) continue;
    const auto n = numbers_of(line.substr(space));
    if (n.size() == 2 && now - static_cast<uint64_t>(n[0]) < k_given_ns)
      out.push_back({static_cast<uint64_t>(n[0]), static_cast<Cycles>(n[1]),
                     line.substr(0, space)});
  }
  return out;
}

// The sum of the last k_given_ns
Cycles given_lately() {
  Cycles sum = 0;
  for (const Given &g : read_given())
    sum += g.amount;
  return sum;
}

// What the webmail or the domain canister says it has
struct Has {
  Cycles balance = 0;
  Cycles liquid = 0; // what it can use, down to its freezing threshold
};

// None when it cannot be read: a wrong answer must not stop the report
std::optional<Has> read_has(const VecBytes &reply) {
  const auto id = CandidTypeGraph::idl_hash;
  const int nat = CandidTypeGraph::prim(CandidKind::Nat);
  CandidTypeGraph graph;
  const std::vector<int> args{
      graph.record({{id("balance"), nat}, {id("liquid"), nat}})};
  std::vector<CandidValue> values;
  std::string error;
  const std::vector<uint8_t> &bytes = reply.vec_uint8_t();
  Has out;
  if (!CandidDecoder::decode(bytes.data(), bytes.size(), graph, args, values,
                             error) ||
      !values[0].field(id("balance"))->n.to_u128(out.balance) ||
      !values[0].field(id("liquid"))->n.to_u128(out.liquid) ||
      out.balance > k_most || out.liquid > out.balance)
    return std::nullopt;
  return out;
}

// total: of all that was given
bool keep_given(const std::vector<Given> &all, Cycles total) {
  Count count = read_count();
  count.given = total;
  std::vector<std::string> lines;
  for (const Given &g : all)
    lines.push_back(g.canister + " " + line_of(g.at_ns, g.amount));
  db::Transaction write(db::control());
  return write && keep_count(count) &&
         db::set_setting(k_given, join_lines(lines)) && write.commit();
}

// What the last report that could count found
struct Status {
  uint64_t at_ns = 0; // 0: there was none
  std::optional<Cycles> excess;
  Cycles reserve = 0;
  Cycles idle_day = 0;
};

bool keep_status(const Status &s, const std::string &problem) {
  return db::set_setting(
             k_status,
             line_of(s.at_ns,
                     s.excess ? static_cast<__int128_t>(*s.excess) : -1,
                     s.reserve, s.idle_day)) &&
         db::set_setting(k_problem, problem);
}

Status read_status() {
  const auto n = numbers_of(db::setting(k_status));
  Status s;
  if (n.size() != 4) return s;
  s.at_ns = static_cast<uint64_t>(n[0]);
  if (n[1] >= 0) s.excess = static_cast<Cycles>(n[1]);
  s.reserve = static_cast<Cycles>(n[2]);
  s.idle_day = static_cast<Cycles>(n[3]);
  return s;
}

// What the last report found, for the next one. On the heap: after an upgrade
// it takes two reports again.
struct Seen {
  uint64_t at_ns = 0; // 0: none yet
  Cycles excess = 0;
};
Seen g_seen;
// What the last report found without the excess, less what was given since. What
// comes in after it is in no report yet, and may be an excess.
Cycles g_own = 0;
// Another one when the count was given up, for a call that is still under way
uint64_t g_epoch = 0;

bool forget() {
  ++g_epoch;
  g_seen = {};
  for (const char *key :
       {k_count, k_penalties, k_url, k_given, k_status, k_problem})
    if (!db::set_setting(key, "")) return false;
  return cycles::forget_use();
}

struct Reading {
  std::string problem; // why there is none
  Cycles used = 0;
  Cycles https = 0; // more that was used, for HTTPS outcalls
  Cycles storage = 0;
  Cycles reserved = 0;
  Cycles idle_day = 0; // what a day costs without any use
  Cycles reserve = 0;  // of the balance: what 90 such days cost
};

// Before the balance is read: what is used meanwhile then makes the excess
// smaller, and what comes in is really there
IC_Task<Reading> read_network(std::string self) {
  Reading out;
  if (IC_API::cost_create_canister() == 0) {
    out.problem = "cycles cost nothing on this subnet, so they do not count";
    co_return out;
  }
  auto metrics =
      co_await IC_Management::canister_metrics(CandidTypePrincipal{self});
  if (!metrics) {
    out.problem = clip(metrics.error().to_string(), k_max_problem);
    co_return out;
  }
  auto status =
      co_await IC_Management::canister_status(CandidTypePrincipal{self});
  if (!status) {
    out.problem = clip(status.error().to_string(), k_max_problem);
    co_return out;
  }
  // Without the HTTPS outcalls, of which the network may count more than it
  // charged: the excess must never be too large
  const IC_CyclesConsumed &c = metrics->cycles_consumed;
  out.used = c.memory + c.compute_allocation + c.ingress_induction +
             c.instructions + c.request_and_response_transmission +
             c.uninstall + c.canister_creation + c.burned_cycles;
  out.https = c.http_outcalls;
  out.storage = c.memory;
  out.reserved = status->reserved_cycles;
  out.idle_day = status->idle_cycles_burned_per_day;
  out.reserve = out.idle_day *
                std::max(status->freezing_threshold, k_reserve_s) / k_day_s;
  co_return out;
}

// The balance without what the payer sent
__int128_t own_balance(IC_API &ic_api, const Count &count) {
  return static_cast<__int128_t>(ic_api.get_canister_self_cycle_balance()) -
         static_cast<__int128_t>(count.total);
}

// What came in another way and was not dealt with yet; none when the start of
// the count could not be stored. The first reading is the start. before and
// now: own_balance before the reading and after it.
std::optional<Cycles> excess_of(Count &count, const Reading &reading,
                                __int128_t before, __int128_t now) {
  const auto used =
      static_cast<__int128_t>(reading.reserved + reading.used + count.given);
  if (!count.start) {
    // What was used while the network was read is in neither number, and would
    // look like an excess for good. So the start takes the higher balance.
    // Calls that are open at this moment hold cycles, which come back when
    // they end and would look like an excess too. So as much as several of them
    // can hold, which like all prices goes by the size of the subnet, is let
    // through once.
    count.start = std::max(before, now) + used +
                  static_cast<__int128_t>(IC_API::cost_create_canister() / 2);
    if (!keep_count(count)) return std::nullopt;
  }
  const __int128_t excess = now + used - *count.start;
  return excess > 0 ? static_cast<Cycles>(excess) : 0;
}

// How much of the excess to deal with now: what two reports, far enough apart,
// both saw
Cycles due(Cycles excess) {
  const uint64_t now = IC_API::time();
  const Seen before = g_seen;
  if (before.at_ns != 0 && now - before.at_ns < g_apart_ns) {
    g_seen.excess = std::min(before.excess, excess);
    return 0;
  }
  g_seen = {now, excess};
  return before.at_ns == 0 ? 0 : std::min(before.excess, excess);
}

// Writes down that it goes, before it does: a failure on the way then never
// takes it twice. None when nothing is due.
std::optional<Penalty> begin_taking(Count count, Cycles amount, Cycles balance,
                                    Cycles reserve) {
  // The call itself is paid from what stays
  const Cycles keep = reserve + k_least;
  if (balance <= keep) return std::nullopt;
  amount = std::min(amount, (balance - keep) / 9 * 10);
  if (amount < k_least) return std::nullopt;
  const Penalty penalty{IC_API::time(), amount, amount / 10 * 9};
  *count.start += penalty.stays();
  std::vector<Penalty> all = read_penalties();
  all.push_back(penalty);
  db::Transaction write(db::control());
  if (!write || !keep_count(count) || !keep_penalties(all) || !write.commit())
    return std::nullopt;
  g_seen.excess -= amount;
  return penalty;
}

// The network sent the cycles back, as the receiver is gone. They wait for two
// reports again, as there may be a new receiver by now, which has seen neither.
void undo(const Penalty &penalty, const std::string &problem) {
  g_seen = {};
  Count count = read_count();
  if (!count.start) return;
  *count.start -= penalty.stays();
  g_own -= std::min<Cycles>(g_own, penalty.stays());
  std::vector<Penalty> all = read_penalties();
  std::erase_if(all,
                [&](const Penalty &p) { return p.at_ns == penalty.at_ns; });
  db::Transaction write(db::control());
  Status status = read_status();
  // One from before could not be replaced, and has these cycles still
  if (status.excess && status.at_ns >= penalty.at_ns)
    *status.excess += penalty.came_in;
  if (write && keep_count(count) && keep_penalties(all) &&
      keep_status(status, problem))
    write.commit();
}

// Brings the webmail or the domain canister up to what it needs. It is only
// asked how much it has: one that does not answer, as a webmail of an earlier
// release, is left alone. But one that has no cycles left to answer with gets
// what it may.
IC_Task<void> top_up(IC_API &ic_api, std::string canister, uint64_t epoch) {
  IC_CallResult<IC_CallReply> reply =
      co_await IC_Call::bounded_wait(CandidTypePrincipal{canister}, "cycles");
  if (epoch != g_epoch || hold::active()) co_return;
  std::vector<Given> all = read_given();
  Cycles before = 0;
  for (const Given &g : all)
    if (g.canister == canister) before += g.amount;
  Cycles amount = before < k_most_given ? k_most_given - before : 0;
  if (reply) {
    const std::optional<Has> has = read_has(reply->bytes);
    if (!has) co_return;
    const Cycles frozen = has->balance - has->liquid;
    if (has->balance >= 2 * frozen + k_low) co_return;
    amount = std::min(amount, 3 * frozen + k_full - has->balance);
  } else if (reply.error().reject_message.find("out of cycles") ==
             std::string::npos) {
    co_return;
  }
  // This canister goes first: it gives a third of what is above its own reserve
  // at most, also after what it used since the report. And it keeps enough for
  // an upgrade of its own, as the manager counts it: twice what 30 days cost,
  // which is a third of the reserve at most.
  const Cycles own = std::min(g_own, ic_api.get_canister_self_cycle_balance());
  const Cycles reserve = read_status().reserve;
  const Cycles keep = std::max(reserve, 2 * reserve / 3 + k_low);
  if (own <= keep) co_return;
  amount = std::min({amount, (own - reserve) / 3, own - keep});
  if (amount < k_least) co_return;
  const Given given{IC_API::time(), amount, canister};
  all.push_back(given);
  if (!keep_given(all, read_count().given + amount)) co_return;
  g_own -= amount;
  IC_CallResult<void> sent = co_await IC_Management::deposit_cycles(
      CandidTypePrincipal{canister}, amount);
  if (sent || epoch != g_epoch) co_return;
  // The network sent them back
  g_own += amount;
  all = read_given();
  std::erase_if(all, [&](const Given &g) {
    return g.at_ns == given.at_ns && g.canister == canister;
  });
  keep_given(all, read_count().given - amount);
}

// A link that a page can show: https, printable and without quotes or spaces
bool valid_url(const std::string &url) {
  return url.size() <= k_max_url && url.starts_with("https://") &&
         std::all_of(url.begin(), url.end(), [](unsigned char c) {
           return c > ' ' && c < 0x7f && c != '"' && c != '\'' && c != '<' &&
                  c != '>' && c != '\\';
         });
}

void require_payer(IC_API &ic_api) {
  const std::string payer = db::setting(k_payer);
  if (payer.empty() || !setup::managed() ||
      ic_api.get_caller().get_text() != payer)
    IC_API::trap("only the canister that pays for this deployment");
}

CandidTypeRecord record(const Penalty &p) {
  CandidTypeRecord r;
  r.append("at_ns", CandidTypeNat64{p.at_ns});
  r.append("came_in", CandidTypeNat{p.came_in});
  r.append("taken", CandidTypeNat{p.taken});
  return r;
}

CandidTypeRecord record(const Given &g) {
  CandidTypeRecord r;
  r.append("at_ns", CandidTypeNat64{g.at_ns});
  r.append("canister", CandidTypePrincipal{g.canister});
  r.append("amount", CandidTypeNat{g.amount});
  return r;
}

CandidTypeRecord record(const Used &u) {
  const Cycles named = u.storage + u.receiving + u.sending;
  CandidTypeRecord r;
  r.append("since_ns", CandidTypeNat64{u.since_ns});
  r.append("total", CandidTypeNat{u.total});
  r.append("storage", CandidTypeNat{u.storage});
  r.append("receiving", CandidTypeNat{u.receiving});
  r.append("sending", CandidTypeNat{u.sending});
  r.append("sending_fee", CandidTypeNat{Cycles{0}}); // no bridge asks for one
  r.append("other", CandidTypeNat{u.total > named ? u.total - named : 0});
  r.append("received", CandidTypeNat64{u.received});
  r.append("sent", CandidTypeNat64{u.sent});
  r.append("receiving_last_day", CandidTypeNat{u.received_day});
  r.append("per_day", CandidTypeNat{u.per_day});
  return r;
}

// Everything the last reports found, and the balance now
CandidTypeRecord status_now(IC_API &ic_api, const std::string &problem) {
  std::vector<CandidType> penalties;
  for (const Penalty &p : read_penalties())
    penalties.push_back(record(p));
  std::vector<CandidType> given;
  for (const Given &g : read_given())
    given.push_back(record(g));
  const Status s = read_status();
  const Used used = cycles::use(given_lately());
  const Cycles balance = ic_api.get_canister_self_cycle_balance();
  const Cycles kept = s.reserve + s.excess.value_or(0);
  CandidTypeRecord r;
  r.append("at_ns", CandidTypeNat64{s.at_ns});
  r.append("total", CandidTypeNat{read_count().total});
  r.append("balance", CandidTypeNat{balance});
  r.append("reserve", CandidTypeNat{s.reserve});
  r.append("excess", CandidTypeOptNat{s.excess});
  r.append("days_left",
           CandidTypeOptNat64{cycles::days_left(
               balance > kept ? balance - kept : 0, used.per_day, s.idle_day)});
  r.append("problem", CandidTypeText{problem});
  r.append("used", record(used));
  r.append("penalties", CandidTypeVecOf(record(Penalty{}), penalties));
  r.append("given", CandidTypeVecOf(record(Given{0, 0, "aaaaa-aa"}), given));
  r.append("top_up_url", CandidTypeText{db::setting(k_url)});
  std::vector<std::string> reminders = store::reminder_mailboxes();
  for (std::string &local : reminders)
    local += "@" + mail_domain(ic_api);
  r.append("reminders_to", CandidTypeVecText{reminders});
  r.append("dns_wrong_since_ns", CandidTypeOptNat64{names::wrong_since()});
  return r;
}

IC_Async add_cycles_async() {
  IC_API ic_api(CanisterUpdate{"add_cycles"}, false);
  require_payer(ic_api);
  hold::refuse();
  Cycles total = 0;
  std::optional<std::string> url;
  CandidTypeRecord in;
  in.append("total", CandidTypeNat{&total});
  in.append("top_up_url", CandidTypeOptText{&url});
  ic_api.from_wire(in);
  if (total > k_most) IC_API::trap("the total is too large");
  if (url && !url->empty() && !valid_url(*url))
    IC_API::trap("top_up_url is no https:// address");
  Count count = read_count();
  if (total < count.total)
    IC_API::trap("the total is lower than the one before");
  // The same report again brings nothing new, so its cycles go back
  ic_api.accept_msg_cycles(
      std::min(ic_api.get_msg_cycles_available(), total - count.total));
  count.total = total;
  if (!keep_count(count) || (url && !db::set_setting(k_url, *url)))
    IC_API::trap("could not store the report");

  const uint64_t epoch = g_epoch;
  const std::string self = ic_api.get_canister_self().get_text();
  const __int128_t before = own_balance(ic_api, count);
  Reading reading = co_await read_network(self);
  // From here on nothing traps: the cycles were accepted, and an error would
  // make the payer send them again
  if (epoch != g_epoch)
    reading.problem = "the deployment has another payer since";
  // From here to the next call is one step: nothing comes between
  std::optional<Cycles> excess;
  if (reading.problem.empty()) {
    count = read_count(); // again: another report may have come meanwhile
    excess = excess_of(count, reading, before, own_balance(ic_api, count));
    if (!excess) reading.problem = "could not store the count";
  }
  const std::string to = db::setting(k_excess_to);
  std::optional<Penalty> penalty;
  bool first_of_day = false;
  if (excess) {
    const std::optional<bool> first = cycles::keep_reading(
        IC_API::time(), reading.used + reading.https, reading.storage);
    if (!first) reading.problem = "could not store the day's reading";
    first_of_day = first.value_or(false);
    const Cycles balance = ic_api.get_canister_self_cycle_balance();
    g_own = balance - std::min(balance, *excess);
    const Cycles amount = due(*excess);
    // Not while an upgrade that began meanwhile may still be taken back
    if (amount > 0 && !to.empty() && to != self && !hold::active())
      penalty = begin_taking(count, amount, balance, reading.reserve);
    if (penalty) {
      *excess -= penalty->came_in;
      g_own += penalty->stays();
    }
  }
  // One that could not count leaves what the last one found
  Status status = read_status();
  if (excess)
    status = {IC_API::time(), excess, reading.reserve, reading.idle_day};
  // Before it waits for others, as a newer report may end first
  if (epoch == g_epoch && !keep_status(status, reading.problem)) {
    reading.problem = "could not store the status";
    first_of_day = false; // a top-up goes by what is stored
  }
  if (penalty) {
    IC_CallResult<void> sent = co_await IC_Management::deposit_cycles(
        CandidTypePrincipal{to}, penalty->taken);
    if (!sent) {
      reading.problem = clip(sent.error().to_string(), k_max_problem);
      *excess += penalty->came_in;
      // Unless the count was given up meanwhile
      if (epoch == g_epoch) undo(*penalty, reading.problem);
    }
  }
  if (first_of_day) {
    for (const char *key : {"webmail", "domain_canister"}) {
      const std::string canister = db::setting(key);
      if (!canister.empty() && canister != self && epoch == g_epoch)
        co_await top_up(ic_api, canister, epoch);
    }
  }
  ic_api.to_wire(status_now(ic_api, reading.problem));
}

} // namespace

namespace cycles {

bool keep(const std::optional<std::string> &payer,
          const std::optional<std::string> &excess_to) {
  return (!payer || db::set_setting(k_payer, *payer)) &&
         (!excess_to || db::set_setting(k_excess_to, *excess_to));
}

bool end() { return keep("", "") && forget(); }

} // namespace cycles

// For the payer: how many cycles it has sent in all, this call's included
void add_cycles() { add_cycles_async(); }

// For the admins: what the last report found. Null without a payer.
void admin_cycles() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  require_admin(ic_api);
  const CandidType now = status_now(ic_api, db::setting(k_problem));
  ic_api.to_wire(db::setting(k_payer).empty() || !setup::managed()
                     ? CandidTypeOptOf(now)
                     : CandidTypeOptOf(now, now));
}

// Controllers only: who pays decides what counts as official
void set_payer() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_controller(ic_api);
  hold::refuse();
  std::optional<std::string> payer;
  std::optional<std::string> excess_to;
  CandidTypeRecord in;
  in.append("payer", CandidTypeOptPrincipal{&payer});
  in.append("excess_to", CandidTypeOptPrincipal{&excess_to});
  ic_api.from_wire(in);
  if (payer && !setup::managed())
    IC_API::trap("only a managed deployment has a payer");
  g_seen = {}; // a new receiver, too, waits for two reports
  if ((!payer && !cycles::end()) ||
      !cycles::keep(payer.value_or(""), excess_to.value_or("")))
    IC_API::trap("could not store the settings");
  ic_api.to_wire();
}

#ifdef EMAIL_CANISTER_TEST_HOOKS
// How far apart the two reports have to be that see an excess
void dev_cycles_apart() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_controller(ic_api);
  ic_api.from_wire(CandidTypeNat64{&g_apart_ns});
  ic_api.to_wire();
}
#endif
