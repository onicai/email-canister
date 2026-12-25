#include "dns.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <utility>

#include "ic_api.h"
#include "lines.h"

namespace dns {

namespace {

const size_t k_max_name = 253; // in characters
const size_t k_max_label = 63;

// DNS-over-HTTPS resolvers that must answer alike: two operators, so that
// neither alone decides what a domain's records are
const std::array<const char *, 2> k_resolvers = {
    "https://cloudflare-dns.com/dns-query", "https://dns.quad9.net/dns-query"};
// Of a response, its headers included: a DKIM key of 4096 bits is about 800
// bytes of TXT
const uint64_t k_max_bytes = 8192;

// Past a name in a message (RFC 1035 4.1.4), or false
bool skip_name(const std::vector<uint8_t> &message, size_t &at) {
  for (int labels = 0; labels < 128; ++labels) {
    if (at >= message.size()) return false;
    const uint8_t length = message[at];
    if ((length & 0xc0) == 0xc0) {
      at += 2;
      return at <= message.size();
    }
    if ((length & 0xc0) != 0) return false;
    at += 1 + length;
    if (length == 0) return at <= message.size();
  }
  return false;
}

uint16_t read16(const std::vector<uint8_t> &message, size_t at) {
  return static_cast<uint16_t>(message[at] << 8 | message[at + 1]);
}

// The name at `at`, whose end may be elsewhere in the message, in lower case;
// empty when it is no valid name
std::string name_at(const std::vector<uint8_t> &message, size_t at) {
  std::string name;
  // Each step is a label or a jump, so a loop of jumps ends too
  for (int steps = 0; steps < 128 && at < message.size(); ++steps) {
    const uint8_t length = message[at];
    if ((length & 0xc0) == 0xc0) {
      if (at + 2 > message.size()) return "";
      at = read16(message, at) & 0x3fffU;
      continue;
    }
    if (length == 0) return valid_name(name) ? name : "";
    if (length > k_max_label || at + 1 + length > message.size()) return "";
    if (!name.empty()) name += '.';
    for (size_t i = at + 1; i <= at + length; ++i) {
      const char c = static_cast<char>(message[i]);
      name += c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    }
    at += 1 + length;
  }
  return "";
}

} // namespace

bool valid_name(const std::string &name) {
  if (name.empty() || name.size() > k_max_name) return false;
  size_t label = 0;
  for (const char c : name) {
    if (c == '.') {
      if (label == 0) return false;
      label = 0;
      continue;
    }
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
          c == '_') ||
        ++label > k_max_label)
      return false;
  }
  return label > 0;
}

std::string query(const std::string &name, uint16_t type) {
  // Id 0 (RFC 8484 4.1), recursion desired, one question in the class IN
  std::vector<uint8_t> message = {0, 0, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0};
  size_t at = 0;
  while (at <= name.size()) {
    const size_t end = std::min(name.find('.', at), name.size());
    message.push_back(static_cast<uint8_t>(end - at));
    message.insert(message.end(),
                   name.begin() + static_cast<std::ptrdiff_t>(at),
                   name.begin() + static_cast<std::ptrdiff_t>(end));
    at = end + 1;
  }
  message.insert(message.end(), {0, 0, static_cast<uint8_t>(type), 0, 1});
  static const char *const digits =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string out;
  for (size_t i = 0; i < message.size(); i += 3) {
    const size_t n = std::min<size_t>(3, message.size() - i);
    uint32_t bits = static_cast<uint32_t>(message[i]) << 16;
    if (n > 1) bits |= static_cast<uint32_t>(message[i + 1]) << 8;
    if (n > 2) bits |= message[i + 2];
    for (size_t j = 0; j <= n; ++j)
      out.push_back(digits[(bits >> (18 - 6 * j)) & 0x3f]);
  }
  return out;
}

uint16_t records(uint64_t http_status, const std::vector<uint8_t> &message,
                 uint16_t type,
                 const std::function<bool(size_t begin, size_t length)> &take) {
  const uint16_t k_failed = 502;
  if (http_status != 200 || message.size() < 12) return k_failed;
  const uint16_t flags = read16(message, 2);
  // A response, not cut short (RFC 1035 4.1.1)
  if ((flags & 0x8000) == 0 || (flags & 0x0200) != 0) return k_failed;
  const uint16_t rcode = flags & 0x000f;
  if (rcode == 3) return 404; // the name does not exist
  if (rcode != 0) return k_failed;
  size_t at = 12;
  for (uint16_t q = read16(message, 4); q > 0; --q) {
    if (!skip_name(message, at) || at + 4 > message.size()) return k_failed;
    at += 4;
  }
  for (uint16_t a = read16(message, 6); a > 0; --a) {
    if (!skip_name(message, at) || at + 10 > message.size()) return k_failed;
    const uint16_t found = read16(message, at);
    const uint16_t klass = read16(message, at + 2);
    const uint16_t length = read16(message, at + 8);
    at += 10;
    if (at + length > message.size()) return k_failed;
    if (found == type && klass == 1 && !take(at, length)) return k_failed;
    at += length;
  }
  return 200;
}

Answer mx_answer(uint64_t http_status, const std::vector<uint8_t> &message) {
  std::vector<std::string> hosts;
  Answer out;
  out.status =
      records(http_status, message, k_mx, [&](size_t begin, size_t length) {
        size_t end = begin + 2;
        if (length < 3 || !skip_name(message, end) || end != begin + length)
          return false;
        // A lone dot, "no mail here" (RFC 7505), is no host
        const std::string host = name_at(message, begin + 2);
        if (!host.empty())
          hosts.push_back(std::to_string(read16(message, begin)) + " " + host);
        return true;
      });
  if (out.status != 200) return out;
  std::sort(hosts.begin(), hosts.end());
  out.text = join_lines(hosts);
  if (hosts.empty()) out.status = 404;
  return out;
}

Answer cname_answer(uint64_t http_status, const std::vector<uint8_t> &message) {
  std::vector<std::string> targets;
  Answer out;
  out.status =
      records(http_status, message, k_cname, [&](size_t begin, size_t length) {
        targets.push_back(name_at(message, begin));
        size_t end = begin;
        return skip_name(message, end) && end == begin + length;
      });
  if (out.status != 200) return out;
  if (targets.size() == 1) out.text = targets[0];
  if (out.text.empty()) out.status = 404;
  return out;
}

IC_Task<Answer> fetch(std::string url, std::vector<IC_HeaderField> headers,
                      std::string transform, std::string context) {
  IC_HttpOutcallRequest request;
  request.url = std::move(url);
  request.headers = std::move(headers);
  request.max_response_bytes = k_max_bytes;
  request.transform_method = std::move(transform);
  request.transform_context.assign(context.begin(), context.end());
  request.pricing_version = 2;
  IC_CallResult<IC_HttpOutcallResponse> result =
      co_await IC_Management::http_request(std::move(request));
  Answer answer;
  if (result) {
    answer.status = static_cast<uint16_t>(result->status);
    answer.text.assign(result->body.begin(), result->body.end());
  }
  co_return answer;
}

IC_Task<Answer> ask(std::string query, std::string transform,
                    std::string context) {
  Answer first;
  for (size_t i = 0; i < k_resolvers.size(); ++i) {
    std::vector<IC_HeaderField> headers = {
        {"Accept", "application/dns-message"}};
    const Answer answer =
        co_await fetch(std::string(k_resolvers[i]) + "?dns=" + query,
                       std::move(headers), transform, context);
    if (i == 0) first = answer;
    if (answer.status == 502 || answer.status != first.status ||
        answer.text != first.text)
      co_return Answer{};
  }
  co_return first;
}

void transform(IC_API &ic_api, const Reader &read) {
  IC_HttpTransformArgs args;
  ic_api.from_wire(args);
  const __uint128_t status = args.response.status;
  const Answer answer = read(
      std::string(args.context.begin(), args.context.end()),
      status > 999 ? 0 : static_cast<uint64_t>(status), args.response.body);
  IC_HttpOutcallResponse out;
  out.status = answer.status;
  out.body.assign(answer.text.begin(), answer.text.end());
  ic_api.to_wire(out);
}

} // namespace dns
