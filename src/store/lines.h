// Lists kept as text, an item to a line, and numbers in such a line

#pragma once

#include <algorithm>
#include <cstddef>
#include <sstream>
#include <string>
#include <vector>

#include "ic_api.h"

inline std::string join_lines(const std::vector<std::string> &items) {
  std::string out;
  for (const std::string &item : items) {
    if (!out.empty()) out.push_back('\n');
    out += item;
  }
  return out;
}

inline std::vector<std::string> split_lines(const std::string &text) {
  std::vector<std::string> out;
  size_t start = 0;
  while (start < text.size()) {
    const size_t end = std::min(text.find('\n', start), text.size());
    out.push_back(text.substr(start, end - start));
    start = end + 1;
  }
  return out;
}

template <class... Numbers> std::string line_of(Numbers... numbers) {
  std::string out;
  ((out += (out.empty() ? "" : " ") +
           IC_API::to_string_128(static_cast<__int128_t>(numbers))),
   ...);
  return out;
}

// None when one of them is not valid
inline std::vector<__int128_t> numbers_of(const std::string &line) {
  std::istringstream text(line);
  std::vector<__int128_t> out;
  for (std::string word; text >> word;) {
    const auto n = IC_API::string_to_int128_t(word);
    if (!n) return {};
    out.push_back(*n);
  }
  return out;
}
