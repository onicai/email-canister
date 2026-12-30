#include "cycles.h"

#include <algorithm>
#include <array>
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

// Between the two reports that see an excess. One alone could have overtaken
// the payer's own cycles, or be the first after a snapshot was restored.
uint64_t g_apart_ns = 3'600'000'000'000;

const char *const k_payer = "payer";
const char *const k_excess_to = "excess_to";
const char *const k_count = "cycles_count";
const char *const k_penalties = "cycles_penalties";
const char *const k_url = "top_up_url";

// What the excess is worked out from. Stored as one text, so that a part of it
// can never be missing.
struct Count {
  std::optional<__int128_t> start; // none until the first reading
  Cycles total = 0;                // what the payer says it sent, in all
  Cycles given = 0;                // that this canister sent on to others
  Cycles dealt_with = 0; // of the excess: what was taken, and what may stay
};

Count read_count() {
  std::istringstream text(db::setting(k_count));
  std::array<std::string, 4> parts;
  for (std::string &part : parts)
    text >> part;
  const auto total = IC_API::string_to_uint128_t(parts[0]);
  const auto given = IC_API::string_to_uint128_t(parts[1]);
  const auto dealt_with = IC_API::string_to_uint128_t(parts[2]);
  if (!total || !given || !dealt_with) return {};
  std::optional<__int128_t> start;
  if (!parts[3].empty()) start = IC_API::string_to_int128_t(parts[3]);
  return {start, *total, *given, *dealt_with};
}

bool keep_count(const Count &c) {
  std::string text = IC_API::to_string_128(c.total) + " " +
                     IC_API::to_string_128(c.given) + " " +
                     IC_API::to_string_128(c.dealt_with);
  if (c.start) text += " " + IC_API::to_string_128(*c.start);
  return db::set_setting(k_count, text);
}

struct Penalty {
  uint64_t at_ns = 0;
  Cycles came_in = 0;
  Cycles taken = 0;
};

// The oldest first
std::vector<Penalty> read_penalties() {
  std::vector<Penalty> out;
  for (const std::string &line : split_lines(db::setting(k_penalties))) {
    std::istringstream text(line);
    std::string at, came_in, taken;
    text >> at >> came_in >> taken;
    const auto at_ns = IC_API::string_to_uint128_t(at);
    const auto in = IC_API::string_to_uint128_t(came_in);
    const auto out_again = IC_API::string_to_uint128_t(taken);
    if (at_ns && in && out_again)
      out.push_back({static_cast<uint64_t>(*at_ns), *in, *out_again});
  }
  return out;
}

bool keep_penalties(std::vector<Penalty> all) {
  if (all.size() > k_kept_penalties)
    all.erase(all.begin(), all.end() - k_kept_penalties);
  std::string text;
  for (const Penalty &p : all)
    text += (text.empty() ? "" : "\n") + std::to_string(p.at_ns) + " " +
            IC_API::to_string_128(p.came_in) + " " +
            IC_API::to_string_128(p.taken);
  return db::set_setting(k_penalties, text);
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

// Gives up the count, as the deployment has no payer any more: if it gets one
// again, what it holds then is official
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

// Before the balance is read: what is used, or comes in, meanwhile can then only
// make the excess smaller, or is really there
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

// What came in another way and was not dealt with yet; none when the start of
// the count could not be stored. The first reading is the start.
std::optional<Cycles> excess_of(const Reading &reading, Cycles balance) {
  Count count = read_count();
  const auto now = static_cast<__int128_t>(balance + reading.reserved +
                                           reading.used + count.given) -
                   static_cast<__int128_t>(count.total) -
                   static_cast<__int128_t>(count.dealt_with);
  if (!count.start) {
    // Calls that are open at this moment hold cycles, which come back when
    // they end and would look like an excess for good. So as much as several
    // of them can hold, which like all prices goes by the size of the subnet,
    // is let through once.
    count.start =
        now + static_cast<__int128_t>(IC_API::cost_create_canister() / 2);
    if (!keep_count(count)) return std::nullopt;
  }
  return now > *count.start ? static_cast<Cycles>(now - *count.start) : 0;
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

struct Taking {
  std::string to;
  Penalty penalty;
  uint64_t epoch = 0;
};

// Writes down that it goes, before it does: a failure on the way then never
// takes it twice. None when nothing is due.
std::optional<Taking> begin_taking(const std::string &self, Cycles excess,
                                   Cycles balance, Cycles reserve) {
  Cycles amount = due(excess);
  const std::string to = db::setting(k_excess_to);
  // The call itself is paid from what stays
  const Cycles keep = reserve + k_least;
  if (to.empty() || to == self || amount < k_least || balance <= keep)
    return std::nullopt;
  amount = std::min(amount, (balance - keep) / 9 * 10);
  if (amount < k_least) return std::nullopt;
  const Taking taking{to, {IC_API::time(), amount, amount / 10 * 9}, g_epoch};
  Count count = read_count();
  count.dealt_with += taking.penalty.came_in;
  count.given += taking.penalty.taken;
  std::vector<Penalty> all = read_penalties();
  all.push_back(taking.penalty);
  db::Transaction write(db::control());
  if (!write || !keep_count(count) || !keep_penalties(all) || !write.commit())
    return std::nullopt;
  g_seen.excess -= amount;
  return taking;
}

// The network sent the cycles back, as the receiver is gone
void undo(const Taking &taking) {
  if (taking.epoch != g_epoch) return;
  Count count = read_count();
  count.dealt_with -= taking.penalty.came_in;
  count.given -= taking.penalty.taken;
  std::vector<Penalty> all = read_penalties();
  std::erase_if(
      all, [&](const Penalty &p) { return p.at_ns == taking.penalty.at_ns; });
  db::Transaction write(db::control());
  if (write && keep_count(count) && keep_penalties(all) && write.commit())
    g_seen.excess += taking.penalty.came_in;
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
  Reading reading = co_await read_network(self);
  // Everything from here to the next call is one step: nothing comes between
  std::optional<Cycles> excess;
  if (epoch != g_epoch) {
    reading.problem = "the deployment has another payer since";
  } else if (reading.problem.empty()) {
    const Cycles balance = ic_api.get_canister_self_cycle_balance();
    excess = excess_of(reading, balance);
    if (!excess) reading.problem = "could not store the count";
    // Not while an upgrade that began meanwhile may still be taken back
    std::optional<Taking> taking;
    if (excess && !hold::active())
      taking = begin_taking(self, *excess, balance, reading.reserve);
    if (taking) {
      IC_CallResult<void> sent = co_await IC_Management::deposit_cycles(
          CandidTypePrincipal{taking->to}, taking->penalty.taken);
      if (sent) {
        *excess -= taking->penalty.came_in;
      } else {
        undo(*taking);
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
  if (!db::set_setting(k_payer, payer.value_or("")) ||
      !db::set_setting(k_excess_to, excess_to.value_or("")) ||
      (!payer && !forget()))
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
