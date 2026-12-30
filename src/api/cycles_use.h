// What a deployment with a payer uses (cycles.h): one reading a day, of the
// network's counters and of the work for mail, and from these how long its
// cycles last. The work is counted in the heap, which costs a mail next to
// nothing, and is stored with the next reading; an upgrade loses what was
// counted since the last one, which then shows as other use.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

namespace cycles {

using Cycles = __uint128_t;

const uint64_t k_day_ns = 86'400'000'000'000;
const uint64_t k_month_ns = 30 * k_day_ns;

// The end of a call that receives a mail of so many bytes. own: from an address
// of the same domain, which counts as sending.
void count_received(size_t bytes, bool own);
// The end of a call that works on mail received before
void count_background();
// The end of a call that took a mail to send from a member, or gave it to the
// bridge
void count_queued(size_t bytes);
void count_relayed(size_t bytes);

struct Used {
  uint64_t since_ns = 0; // of the last 30 days, or of what was measured
  Cycles total = 0;
  Cycles storage = 0;
  Cycles receiving = 0;
  Cycles sending = 0;
  uint64_t received = 0; // mails
  uint64_t sent = 0;
  Cycles received_day = 0; // receiving, of the last day
  // The higher average of the last 7 and the last 30 days, and what was given.
  // 0: less than a day was measured.
  Cycles per_day = 0;
};

// Stores what the network counted until now, with the work since the last time.
// Whether it is the first reading of a day; none when it could not be stored.
std::optional<bool> keep_reading(uint64_t now, Cycles used, Cycles storage);

// From the stored readings, until the last one. given: what went to other
// canisters in the last 30 days, which the network does not count as use.
Used use(Cycles given);

// How many days the cycles last that can be used, on the careful side: a fifth
// less than the average use says, and at least a week less. None in the first
// day. idle: what a day costs without any use.
std::optional<uint64_t> days_left(Cycles usable, Cycles per_day, Cycles idle);

bool forget_use();

} // namespace cycles
