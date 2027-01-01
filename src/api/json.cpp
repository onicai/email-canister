#include "json.h"

#include "db.h"

namespace json {

namespace {

// More than any request that the endpoint knows has
const size_t k_max_members = 100;

// The length of the UTF-8 character at `at`, or 0 when it is none (RFC 3629)
size_t character(std::string_view s, size_t at) {
  const auto byte = [&](size_t i) {
    return at + i < s.size() ? static_cast<unsigned char>(s[at + i]) : 0u;
  };
  const unsigned first = byte(0);
  if (first < 0x80) return 1;
  const size_t length = first >= 0xC2 && first < 0xE0   ? 2
                        : first >= 0xE0 && first < 0xF0 ? 3
                        : first >= 0xF0 && first < 0xF5 ? 4
                                                        : 0;
  for (size_t i = 1; i < length; ++i)
    if ((byte(i) & 0xC0) != 0x80) return 0;
  const unsigned second = byte(1);
  if ((first == 0xE0 && second < 0xA0) || (first == 0xED && second > 0x9F) ||
      (first == 0xF0 && second < 0x90) || (first == 0xF4 && second > 0x8F))
    return 0;
  return length;
}

bool is_utf8(std::string_view s) {
  for (size_t at = 0; at < s.size();) {
    const size_t length = character(s, at);
    if (length == 0) return false;
    at += length;
  }
  return true;
}

} // namespace

std::optional<Object> object(const std::string &text) {
  // SQLite reads to a NUL, and looks a name up to one
  if (text.find('\0') != std::string::npos || !is_utf8(text))
    return std::nullopt;
  {
    db::Stmt valid(db::control(), "SELECT json_valid(?1) AND "
                                  "json_type(?1) = 'object'");
    if (!valid || !valid.text(1, text).row() || valid.column_integer(0) != 1)
      return std::nullopt;
  }
  // A number as it is written: SQLite would round a long one
  db::Stmt members(db::control(),
                   "SELECT key, type, CASE WHEN type IN ('integer', 'real') "
                   "THEN ?1 -> fullkey ELSE value END FROM json_each(?1)");
  if (!members) return std::nullopt;
  members.text(1, text);
  Object out;
  while (members.row()) {
    // Each number is looked up from the start
    if (out.size() == k_max_members) return std::nullopt;
    Value value{members.column_text(1), members.column_text(2)};
    // An escape such as \ud800 stands for no character
    if (value.type == "text" && !is_utf8(value.text)) return std::nullopt;
    std::string name = members.column_text(0);
    if (name.find('\0') != std::string::npos || !is_utf8(name) ||
        !out.emplace(std::move(name), std::move(value)).second)
      return std::nullopt;
  }
  if (members.failed()) return std::nullopt;
  return out;
}

std::optional<std::vector<std::string>> texts(const std::string &text,
                                              size_t max) {
  db::Stmt items(db::control(), "SELECT type, value FROM json_each(?1)");
  if (!items) return std::nullopt;
  items.text(1, text);
  std::vector<std::string> out;
  while (items.row()) {
    std::string item = items.column_text(1);
    if (items.column_text(0) != "text" || out.size() == max || !is_utf8(item))
      return std::nullopt;
    out.push_back(std::move(item));
  }
  if (items.failed()) return std::nullopt;
  return out;
}

std::optional<std::string> text_in(const Object &object,
                                   const std::string &name) {
  const auto found = object.find(name);
  if (found == object.end() || found->second.type != "text")
    return std::nullopt;
  return found->second.text;
}

std::optional<Object> object_in(const Object &parent, const std::string &name) {
  const auto found = parent.find(name);
  if (found == parent.end() || found->second.type != "object")
    return std::nullopt;
  return object(found->second.text);
}

std::string quoted(std::string_view text) {
  static const char *const digits = "0123456789abcdef";
  std::string out;
  out.reserve(text.size() + 2);
  out += '"';
  for (size_t at = 0; at < text.size();) {
    const size_t length = character(text, at);
    const auto c = static_cast<unsigned char>(text[at]);
    if (length == 0) {
      out += "\xEF\xBF\xBD";
      ++at;
      continue;
    }
    if (c == '"' || c == '\\') {
      out += '\\';
      out += static_cast<char>(c);
    } else if (c == '\n') {
      out += "\\n";
    } else if (c < 0x20 || c == 0x7F) {
      out += "\\u00";
      out += digits[c >> 4];
      out += digits[c & 15];
    } else {
      out.append(text, at, length);
    }
    at += length;
  }
  out += '"';
  return out;
}

std::string object_of(const Members &members) {
  std::string out = "{";
  for (const auto &[name, value] : members) {
    if (out.size() > 1) out += ',';
    out += quoted(name) + ':' + value;
  }
  return out + '}';
}

std::string array_of(const std::vector<std::string> &items) {
  std::string out = "[";
  for (const std::string &item : items) {
    if (out.size() > 1) out += ',';
    out += item;
  }
  return out + ']';
}

std::string array_of_texts(const std::vector<std::string> &texts) {
  std::vector<std::string> items;
  items.reserve(texts.size());
  for (const std::string &text : texts)
    items.push_back(quoted(text));
  return array_of(items);
}

} // namespace json
