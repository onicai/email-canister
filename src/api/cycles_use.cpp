#include "cycles_use.h"

#include <algorithm>
#include <string>
#include <vector>

#include "db.h"
#include "ic_api.h"
#include "lines.h"

namespace cycles {
namespace {

const char *const k_days = "cycles_days";

const uint64_t k_hour_ns = 3'600'000'000'000;
// The payer's clock is not exact: a reading an hour early is the day's too
const uint64_t k_reading_ns = k_day_ns - k_hour_ns;
const uint64_t k_week_ns = 7 * k_day_ns;

// What the network charges on a subnet of 13 nodes, where a new canister costs
// k_canister; the prices of a larger one are higher by the same factor.
const Cycles k_canister = 500'000'000'000;
const Cycles k_update = 5'000'000; // and 1 for each instruction
const Cycles k_ingress = 1'200'000;
const Cycles k_ingress_byte = 2'000;
const Cycles k_call = 260'000;
const Cycles k_call_byte = 1'000;

// Since the last reading
struct Counted {
  Cycles receiving = 0;
  Cycles background = 0;
  Cycles sending = 0;
  uint64_t bytes = 0;
  uint64_t own_bytes = 0;
  uint64_t received = 0;
  uint64_t sent = 0;
};
Counted g_counted;

Cycles this_call() {
  return k_update +
         IC_API::performance_counter(
             IC_API::PerformanceCounterType::CallContextInstructions);
}

// A reading. All but the time grows from one to the next.
struct Day {
  uint64_t at_ns = 0;
  Cycles used = 0;
  Cycles storage = 0;
  Cycles receiving = 0;
  Cycles sending = 0;
  uint64_t received = 0;
  uint64_t sent = 0;
};

// The oldest first
std::vector<Day> read_days() {
  std::vector<Day> out;
  for (const std::string &line : split_lines(db::setting(k_days))) {
    const auto n = numbers_of(line);
    if (n.size() == 7)
      out.push_back({static_cast<uint64_t>(n[0]), static_cast<Cycles>(n[1]),
                     static_cast<Cycles>(n[2]), static_cast<Cycles>(n[3]),
                     static_cast<Cycles>(n[4]), static_cast<uint64_t>(n[5]),
                     static_cast<uint64_t>(n[6])});
  }
  return out;
}

bool keep_days(const std::vector<Day> &days) {
  std::vector<std::string> lines;
  for (const Day &d : days)
    lines.push_back(line_of(d.at_ns, d.used, d.storage, d.receiving, d.sending,
                            d.received, d.sent));
  return db::set_setting(k_days, join_lines(lines));
}

void add_counted(Day &day) {
  const Counted &c = g_counted;
  // The work after a mail is queued does not know whose it is: it is shared
  // out by the size of the mail
  const Cycles own = c.bytes == 0 ? 0 : c.background * c.own_bytes / c.bytes;
  const Cycles price = IC_API::cost_create_canister();
  day.receiving += (c.receiving + c.background - own) * price / k_canister;
  day.sending += (c.sending + own) * price / k_canister;
  day.received += c.received;
  day.sent += c.sent;
}

// The reading from which on a time is measured that ends now: the newest that is
// old enough, or the oldest there is
const Day &start_of(const std::vector<Day> &days, uint64_t now,
                    uint64_t time_ns) {
  const auto start =
      std::find_if(days.rbegin(), days.rend(), [&](const Day &d) {
        return now - d.at_ns >= time_ns - k_hour_ns;
      });
  return start == days.rend() ? days.front() : *start;
}

} // namespace

void count_received(size_t bytes, bool own) {
  Counted &c = g_counted;
  const Cycles cost = this_call() + k_ingress + k_ingress_byte * bytes;
  c.bytes += bytes;
  if (own) {
    c.own_bytes += bytes;
    c.sending += cost;
  } else {
    c.receiving += cost;
    ++c.received;
  }
}

void count_background() { g_counted.background += this_call(); }

void count_queued(size_t bytes) {
  g_counted.sending += this_call() + k_ingress + k_ingress_byte * bytes;
  ++g_counted.sent;
}

void count_relayed(size_t bytes) {
  g_counted.sending += this_call() + k_call + k_call_byte * bytes;
}

// One a day is kept, and the last one: it goes when the next comes on its day
std::optional<bool> keep_reading(uint64_t now, Cycles used, Cycles storage) {
  std::vector<Day> days = read_days();
  Day last = days.empty() ? Day{} : days.back();
  last.at_ns = now;
  // Reports can overlap, and the network's older numbers come last then
  last.used = std::max(last.used, used);
  last.storage = std::max(last.storage, storage);
  add_counted(last);
  const size_t n = days.size();
  if (n > 1 && days[n - 1].at_ns - days[n - 2].at_ns < k_reading_ns)
    days.pop_back();
  const bool first = days.empty() || now - days.back().at_ns >= k_reading_ns;
  days.push_back(last);
  // What a month is measured from stays
  while (now - days.front().at_ns > k_month_ns &&
         now - days[1].at_ns >= k_month_ns - k_hour_ns)
    days.erase(days.begin());
  if (!keep_days(days)) return std::nullopt;
  g_counted = {};
  return first;
}

Used use(Cycles given) {
  const std::vector<Day> days = read_days();
  Used out;
  if (days.empty()) return out;
  const Day &last = days.back();
  const Day &first = start_of(days, last.at_ns, k_month_ns);
  out.since_ns = first.at_ns;
  out.total = last.used - first.used + given;
  out.storage = last.storage - first.storage;
  out.receiving = last.receiving - first.receiving;
  out.sending = last.sending - first.sending;
  out.received = last.received - first.received;
  out.sent = last.sent - first.sent;
  const Day &yesterday = start_of(days, last.at_ns, k_day_ns);
  out.received_day = (last.receiving - yesterday.receiving) * k_day_ns /
                     std::max(last.at_ns - yesterday.at_ns, k_day_ns);
  for (const uint64_t time_ns : {k_week_ns, k_month_ns}) {
    const Day &from = start_of(days, last.at_ns, time_ns);
    const uint64_t time = last.at_ns - from.at_ns;
    if (time >= k_reading_ns)
      out.per_day =
          std::max(out.per_day, (last.used - from.used) * k_day_ns / time);
  }
  // Averaged over the time of its limit, as it comes in a few large amounts
  if (out.per_day > 0) out.per_day += given * k_day_ns / k_month_ns;
  return out;
}

std::optional<uint64_t> days_left(Cycles usable, Cycles per_day, Cycles idle) {
  if (per_day == 0) return std::nullopt;
  const Cycles days = usable / std::max(per_day, idle);
  if (days <= 7) return 0;
  // More than that is no forecast
  return static_cast<uint64_t>(
      std::min<Cycles>({days * 4 / 5, days - 7, 36'500}));
}

bool forget_use() {
  g_counted = {};
  return db::set_setting(k_days, "");
}

} // namespace cycles
