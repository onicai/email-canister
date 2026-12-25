// Texts that the manager and the creator (creator/) read and write

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace texts {

// What is wrong with these settings of a new deployment, or empty. The creator
// asks this before it makes a canister, and the manager before it installs one.
// `website` is empty without a domain canister.
std::string wrong_with(const std::string &mail_domain,
                       const std::vector<std::string> &addresses,
                       const std::string &website,
                       const std::vector<uint8_t> &claim_hash);

// Names without a space, as one text for the database, and back
std::string joined(const std::vector<std::string> &names);
std::vector<std::string> parts(const std::string &joined);

// For the log and the pages, whatever another canister said
std::string plain(const std::string &text);

} // namespace texts
