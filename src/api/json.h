// JSON for the agents' endpoint: read with SQLite's parser, which takes only
// what RFC 8259 allows, and written by hand. The input is hostile. Nothing
// here traps.

#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace json {

struct Value {
  // As SQLite names it: null, true, false, integer, real, text, array, object
  std::string type;
  // A text's characters, a number's digits, or the JSON of an array or object
  std::string text;
};

using Object = std::map<std::string, Value>;

// The members of the object that `text` is, or nullopt when it is no object,
// no JSON or no UTF-8, has more than 100 members, or names one twice, which
// two readers could take differently
std::optional<Object> object(const std::string &text);

// The texts in the array that `text` is, or nullopt when it has anything else
// in it, or more than `max` of them
std::optional<std::vector<std::string>> texts(const std::string &text,
                                              size_t max);

// The member's text, or nullopt when there is none or it is no text
std::optional<std::string> text_in(const Object &object,
                                   const std::string &name);
// The member's own object, or nullopt when there is none or it is no object
std::optional<Object> object_in(const Object &object, const std::string &name);

// The text as a JSON string, with its quotes. What is no UTF-8 is written as
// U+FFFD.
std::string quoted(std::string_view text);

// Names and their values, which are JSON already
using Members = std::vector<std::pair<std::string_view, std::string>>;
// {"name":value,...}
std::string object_of(const Members &members);
// [item,...], of items that are JSON already
std::string array_of(const std::vector<std::string> &items);
// ["text",...]
std::string array_of_texts(const std::vector<std::string> &texts);

} // namespace json
