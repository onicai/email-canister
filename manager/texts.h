// What the manager and the creator (creator/) have to agree on

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "ic_async.h"

namespace texts {

// What the manager wants of a new canister, at least: a freezing threshold in
// seconds, and cycles, of which a setup uses some
inline constexpr __uint128_t k_new_reserve = 90 * 86'400;
inline constexpr __uint128_t k_new_cycles = 500'000'000'000;

// What is wrong with the mail domain of a new deployment, or empty. The creator
// asks this before it makes a canister, and the manager before it installs one.
std::string wrong_with(const std::string &mail_domain);
// Of the SHA-256 of the code in the first admin's link
std::string wrong_hash(const std::vector<uint8_t> &claim_hash);

// Whether it is no one in particular: everyone, or the IC itself
bool nobody(const std::string &principal);

// For the log and the pages, whatever another canister said
std::string plain(const std::string &text);

// Whether this call certainly changed nothing: the canister said no, or it is
// stopped
bool refused(const IC_CallError &error);

} // namespace texts
