// What the query methods of the manager and of the creator (creator/) have in
// common

#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>

#include "ic_api.h"

namespace pages {

inline CandidTypeNat64 nat64(int64_t value) {
  return CandidTypeNat64{static_cast<uint64_t>(value)};
}

// 0 is none
inline CandidTypeOptNat64 opt_time(int64_t ns) {
  std::optional<uint64_t> value;
  if (ns != 0) value = static_cast<uint64_t>(ns);
  return CandidTypeOptNat64{value};
}

// The .did's Page: newest first, up to 100
struct Page {
  int64_t before{INT64_MAX};
  int64_t limit{0};
};

inline Page read_page(IC_API &ic_api) {
  std::optional<uint64_t> before;
  uint64_t limit = 0;
  CandidTypeRecord in;
  in.append("before", CandidTypeOptNat64{&before});
  in.append("limit", CandidTypeNat64{&limit});
  ic_api.from_wire(in);
  Page page;
  if (before)
    page.before = static_cast<int64_t>(
        std::min(*before, static_cast<uint64_t>(INT64_MAX)));
  page.limit = static_cast<int64_t>(std::min(limit, uint64_t{100}));
  return page;
}

// The .did's Event. `who` is empty for the canister itself.
inline CandidTypeRecord event_value(int64_t id, int64_t at_ns,
                                    const std::string &who,
                                    const std::string &what) {
  std::optional<std::string> by;
  if (!who.empty()) by = who;
  CandidTypeRecord r;
  r.append("id", nat64(id));
  r.append("at_ns", nat64(at_ns));
  r.append("who", CandidTypeOptPrincipal{by});
  r.append("what", CandidTypeText{what});
  return r;
}

} // namespace pages
