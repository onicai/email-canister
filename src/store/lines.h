// Lists kept as text, an item to a line

#pragma once

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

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
