// The wasms: an approver uploads the two of a release in pieces, the backend's
// and the webmail's, and proposes them as one release

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace uploads {

// `program` is backend or webmail
void start(const std::string &who, const std::string &program, uint64_t size);
// Replies how many pieces are still to come
int64_t add(const std::string &who, const std::string &program, uint64_t number,
            const std::vector<uint8_t> &data);

bool is_version(const std::string &text); // X.Y.Z
// The version as one number, higher for a newer one
int64_t order_of(const std::string &version);

// Makes the caller's two uploads the release of the proposal. Traps unless they
// are whole and have these SHA-256.
void make_release(const std::string &who, int64_t proposal,
                  const std::string &version, const std::string &sha256,
                  const std::string &webmail_sha256);
// Deletes the release of the proposal, if it has one, and its wasms
void drop_release(int64_t proposal);
// Deletes the uploads of everyone who is neither approver nor operator in these
// settings
void drop_strangers(int64_t settings);

} // namespace uploads
