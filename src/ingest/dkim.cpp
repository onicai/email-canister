#include "dkim.h"

#include <algorithm>
#include <array>
#include <map>

#include "sha256.h"

namespace dkim {

namespace {

const size_t k_max_signatures = 4;  // aligned ones read, of one message
const size_t k_max_key_records = 4; // tried, of one key name
const size_t k_min_key_bytes = 128; // 1024 bits (RFC 8301 3.2)
const size_t k_max_key_bytes = 512; // 4096 bits
// Of the public exponent, which is 65537 in practice: a larger one would cost
// a squaring per bit
const size_t k_max_exponent_bytes = 8;
const size_t k_max_headers = 64; // signed, of one signature

using Tags = std::map<std::string, std::string>;
using Limbs = std::vector<uint32_t>; // least significant first

bool is_wsp(char c) { return c == ' ' || c == '\t'; }
bool is_fws(char c) { return is_wsp(c) || c == '\r' || c == '\n'; }

std::string lower(std::string_view s) {
  std::string out(s);
  for (char &c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

std::string_view trim(std::string_view s) {
  while (!s.empty() && is_fws(s.front()))
    s.remove_prefix(1);
  while (!s.empty() && is_fws(s.back()))
    s.remove_suffix(1);
  return s;
}

bool ends_with(const std::string &s, const std::string &end) {
  return s.size() >= end.size() &&
         s.compare(s.size() - end.size(), end.size(), end) == 0;
}

// The parts of a colon-separated list, trimmed
std::vector<std::string> list_of(std::string_view s) {
  std::vector<std::string> out;
  size_t at = 0;
  while (at <= s.size()) {
    const size_t end = std::min(s.find(':', at), s.size());
    out.emplace_back(trim(s.substr(at, end - at)));
    at = end + 1;
  }
  return out;
}

bool has(const std::vector<std::string> &items, const std::string &wanted) {
  return std::find(items.begin(), items.end(), wanted) != items.end();
}

// RFC 6376 3.2: ALPHA *ALNUMPUNC
bool tag_name(std::string_view name) {
  const auto alpha = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
  };
  if (name.empty() || !alpha(name[0])) return false;
  return std::all_of(name.begin(), name.end(), [&](char c) {
    return alpha(c) || (c >= '0' && c <= '9') || c == '_';
  });
}

// RFC 6376 3.2: runs of VALCHAR (%x21-3A / %x3C-7E) that white space, folded
// or not, separates; and any byte of 0x80 up, for the UTF-8 (RFC 8616 4) of an
// i= of SMTPUTF8 mail
bool tag_value(std::string_view value) {
  for (size_t i = 0; i < value.size(); ++i) {
    const char c = value[i];
    if ((c >= 0x21 && c <= 0x3a) || (c >= 0x3c && c <= 0x7e) || is_wsp(c) ||
        static_cast<unsigned char>(c) >= 0x80)
      continue;
    // A fold: CRLF, then white space
    if (c == '\r' && i + 2 < value.size() && value[i + 1] == '\n' &&
        is_wsp(value[i + 2])) {
      ++i;
      continue;
    }
    return false;
  }
  return true;
}

// A tag-list (RFC 6376 3.2): tag-spec *(";" tag-spec) [";"], each tag-spec
// [FWS] tag-name [FWS] "=" [FWS] tag-value [FWS]. Nullopt when it is none, is
// not one, or names a tag twice. Names are case-sensitive. `first` gets the
// first tag's name.
std::optional<Tags> tags_of(std::string_view s, std::string *first = nullptr) {
  Tags out;
  size_t at = 0;
  while (at <= s.size()) {
    const size_t end = std::min(s.find(';', at), s.size());
    const std::string_view spec = trim(s.substr(at, end - at));
    at = end + 1;
    if (spec.empty()) {
      // A last ; is allowed, not an empty tag-spec
      if (end == s.size() && !out.empty()) break;
      return std::nullopt;
    }
    const size_t equals = spec.find('=');
    if (equals == std::string_view::npos) return std::nullopt;
    const std::string_view name = trim(spec.substr(0, equals));
    const std::string_view value = trim(spec.substr(equals + 1));
    if (!tag_name(name) || !tag_value(value)) return std::nullopt;
    if (out.empty() && first != nullptr) *first = name;
    if (!out.emplace(name, value).second) return std::nullopt;
  }
  return out;
}

std::optional<std::vector<uint8_t>> base64_decode(std::string_view s) {
  std::vector<uint8_t> out;
  uint32_t bits = 0;
  int count = 0;
  size_t padding = 0;
  for (char c : s) {
    if (is_fws(c)) continue;
    int v = -1;
    if (c >= 'A' && c <= 'Z') v = c - 'A';
    else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
    else if (c >= '0' && c <= '9') v = c - '0' + 52;
    else if (c == '+') v = 62;
    else if (c == '/') v = 63;
    else if (c == '=' && padding < 2) {
      ++padding;
      continue;
    }
    if (v < 0 || padding > 0) return std::nullopt;
    bits = bits << 6 | static_cast<uint32_t>(v);
    if (++count == 4) {
      out.push_back(static_cast<uint8_t>(bits >> 16));
      out.push_back(static_cast<uint8_t>(bits >> 8));
      out.push_back(static_cast<uint8_t>(bits));
      bits = 0;
      count = 0;
    }
  }
  if (count == 1 || (count == 0 && padding > 0) ||
      (count > 0 && padding > 0 && count + padding != 4))
    return std::nullopt;
  if (count == 2) out.push_back(static_cast<uint8_t>(bits >> 4));
  if (count == 3) {
    out.push_back(static_cast<uint8_t>(bits >> 10));
    out.push_back(static_cast<uint8_t>(bits >> 2));
  }
  return out;
}

// A header field as it came, with the line ends of its folding but not its
// last, and its name in lower case
struct Field {
  std::string name;
  std::string_view text;
};

// The header fields of the message and its body, or false when it has no
// body or its header cannot be read as one
bool split(std::string_view message, std::vector<Field> &fields,
           std::string_view &body) {
  size_t at = 0;
  while (at < message.size()) {
    if (message.compare(at, 2, "\r\n") == 0) {
      body = message.substr(at + 2);
      // A CR or LF not in a CRLF may end a line for another reader, which
      // would then read a field this one does not
      const std::string_view head = message.substr(0, at + 2);
      for (size_t i = 0; i < head.size(); ++i) {
        if (head[i] == '\r' && (i + 1 == head.size() || head[i + 1] != '\n'))
          return false;
        if (head[i] == '\n' && (i == 0 || head[i - 1] != '\r')) return false;
      }
      return true;
    }
    size_t end = at;
    for (;;) {
      const size_t line_end = message.find("\r\n", end);
      if (line_end == std::string_view::npos) return false;
      end = line_end + 2;
      if (end >= message.size() || !is_wsp(message[end])) break;
    }
    const std::string_view text = message.substr(at, end - 2 - at);
    const size_t colon = text.find(':');
    if (colon == std::string_view::npos) return false;
    fields.push_back({lower(trim(text.substr(0, colon))), text});
    at = end;
  }
  // No blank line before a body: none of the mail read here
  return false;
}

// RFC 6376 3.4.2: the name in lower case, the value unfolded, each run of
// white space one space, none at its ends
std::string relaxed_header(std::string_view name, std::string_view text) {
  std::string out = lower(trim(name)) + ":";
  bool space = false;
  bool started = false;
  for (char c : text.substr(text.find(':') + 1)) {
    if (c == '\r' || c == '\n') continue;
    if (is_wsp(c)) {
      space = true;
      continue;
    }
    if (space && started) out.push_back(' ');
    space = false;
    started = true;
    out.push_back(c);
  }
  return out;
}

std::string canonical_header(const std::string &how, std::string_view text) {
  if (how == "simple") return std::string(text);
  return relaxed_header(text.substr(0, text.find(':')), text);
}

// RFC 6376 3.4.3 and 3.4.4
std::string canonical_body(const std::string &how, std::string_view body) {
  std::string out;
  if (how == "simple") {
    out = std::string(body);
    while (ends_with(out, "\r\n\r\n"))
      out.resize(out.size() - 2);
    if (!ends_with(out, "\r\n")) out += "\r\n";
    return out;
  }
  out.reserve(body.size());
  size_t at = 0;
  while (at < body.size()) {
    size_t end = body.find("\r\n", at);
    const bool last = end == std::string_view::npos;
    if (last) end = body.size();
    std::string_view line = body.substr(at, end - at);
    while (!line.empty() && is_wsp(line.back()))
      line.remove_suffix(1);
    bool space = false;
    for (char c : line) {
      if (is_wsp(c)) {
        space = true;
        continue;
      }
      if (space) out.push_back(' ');
      space = false;
      out.push_back(c);
    }
    if (space) out.push_back(' ');
    out += "\r\n";
    at = end + (last ? 0 : 2);
    if (last) break;
  }
  while (out == "\r\n" || ends_with(out, "\r\n\r\n"))
    out.resize(out.size() - 2);
  return out;
}

// The signature's field with the value of its b= tag left out (RFC 6376
// 3.7), as it is hashed
std::string without_signature(std::string_view text) {
  const size_t colon = text.find(':');
  size_t at = colon + 1;
  while (at <= text.size()) {
    const size_t end = std::min(text.find(';', at), text.size());
    const std::string_view spec = text.substr(at, end - at);
    const size_t equals = spec.find('=');
    if (equals != std::string_view::npos &&
        trim(spec.substr(0, equals)) == "b") {
      std::string out(text.substr(0, at + equals + 1));
      out += text.substr(end);
      return out;
    }
    at = end + 1;
  }
  return std::string(text);
}

// Reads DER (X.690): one element of `tag`, its content in `content`
bool der_read(const uint8_t *&p, const uint8_t *end, uint8_t tag,
              const uint8_t *&content, size_t &size) {
  if (end - p < 2 || *p != tag) return false;
  ++p;
  size_t length = *p++;
  if (length & 0x80) {
    const size_t bytes = length & 0x7f;
    if (bytes == 0 || bytes > 3 || static_cast<size_t>(end - p) < bytes)
      return false;
    length = 0;
    for (size_t i = 0; i < bytes; ++i)
      length = length << 8 | *p++;
  }
  if (static_cast<size_t>(end - p) < length) return false;
  content = p;
  size = length;
  p += length;
  return true;
}

// An INTEGER's magnitude, without its leading zeros
bool der_unsigned(const uint8_t *&p, const uint8_t *end,
                  std::vector<uint8_t> &out) {
  const uint8_t *content = nullptr;
  size_t size = 0;
  if (!der_read(p, end, 0x02, content, size) || size == 0 ||
      (content[0] & 0x80) != 0)
    return false;
  while (size > 0 && *content == 0) {
    ++content;
    --size;
  }
  out.assign(content, content + size);
  return true;
}

// The modulus and exponent of an RSA key: a SubjectPublicKeyInfo (RFC 5280
// 4.1) of rsaEncryption, as RFC 6376 3.6.1 has it, or an RSAPublicKey (RFC
// 8017 A.1.1) alone
bool rsa_key(const std::vector<uint8_t> &der, std::vector<uint8_t> &n,
             std::vector<uint8_t> &e) {
  static const std::array<uint8_t, 9> k_rsa = {0x2a, 0x86, 0x48, 0x86, 0xf7,
                                               0x0d, 0x01, 0x01, 0x01};
  const uint8_t *p = der.data();
  const uint8_t *end = p + der.size();
  const uint8_t *outer = nullptr;
  size_t size = 0;
  if (!der_read(p, end, 0x30, outer, size) || p != end) return false;
  p = outer;
  end = outer + size;
  if (p < end && *p == 0x30) {
    const uint8_t *algorithm = nullptr;
    const uint8_t *bits = nullptr;
    if (!der_read(p, end, 0x30, algorithm, size)) return false;
    const uint8_t *a = algorithm;
    const uint8_t *a_end = algorithm + size;
    const uint8_t *oid = nullptr;
    size_t oid_size = 0;
    if (!der_read(a, a_end, 0x06, oid, oid_size) || oid_size != k_rsa.size() ||
        !std::equal(k_rsa.begin(), k_rsa.end(), oid))
      return false;
    if (!der_read(p, end, 0x03, bits, size) || p != end || size < 1 ||
        bits[0] != 0)
      return false;
    p = bits + 1;
    end = bits + size;
    const uint8_t *key = nullptr;
    if (!der_read(p, end, 0x30, key, size) || p != end) return false;
    p = key;
    end = key + size;
  }
  return der_unsigned(p, end, n) && der_unsigned(p, end, e) && p == end;
}

Limbs limbs_of(const std::vector<uint8_t> &bytes, size_t count) {
  Limbs out(count, 0);
  for (size_t i = 0; i < bytes.size(); ++i) {
    const size_t bit = 8 * (bytes.size() - 1 - i);
    out[bit / 32] |= static_cast<uint32_t>(bytes[i]) << (bit % 32);
  }
  return out;
}

// a >= b, of the same size
bool at_least(const Limbs &a, const Limbs &b) {
  for (size_t i = a.size(); i-- > 0;) {
    if (a[i] != b[i]) return a[i] > b[i];
  }
  return true;
}

void subtract(Limbs &a, const Limbs &b) {
  uint64_t borrow = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    const uint64_t d = static_cast<uint64_t>(a[i]) - b[i] - borrow;
    a[i] = static_cast<uint32_t>(d);
    borrow = (d >> 32) & 1;
  }
}

// a b / R mod n (Montgomery, CIOS), for a and b below n, which is odd
Limbs montgomery(const Limbs &a, const Limbs &b, const Limbs &n,
                 uint32_t n_inverse) {
  const size_t s = n.size();
  std::vector<uint32_t> t(s + 2, 0);
  for (size_t i = 0; i < s; ++i) {
    uint64_t carry = 0;
    for (size_t j = 0; j < s; ++j) {
      const uint64_t x = t[j] + static_cast<uint64_t>(a[j]) * b[i] + carry;
      t[j] = static_cast<uint32_t>(x);
      carry = x >> 32;
    }
    uint64_t x = t[s] + carry;
    t[s] = static_cast<uint32_t>(x);
    t[s + 1] = static_cast<uint32_t>(x >> 32);
    const uint32_t m = t[0] * n_inverse;
    x = t[0] + static_cast<uint64_t>(m) * n[0];
    carry = x >> 32;
    for (size_t j = 1; j < s; ++j) {
      x = t[j] + static_cast<uint64_t>(m) * n[j] + carry;
      t[j - 1] = static_cast<uint32_t>(x);
      carry = x >> 32;
    }
    x = t[s] + carry;
    t[s - 1] = static_cast<uint32_t>(x);
    t[s] = t[s + 1] + static_cast<uint32_t>(x >> 32);
    t[s + 1] = 0;
  }
  Limbs out(t.begin(), t.begin() + static_cast<std::ptrdiff_t>(s));
  if (t[s] != 0 || at_least(out, n)) subtract(out, n);
  return out;
}

// base^e mod n, for base below n, which is odd
Limbs power(const Limbs &base, const std::vector<uint8_t> &e, const Limbs &n) {
  const size_t s = n.size();
  uint32_t inverse = n[0]; // of n[0] mod 2^32, by Newton's method
  for (int i = 0; i < 5; ++i)
    inverse *= 2 - n[0] * inverse;
  const uint32_t n_inverse = 0 - inverse;
  // R^2 mod n, R = 2^(32 s), by doubling
  Limbs r2(s + 1, 0);
  Limbs wide_n(n);
  wide_n.push_back(0);
  r2[0] = 1;
  for (size_t i = 0; i < 64 * s; ++i) {
    uint32_t carry = 0;
    for (uint32_t &limb : r2) {
      const uint32_t next = limb >> 31;
      limb = limb << 1 | carry;
      carry = next;
    }
    if (at_least(r2, wide_n)) subtract(r2, wide_n);
  }
  r2.pop_back();
  Limbs one(s, 0);
  one[0] = 1;
  const Limbs b = montgomery(base, r2, n, n_inverse);
  Limbs x = montgomery(one, r2, n, n_inverse);
  for (uint8_t byte : e) {
    for (int bit = 7; bit >= 0; --bit) {
      x = montgomery(x, x, n, n_inverse);
      if ((byte >> bit) & 1) x = montgomery(x, b, n, n_inverse);
    }
  }
  return montgomery(x, one, n, n_inverse);
}

// Whether rsa_verifies can use the key (n, e): of 1024 to 4096 bits (RFC 8301
// 3.2), odd, its exponent not too large
bool usable_key(const std::vector<uint8_t> &n, const std::vector<uint8_t> &e) {
  // n has no leading zero byte, as der_unsigned strips them: of 1024 bits,
  // its first byte has its top bit
  return n.size() >= k_min_key_bytes && n.size() <= k_max_key_bytes &&
         (n.size() > k_min_key_bytes || (n[0] & 0x80) != 0) &&
         (n.back() & 1) != 0 && !e.empty() && e.size() <= k_max_exponent_bytes;
}

// RSASSA-PKCS1-v1_5 with SHA-256 (RFC 8017 8.2.2)
bool rsa_verifies(const std::vector<uint8_t> &n, const std::vector<uint8_t> &e,
                  const std::array<uint8_t, 32> &hash,
                  const std::vector<uint8_t> &signature) {
  static const std::array<uint8_t, 19> k_digest_info = {
      0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
      0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20};
  const size_t k = n.size();
  if (!usable_key(n, e) || signature.size() != k) return false;
  const size_t count = (k + 3) / 4;
  const Limbs modulus = limbs_of(n, count);
  const Limbs s = limbs_of(signature, count);
  if (at_least(s, modulus)) return false;
  const Limbs m = power(s, e, modulus);
  std::vector<uint8_t> em(k);
  for (size_t i = 0; i < k; ++i) {
    const size_t bit = 8 * (k - 1 - i);
    em[i] = static_cast<uint8_t>(m[bit / 32] >> (bit % 32));
  }
  std::vector<uint8_t> expected(k, 0xff);
  expected[0] = 0x00;
  expected[1] = 0x01;
  const size_t tail = k_digest_info.size() + hash.size();
  expected[k - tail - 1] = 0x00;
  std::copy(k_digest_info.begin(), k_digest_info.end(),
            expected.begin() + static_cast<std::ptrdiff_t>(k - tail));
  std::copy(hash.begin(), hash.end(),
            expected.end() - static_cast<std::ptrdiff_t>(hash.size()));
  return em == expected;
}

// A DKIM-Signature's tags that this verifier reads, checked (RFC 6376 3.5)
struct Signature {
  KeyName key;
  std::string header_how;
  std::string body_how;
  std::vector<std::string> headers;
  std::vector<uint8_t> body_hash;
  std::vector<uint8_t> value;
  std::string agent_domain; // of i=, or empty
};

std::optional<Signature> signature_of(std::string_view text,
                                      int64_t now_seconds) {
  const std::optional<Tags> tags = tags_of(text.substr(text.find(':') + 1));
  if (!tags) return std::nullopt;
  const auto tag = [&](const char *name) -> const std::string * {
    const auto found = tags->find(name);
    return found == tags->end() ? nullptr : &found->second;
  };
  const std::string *v = tag("v");
  const std::string *a = tag("a");
  const std::string *b = tag("b");
  const std::string *bh = tag("bh");
  const std::string *d = tag("d");
  const std::string *h = tag("h");
  const std::string *s = tag("s");
  // A body length (l=) signs only part of the body: not taken
  if (v == nullptr || *v != "1" || a == nullptr || lower(*a) != "rsa-sha256" ||
      b == nullptr || bh == nullptr || d == nullptr || h == nullptr ||
      s == nullptr || tag("l") != nullptr)
    return std::nullopt;
  Signature out;
  out.key = {lower(*d), lower(*s)};
  if (!dns::valid_name(out.key.domain) || !dns::valid_name(out.key.selector))
    return std::nullopt;
  out.header_how = "simple";
  out.body_how = "simple";
  if (const std::string *c = tag("c")) {
    const std::string how = lower(*c);
    const size_t slash = how.find('/');
    out.header_how = how.substr(0, slash);
    if (slash != std::string::npos) out.body_how = how.substr(slash + 1);
    for (const std::string *one : {&out.header_how, &out.body_how}) {
      if (*one != "simple" && *one != "relaxed") return std::nullopt;
    }
  }
  if (const std::string *q = tag("q")) {
    if (!has(list_of(lower(*q)), "dns/txt")) return std::nullopt;
  }
  if (const std::string *x = tag("x")) {
    if (x->empty() || x->size() > 12 ||
        !std::all_of(x->begin(), x->end(),
                     [](char c) { return c >= '0' && c <= '9'; }) ||
        std::stoll(*x) < now_seconds)
      return std::nullopt;
  }
  if (const std::string *i = tag("i")) {
    const size_t at = i->rfind('@');
    if (at == std::string::npos) return std::nullopt;
    out.agent_domain = lower(i->substr(at + 1));
    if (out.agent_domain != out.key.domain &&
        !ends_with(out.agent_domain, "." + out.key.domain))
      return std::nullopt;
  }
  for (const std::string &name : list_of(*h))
    out.headers.push_back(lower(name));
  if (out.headers.size() > k_max_headers || !has(out.headers, "from"))
    return std::nullopt;
  std::optional<std::vector<uint8_t>> body_hash = base64_decode(*bh);
  std::optional<std::vector<uint8_t>> value = base64_decode(*b);
  if (!body_hash || body_hash->size() != 32 || !value || value->empty())
    return std::nullopt;
  out.body_hash = std::move(*body_hash);
  out.value = std::move(*value);
  return out;
}

// An RSA public key of a key record
struct Key {
  std::vector<uint8_t> n;
  std::vector<uint8_t> e;
  bool strict{false}; // t=s: i= is in d= itself
};

// The key of a key record (RFC 6376 3.6.1) that verifies an rsa-sha256
// signature of mail, or nullopt: when it is no tag-list; has v= other than
// DKIM1 or not as its first tag; an h= without sha256; a k= other than rsa
// (the default); an s= without email or * (the default); a t= with y, a
// domain testing DKIM, whose mail counts as unsigned; no p=, an empty one (a
// revoked key), or one that is not an RSA key (RFC 8301 3.2 for its size)
std::optional<Key> key_of(std::string_view record) {
  std::string first;
  const std::optional<Tags> tags = tags_of(record, &first);
  if (!tags) return std::nullopt;
  const auto tag = [&](const char *name) -> const std::string * {
    const auto found = tags->find(name);
    return found == tags->end() ? nullptr : &found->second;
  };
  if (const std::string *v = tag("v")) {
    if (*v != "DKIM1" || first != "v") return std::nullopt;
  }
  if (const std::string *h = tag("h")) {
    if (!has(list_of(lower(*h)), "sha256")) return std::nullopt;
  }
  if (const std::string *k = tag("k")) {
    if (lower(*k) != "rsa") return std::nullopt;
  }
  if (const std::string *s = tag("s")) {
    const std::vector<std::string> services = list_of(lower(*s));
    if (!has(services, "*") && !has(services, "email")) return std::nullopt;
  }
  Key key;
  if (const std::string *t = tag("t")) {
    const std::vector<std::string> flags = list_of(lower(*t));
    if (has(flags, "y")) return std::nullopt;
    key.strict = has(flags, "s");
  }
  const std::string *p = tag("p");
  if (p == nullptr) return std::nullopt;
  const std::optional<std::vector<uint8_t>> der = base64_decode(*p);
  if (!der || der->empty() || !rsa_key(*der, key.n, key.e)) return std::nullopt;
  if (!usable_key(key.n, key.e)) return std::nullopt;
  return key;
}

// Whether the key record verifies the hash for this signature
bool key_verifies(std::string_view record, const Signature &signature,
                  const std::array<uint8_t, 32> &hash) {
  const std::optional<Key> key = key_of(record);
  if (!key) return false;
  if (key->strict && !signature.agent_domain.empty() &&
      signature.agent_domain != signature.key.domain)
    return false;
  return rsa_verifies(key->n, key->e, hash, signature.value);
}

// The hash a signature signs (RFC 6376 3.7): the fields its h= names, each the
// last not taken yet, then its own field without its b= value
std::array<uint8_t, 32> header_hash(const std::vector<Field> &fields,
                                    const Signature &signature,
                                    std::string_view own) {
  std::string input;
  std::map<std::string, size_t> taken;
  for (const std::string &name : signature.headers) {
    size_t &count = taken[name];
    size_t seen = 0;
    for (size_t i = fields.size(); i-- > 0;) {
      if (fields[i].name != name) continue;
      if (seen++ < count) continue;
      input += canonical_header(signature.header_how, fields[i].text);
      input += "\r\n";
      ++count;
      break;
    }
  }
  input += canonical_header(signature.header_how, without_signature(own));
  return sha256(reinterpret_cast<const uint8_t *>(input.data()), input.size());
}

} // namespace

bool aligned(const std::string &d, const std::string &from_domain) {
  // Not one under from_domain: someone else may run it (D22)
  return d.find('.') != std::string::npos &&
         (d == from_domain || ends_with(from_domain, "." + d));
}

Result verify(std::string_view message, const std::string &from_domain,
              int64_t now_seconds, const KeyLookup &lookup, KeyName &wanted) {
  std::vector<Field> fields;
  std::string_view body;
  // One From (RFC 5322 3.6), and at most one of each field that says how the
  // body is read (RFC 2045 4, 5, 6), so that the one signed is the one read
  const auto count = [&](const char *name) {
    return std::count_if(fields.begin(), fields.end(),
                         [&](const Field &f) { return f.name == name; });
  };
  if (!split(message, fields, body) || count("from") != 1 ||
      count("mime-version") > 1 || count("content-type") > 1 ||
      count("content-transfer-encoding") > 1)
    return Result::Fail;
  const std::string from = lower(from_domain);
  std::map<std::string, std::string> bodies; // canonical, by how
  size_t read = 0;
  for (const Field &field : fields) {
    if (field.name != "dkim-signature") continue;
    const std::optional<Signature> signature =
        signature_of(field.text, now_seconds);
    if (!signature || !aligned(signature->key.domain, from)) continue;
    if (++read > k_max_signatures) break;
    auto canonical = bodies.find(signature->body_how);
    if (canonical == bodies.end())
      canonical = bodies
                      .emplace(signature->body_how,
                               canonical_body(signature->body_how, body))
                      .first;
    const std::array<uint8_t, 32> body_hash =
        sha256(reinterpret_cast<const uint8_t *>(canonical->second.data()),
               canonical->second.size());
    if (!std::equal(body_hash.begin(), body_hash.end(),
                    signature->body_hash.begin()))
      continue;
    // Each field that says how the body is read is signed: one added or
    // replaced after signing could read the same body as other parts
    for (const char *name :
         {"mime-version", "content-type", "content-transfer-encoding"})
      if (count(name) > 0 && !has(signature->headers, name))
        return Result::Fail;
    // The first such signature decides: one key at most to fetch, so that
    // fetching one never pushes another out of the cache before it is read
    const std::optional<std::string> record = lookup(signature->key);
    if (!record) {
      wanted = signature->key;
      return Result::NeedKey;
    }
    // Any of the name's key records, one to a line (txt_answer)
    const std::array<uint8_t, 32> hash =
        header_hash(fields, *signature, field.text);
    size_t at = 0;
    while (at < record->size()) {
      const size_t end = std::min(record->find('\n', at), record->size());
      if (key_verifies(record->substr(at, end - at), *signature, hash))
        return Result::Pass;
      at = end + 1;
    }
    return Result::Fail;
  }
  return Result::Fail;
}

std::string txt_query(const KeyName &name) {
  if (!dns::valid_name(name.domain) || !dns::valid_name(name.selector))
    return "";
  const std::string full = name.selector + "._domainkey." + name.domain;
  return dns::valid_name(full) ? dns::query(full, dns::k_txt) : "";
}

dns::Answer txt_answer(uint64_t http_status,
                       const std::vector<uint8_t> &message) {
  std::vector<std::string> records;
  const auto read = [&](size_t begin, size_t length) {
    std::string record;
    bool printable = true;
    size_t r = begin;
    while (r < begin + length) {
      const size_t n = message[r++];
      if (r + n > begin + length) return false;
      for (size_t i = 0; i < n; ++i) {
        const uint8_t c = message[r + i];
        printable = printable && ((c >= 0x20 && c < 0x7f) || c == '\t' ||
                                  c == '\r' || c == '\n');
        record.push_back(static_cast<char>(c));
      }
      r += n;
    }
    // A CR or LF only in a fold, CRLF and white space (RFC 6376 3.2), which
    // becomes white space: a line holds one record here
    for (size_t i = 0; printable && i < record.size(); ++i) {
      if (record[i] == '\n') printable = false;
      if (record[i] != '\r') continue;
      printable = i + 2 < record.size() && record[i + 1] == '\n' &&
                  is_wsp(record[i + 2]);
      if (printable) record[i] = record[i + 1] = ' ';
    }
    // A key record is printable text and white space (RFC 6376 3.6.2.2, 3.2)
    if (printable && !record.empty()) records.push_back(std::move(record));
    return true;
  };
  dns::Answer out;
  out.status = dns::records(http_status, message, dns::k_txt, read);
  if (out.status != 200) return out;
  // The key records key_of takes, where the name has other text or keys too,
  // sorted, one to a line, the first k_max_key_records; verify tries each
  std::sort(records.begin(), records.end());
  size_t kept = 0;
  for (const std::string &record : records) {
    if (!key_of(record)) continue;
    if (kept++ == k_max_key_records) break;
    out.text += (out.text.empty() ? "" : "\n") + record;
  }
  out.status = kept == 0 ? 404 : 200;
  return out;
}

} // namespace dkim
