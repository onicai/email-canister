#include "texts.h"

#include <string_view>

namespace {

// A lower-case name of at least two labels, as mail.example.com. The programs
// check it again when they are installed.
bool is_domain(std::string_view name) {
  if (name.size() > 253) return false;
  for (size_t labels = 1;; ++labels) {
    const size_t dot = name.find('.');
    const std::string_view label = name.substr(0, dot);
    if (label.empty() || label.size() > 63 || label.front() == '-' ||
        label.back() == '-')
      return false;
    bool letter = false;
    for (const char c : label) {
      const bool small = c >= 'a' && c <= 'z';
      if (!small && !(c >= '0' && c <= '9') && c != '-') return false;
      letter = letter || small;
    }
    if (dot == std::string_view::npos) return labels > 1 && letter;
    name.remove_prefix(dot + 1);
  }
}

} // namespace

namespace texts {

std::string wrong_with(const std::string &mail_domain,
                       const std::string &address, const std::string &website,
                       const std::vector<uint8_t> &claim_hash) {
  // The webmail refuses a longer name for its look, and addresses under these:
  // better before the backend is installed
  if (!is_domain(mail_domain) || mail_domain.size() > 200)
    return "give a mail domain like example.com";
  for (const char *gateway : {"icp0.io", "ic0.app", "icp-api.io"})
    if (("." + mail_domain).ends_with("." + std::string(gateway)))
      return "a mail domain cannot be under " + std::string(gateway);
  if (claim_hash.size() != 32)
    return "claim_hash is the SHA-256 of the link's code, 32 bytes";
  if (!is_domain(address) || !address.ends_with("." + mail_domain))
    return "give an address under the mail domain, like mail.example.com";
  if (!website.empty() && (!website.starts_with("https://") ||
                           !is_domain(std::string_view(website).substr(8)) ||
                           website.substr(8) == mail_domain))
    return "give a website like https://www.example.com";
  return "";
}

bool nobody(const std::string &principal) {
  return principal == "2vxsx-fae" || principal == "aaaaa-aa";
}

std::string plain(const std::string &text) {
  std::string out;
  for (const char c : text.substr(0, 300))
    out += c >= ' ' && c <= '~' ? c : '?';
  return out;
}

} // namespace texts
