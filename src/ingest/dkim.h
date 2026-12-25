// Verifies the DKIM signatures of a message (RFC 6376) that came by mail:
// only rsa-sha256 (RFC 8301), with a key of 1024 to 4096 bits. It is hostile
// input: nothing here traps, and a signature that cannot be read is no
// signature. The keys come from DNS, which a canister cannot ask; they are
// looked up through `KeyLookup`, and fetched by the ingest pump over
// DNS-over-HTTPS (RFC 8484) when they are not known yet.

#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "dns.h"

namespace dkim {

// A key's DNS name, <selector>._domainkey.<domain> (RFC 6376 3.6.2.1), in
// lower case
struct KeyName {
  std::string domain;
  std::string selector;
  bool operator<(const KeyName &other) const {
    return std::tie(domain, selector) < std::tie(other.domain, other.selector);
  }
  bool operator==(const KeyName &other) const {
    return domain == other.domain && selector == other.selector;
  }
};

enum class Result { Pass, Fail, NeedKey };

// The key records at a name, one to a line: nullopt while they are not known,
// empty when the name has none
using KeyLookup =
    std::function<std::optional<std::string>(const KeyName &name)>;

// Whether a valid signature of `message`, as it was received, comes from a
// domain aligned with `from_domain`, the From address's: Pass, Fail, or
// NeedKey with `wanted` the key to fetch before it can be told. Signatures
// whose domain is not aligned are not read; of the others, the first whose
// body hash matches decides.
Result verify(std::string_view message, const std::string &from_domain,
              int64_t now_seconds, const KeyLookup &lookup, KeyName &wanted);

// Whether the signing domain `d` is aligned with `from_domain`, narrower than
// RFC 7489 3.1.1's relaxed mode: the same, or one above it, where `d` has more
// than one label. Not one under it, which someone else may run (D22). Both in
// lower case.
bool aligned(const std::string &d, const std::string &from_domain);

// The DNS query (RFC 1035 4.1) for the TXT records of the name, in base64url
// without padding as RFC 8484 4.1 sends it, or empty when it is no name
std::string txt_query(const KeyName &name);

// The DKIM RSA key records of a DoH response, each one's strings joined
// (RFC 6376 3.6.2.2), sorted and one to a line, a few at most; 404 when the
// name has none
dns::Answer txt_answer(uint64_t http_status,
                       const std::vector<uint8_t> &message);

} // namespace dkim
