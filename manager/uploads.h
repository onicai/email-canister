// The wasms: an approver uploads one in pieces, and proposes it as a release

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace uploads {

void start(const std::string &who, uint64_t size);
// Replies how many pieces are still to come
int64_t add(const std::string &who, uint64_t number,
            const std::vector<uint8_t> &data);

bool is_version(const std::string &text); // X.Y.Z
// The version as one number, higher for a newer one
int64_t order_of(const std::string &version);

// Makes the caller's upload the release of the proposal. Traps unless it is
// whole and its SHA-256 is `sha256`.
void make_release(const std::string &who, int64_t proposal,
                  const std::string &version, const std::string &sha256);
// Deletes the release of the proposal, if it has one, and its wasm
void drop_release(int64_t proposal);
// Deletes the uploads of everyone who is no approver in these settings
void drop_strangers(int64_t settings);

} // namespace uploads
