#include "cycles_use.h"

#include <algorithm>
#include <sstream>

#include "db.h"
#include "ic_api.h"
#include "lines.h"

namespace cycles {
namespace {

const char *const k_days = "cycles_days";

const uint64_t k_hour_ns = 3'600'000'000'000;
const uint64_t k_day_ns = 24 * k_hour_ns;
// The payer's clock is not exact: a reading an hour early is the day's too
const uint64_t k_reading_ns = k_day_ns - k_hour_ns;
const uint64_t k_week_ns = 7 * k_day_ns;
const uint64_t k_month_ns = 30 * k_day_ns;

// What the network charges on a subnet of 13 nodes, where a new canister costs
// k_canister; the prices of a larger one are higher by the same factor.
const Cycles k_canister = 500'000'000'000;
const Cycles k_update = 5'000'000; // and 1 for each instruction
const Cycles k_ingress = 1'200'000;
const Cycles k_ingress_byte = 2'000;
const Cycles k_call = 260'000;
const Cycles k_call_byte = 1'000;

// Since the last day's reading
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

// A day's reading. All but the time grows from one to the next.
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
    const auto n = numbers(line);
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
    lines.push_back(line_of({static_cast<__int128_t>(d.at_ns),
                             static_cast<__int128_t>(d.used),
                             static_cast<__int128_t>(d.storage),
                             static_cast<__int128_t>(d.receiving),
                             static_cast<__int128_t>(d.sending),
                             static_cast<__int128_t>(d.received),
                             static_cast<__int128_t>(d.sent)}));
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

// The first reading of a time that ends now
const Day &first_of(const std::vector<Day> &days, uint64_t now,
                    uint64_t time_ns) {
  const auto first = std::find_if(days.begin(), days.end(), [&](const Day &d) {
    return now - d.at_ns <= time_ns + k_hour_ns;
  });
  return first == days.end() ? days.back() : *first;
}

} // namespace

void count_received(size_t bytes, bool own) {
  Counted &c = g_counted;
  c.bytes += bytes;
  if (own) {
    c.own_bytes += bytes;
    c.sending += this_call();
  } else {
    c.receiving += this_call();
    ++c.received;
  }
}

void count_background() { g_counted.background += this_call(); }

void count_queued(size_t bytes) {
  g_counted.sending += this_call() + k_ingress + k_ingress_byte * bytes;
}

void count_relayed(size_t bytes, bool sent) {
  g_counted.sending += this_call() + k_call + k_call_byte * bytes;
  if (sent) ++g_counted.sent;
}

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

std::string line_of(const std::vector<__int128_t> &numbers) {
  std::string out;
  for (const __int128_t n : numbers)
    out += (out.empty() ? "" : " ") + IC_API::to_string_128(n);
  return out;
}

Used use_until(uint64_t now, Cycles used, Cycles storage, bool &day) {
  std::vector<Day> days = read_days();
  Day last = days.empty() ? Day{} : days.back();
  last.at_ns = now;
  last.used = used;
  last.storage = storage;
  add_counted(last);

  Used out;
  out.since_ns = now;
  if (!days.empty()) {
    const Day &first = first_of(days, now, k_month_ns);
    out.since_ns = first.at_ns;
    out.total = last.used - first.used;
    out.storage = last.storage - first.storage;
    out.receiving = last.receiving - first.receiving;
    out.sending = last.sending - first.sending;
    out.received = last.received - first.received;
    out.sent = last.sent - first.sent;
    out.received_day = last.receiving - first_of(days, now, k_day_ns).receiving;
    for (const uint64_t time_ns : {k_week_ns, k_month_ns}) {
      const Day &from = first_of(days, now, time_ns);
      if (now - from.at_ns >= k_reading_ns)
        out.per_day = std::max(out.per_day, (last.used - from.used) * k_day_ns /
                                                (now - from.at_ns));
    }
  }

  day = days.empty() || now - days.back().at_ns >= k_reading_ns;
  if (day) {
    std::erase_if(days, [&](const Day &d) {
      return now - d.at_ns > k_month_ns + k_hour_ns;
    });
    days.push_back(last);
    if (keep_days(days)) g_counted = {};
  }
  return out;
}

bool forget_use() {
  g_counted = {};
  return db::set_setting(k_days, "");
}

} // namespace cycles
