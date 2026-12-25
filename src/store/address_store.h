// The webmail's addresses that came and went, in control.db, to tell every
// user about a new one: whoever gets an address on the list could, with the
// domain's DNS, show a page there that acts as the users who sign in. The
// webmail canister itself holds the list in force.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace store {

struct AddressNews {
  std::string address;
  int64_t added_ns;
  std::string added_by; // a principal; empty when no admin did it here
  bool removed;
};

// Compares the webmail's list with the one of before, and notes what came and
// went. The first list of all is no news. False when it could not be stored.
bool see_addresses(const std::vector<std::string> &addresses, int64_t now_ns);

// Notes that an admin added or removed this one alone: others may have changed
// since the list was read. False when it could not be stored.
bool address_added(const std::string &address, const std::string &by,
                   int64_t now_ns);
bool address_removed(const std::string &address, int64_t now_ns);

// Whether the webmail had it when its list was last read
bool is_address(const std::string &name);

// Those of the last 30 days, 20 at most: the present ones first, so that others
// that came and went hide none, and of each kind the last one first
constexpr int64_t k_news_ns = int64_t{30} * 24 * 3600 * 1'000'000'000;
std::vector<AddressNews> address_news(int64_t now_ns);

} // namespace store
