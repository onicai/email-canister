#include "cycles.h"

#include <algorithm>
#include <cstdint>
#include <sstream>
#include <utility>
#include <vector>

#include "api.h"
#include "db.h"
#include "hold.h"
#include "ic_api.h"
#include "ic_async.h"
#include "lines.h"
#include "owner.h"
#include "setup.h"

namespace {

using Cycles = __uint128_t;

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

// The numbers in a line of a setting; none when one of them is not valid
std::vector<__int128_t> numbers(const std::string &line) {
  std::istringstream text(line);
  std::vector<__int128_t> out;
  for (std::string word; text >> word;) {
    const auto n = IC_API::string_to_int128_t(word);
    if (!n) return {};
    out.push_back(*n);
  }
  return out;
}

// What the excess is worked out from. Stored as one text, so that a part of it
// can never be missing.
struct Count {
  Cycles total = 0; // what the payer says it sent, in all
  // What there was without it at the first reading, none until then. What stays
  // of an excess is added.
  std::optional<__int128_t> start;
};

Count read_count() {
  const auto n = numbers(db::setting(k_count));
  Count out;
  if (!n.empty()) out.total = static_cast<Cycles>(n[0]);
  if (n.size() > 1) out.start = n[1];
  return out;
}

bool keep_count(const Count &c) {
  std::string text = IC_API::to_string_128(c.total);
  if (c.start) text += " " + IC_API::to_string_128(*c.start);
  return db::set_setting(k_count, text);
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
    const auto n = numbers(line);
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
    lines.push_back(std::to_string(p.at_ns) + " " +
                    IC_API::to_string_128(p.came_in) + " " +
                    IC_API::to_string_128(p.taken));
  return db::set_setting(k_penalties, join_lines(lines));
}

// What the last report found, for the next one. On the heap: after an upgrade
// it takes two reports again.
struct Seen {
  uint64_t at_ns = 0; // 0: none yet
  Cycles excess = 0;
};
Seen g_seen;
// Another one when the count was given up, for a call that is still under way
uint64_t g_epoch = 0;

bool forget() {
  ++g_epoch;
  g_seen = {};
  return db::set_setting(k_count, "") && db::set_setting(k_penalties, "") &&
         db::set_setting(k_url, "");
}

struct Reading {
  std::string problem; // why there is none
  Cycles used = 0;
  Cycles reserved = 0;
  Cycles reserve = 0; // of the balance: what 90 days without any use cost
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
  out.reserved = status->reserved_cycles;
  out.reserve = status->idle_cycles_burned_per_day *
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
  const auto used = static_cast<__int128_t>(reading.reserved + reading.used);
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
void undo(const Penalty &penalty) {
  g_seen = {};
  Count count = read_count();
  if (!count.start) return;
  *count.start -= penalty.stays();
  std::vector<Penalty> all = read_penalties();
  std::erase_if(all,
                [&](const Penalty &p) { return p.at_ns == penalty.at_ns; });
  db::Transaction write(db::control());
  if (write && keep_count(count) && keep_penalties(all)) write.commit();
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
  // Everything from here to the next call is one step: nothing comes between
  std::optional<Cycles> excess;
  if (epoch != g_epoch) {
    reading.problem = "the deployment has another payer since";
  } else if (reading.problem.empty()) {
    const Cycles balance = ic_api.get_canister_self_cycle_balance();
    count = read_count(); // again: another report may have come meanwhile
    excess = excess_of(count, reading, before, own_balance(ic_api, count));
    if (!excess) reading.problem = "could not store the count";
    const std::string to = db::setting(k_excess_to);
    // Not while an upgrade that began meanwhile may still be taken back
    std::optional<Penalty> penalty;
    const Cycles amount = excess ? due(*excess) : 0;
    if (amount > 0 && !to.empty() && to != self && !hold::active())
      penalty = begin_taking(count, amount, balance, reading.reserve);
    if (penalty) {
      IC_CallResult<void> sent = co_await IC_Management::deposit_cycles(
          CandidTypePrincipal{to}, penalty->taken);
      if (sent) {
        *excess -= penalty->came_in;
      } else {
        // Unless the count was given up meanwhile
        if (epoch == g_epoch) undo(*penalty);
        reading.problem = clip(sent.error().to_string(), k_max_problem);
      }
    }
  }
  std::vector<CandidType> penalties;
  for (const Penalty &p : read_penalties())
    penalties.push_back(record(p));
  CandidTypeRecord r;
  r.append("total", CandidTypeNat{read_count().total});
  r.append("balance", CandidTypeNat{ic_api.get_canister_self_cycle_balance()});
  r.append("excess", CandidTypeOptNat{excess});
  r.append("problem", CandidTypeText{reading.problem});
  r.append("penalties", CandidTypeVecOf(record(Penalty{}), penalties));
  ic_api.to_wire(r);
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
