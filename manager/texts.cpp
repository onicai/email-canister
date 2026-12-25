#include "texts.h"

#include <set>
#include <string_view>

namespace {

const size_t k_max_addresses = 10; // the webmail's own limit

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
                       const std::vector<std::string> &addresses,
                       const std::string &website,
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
  if (addresses.size() > k_max_addresses) return "at most 10 addresses";
  std::set<std::string> known;
  for (const std::string &address : addresses) {
    if (!is_domain(address) || !address.ends_with("." + mail_domain))
      return "an address is a name under the mail domain";
    if (!known.insert(address).second) return "an address is given twice";
  }
  if (!website.empty() && (!website.starts_with("https://") ||
                           !is_domain(std::string_view(website).substr(8)) ||
                           website.substr(8) == mail_domain))
    return "give a website like https://www.example.com";
  return "";
}

bool nobody(const std::string &principal) {
  return principal == "2vxsx-fae" || principal == "aaaaa-aa";
}

std::string joined(const std::vector<std::string> &names) {
  std::string text;
  for (const std::string &name : names)
    text += name + " ";
  return text;
}

std::vector<std::string> parts(const std::string &joined) {
  std::vector<std::string> names;
  for (size_t at = 0; at < joined.size();) {
    const size_t end = joined.find(' ', at);
    names.push_back(joined.substr(at, end - at));
    at = end + 1;
  }
  return names;
}

std::string plain(const std::string &text) {
  std::string out;
  for (const char c : text.substr(0, 300))
    out += c >= ' ' && c <= '~' ? c : '?';
  return out;
}

} // namespace texts
