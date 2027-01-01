#include "style.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <utility>

namespace ingest {

namespace {

using Kind = Declaration::Kind;

const int k_max_nesting = 8;       // of blocks in a style sheet
const size_t k_max_rules = 5000;   // those with a declaration that matters
const size_t k_max_compounds = 50; // of a selector, and of the tests in one
const double k_min_font_px = 4;
const double k_min_opacity = 0.1;
const size_t k_max_palettes = 16;
// Two colors no further apart than this in any of red, green and blue are one
const double k_same_color = 24;
// The page a mail is judged on
const double k_page_width = 800;
const double k_screen_width = 1280;
// A box moved this far is off the page
const double k_far_back = -200;
const double k_far_ahead = k_page_width;

// In one selector, which each of its rules has a copy of
const size_t k_max_selector_bytes = 2000;
const size_t k_max_name_bytes = 200; // in a selector

const uint64_t k_important_weight = 1ULL << 62;
const uint64_t k_most_specific = 0xFFFFFF; // of a selector

struct NamedColor {
  std::string_view name;
  uint32_t rgb;
};
const NamedColor k_color_names[] = {
#include "color_names.inc"
};

char lower(char c) {
  return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c;
}

std::string lower(std::string_view s) {
  std::string out(s);
  for (char &c : out)
    c = lower(c);
  return out;
}

bool is_digit(char c) { return c >= '0' && c <= '9'; }

int hex_digit(char c) {
  if (is_digit(c)) return c - '0';
  c = lower(c);
  return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

// Of a CSS name; every byte of a character that is not ASCII is
bool is_name(char c) {
  return is_digit(c) || (lower(c) >= 'a' && lower(c) <= 'z') || c == '-' ||
         c == '_' || (static_cast<unsigned char>(c) & 0x80) != 0;
}

std::string_view trim(std::string_view s) {
  while (!s.empty() && s.front() == ' ')
    s.remove_prefix(1);
  while (!s.empty() && s.back() == ' ')
    s.remove_suffix(1);
  return s;
}

template <size_t N>
bool one_of(std::string_view word, const std::string_view (&words)[N]) {
  return std::find(std::begin(words), std::end(words), word) != std::end(words);
}

// --- Reading CSS ---

bool is_space(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

// A character that stands for itself and never for a part of CSS, as in a
// string or after a backslash: written as 0x01 and the character with its high
// bit set, unless a name may have it
void put_plain(std::string &out, char c) {
  if (is_name(c)) {
    out += c;
  } else {
    out += '\x01';
    out += static_cast<char>(c | 0x80);
  }
}

// The text with what put_plain wrote as it was
std::string plain(std::string_view s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\x01' && i + 1 < s.size())
      out += static_cast<char>(s[++i] & 0x7f);
    else out += s[i];
  }
  return out;
}

// The same for one that an escape gives. In a number or a unit it is not what it
// is without the escape, which 0x03 before a digit or an "e" tells
void put_escaped(std::string &out, char c) {
  if (is_digit(c) || lower(c) == 'e') out += '\x03';
  put_plain(out, c);
}

// The text without those marks, and with a digit after one as in a name
std::string unmarked(std::string_view s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] != '\x03') {
      out += s[i];
    } else if (i + 1 < s.size() && is_digit(s[i + 1])) {
      out += '\x01';
      out += static_cast<char>(s[++i] | 0x80);
    }
  }
  return out;
}

void put_utf8(std::string &out, uint32_t cp) {
  if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000)) cp = 0xFFFD;
  if (cp < 0x80) {
    put_escaped(out, static_cast<char>(cp));
    return;
  }
  const int more = cp < 0x800 ? 1 : cp < 0x10000 ? 2 : 3;
  out += static_cast<char>((0xF00 >> (more + 1)) | (cp >> (6 * more)));
  for (int i = more - 1; i >= 0; --i)
    out += static_cast<char>(0x80 | ((cp >> (6 * i)) & 0x3F));
}

// Reads the escape whose backslash is at `i`, and returns where it ends
size_t read_escape(std::string_view css, size_t i, std::string &out) {
  ++i;
  if (i == css.size()) return i;
  uint32_t cp = 0;
  size_t digits = 0;
  for (; digits < 6 && i < css.size() && hex_digit(css[i]) >= 0; ++digits)
    cp = cp * 16 + static_cast<uint32_t>(hex_digit(css[i++]));
  if (digits > 0) {
    put_utf8(out, cp);
    return i < css.size() && is_space(css[i]) ? i + 1 : i;
  }
  put_escaped(out, css[i]);
  return i + 1;
}

// The CSS without comments, its white space as single spaces, and its strings,
// addresses and escapes such that no character in them reads as a part of CSS.
// The value of a string stays, between double quotes
std::string normalize(std::string_view text) {
  std::string css;
  css.reserve(text.size());
  for (size_t n = 0; n < text.size(); ++n) {
    if (text[n] == '\r' && n + 1 < text.size() && text[n + 1] == '\n') continue;
    css += text[n] == '\r' || text[n] == '\f' ? '\n' : text[n];
  }
  std::string out;
  out.reserve(css.size());
  size_t i = 0;
  const auto space = [&out]() {
    if (!out.empty() && out.back() != ' ') out += ' ';
  };
  while (i < css.size()) {
    const char c = css[i];
    if (c == '/' && css.compare(i, 2, "/*") == 0) {
      // What is on its two sides is no one word: 0x02 is between them
      const size_t end = css.find("*/", i + 2);
      i = end == std::string_view::npos ? css.size() : end + 2;
      const auto joins = [](char one) {
        return is_name(one) || one == '#' || one == '.' || one == '%';
      };
      if (!out.empty() && joins(out.back()) && i < css.size() &&
          (joins(css[i]) || css[i] == '(' || css[i] == '+' || css[i] == '\\'))
        out += '\x02';
    } else if (c == '"' || c == '\'') {
      out += '"';
      for (++i; i < css.size() && css[i] != c;) {
        if (css[i] == '\n' || css[i] == '\r' || css[i] == '\f') break;
        if (css[i] != '\\') {
          put_plain(out, css[i++]);
        } else if (i + 1 < css.size() && css[i + 1] == '\n') {
          i += 2;
        } else {
          i = read_escape(css, i, out);
        }
      }
      if (i < css.size() && css[i] == c) ++i;
      out += '"';
    } else if (c == '\\') {
      i = read_escape(css, i, out);
    } else if (is_space(c)) {
      space();
      ++i;
    } else if (c == '(' && out.size() >= 3 &&
               lower(std::string_view(out).substr(out.size() - 3)) == "url" &&
               (out.size() == 3 ||
                (!is_name(out[out.size() - 4]) && out[out.size() - 4] != '#' &&
                 out[out.size() - 4] != '@'))) {
      // An address without quotes may hold any character but these; with one
      // that it may not hold it is none, and has a "!" in the place of that
      out += '(';
      ++i;
      while (i < css.size() && is_space(css[i]))
        ++i;
      if (i < css.size() && (css[i] == '"' || css[i] == '\'')) continue;
      bool ended = false;
      bool bad = false;
      while (i < css.size() && css[i] != ')') {
        const char one = css[i];
        bad = bad || one == '"' || one == '\'' || one == '(' ||
              (ended && !is_space(one));
        ended = ended || is_space(one);
        if (one == '\\') i = read_escape(css, i, out);
        else put_plain(out, css[i++]);
      }
      out += bad ? "!)" : ")";
      if (i < css.size()) ++i;
    } else {
      // A control character is no part of CSS
      out += static_cast<unsigned char>(c) < 0x20 || c == 0x7f ? '?' : c;
      ++i;
    }
  }
  return out;
}

// Where the first of `stops` is from `i` on that is in no bracket, or the end
size_t find_end(std::string_view css, size_t i, std::string_view stops) {
  std::string open; // the brackets that would close those open
  for (; i < css.size(); ++i) {
    const char c = css[i];
    if (open.empty() && stops.find(c) != std::string_view::npos) return i;
    if (c == '(') open += ')';
    else if (c == '[') open += ']';
    else if (c == '{') open += '}';
    else if (!open.empty() && c == open.back()) open.pop_back();
  }
  return css.size();
}

// The parts of a value between spaces, commas and slashes, or other `stops`,
// that are in no bracket
std::vector<std::string_view> words_of(std::string_view value,
                                       std::string_view stops = " ,/") {
  std::vector<std::string_view> out;
  for (size_t i = 0; i < value.size();) {
    const size_t end = find_end(value, i, stops);
    if (end > i) out.push_back(value.substr(i, end - i));
    i = end + 1;
  }
  return out;
}

// --- Values ---

// A number at the start of the text, which is cut off it
std::optional<double> take_number(std::string_view &s) {
  size_t i = 0;
  if (i < s.size() && (s[i] == '-' || s[i] == '+')) ++i;
  const size_t digits = i;
  while (i < s.size() && is_digit(s[i]))
    ++i;
  size_t count = i - digits;
  if (i + 1 < s.size() && s[i] == '.' && is_digit(s[i + 1])) {
    const size_t point = i++;
    while (i < s.size() && is_digit(s[i]))
      ++i;
    count += i - point - 1;
  }
  if (count == 0) return std::nullopt;
  if (i + 1 < s.size() && s[i] == 'e' &&
      (is_digit(s[i + 1]) || (i + 2 < s.size() && is_digit(s[i + 2]) &&
                              (s[i + 1] == '-' || s[i + 1] == '+')))) {
    i += 2;
    while (i < s.size() && is_digit(s[i]))
      ++i;
  }
  const std::string number(s.substr(0, i));
  s.remove_prefix(i);
  const double value = std::strtod(number.c_str(), nullptr);
  // So that what is worked out with a few of them is a number too
  return std::clamp(value, -1e30, 1e30);
}

struct Length {
  Kind kind; // Px, Em, Percent, Unknown
  double number;
};

std::optional<Length> length_of(std::string_view word, double whole, double em);

// Works out a calc(), min(), max() or clamp(), in px
class Sum {
public:
  // `whole` is what 100% is, and `em` the size of the font
  Sum(std::string_view text, double whole, double em)
      : text_(text), whole_(whole), em_(em) {}

  // nullopt when a browser takes none of the declaration. Unknown when that, or
  // what it comes to, can't be told.
  std::optional<Length> result() {
    const Value value = one();
    if (failed_ || at_ != text_.size() || !std::isfinite(value.number))
      return Length{Kind::Unknown, 0};
    if (!value.length) return std::nullopt;
    return Length{Kind::Px, value.number};
  }

private:
  struct Value {
    double number{0};
    bool length{false}; // and not a plain number
  };
  std::string_view text_;
  double whole_;
  double em_;
  size_t at_{0};
  int depth_{0};
  bool failed_{false};

  bool take(char c) {
    if (at_ == text_.size() || text_[at_] != c) return false;
    ++at_;
    return true;
  }
  Value fail() {
    failed_ = true;
    return {};
  }

  Value one() {
    if (failed_ || depth_ == 16) return fail();
    size_t end = at_;
    while (end < text_.size() && (is_name(text_[end]) || text_[end] == '.' ||
                                  text_[end] == '+' || text_[end] == '%'))
      ++end;
    const std::string_view word = text_.substr(at_, end - at_);
    at_ = end;
    if (!take('(')) {
      std::string_view rest = word;
      const std::optional<double> number = take_number(rest);
      if (number && rest.empty()) return {*number, false};
      const std::optional<Length> length = length_of(word, whole_, em_);
      if (!length || length->kind == Kind::Unknown) return fail();
      return {length->number * (length->kind == Kind::Em        ? em_
                                : length->kind == Kind::Percent ? whole_ / 100
                                                                : 1),
              true};
    }
    const bool plain = word.empty() || word == "calc" || word == "-webkit-calc";
    if (!plain && word != "min" && word != "max" && word != "clamp")
      return fail();
    ++depth_;
    std::vector<Value> values;
    do {
      take(' ');
      values.push_back(sum());
      take(' ');
    } while (!failed_ && take(','));
    --depth_;
    if (failed_ || !take(')') || (plain && values.size() != 1) ||
        (word == "clamp" && values.size() != 3))
      return fail();
    Value out = values[0];
    for (const Value &value : values) {
      if (value.length != out.length || !std::isfinite(value.number))
        return fail();
      if (word == "min") out.number = std::min(out.number, value.number);
      if (word == "max") out.number = std::max(out.number, value.number);
    }
    if (word == "clamp")
      out.number = std::max(values[0].number,
                            std::min(values[1].number, values[2].number));
    return out;
  }

  Value product() {
    Value out = one();
    while (!failed_) {
      const size_t before = at_;
      take(' ');
      const bool times = take('*');
      if (!times && !take('/')) {
        at_ = before;
        break;
      }
      take(' ');
      const Value by = one();
      if (times ? out.length && by.length : by.length || by.number == 0)
        return fail();
      out.number = times ? out.number * by.number : out.number / by.number;
      out.length = out.length || by.length;
    }
    return out;
  }

  Value sum() {
    Value out = product();
    while (!failed_) {
      const std::string_view sign = text_.substr(at_, 3);
      if (sign != " + " && sign != " - ") break;
      at_ += 3;
      const Value more = product();
      if (more.length != out.length) return fail();
      out.number += sign[1] == '+' ? more.number : -more.number;
    }
    return out;
  }
};

// Of `word`, in lower case; nullopt when it is no length, and a browser would
// take none of the declaration
std::optional<Length> length_of(std::string_view word,
                                double whole = k_page_width, double em = 16) {
  if (word.find('(') != std::string_view::npos)
    return Sum(word, whole, em).result();
  std::string_view unit = word;
  const std::optional<double> number = take_number(unit);
  if (!number) return std::nullopt;
  if (unit.empty())
    return *number == 0 ? std::optional(Length{Kind::Px, 0}) : std::nullopt;
  if (unit == "%") return Length{Kind::Percent, *number};
  if (unit == "em") return Length{Kind::Em, *number};
  if (unit == "ex" || unit == "ch") return Length{Kind::Em, *number / 2};
  static constexpr std::pair<std::string_view, double> units[] = {
      {"px", 1},    {"pt", 4.0 / 3}, {"pc", 16},   {"in", 96},  {"cm", 37.8},
      {"mm", 3.78}, {"q", 0.945},    {"rem", 16},  {"vw", 8},   {"vh", 6},
      {"vi", 8},    {"vb", 6},       {"vmin", 6},  {"vmax", 8}, {"lh", 19},
      {"rlh", 19},  {"cap", 11},     {"rcap", 11}, {"ic", 16},  {"ric", 16},
      {"rex", 8},   {"rch", 8}};
  // Of the page at its smallest, its largest or as it is now
  const std::string_view page =
      unit.size() > 2 && unit[1] == 'v' &&
              (unit[0] == 's' || unit[0] == 'l' || unit[0] == 'd')
          ? unit.substr(1)
          : unit;
  for (const auto &[name, px] : units)
    if (unit == name || (page == name && name.front() == 'v'))
      return Length{Kind::Px, *number * px};
  // Of a container
  if (unit.size() >= 3 && unit.substr(0, 2) == "cq")
    return Length{Kind::Unknown, 0};
  return std::nullopt;
}

Color from_rgb(uint32_t rgb) {
  return {static_cast<double>(rgb >> 16 & 0xff),
          static_cast<double>(rgb >> 8 & 0xff), static_cast<double>(rgb & 0xff),
          1};
}

std::optional<Color> named_color(std::string_view name) {
  const auto *found = std::lower_bound(
      std::begin(k_color_names), std::end(k_color_names), name,
      [](const NamedColor &c, std::string_view n) { return c.name < n; });
  if (found == std::end(k_color_names) || found->name != name)
    return std::nullopt;
  return from_rgb(found->rgb);
}

// "fff", "ffff", "ffffff" or "ffffffff"
std::optional<Color> hex_color(std::string_view digits) {
  const size_t each = digits.size() < 6 ? 1 : 2;
  const size_t parts = digits.size() / each;
  if (digits.size() % each != 0 || parts < 3 || parts > 4) return std::nullopt;
  double values[4] = {0, 0, 0, 255};
  for (size_t i = 0; i < parts; ++i) {
    const int high = hex_digit(digits[i * each]);
    const int low = hex_digit(digits[i * each + each - 1]);
    if (high < 0 || low < 0) return std::nullopt;
    values[i] = high * 16 + low;
  }
  return Color{values[0], values[1], values[2], values[3] / 255};
}

Color from_hsl(double hue, double saturation, double lightness, double alpha) {
  hue = std::fmod(std::fmod(hue, 360) + 360, 360);
  const auto part = [&](double n) {
    const double k = std::fmod(n + hue / 30, 12);
    const double a = saturation * std::min(lightness, 1 - lightness);
    return 255 *
           (lightness - a * std::max(-1.0, std::min({k - 3, 9 - k, 1.0})));
  };
  return {part(0), part(8), part(4), alpha};
}

// A color in lower case. nullopt when it is none; `unknown` is set when it may
// be one of a kind that is not read.
std::optional<Color> color_of(std::string_view word, bool &unknown) {
  if (word.empty()) return std::nullopt;
  if (word.front() == '#') return hex_color(word.substr(1));
  if (word == "transparent") return Color{0, 0, 0, 0};
  if (word == "currentcolor") return Color{0, 0, 0, 1, true};
  const size_t open = word.find('(');
  if (open == std::string_view::npos) {
    // What the reader's system, or one browser, has a color of its own for
    static constexpr std::string_view others[] = {
        "accentcolor",         "accentcolortext",
        "activeborder",        "activecaption",
        "appworkspace",        "background",
        "buttonborder",        "buttonhighlight",
        "buttonshadow",        "highlight",
        "inactiveborder",      "inactivecaption",
        "infobackground",      "mark",
        "inactivecaptiontext", "scrollbar",
        "selecteditem",        "selecteditemtext",
        "threeddarkshadow",    "threedface",
        "threedhighlight",     "threedlightshadow",
        "threedshadow",        "windowframe"};
    unknown = one_of(word, others) || word.front() == '-';
    return named_color(word);
  }
  const std::string_view name = word.substr(0, open);
  const bool rgb = name == "rgb" || name == "rgba";
  if ((!rgb && name != "hsl" && name != "hsla") || word.back() != ')') {
    unknown = true;
    return std::nullopt;
  }
  const std::string_view inside = word.substr(open + 1, word.size() - open - 2);
  // Three parts and the alpha: with a comma after each, or with spaces and a
  // "/" before the alpha
  const bool commas = inside.find(',') != std::string_view::npos;
  std::vector<std::string_view> parts;
  const auto split = [&parts](std::string_view text, char stop) {
    for (size_t i = 0; i <= text.size() && parts.size() < 5;) {
      const size_t end = find_end(text, i, std::string_view(&stop, 1));
      parts.push_back(trim(text.substr(i, end - i)));
      i = end + 1;
    }
  };
  if (commas) {
    split(inside, ',');
  } else {
    const size_t slash = find_end(inside, 0, "/");
    split(trim(inside.substr(0, slash)), ' ');
    if (parts.size() != 3) return std::nullopt;
    if (slash < inside.size()) parts.push_back(trim(inside.substr(slash + 1)));
  }
  if (parts.size() < 3 || parts.size() > 4) return std::nullopt;
  double values[4] = {0, 0, 0, 1};
  size_t count = 0;
  size_t percents = 0;
  for (std::string_view part : parts) {
    const std::optional<double> number = take_number(part);
    if (!number && (commas || part != "none")) {
      // As calc() and "from"
      unknown = part.find('(') != std::string_view::npos || !commas;
      return std::nullopt;
    }
    double value = number.value_or(0);
    if (part == "none") {
      part = "";
    } else if (part == "%") {
      if (count < 3) ++percents;
      value *= rgb && count < 3 ? 2.55 : 0.01;
      part = "";
      if (!rgb && count == 0) return std::nullopt;
    } else if (!rgb && (count == 1 || count == 2)) {
      value *= 0.01;
    } else if (!rgb && count == 0) {
      if (part == "turn") value *= 360;
      else if (part == "rad") value *= 57.29578;
      else if (part == "grad") value *= 0.9;
      else if (!part.empty() && part != "deg") return std::nullopt;
      part = "";
    }
    if (!part.empty()) return std::nullopt;
    values[count++] = value;
  }
  if (commas && (rgb ? percents != 0 && percents != 3 : percents != 2))
    return std::nullopt;
  const auto within = [](double v, double most) {
    return std::clamp(v, 0.0, most);
  };
  const double alpha = within(values[3], 1);
  if (rgb)
    return Color{within(values[0], 255), within(values[1], 255),
                 within(values[2], 255), alpha};
  return from_hsl(values[0], within(values[1], 1), within(values[2], 1), alpha);
}

// `over`, as it looks on `under`, which lets nothing through
Color blend(const Color &over, const Color &under) {
  const auto part = [&](double a, double b) {
    return a * over.alpha + b * (1 - over.alpha);
  };
  return {part(over.red, under.red), part(over.green, under.green),
          part(over.blue, under.blue), 1};
}

// Whether nobody tells them apart, when `part` of the difference is seen
bool same_color(const Color &a, const Color &b, double part) {
  return std::abs(a.red - b.red) * part <= k_same_color &&
         std::abs(a.green - b.green) * part <= k_same_color &&
         std::abs(a.blue - b.blue) * part <= k_same_color;
}

// --- Declarations ---

bool is_inherited(Property property) {
  return property == Property::Visibility || property == Property::FontSize ||
         property == Property::Color || property == Property::Fill ||
         property == Property::TextIndent || property == Property::LineHeight ||
         property == Property::WhiteSpace;
}

// Collects the declarations of one block
struct Reader {
  std::vector<Declaration> out;
  bool important{false};
  bool unsure{false};  // what is added is
  bool doubted{false}; // a browser may take none of the declaration

  void add(Property property, Kind kind, double number = 0,
           std::vector<Color> colors = {}) {
    Declaration d;
    d.property = property;
    d.kind = kind;
    d.number = number;
    d.colors = std::move(colors);
    d.important = important;
    d.unsure = unsure || doubted;
    out.push_back(std::move(d));
  }

  // What `word` means for the property, or nullopt when a browser would take
  // none of the declaration
  static std::optional<Length> read_length(Property property,
                                           std::string_view word) {
    static constexpr std::string_view contents[] = {
        "min-content", "max-content", "fit-content"};
    const bool most =
        property == Property::MaxWidth || property == Property::MaxHeight;
    const bool sized =
        most || property == Property::Width || property == Property::Height;
    if ((word == "none" && most) || (sized && one_of(word, contents)) ||
        (word == "auto" && !most && property != Property::TextIndent))
      return Length{Kind::Shows, 0};
    return length_of(word);
  }

  void add_length(Property property, std::string_view word) {
    if (const auto length = read_length(property, word))
      add(property, length->kind, length->number);
  }

  static std::optional<Length> font_length(std::string_view word) {
    static constexpr std::pair<std::string_view, double> sizes[] = {
        {"xx-small", 9}, {"x-small", 10}, {"small", 13},    {"medium", 16},
        {"large", 18},   {"x-large", 24}, {"xx-large", 32}, {"xxx-large", 48}};
    for (const auto &[name, px] : sizes)
      if (word == name) return Length{Kind::Px, px};
    if (word == "smaller") return Length{Kind::Em, 0.83};
    if (word == "larger") return Length{Kind::Em, 1.2};
    const std::optional<Length> length = length_of(word, 16);
    if (!length || length->number < 0) return std::nullopt;
    // A function that is a part of the font around it, as "calc(1em)"
    if (length->kind == Kind::Px && length->number > 0 &&
        word.find('(') != std::string_view::npos) {
      const std::optional<Length> none = length_of(word, 0, 0);
      const std::optional<Length> twice = length_of(word, 32, 32);
      if (none && none->kind == Kind::Px && none->number == 0 && twice &&
          std::abs(twice->number / length->number - 2) < 1e-6)
        return Length{Kind::Em, length->number / 16};
    }
    return length;
  }

  void font_size(std::string_view word) {
    if (const auto length = font_length(word))
      add(Property::FontSize, length->kind, length->number);
  }

  // Whether the lines have no height to speak of, or nullopt for none of its
  // values
  static std::optional<bool> flat(std::string_view word) {
    if (word == "normal") return false;
    std::string_view rest = word;
    const std::optional<double> number = take_number(rest);
    if (number && rest.empty())
      return *number < 0 ? std::nullopt : std::optional(*number < 0.2);
    const std::optional<Length> length = length_of(word, 16);
    // A plain number may come out of a function too
    if (!length && word.find('(') != std::string_view::npos) return true;
    if (!length || length->number < 0) return std::nullopt;
    return length->kind == Kind::Unknown ||
           length->number < (length->kind == Kind::Percent ? 20
                             : length->kind == Kind::Em    ? 0.2
                                                           : 3);
  }

  void line_height(std::string_view word) {
    if (const auto is_flat = flat(word))
      add(Property::LineHeight, *is_flat ? Kind::Hides : Kind::Shows);
  }

  // "Arial, 'Segoe UI', sans-serif"
  static bool is_families(std::string_view text) {
    for (size_t i = 0; i <= text.size();) {
      const size_t end = find_end(text, i, ",");
      const std::string_view one = trim(text.substr(i, end - i));
      i = end + 1;
      if (one.empty()) return false;
      if (one.front() == '"') {
        if (one.find('"', 1) != one.size() - 1) return false;
        continue;
      }
      static constexpr std::string_view wide[] = {
          "inherit", "initial", "unset", "revert", "revert-layer", "default"};
      if (one_of(one, wide)) return false;
      for (const std::string_view word : words_of(one, " ")) {
        if (is_digit(word.front())) return false;
        for (size_t n = 0; n < word.size(); ++n) {
          if (word[n] == '\x01') ++n;
          else if (!is_name(word[n])) return false;
        }
      }
    }
    return true;
  }

  // "italic bold 12px/1.4 Arial": what comes before the size is of a fixed
  // list, with one of each kind at most, and a family comes after it
  void font(std::string_view value) {
    static constexpr std::pair<std::string_view, int> before[] = {
        {"italic", 1},          {"oblique", 1},         {"bold", 2},
        {"bolder", 2},          {"lighter", 2},         {"small-caps", 3},
        {"condensed", 4},       {"expanded", 4},        {"semi-condensed", 4},
        {"semi-expanded", 4},   {"extra-condensed", 4}, {"extra-expanded", 4},
        {"ultra-condensed", 4}, {"ultra-expanded", 4}};
    int kinds = 0;
    for (size_t i = 0, count = 0; i < value.size(); ++count) {
      const size_t end = find_end(value, i, " /");
      const std::string_view word = value.substr(i, end - i);
      std::string_view rest = trim(value.substr(end));
      int kind = word == "normal" ? 0 : -1;
      for (const auto &[name, one] : before)
        if (word == name) kind = one;
      std::string_view unit = word;
      if (const auto number = take_number(unit);
          number && unit.empty() && *number >= 1 && *number <= 1000)
        kind = 2;
      if (kind >= 0) {
        if (count == 4 || (kind > 0 && (kinds >> kind & 1) != 0)) return;
        kinds |= 1 << kind;
        if (!rest.empty() && rest.front() == '/') return;
        i = value.size() - rest.size();
        // "oblique 10deg"
        const size_t next = find_end(value, i, " /");
        const std::string_view tilt = value.substr(i, next - i);
        const auto angle = degrees(tilt);
        if (word == "oblique" && angle && !is_digit(tilt.back())) {
          if (std::abs(*angle) > 90 || next == value.size() ||
              value[next] == '/')
            return;
          i = next + 1;
        }
        continue;
      }
      std::string_view height = "normal";
      if (!rest.empty() && rest.front() == '/') {
        rest = trim(rest.substr(1));
        const size_t line = find_end(rest, 0, " ");
        height = rest.substr(0, line);
        rest = trim(rest.substr(line));
      }
      if (!font_length(word) || !flat(height) ||
          !(doubted ? !rest.empty() : is_families(rest)))
        return;
      font_size(word);
      line_height(height);
      return;
    }
  }

  // The colors of a gradient, or none when a browser would not take it: a
  // direction, and then colors, each with the places it is at
  static std::vector<Color> gradient(std::string_view inside, bool &unknown) {
    std::vector<Color> out;
    size_t part = 0;
    for (size_t i = 0; i <= inside.size(); ++part) {
      const size_t end = find_end(inside, i, ",");
      const std::vector<std::string_view> words =
          words_of(inside.substr(i, end - i), " ");
      i = end + 1;
      if (words.empty()) return {};
      bool other = false;
      if (const auto color = color_of(words.front(), other)) {
        if (words.size() > 3) return {};
        for (size_t w = 1; w < words.size(); ++w)
          if (!length_of(words[w])) return {};
        out.push_back(*color);
      } else if (other || words.front().find('(') != std::string_view::npos) {
        unknown = unknown || other;
      } else if (part > 0 && !(words.size() == 1 && length_of(words[0]))) {
        return {};
      }
    }
    return out.size() < 2 ? std::vector<Color>{} : out;
  }

  void color(Property property, std::string_view word) {
    bool unknown = false;
    const auto color = color_of(word, unknown);
    if (color && color->current && property == Property::Color)
      add(property, Kind::Inherit);
    else if (color && color->current && property == Property::Fill)
      add(property, Kind::Initial);
    else if (color) add(property, Kind::Colors, 0, {*color});
    else if (unknown) add(property, Kind::Unknown);
  }

  // One layer of a background
  struct Layer {
    std::vector<Color> colors; // of its gradient
    std::optional<Color> color;
    bool image{false};
    bool whole{true};  // what is drawn fills the box, as far as can be told
    bool behind{true}; // the text, and is not cut to its letters
  };

  // The picture `word` is, in the layer; false when it is none that a browser
  // takes. A picture from the web counts for none: until the reader asks for
  // them, none is shown.
  static bool picture(std::string_view word, Layer &layer, bool &unknown) {
    if (layer.image) return false;
    layer.image = true;
    if (word == "none") return true;
    const std::string_view name = word.substr(0, word.find('('));
    if (name == word || word.back() != ')') return false;
    if (name == "url" || name == "image-set" || name == "-webkit-image-set")
      return word.find('!') == std::string_view::npos;
    if (!name.ends_with("gradient")) {
      unknown = true;
      return true;
    }
    bool other = false;
    layer.colors = gradient(
        word.substr(name.size() + 1, word.size() - name.size() - 2), other);
    unknown = unknown || other;
    return other || !layer.colors.empty();
  }

  // Where a picture is: nullopt for no place, and else whether it is one that
  // leaves a picture as large as the box where it is
  static std::optional<bool> place(const std::vector<std::string_view> &words) {
    static constexpr std::string_view across[] = {"left", "right"};
    static constexpr std::string_view down[] = {"top", "bottom"};
    if (words.empty() || words.size() > 4) return std::nullopt;
    bool whole = words.size() <= 2;
    int x = 0;
    int y = 0;
    for (const std::string_view word : words) {
      if (one_of(word, across)) ++x;
      else if (one_of(word, down)) ++y;
      else if (word != "center") {
        const std::optional<Length> length = length_of(word);
        if (!length) return std::nullopt;
        whole = whole && (length->number == 0 || length->kind == Kind::Percent);
      }
    }
    if (x > 1 || y > 1) return std::nullopt;
    if (words.size() == 2 &&
        ((one_of(words[0], down) && x == 0 && words[1] != "center") ||
         (one_of(words[1], across) && y == 0 && words[0] != "center")))
      return std::nullopt;
    return whole;
  }

  // The size of a picture: nullopt for none, and else whether it is the box's
  static std::optional<bool> size(const std::vector<std::string_view> &words) {
    if (words.empty() || words.size() > 2) return std::nullopt;
    bool whole = true;
    for (const std::string_view word : words) {
      if (word == "auto" || word == "100%") continue;
      if (word == "cover" || word == "contain") {
        if (words.size() == 2) return std::nullopt;
        continue;
      }
      if (!length_of(word)) return std::nullopt;
      whole = false;
    }
    return whole;
  }

  // False when a browser takes no such layer
  static bool read_layer(std::string_view text, Layer &layer, bool &unknown) {
    static constexpr std::string_view repeats[] = {"repeat", "no-repeat",
                                                   "space", "round"};
    static constexpr std::string_view moves[] = {"scroll", "fixed", "local"};
    static constexpr std::string_view boxes[] = {"border-box", "padding-box",
                                                 "content-box", "text"};
    static constexpr std::string_view sides[] = {"left", "right", "top",
                                                 "bottom", "center"};
    // What the words before were: a place, or the size after it, is in one
    // piece
    enum class Piece : uint8_t { Other, Place, Size };
    Piece piece = Piece::Other;
    std::vector<std::string_view> at;
    std::vector<std::string_view> as;
    int repeat = 0;
    int move = 0;
    int box = 0;
    bool sized = false;
    for (size_t i = 0; i < text.size();) {
      if (text[i] == ' ') {
        ++i;
        continue;
      }
      if (text[i] == '/') {
        if (piece != Piece::Place) return false;
        piece = Piece::Size;
        sized = true;
        ++i;
        continue;
      }
      const size_t end = find_end(text, i, " /");
      const std::string_view word = text.substr(i, end - i);
      i = end;
      if (piece == Piece::Size && as.size() < 2 && size({word})) {
        as.push_back(word);
        continue;
      }
      if (one_of(word, sides) || length_of(word)) {
        // A function that is no length here may be a color or a picture
        const auto length = length_of(word);
        if (!length || length->kind != Kind::Unknown) {
          if (piece != Piece::Place && !at.empty()) return false;
          piece = Piece::Place;
          at.push_back(word);
          continue;
        }
      }
      piece = Piece::Other;
      bool other = false;
      if (const auto color = color_of(word, other)) {
        if (layer.color) return false;
        layer.color = color;
      } else if (word == "repeat-x" || word == "repeat-y") {
        if (repeat > 0) return false;
        repeat = 2;
      } else if (one_of(word, repeats)) {
        if (++repeat > 2) return false;
      } else if (one_of(word, moves)) {
        if (++move > 1) return false;
      } else if (one_of(word, boxes)) {
        if (++box > 2) return false;
        layer.behind = layer.behind && word != "text";
      } else if (!picture(word, layer, unknown)) {
        if (!other || layer.color) return false;
        unknown = true;
      }
    }
    if (!at.empty()) {
      const std::optional<bool> whole = place(at);
      if (!whole) return false;
      layer.whole = *whole;
    }
    if (sized) {
      const std::optional<bool> whole = size(as);
      if (!whole) return false;
      layer.whole = layer.whole && *whole;
    }
    return true;
  }

  static Kind shows_if(bool shows) { return shows ? Kind::Shows : Kind::Hides; }

  // The colors and pictures behind the text
  void background(std::string_view value, bool shorthand) {
    Layer all;
    bool unknown = false;
    size_t gradients = 0;
    for (size_t i = 0; i <= value.size();) {
      const size_t end = find_end(value, i, ",");
      const std::string_view text = trim(value.substr(i, end - i));
      i = end + 1;
      Layer layer;
      if (text.empty()) return;
      if (shorthand ? !read_layer(text, layer, unknown)
                    : !picture(text, layer, unknown))
        return;
      // Only the last has a color
      if (layer.color && end < value.size()) return;
      all.color = layer.color;
      all.whole = all.whole && layer.whole;
      all.behind = all.behind && layer.behind;
      if (!layer.colors.empty() && ++gradients == 1) all.colors = layer.colors;
    }
    if (unknown) return add(Property::Background, Kind::Unknown);
    if (shorthand) {
      add(Property::Background, Kind::Colors, 0,
          all.color ? std::vector<Color>{*all.color} : std::vector<Color>{});
      add(Property::BackgroundSize, shows_if(all.whole));
      add(Property::BackgroundPosition, Kind::Shows);
      add(Property::BackgroundClip, shows_if(all.behind));
    }
    add(Property::BackgroundImage, Kind::Colors, 0, all.colors);
    // Of several pictures, one over the other, only the first is looked at
    if (gradients > 1) add(Property::BackgroundSize, Kind::Hides);
  }

  void display(std::string_view value) {
    static constexpr std::string_view gone[] = {"none", "table-column",
                                                "table-column-group"};
    static constexpr std::string_view shown[] = {"block",
                                                 "inline",
                                                 "inline-block",
                                                 "flex",
                                                 "inline-flex",
                                                 "grid",
                                                 "inline-grid",
                                                 "table",
                                                 "inline-table",
                                                 "table-row",
                                                 "table-cell",
                                                 "table-row-group",
                                                 "table-caption",
                                                 "list-item",
                                                 "table-header-group",
                                                 "flow-root",
                                                 "table-footer-group",
                                                 "-webkit-box",
                                                 "-webkit-flex",
                                                 "-webkit-inline-box",
                                                 "-webkit-inline-flex"};
    if (one_of(value, gone)) add(Property::Display, Kind::Hides);
    else if (value == "contents") // draws no background, which the 1 tells
      add(Property::Display, Kind::Shows, 1);
    else if (one_of(value, shown)) add(Property::Display, Kind::Shows);
    else if (value.find('(') != std::string_view::npos)
      add(Property::Display, Kind::Unknown);
  }

  // One keyword for showing, and others for hiding
  template <size_t N>
  void keyword(Property property, std::string_view word, std::string_view shows,
               const std::string_view (&hides)[N]) {
    if (word == shows) add(property, Kind::Shows);
    else if (one_of(word, hides)) add(property, Kind::Hides);
    else if (word.find('(') != std::string_view::npos)
      add(property, Kind::Unknown);
  }

  void overflow(std::string_view name, std::string_view value) {
    static constexpr std::string_view cuts[] = {"hidden", "clip", "scroll",
                                                "auto"};
    for (const std::string_view word : words_of(value, " "))
      if (one_of(word, cuts)) return add(Property::Overflow, Kind::Hides);
    // One direction alone does not undo the other
    if (name == "overflow") keyword(Property::Overflow, value, "visible", cuts);
  }

  void number(Property property, std::string_view word) {
    std::string_view rest = word;
    const std::optional<double> number = take_number(rest);
    if (number && rest.empty()) add(property, Kind::Px, *number);
    else if (number && rest == "%") add(property, Kind::Px, *number / 100);
    else if (word.find('(') != std::string_view::npos)
      add(property, Kind::Unknown);
  }

  // Goes through the functions of a value, as in "scale(2) rotate(3deg)", with
  // the name and the arguments of each. What is no function is given by its name
  // alone.
  template <typename Each>
  static void functions(std::string_view value, Each each) {
    for (const std::string_view word : words_of(value, " ")) {
      const size_t open = std::min(word.find('('), word.size());
      const size_t inside = std::min(open + 1, word.size());
      const size_t end = word.size() - (word.back() == ')' ? 1 : 0);
      each(word.substr(0, open),
           words_of(word.substr(inside, std::max(end, inside) - inside), " ,"));
    }
  }

  // A plain number, or a percentage as a part of 1
  static std::optional<double> ratio(std::string_view word) {
    const std::optional<double> number = take_number(word);
    if (!number || (!word.empty() && word != "%")) return std::nullopt;
    return word.empty() ? *number : *number / 100;
  }

  static std::optional<double> degrees(std::string_view word) {
    const std::optional<double> number = take_number(word);
    if (!number) return std::nullopt;
    if (word == "deg" || (word.empty() && *number == 0)) return number;
    if (word == "rad") return *number * 57.29578;
    if (word == "turn") return *number * 360;
    if (word == "grad") return *number * 0.9;
    return std::nullopt;
  }

  static bool is_moved_off(const std::vector<std::string_view> &words) {
    return std::any_of(words.begin(), words.end(), [](std::string_view word) {
      const std::optional<Length> length = length_of(word);
      return !length || length->kind == Kind::Unknown || is_far(*length);
    });
  }

  // How small it makes the element, 1 for as large as it is or larger, or 0
  // when that can't be told
  static double least(const std::vector<std::string_view> &words) {
    double out = words.empty() ? 0 : 1;
    for (const std::string_view word : words)
      out = std::min(out, std::abs(ratio(word).value_or(0)));
    return out;
  }

  // One with any function that is not known here counts for hiding
  void transform(std::string_view value) {
    if (value == "none") return add(Property::Transform, Kind::Shows);
    double scale = 1;
    double turned = 0; // all its angles, of those out of the page
    double across = 0;
    double down = 0;
    double all_moves = 0; // whatever their direction
    bool turns = false;   // with which that may change
    bool hides = false;
    functions(value, [&](std::string_view name,
                         const std::vector<std::string_view> &words) {
      const double angle =
          words.empty() ? 0 : std::abs(degrees(words[0]).value_or(90));
      turns = turns || !name.starts_with("translate");
      if (name.starts_with("translate")) {
        hides = hides || is_moved_off(words);
        const auto px = [&words](size_t n) {
          const auto length =
              n < words.size() ? length_of(words[n]) : std::optional<Length>();
          if (!length) return 0.0;
          return length->number * (length->kind == Kind::Em        ? 16
                                   : length->kind == Kind::Percent ? 2
                                                                   : 1);
        };
        all_moves += std::abs(px(0)) + std::abs(px(1));
        if (name == "translatey") {
          down += px(0);
        } else if (name != "translatez") {
          across += px(0);
          down += px(1);
        }
      } else if (name.starts_with("scale")) {
        scale *= least(words);
      } else if (name == "matrix") {
        double m[6] = {0, 0, 0, 0, 0, 0};
        for (size_t i = 0; i < 6 && i < words.size(); ++i)
          m[i] = ratio(words[i]).value_or(0);
        // The smaller of the two scales it comes to
        const double all =
            m[0] * m[0] + m[1] * m[1] + m[2] * m[2] + m[3] * m[3];
        const double area = std::abs(m[0] * m[3] - m[1] * m[2]);
        const double most = std::sqrt(
            (all + std::sqrt(std::max(0.0, all * all - 4 * area * area))) / 2);
        scale *= most > 0 ? std::min(1.0, area / most) : 0;
        all_moves += std::abs(m[4]) + std::abs(m[5]);
        across += m[4];
        down += m[5];
        hides = hides || words.size() != 6;
      } else if (name.starts_with("skew")) {
        for (const std::string_view word : words)
          turned += std::abs(degrees(word).value_or(90));
      } else if (name == "rotatex" || name == "rotatey") {
        turned += angle;
      } else if (name != "rotate" && name != "rotatez" &&
                 name != "perspective") {
        hides = true;
      }
    });
    if (hides || turned > 45 || is_far({Kind::Px, across}) ||
        is_far({Kind::Px, down}) || (turns && all_moves >= k_far_ahead))
      return add(Property::Transform, Kind::Hides);
    // Whether a browser takes it is not checked, so it undoes none before it
    unsure = true;
    add(Property::Transform, Kind::Px, scale);
    unsure = false;
  }

  void filter(std::string_view value) {
    if (value == "none") return add(Property::Filter, Kind::Shows);
    static constexpr std::string_view harmless[] = {
        "grayscale", "sepia", "saturate", "hue-rotate", "drop-shadow"};
    double opacity = 1;
    double brightness = 1;
    double contrast = 1;
    bool hides = false;
    functions(value, [&](std::string_view name,
                         const std::vector<std::string_view> &words) {
      const double amount = words.empty() ? 1 : ratio(words[0]).value_or(-1);
      if (name == "opacity") {
        opacity *= std::clamp(amount, 0.0, 1.0);
      } else if (name == "brightness") {
        brightness *= amount;
        hides = hides || amount < 0.8 || amount > 1.2;
      } else if (name == "contrast") {
        contrast *= amount;
        hides = hides || amount < 0.8 || amount > 1.2;
      } else if (name == "invert") {
        hides = hides || amount < 0 || amount > 0.2;
      } else if (name == "blur") {
        const auto length = words.empty() ? std::optional(Length{Kind::Px, 0})
                                          : length_of(words[0]);
        hides =
            hides || !length || length->kind != Kind::Px || length->number > 1;
      } else if (!one_of(name, harmless)) {
        hides = true;
      }
    });
    for (const double amount : {brightness, contrast})
      hides = hides || amount < 0.8 || amount > 1.2;
    if (hides) return add(Property::Filter, Kind::Hides);
    unsure = true;
    add(Property::Filter, Kind::Px, opacity);
    unsure = false;
  }

  static bool is_far(const Length &length, double em = 16) {
    if (length.kind == Kind::Percent) return std::abs(length.number) >= 100;
    const double px = length.number * (length.kind == Kind::Em ? em : 1);
    return px <= k_far_back || px >= k_far_ahead;
  }

  // One to four values: top, right, bottom, left
  void sides(std::string_view value, std::optional<Property> top,
             std::optional<Property> right, std::optional<Property> bottom,
             std::optional<Property> left) {
    const auto words = words_of(value, " ");
    if (words.empty() || words.size() > 4) return;
    for (const std::string_view word : words)
      if (!read_length(Property::Left, word)) return;
    const std::string_view one = words[0];
    const std::string_view two = words.size() > 1 ? words[1] : one;
    if (top) add_length(*top, one);
    if (right) add_length(*right, two);
    if (bottom) add_length(*bottom, words.size() > 2 ? words[2] : one);
    if (left) add_length(*left, words.size() > 3 ? words[3] : two);
  }

  // Of a property of which one value is known to hide nothing, and any other
  // may
  void harmless(Property property, std::string_view value,
                std::initializer_list<std::string_view> values) {
    add(property, shows_if(std::find(values.begin(), values.end(), value) !=
                           values.end()));
  }

  static bool has_word(std::string_view value, std::string_view word) {
    const auto words = words_of(value, " ");
    return std::find(words.begin(), words.end(), word) != words.end();
  }

  void white_space(std::string_view value) {
    static constexpr std::string_view keeps[] = {
        "pre",      "pre-wrap",        "pre-line",       "break-spaces",
        "preserve", "preserve-breaks", "preserve-spaces"};
    static constexpr std::string_view others[] = {"normal", "nowrap",
                                                  "collapse", "wrap"};
    for (const std::string_view word : words_of(value, " ")) {
      if (one_of(word, keeps)) return add(Property::WhiteSpace, Kind::Px, 1);
      if (!one_of(word, others)) return;
    }
    add(Property::WhiteSpace, Kind::Px, 0);
  }

  void read(std::string_view name, std::string_view value) {
    static constexpr std::pair<std::string_view, Property> lengths[] = {
        {"width", Property::Width},
        {"height", Property::Height},
        {"max-width", Property::MaxWidth},
        {"max-height", Property::MaxHeight},
        {"inline-size", Property::Width},
        {"block-size", Property::Height},
        {"max-inline-size", Property::MaxWidth},
        {"max-block-size", Property::MaxHeight},
        {"left", Property::Left},
        {"top", Property::Top},
        {"right", Property::Right},
        {"bottom", Property::Bottom},
        {"inset-inline-start", Property::Left},
        {"inset-inline-end", Property::Right},
        {"inset-block-start", Property::Top},
        {"inset-block-end", Property::Bottom},
        {"margin-left", Property::MarginLeft},
        {"margin-top", Property::MarginTop},
        {"margin-right", Property::MarginRight},
        {"margin-inline-end", Property::MarginRight},
        {"margin-inline-start", Property::MarginLeft},
        {"margin-block-start", Property::MarginTop},
        {"text-indent", Property::TextIndent},
        {"-webkit-logical-width", Property::Width},
        {"-webkit-logical-height", Property::Height},
        {"-webkit-max-logical-width", Property::MaxWidth},
        {"-webkit-max-logical-height", Property::MaxHeight},
        {"-webkit-margin-start", Property::MarginLeft},
        {"-webkit-margin-end", Property::MarginRight},
        {"-webkit-margin-before", Property::MarginTop}};
    static constexpr std::pair<std::string_view, Property> others[] = {
        {"display", Property::Display},
        {"content-visibility", Property::ContentVisibility},
        {"visibility", Property::Visibility},
        {"opacity", Property::Opacity},
        {"-webkit-opacity", Property::Opacity},
        {"zoom", Property::Zoom},
        {"font-size", Property::FontSize},
        {"font", Property::FontSize},
        {"font-size-adjust", Property::FontSizeAdjust},
        {"line-height", Property::LineHeight},
        {"white-space", Property::WhiteSpace},
        {"white-space-collapse", Property::WhiteSpace},
        {"letter-spacing", Property::LetterSpacing},
        {"color", Property::Color},
        {"-webkit-text-fill-color", Property::Fill},
        {"-webkit-text-stroke", Property::Stroke},
        {"-webkit-text-stroke-width", Property::Stroke},
        {"-webkit-text-security", Property::Masking},
        {"background", Property::Background},
        {"background-color", Property::Background},
        {"background-image", Property::BackgroundImage},
        {"background-size", Property::BackgroundSize},
        {"-webkit-background-size", Property::BackgroundSize},
        {"background-position", Property::BackgroundPosition},
        {"background-position-x", Property::BackgroundPosition},
        {"background-position-y", Property::BackgroundPosition},
        {"background-clip", Property::BackgroundClip},
        {"-webkit-background-clip", Property::BackgroundClip},
        {"overflow", Property::Overflow},
        {"overflow-x", Property::Overflow},
        {"overflow-y", Property::Overflow},
        {"overflow-inline", Property::Overflow},
        {"overflow-block", Property::Overflow},
        {"position", Property::Position},
        {"inset", Property::Left},
        {"inset-inline", Property::Left},
        {"inset-block", Property::Top},
        {"margin", Property::MarginLeft},
        {"margin-inline", Property::MarginLeft},
        {"margin-block", Property::MarginTop},
        {"clip", Property::Clip},
        {"clip-path", Property::ClipPath},
        {"-webkit-clip-path", Property::ClipPath},
        {"transform", Property::Transform},
        {"-webkit-transform", Property::Transform},
        {"scale", Property::Scale},
        {"translate", Property::Translate},
        {"rotate", Property::Rotate},
        {"filter", Property::Filter},
        {"-webkit-filter", Property::Filter},
        {"mask", Property::Mask},
        {"mask-image", Property::Mask},
        {"-webkit-mask", Property::Mask},
        {"-webkit-mask-image", Property::Mask},
        {"-webkit-mask-box-image", Property::Mask},
        {"mix-blend-mode", Property::Blend},
        {"offset", Property::OffsetPath},
        {"offset-path", Property::OffsetPath},
        {"animation", Property::Animation},
        {"animation-name", Property::Animation},
        {"-webkit-animation", Property::Animation},
        {"-webkit-animation-name", Property::Animation},
        {"color-scheme", Property::ColorScheme},
        {"contain", Property::Contain},
        {"container-type", Property::Contain},
        {"content", Property::Content},
        {"all", Property::All}};
    std::optional<Property> found;
    bool measured = false;
    for (const auto &[known, one] : others)
      if (name == known) found = one;
    for (const auto &[known, one] : lengths) {
      if (name != known) continue;
      found = one;
      measured = true;
    }
    if (!found) return;
    const Property property = *found;

    // What takes its value from elsewhere, and what goes back to the browser's
    // own style
    static constexpr std::string_view elsewhere[] = {
        "var(", "env(", "attr(", "if(", "inherit(", "random-item("};
    const bool open =
        value.starts_with("revert") ||
        std::any_of(std::begin(elsewhere), std::end(elsewhere),
                    [&](std::string_view one) {
                      return value.find(one) != std::string_view::npos;
                    });
    if (property == Property::All || open) {
      if (property == Property::WhiteSpace) return;
      const bool part = property == Property::LineHeight ||
                        property == Property::BackgroundSize ||
                        property == Property::BackgroundPosition ||
                        property == Property::BackgroundClip;
      return add(property, part ? Kind::Hides : Kind::Unknown);
    }
    const bool unset = value == "unset";
    if (value == "inherit" || (unset && is_inherited(property)))
      return add(property, Kind::Inherit);
    if (value == "initial" || unset) {
      // One direction alone does not undo the other
      if (name.starts_with("overflow-")) return;
      if (name == "background") add(Property::BackgroundImage, Kind::Initial);
      return add(property, Kind::Initial);
    }
    if (measured) return add_length(property, value);

    static constexpr std::string_view hidden[] = {"hidden", "collapse"};
    static constexpr std::string_view moved[] = {"absolute", "fixed",
                                                 "relative", "sticky"};
    switch (property) {
    case Property::Display:
      return display(value);
    case Property::Visibility:
    case Property::ContentVisibility:
      if (value == "auto" && property == Property::ContentVisibility)
        return add(property, Kind::Shows);
      return keyword(property, value, "visible", hidden);
    case Property::Opacity:
      return number(property, value);
    case Property::Zoom:
      if (value == "normal") return add(property, Kind::Px, 1);
      return number(property, value);
    case Property::FontSize:
      return name == "font" ? font(value) : font_size(value);
    case Property::FontSizeAdjust: {
      // "0.5", or "ex-height 0.5"
      const auto words = words_of(value, " ");
      const std::optional<double> number = ratio(words.back());
      return add(property, shows_if(!number || *number >= 0.3));
    }
    case Property::LineHeight:
      return line_height(value);
    case Property::WhiteSpace:
      return white_space(value);
    case Property::LetterSpacing: {
      const auto length = length_of(value);
      if (value != "normal" && !length) return;
      return add(property,
                 shows_if(!length ||
                          (length->kind == Kind::Px && length->number > -3) ||
                          (length->kind == Kind::Em && length->number > -0.2)));
    }
    case Property::Color:
    case Property::Fill:
      return color(property, value);
    case Property::Stroke: {
      bool thick = false;
      for (const std::string_view word : words_of(value, " ")) {
        const auto length = length_of(word);
        thick = thick || word == "medium" || word == "thick" ||
                (length && (length->kind != Kind::Px || length->number > 1));
      }
      return add(property, shows_if(!thick));
    }
    case Property::Background:
      if (name == "background") return background(value, true);
      return color(property, value);
    case Property::BackgroundImage:
      return background(value, false);
    case Property::BackgroundSize:
      if (const auto whole = size(words_of(value, " ")))
        add(property, shows_if(*whole));
      else if (value.find(',') != std::string_view::npos)
        add(property, Kind::Hides);
      return;
    case Property::BackgroundPosition:
      if (const auto whole = place(words_of(value, " ")))
        add(property, shows_if(*whole));
      else if (value.find(',') != std::string_view::npos)
        add(property, Kind::Hides);
      return;
    case Property::BackgroundClip:
      return harmless(property, value,
                      {"border-box", "padding-box", "content-box"});
    case Property::Overflow:
      return overflow(name, value);
    case Property::Position:
      return keyword(property, value, "static", moved);
    case Property::Left:
      if (name == "inset")
        return sides(value, Property::Top, Property::Right, Property::Bottom,
                     Property::Left);
      return sides(value, Property::Left, Property::Right, {}, {});
    case Property::Top:
      return sides(value, Property::Top, Property::Bottom, {}, {});
    case Property::MarginLeft:
      if (name == "margin")
        return sides(value, Property::MarginTop, Property::MarginRight, {},
                     Property::MarginLeft);
      return sides(value, Property::MarginLeft, Property::MarginRight, {}, {});
    case Property::MarginTop:
      return sides(value, Property::MarginTop, {}, {}, {});
    case Property::Clip:
    case Property::ClipPath:
      if (value.find('(') != std::string_view::npos) add(property, Kind::Hides);
      else if (value == (name == "clip" ? "auto" : "none"))
        add(property, Kind::Shows);
      return;
    case Property::Transform:
      return transform(value);
    case Property::Scale:
      if (value == "none") return add(property, Kind::Shows);
      unsure = true;
      add(property, Kind::Px, least(words_of(value, " ")));
      unsure = false;
      return;
    case Property::Translate:
      if (value == "none") return add(property, Kind::Shows);
      if (is_moved_off(words_of(value, " "))) add(property, Kind::Hides);
      return;
    case Property::Rotate:
      if (value == "none") return add(property, Kind::Shows);
      if (!degrees(value)) add(property, Kind::Hides);
      return;
    case Property::Filter:
      return filter(value);
    case Property::Blend:
      return harmless(property, value, {"normal"});
    case Property::ColorScheme:
      return add(property,
                 shows_if(value.find("dark") == std::string_view::npos ||
                          value.find("light") != std::string_view::npos));
    case Property::Contain:
      return add(property,
                 shows_if(value != "strict" && !has_word(value, "size")));
    case Property::Content:
      // A picture in the place of what is in the element
      return add(property, shows_if(value.find('(') == std::string_view::npos));
    default: // a mask, masked characters, a path, an animation
      return harmless(property, value, {"none"});
    }
  }
};

// Adds the declaration "name: value" to the reader's
void read_declaration(std::string_view text, Reader &reader) {
  const size_t colon = text.find(':');
  if (colon == std::string_view::npos) return;
  const std::string name = lower(trim(unmarked(text.substr(0, colon))));
  std::string value = lower(trim(text.substr(colon + 1)));
  // An escape in a number makes it none, and old names are of some browsers only
  reader.doubted = std::erase(value, '\x03') > 0 || name == "-webkit-opacity" ||
                   name.starts_with("-webkit-margin-") ||
                   name.starts_with("-webkit-logical-") ||
                   name.starts_with("-webkit-max-logical-");
  std::replace(value.begin(), value.end(), '\x02', ' ');
  reader.important = false;
  static constexpr std::string_view important = "important";
  if (value.size() > important.size() &&
      value.compare(value.size() - important.size(), important.size(),
                    important) == 0) {
    const std::string_view rest = trim(
        std::string_view(value).substr(0, value.size() - important.size()));
    if (!rest.empty() && rest.back() == '!') {
      reader.important = true;
      value = std::string(trim(rest.substr(0, rest.size() - 1)));
    }
  }
  if (!value.empty()) reader.read(name, value);
}

// --- Conditions ---

enum class Truth : uint8_t { No, Unsure, Yes };

// One feature of a media query, without its brackets
Truth feature(std::string_view text) {
  const size_t colon = text.find(':');
  if (colon == std::string_view::npos) return Truth::Unsure;
  const std::string_view name = trim(text.substr(0, colon));
  const std::string_view value = trim(text.substr(colon + 1));
  if (name == "prefers-color-scheme" && (value == "dark" || value == "light"))
    return value == "light" ? Truth::Yes : Truth::No;
  if (name.size() < 5 ||
      (name.substr(0, 4) != "min-" && name.substr(0, 4) != "max-"))
    return Truth::Unsure;
  const std::string_view what = name.substr(4);
  const double have = what == "width"          ? k_page_width
                      : what == "device-width" ? k_screen_width
                                               : -1;
  const auto length = length_of(value);
  if (have < 0 || !length ||
      (length->kind != Kind::Px && length->kind != Kind::Em) ||
      value.find('(') != std::string_view::npos)
    return Truth::Unsure;
  const double px = length->number * (length->kind == Kind::Em ? 16 : 1);
  return (name[1] == 'i' ? have >= px : have <= px) ? Truth::Yes : Truth::No;
}

// "only screen and (min-width: 600px) and ...", or the features alone. Any
// other is unsure
Truth media_query(std::string_view text) {
  const std::vector<std::string_view> words = words_of(text, " ");
  size_t i = 0;
  const bool negated = !words.empty() && words[0] == "not";
  if (negated || (!words.empty() && words[0] == "only")) ++i;
  if (i == words.size() || (words[0] == "only" && words[1][0] == '('))
    return Truth::Unsure;
  Truth out = Truth::Yes;
  for (bool first = true; i < words.size(); first = false) {
    if (!first && (words[i++] != "and" || i == words.size()))
      return Truth::Unsure;
    const std::string_view word = words[i++];
    Truth one = Truth::Unsure;
    if (word.size() > 2 && word.front() == '(' && word.back() == ')')
      one = feature(word.substr(1, word.size() - 2));
    else if (!first) return Truth::Unsure;
    else if (word == "all" || word == "screen") one = Truth::Yes;
    else if (word == "print" || word == "speech") one = Truth::No;
    // One that is unsure may be one that no browser takes
    if (one == Truth::Unsure) return Truth::Unsure;
    out = std::min(out, one);
  }
  if (!negated) return out;
  return out == Truth::Yes ? Truth::No : Truth::Yes;
}

// `text` in lower case
Truth media(std::string_view text) {
  Truth out = trim(text).empty() ? Truth::Yes : Truth::No;
  for (size_t i = 0; i < text.size();) {
    const size_t end = find_end(text, i, ",");
    out = std::max(out, media_query(trim(text.substr(i, end - i))));
    i = end + 1;
  }
  return out;
}

} // namespace

std::vector<Declaration> read_declarations(std::string_view css) {
  const std::string text = normalize(css);
  Reader reader;
  for (size_t i = 0; i < text.size();) {
    const size_t end = find_end(text, i, ";");
    read_declaration(std::string_view(text).substr(i, end - i), reader);
    i = end + 1;
  }
  return std::move(reader.out);
}

std::optional<Color> attribute_color(std::string_view text) {
  while (!text.empty() && static_cast<unsigned char>(text.front()) <= ' ')
    text.remove_prefix(1);
  while (!text.empty() && static_cast<unsigned char>(text.back()) <= ' ')
    text.remove_suffix(1);
  std::string s = lower(text.substr(0, 128));
  if (s.empty() || s == "transparent") return std::nullopt;
  if (const auto named = named_color(s)) return named;
  if (s.size() == 4 && s[0] == '#')
    if (const auto short_form = hex_color(std::string_view(s).substr(1)))
      return short_form;
  // Any other text is a color too: what is no digit counts as 0, and each
  // third gives one part of the color
  if (s[0] == '#') s.erase(0, 1);
  for (char &c : s)
    if (hex_digit(c) < 0) c = '0';
  while (s.empty() || s.size() % 3 != 0)
    s += '0';
  size_t length = s.size() / 3;
  size_t from = length > 8 ? length - 8 : 0;
  while (length - from > 2 && s[from] == '0' && s[length + from] == '0' &&
         s[2 * length + from] == '0')
    ++from;
  double parts[3];
  for (size_t i = 0; i < 3; ++i) {
    const size_t at = i * length + from;
    parts[i] = length - from == 1
                   ? hex_digit(s[at])
                   : hex_digit(s[at]) * 16 + hex_digit(s[at + 1]);
  }
  return Color{parts[0], parts[1], parts[2], 1};
}

const std::string *Styled::attribute(std::string_view name) const {
  for (const Attribute &one : attributes)
    if (one.name == name) return one.refused ? nullptr : &one.value;
  return nullptr;
}

void Cascade::offer(const Declaration &declaration, uint64_t weight,
                    size_t rule, bool unsure) {
  if (declaration.important) weight |= k_important_weight;
  offers_.push_back({&declaration, weight, rule, unsure || declaration.unsure});
}

std::vector<Cascade::Offer> Cascade::candidates() const {
  // The strongest of each property that is sure, as one more than its place
  size_t best[static_cast<size_t>(Property::Count)] = {};
  const auto best_of = [&](const Offer &offer) -> size_t & {
    return best[static_cast<size_t>(offer.declaration->property)];
  };
  for (size_t i = 0; i < offers_.size(); ++i) {
    size_t &at = best_of(offers_[i]);
    if (!offers_[i].unsure &&
        (at == 0 || offers_[i].weight >= offers_[at - 1].weight))
      at = i + 1;
  }
  std::vector<Offer> out;
  for (size_t i = 0; i < offers_.size(); ++i) {
    const Offer &offer = offers_[i];
    const size_t at = best_of(offer);
    if (at == i + 1 ||
        (offer.unsure && (at == 0 || offer.weight > offers_[at - 1].weight ||
                          (offer.weight == offers_[at - 1].weight && i >= at))))
      out.push_back(offer);
  }
  return out;
}

// --- How it looks ---

bool Palette::shows(double part) const {
  const Color &ink = fill ? *fill : color;
  return std::any_of(behind.begin(), behind.end(), [&](const Color &under) {
    return !same_color(blend(ink, under), under, part);
  });
}

bool Look::shows_text() const {
  return !gone && !invisible && !(cut && flat) && opacity >= k_min_opacity &&
         font_px * scale >= k_min_font_px &&
         std::all_of(palettes.begin(), palettes.end(),
                     [&](const Palette &one) { return one.shows(opacity); });
}

namespace {

// The declarations that make the colors of an element, when those of some
// unsure rules count
struct Colors {
  const Declaration *color{nullptr};
  const Declaration *fill{nullptr};
  const Declaration *under{nullptr};
  const Declaration *image{nullptr};

  // False when it is none of these
  bool take(const Declaration &d) {
    if (d.property == Property::Color) color = &d;
    else if (d.property == Property::Fill) fill = &d;
    else if (d.property == Property::Background) under = &d;
    else if (d.property == Property::BackgroundImage) image = &d;
    else return false;
    return true;
  }

  Palette in(const Palette &parent) const {
    Palette out = parent;
    if (color != nullptr && color->kind == Kind::Colors)
      out.color = color->colors.front();
    else if (color != nullptr && color->kind == Kind::Initial)
      out.color = Color{};
    if (fill != nullptr && fill->kind == Kind::Colors)
      out.fill = fill->colors.front();
    else if (fill != nullptr && fill->kind == Kind::Initial) out.fill.reset();
    const auto own = [&](const Color &one) {
      return one.current ? out.color : one;
    };
    if (under != nullptr && under->kind == Kind::Colors &&
        !under->colors.empty()) {
      for (Color &behind : out.behind)
        behind = blend(own(under->colors.front()), behind);
    }
    if (image != nullptr && !image->colors.empty()) {
      const Color behind = out.behind.front();
      out.behind.clear();
      for (const Color &stop : image->colors)
        if (out.behind.size() < 8)
          out.behind.push_back(blend(own(stop), behind));
    }
    return out;
  }
};

// The palettes of an element whose parent has those of `look`. `drawn` is
// whether what is behind the text is sure to be drawn there, and `whole` the
// same of a picture.
void color_in(Look &look, const std::vector<Cascade::Offer> &candidates,
              bool drawn, bool whole) {
  // What is sure, that with all that is unsure, and with each rule of that
  Colors sure;
  Colors all;
  bool any = false;
  std::vector<size_t> rules;
  std::vector<Cascade::Offer> ordered;
  for (const Cascade::Offer &offer : candidates) {
    Colors none;
    if (!none.take(*offer.declaration)) continue;
    any = true;
    ordered.push_back(offer);
    if (!offer.unsure) sure.take(*offer.declaration);
    else if (rules.empty() || rules.back() != offer.rule)
      rules.push_back(offer.rule);
  }
  if (!any) return;
  std::stable_sort(
      ordered.begin(), ordered.end(),
      [](const auto &a, const auto &b) { return a.weight < b.weight; });
  for (const Cascade::Offer &offer : ordered)
    all.take(*offer.declaration);
  std::vector<Colors> ways{sure};
  if (!rules.empty()) ways.push_back(all);
  if (rules.size() > 1) {
    for (const size_t rule : rules) {
      if (ways.size() > k_max_palettes) break;
      Colors one = sure;
      for (const Cascade::Offer &offer : ordered)
        if (offer.unsure && offer.rule == rule) one.take(*offer.declaration);
      ways.push_back(one);
    }
  }
  for (size_t i = 0, count = ways.size(); i < count; ++i) {
    Colors less = ways[i];
    if (!whole && less.image != nullptr) {
      less.image = nullptr;
      ways.push_back(less);
    }
    if (!drawn && (less.under != nullptr || less.image != nullptr)) {
      less.under = less.image = nullptr;
      ways.push_back(less);
    }
  }
  std::vector<Palette> out;
  for (const Palette &parent : look.palettes) {
    for (const Colors &way : ways) {
      Palette one = way.in(parent);
      if (std::find(out.begin(), out.end(), one) == out.end())
        out.push_back(std::move(one));
      // Too many to tell whether the text shows in each
      if (out.size() > k_max_palettes) {
        look.gone = true;
        return;
      }
    }
  }
  look.palettes = std::move(out);
}

} // namespace

Look look_of(const Look &parent, const Cascade &cascade, bool grows) {
  Look out = parent;
  out.tiny = false;
  if (out.gone) return out; // nothing in it shows again
  const std::vector<Cascade::Offer> candidates = cascade.candidates();
  if (candidates.empty()) return out;

  // A property with a value that is sure has that and not the parent's, which
  // the unsure ones only add to
  constexpr double none = std::numeric_limits<double>::infinity();
  bool has_font = false;
  for (const Cascade::Offer &offer : candidates) {
    if (offer.unsure) continue;
    switch (offer.declaration->property) {
    case Property::Visibility:
      out.invisible = false;
      break;
    case Property::LineHeight:
      out.flat = false;
      break;
    case Property::FontSize:
      has_font = true;
      break;
    default:
      break;
    }
  }
  double font = has_font ? none : parent.font_px;
  double em = parent.font_px;
  for (const Cascade::Offer &offer : candidates) {
    const Declaration &d = *offer.declaration;
    if (d.property != Property::FontSize) continue;
    if (d.kind == Kind::Px) em = std::max(em, d.number);
    else if (d.kind == Kind::Em) em = std::max(em, parent.font_px * d.number);
    else if (d.kind == Kind::Percent)
      em = std::max(em, parent.font_px * d.number / 100);
  }
  double opacity = none;
  double scales[3] = {none, none, none};
  double filter = none;
  bool overflow = false;
  bool moved = false;
  bool small = false;
  bool low = false;
  bool far = false;
  bool drawn = true;
  bool whole = true;
  for (const Cascade::Offer &offer : candidates) {
    const Declaration &d = *offer.declaration;
    const bool hides = d.kind == Kind::Hides;
    const bool inherits = d.kind == Kind::Inherit;
    const bool measured =
        d.kind == Kind::Px || d.kind == Kind::Em || d.kind == Kind::Percent;
    if (d.kind == Kind::Unknown || (hides && d.property <= Property::All)) {
      out.gone = true;
      return out;
    }
    const auto least = [&](double &value, double parents) {
      if (d.kind == Kind::Px)
        value = std::min(value, std::clamp(d.number, 0.0, 1.0));
      else if (inherits) value = std::min(value, parents);
      else value = std::min(value, 1.0);
    };
    switch (d.property) {
    case Property::Display:
      drawn = drawn && d.number == 0;
      break;
    case Property::Visibility:
      out.invisible = out.invisible || hides || (inherits && parent.invisible);
      break;
    case Property::Opacity:
      least(opacity, parent.opacity);
      break;
    case Property::Filter:
      least(filter, 1);
      break;
    case Property::Zoom:
      least(scales[0], parent.scale);
      break;
    case Property::Transform:
      least(scales[1], parent.scale);
      break;
    case Property::Scale:
      least(scales[2], parent.scale);
      break;
    case Property::FontSize:
      if (d.kind == Kind::Px) font = std::min(font, d.number);
      else if (d.kind == Kind::Em)
        font = std::min(font, parent.font_px * d.number);
      else if (d.kind == Kind::Percent)
        font = std::min(font, parent.font_px * d.number / 100);
      else font = std::min(font, inherits ? parent.font_px : 16);
      break;
    case Property::LineHeight:
      out.flat = out.flat || hides || (inherits && parent.flat);
      break;
    case Property::WhiteSpace:
      if (!inherits) out.pre = d.number != 0;
      break;
    case Property::BackgroundSize:
    case Property::BackgroundPosition:
      whole = whole && !hides && !inherits;
      break;
    case Property::BackgroundClip:
      drawn = drawn && !hides && !inherits;
      break;
    case Property::Width:
    case Property::Height:
    case Property::MaxWidth:
    case Property::MaxHeight:
      if (!inherits && !(d.kind == Kind::Px && d.number <= 5) &&
          !(d.kind == Kind::Em && d.number <= 0.3) &&
          !(d.kind == Kind::Percent && d.number <= 0.5))
        break;
      small = true;
      low = low || d.property == Property::Height ||
            d.property == Property::MaxHeight;
      break;
    case Property::Overflow:
      overflow = overflow || hides || inherits;
      break;
    case Property::Position:
      moved = moved || hides || inherits;
      break;
    case Property::Left:
    case Property::Top:
    case Property::Right:
    case Property::Bottom:
      far = far || inherits ||
            (measured && Reader::is_far({d.kind, d.number}, em));
      break;
    case Property::MarginLeft:
    case Property::MarginTop:
    case Property::MarginRight:
    case Property::TextIndent:
      if (measured && Reader::is_far({d.kind, d.number}, em)) out.gone = true;
      break;
    default:
      break;
    }
  }
  // Bounded, so that a part of it is a number too
  out.font_px = std::min(font, 1e4);
  out.opacity *= std::min(opacity, 1.0) * std::min(filter, 1.0);
  for (const double scale : scales)
    out.scale *= std::min(scale, 1.0);
  out.cut = out.cut || overflow;
  out.tiny = small;
  out.gone = out.gone || (overflow && small) || (moved && far) ||
             (parent.cut && low && !grows);
  drawn = drawn && (grows || !small);
  // An element that is not visible draws nothing behind one in it that is
  color_in(out, candidates, drawn && !out.invisible, whole);
  return out;
}

// --- Style sheets ---

bool StyleSheets::add(const std::string &css, const std::string &media_text,
                      bool unsure) {
  const Truth applies = media(lower(normalize(media_text)));
  if (applies == Truth::No) return true;
  return read_block(normalize(css),
                    unsure || applies == Truth::Unsure ? Trust::Unsure
                                                       : Trust::Sure,
                    nullptr, 0);
}

// The rules of a sheet or, with `parents`, of a block in a rule for them, which
// has declarations too
bool StyleSheets::read_block(std::string_view css, Trust trust,
                             const Selectors *parents, int depth) {
  Reader own;
  size_t i = 0;
  while (i < css.size()) {
    if (css[i] == ' ' || css[i] == ';') {
      ++i;
      continue;
    }
    // Left from when a page hid its styles from old browsers
    if (depth == 0 && css.substr(i, 4) == "<!--") {
      i += 4;
      continue;
    }
    if (depth == 0 && css.substr(i, 3) == "-->") {
      i += 3;
      continue;
    }
    const bool at = css[i] == '@';
    const size_t end = find_end(css, i, at || parents != nullptr ? ";{" : "{");
    const std::string_view head = trim(css.substr(i, end - i));
    if (end == css.size() || css[end] == ';') {
      if (!at && parents != nullptr) read_declaration(head, own);
      // The rules are for the elements of another language then
      if (at && lower(unmarked(head)).starts_with("@namespace"))
        trust = std::max(trust, Trust::Unsure);
      i = end + 1;
      continue;
    }
    const size_t close = find_end(css, end + 1, "}");
    const std::string_view body = css.substr(end + 1, close - end - 1);
    i = close + 1;
    if (depth == k_max_nesting) return false;
    // What is declared before a rule in this one comes before it
    if (parents != nullptr && !own.out.empty()) {
      add_rules(*parents, std::exchange(own.out, {}), trust);
      if (rules_.size() > k_max_rules) return false;
    }
    if (at) {
      std::string rule = lower(unmarked(head));
      std::replace(rule.begin(), rule.end(), '\x02', ' ');
      const std::string name = rule.substr(0, rule.find_first_of(" (\""));
      Trust inner = trust;
      if (name == "@media") {
        const Truth applies = media(std::string_view(rule).substr(6));
        if (applies == Truth::No) continue;
        if (applies == Truth::Unsure) inner = std::max(trust, Trust::Unsure);
      } else if (name == "@supports" || name == "@container" ||
                 name == "@document" || name == "@-moz-document") {
        inner = std::max(trust, Trust::Unsure);
      } else if (name == "@layer" || name == "@scope" ||
                 name == "@starting-style") {
        inner = Trust::Ahead; // with an order of their own
      } else {
        continue; // as @font-face, @keyframes and @page
      }
      if (!read_block(body, inner, parents, depth + 1)) return false;
      continue;
    }
    if (parents == nullptr) {
      const Selectors read = read_selectors(head);
      if (read.complex || !read_block(body, trust, &read, depth + 1))
        return false;
      continue;
    }
    // A rule in a rule: in "b &", for the elements of the rule around it, when
    // they are somewhere, and else for what it names, wherever that is
    bool within = false;
    std::string names;
    for (size_t from = 0; from <= head.size();) {
      const size_t to = find_end(head, from, ",");
      const std::string_view one = trim(head.substr(from, to - from));
      from = to + 1;
      const size_t place = one.rfind('&');
      if (one == "&" ||
          (place != std::string_view::npos && place > 0 &&
           one.find_first_of(" >+~)]", place) == std::string_view::npos)) {
        within = true;
        continue;
      }
      if (!names.empty()) names += ',';
      names += one;
    }
    std::replace(names.begin(), names.end(), '&', '*');
    // Each of the two reads the block
    if (within && !names.empty() && depth > 2) return false;
    if (within && !read_block(body, Trust::Ahead, parents, depth + 1))
      return false;
    if (names.empty()) continue;
    const Selectors read = read_selectors(names);
    if (read.complex || !read_block(body, Trust::Ahead, &read, depth + 1))
      return false;
  }
  if (parents != nullptr && !own.out.empty())
    add_rules(*parents, std::move(own.out), trust);
  return rules_.size() <= k_max_rules;
}

void StyleSheets::add_rules(const Selectors &selectors,
                            std::vector<Declaration> declarations,
                            Trust trust) {
  const size_t first = declarations_.size();
  std::move(declarations.begin(), declarations.end(),
            std::back_inserter(declarations_));
  for (const Selector &selector : selectors.list) {
    if (rules_.size() > k_max_rules) return;
    const Compound &own = selector.compounds.back();
    const std::string key = !own.id.empty()        ? "#" + own.id
                            : !own.classes.empty() ? "." + own.classes.front()
                                                   : own.tag;
    by_key_[key].push_back(rules_.size());
    // The later of two rules as specific as each other wins
    const uint64_t specificity =
        trust == Trust::Ahead ? k_most_specific : selector.specificity;
    const uint64_t weight = specificity << 24 | (rules_.size() + 1);
    rules_.push_back({selector, first, declarations_.size(), weight,
                      trust != Trust::Sure || selectors.unsure});
  }
}

// One selector that a browser does not know takes the others of its list with
// it, so the whole list is unsure then
StyleSheets::Selectors StyleSheets::read_selectors(std::string_view css) {
  std::string text = unmarked(css);
  Selectors out;
  // Two names with a comment between them are not one
  for (size_t i = text.find('\x02'); i != std::string::npos;
       i = text.find('\x02', i + 1))
    out.unsure =
        out.unsure ||
        (i > 0 && i + 1 < text.size() && is_name(text[i - 1]) &&
         (is_name(text[i + 1]) || text[i + 1] == '\x01' || text[i + 1] == '('));
  std::erase(text, '\x02');
  for (size_t i = 0; i <= text.size();) {
    const size_t end = find_end(text, i, ",");
    if (end - i > k_max_selector_bytes) {
      out.complex = true;
      break;
    }
    Selector one;
    if (read_selector(trim(std::string_view(text).substr(i, end - i)), one,
                      out))
      out.list.push_back(std::move(one));
    out.complex = out.complex || out.list.size() > k_max_rules;
    if (out.complex) break;
    i = end + 1;
  }
  return out;
}

// False when it can select no element of a mail, as "a:hover"
bool StyleSheets::read_selector(std::string_view text, Selector &out,
                                Selectors &list) {
  bool &unsure = list.unsure;
  // What a reader's pointer or keys do, and what is no element
  static constexpr std::string_view never[] = {
      "hover",  "focus",        "active",       "visited",
      "target", "focus-within", "focus-visible"};
  static constexpr std::string_view pieces[] = {"before", "after", "marker",
                                                "placeholder", "selection"};
  // The attributes that a mail keeps as they were
  static constexpr std::string_view kept[] = {
      "class", "align",  "valign", "width", "height", "bgcolor",
      "color", "dir",    "lang",   "title", "alt",    "border",
      "size",  "hidden", "role",   "face",  "style"};
  // Those whose capitals are as small letters to HTML
  static constexpr std::string_view either[] = {
      "align",  "alink",    "axis",   "bgcolor", "charset", "clear",
      "color",  "compact",  "dir",    "face",    "frame",   "hreflang",
      "lang",   "language", "link",   "media",   "method",  "nowrap",
      "rel",    "rev",      "rules",  "scope",   "shape",   "target",
      "text",   "type",     "valign", "vlink",   "checked", "disabled",
      "noshade"};
  bool selects = true;
  bool fresh = true; // whether the next piece begins a compound
  bool child = false;
  bool named = false; // whether the compound has a piece
  bool ahead = false; // may be more specific than it seems
  uint64_t a = 0;
  uint64_t b = 0;
  uint64_t c = 0;
  size_t i = 0;
  const auto name_at = [&](size_t from) {
    size_t end = from;
    while (end < text.size() && (is_name(text[end]) || text[end] == '\x01'))
      end += text[end] == '\x01' ? 2 : 1;
    end = std::min(end, text.size());
    i = end;
    if (end - from > k_max_name_bytes) list.complex = true;
    return plain(text.substr(from, end - from));
  };
  while (i < text.size()) {
    const char next = text[i];
    if (next == ' ' || next == '>' || next == '+' || next == '~') {
      if (next == '+' || next == '~') {
        // What comes before a sibling is not looked at
        unsure = true;
        if (!out.compounds.empty()) {
          child = out.compounds.back().child;
          out.compounds.pop_back();
        }
      } else if (next == '>') {
        unsure = unsure || child || out.compounds.empty();
        child = true;
      }
      fresh = true;
      ++i;
      continue;
    }
    if (fresh) {
      out.compounds.emplace_back();
      out.compounds.back().child = child;
      fresh = child = named = false;
    }
    Compound &compound = out.compounds.back();
    if (out.compounds.size() > k_max_compounds ||
        compound.classes.size() + compound.tests.size() > k_max_compounds) {
      list.complex = true;
      return false;
    }
    // The name of an element comes first, and begins with no digit
    if ((next == '*' || is_name(next) || next == '\x01') &&
        (named || is_digit(next)))
      unsure = true;
    named = true;
    if (next == '*') {
      ++i;
    } else if (next == '.') {
      compound.classes.push_back(name_at(i + 1));
      unsure = unsure || compound.classes.back().empty() ||
               is_digit(compound.classes.back().front());
      ++b;
    } else if (next == '#') {
      // The webmail leaves out some ids
      compound.id = name_at(i + 1);
      unsure = true;
      ++a;
    } else if (next == '[') {
      const size_t end = find_end(text, i + 1, "]");
      std::string_view test = trim(text.substr(i + 1, end - i - 1));
      i = std::min(end + 1, text.size());
      Test out_test;
      bool folds = false; // whether the attribute's own rule decides
      const size_t equals = test.find('=');
      if (equals != std::string_view::npos && equals > 0) {
        const char before = test[equals - 1];
        const bool plain_equals = is_name(before) || before == ' ';
        out_test.compare = plain_equals ? '=' : before;
        std::string_view value = trim(test.substr(equals + 1));
        const size_t last = !value.empty() && value.front() == '"'
                                ? std::min(value.find('"', 1), value.size() - 1)
                                : find_end(value, 0, " ") - 1;
        std::string_view flag;
        if (!value.empty()) {
          unsure = unsure || is_digit(value.front());
          flag = trim(value.substr(last + 1));
          value = value.substr(0, last + 1);
          if (value.front() == '"')
            value = value.substr(1, last > 0 ? last - 1 : 0);
        }
        static constexpr std::string_view kinds = "=^$*~|";
        unsure = unsure ||
                 kinds.find(out_test.compare) == std::string_view::npos ||
                 (!flag.empty() && flag != "i" && flag != "I" && flag != "s" &&
                  flag != "S");
        out_test.fold = flag == "i" || flag == "I";
        folds = flag.empty();
        unsure = unsure || trim(test.substr(equals + 1)).empty();
        out_test.value = plain(value);
        test = trim(test.substr(0, plain_equals ? equals : equals - 1));
      }
      if (test.size() > k_max_name_bytes) list.complex = true;
      out_test.name = lower(plain(test));
      out_test.fold = out_test.fold || (folds && one_of(out_test.name, either));
      if (out_test.fold) out_test.value = lower(out_test.value);
      unsure = unsure || (!one_of(out_test.name, kept) &&
                          out_test.name.compare(0, 5, "data-") != 0);
      compound.tests.push_back(std::move(out_test));
      ++b;
    } else if (next == ':') {
      const bool element = text.substr(i, 2) == "::";
      const std::string name = lower(name_at(i + (element ? 2 : 1)));
      const bool call = i < text.size() && text[i] == '(';
      if (call) i = std::min(find_end(text, i + 1, ")") + 1, text.size());
      // How specific one with an argument is, is not worked out, and the first
      // line or letter has its style whatever the element's is
      const bool first = name == "first-line" || name == "first-letter";
      if (call || first) ahead = true;
      // With one colon these are none, and a link has no argument
      if (call || (!element && one_of(name, pieces) && name != "before" &&
                   name != "after"))
        unsure = true;
      if (element && name.starts_with('-')) {
        // As a scroll bar in one browser, and in any other no selector
        selects = false;
        unsure = true;
      } else if (one_of(name, pieces) || (!element && one_of(name, never)))
        selects = false;
      else if (!element && (name == "link" || name == "any-link"))
        compound.link = true;
      else if (!element && name == "root" &&
               (compound.tag.empty() || compound.tag == "html"))
        compound.tag = "html";
      else unsure = true;
      ++b;
    } else if (is_name(next) || next == '\x01') {
      compound.tag = lower(name_at(i));
      ++c;
    } else {
      unsure = true;
      ++i;
    }
  }
  const auto most = [](uint64_t n) { return std::min<uint64_t>(n, 255); };
  out.specificity =
      ahead ? k_most_specific : most(a) << 16 | most(b) << 8 | most(c);
  // As in "a >", which is no selector
  if (out.compounds.empty() || fresh) unsure = true;
  return selects && !out.compounds.empty();
}

bool StyleSheets::fits(const Compound &compound, const Styled &element,
                       int64_t &work) {
  work -= static_cast<int64_t>(1 + compound.classes.size() *
                                       element.classes.size() / 4);
  if (!compound.tag.empty() && compound.tag != element.tag) return false;
  if (compound.link &&
      (element.tag != "a" || element.attribute("href") == nullptr))
    return false;
  for (const std::string &one : compound.classes)
    if (std::find(element.classes.begin(), element.classes.end(), one) ==
        element.classes.end())
      return false;
  if (!compound.id.empty()) {
    const std::string *id = element.attribute("id");
    if (id == nullptr || *id != compound.id) return false;
  }
  for (const Test &test : compound.tests) {
    const std::string *have = element.attribute(test.name);
    work -= static_cast<int64_t>(element.attributes.size() / 4);
    // The webmail sets these two on a link itself
    if (element.tag == "a" && (test.name == "target" || test.name == "rel"))
      continue;
    if (have == nullptr) return false;
    if (test.compare == 0) continue;
    work -= static_cast<int64_t>((have->size() + test.value.size()) / 64);
    const std::string &want = test.value;
    std::string folded;
    if (test.fold) {
      folded = lower(*have);
      have = &folded;
    }
    bool ok = false;
    switch (test.compare) {
    case '=':
      ok = *have == want;
      break;
    case '^':
      ok = !want.empty() && have->starts_with(want);
      break;
    case '$':
      ok = !want.empty() && have->ends_with(want);
      break;
    case '*':
      // In 64 bits: a size has 32 in a canister
      work -= static_cast<int64_t>(have->size()) *
              static_cast<int64_t>(want.size()) / 64;
      if (work <= 0) return false;
      ok = !want.empty() && have->find(want) != std::string::npos;
      break;
    case '~':
      for (size_t i = 0; i < have->size() && !ok;) {
        size_t end = i;
        while (end < have->size() && !is_space((*have)[end]))
          ++end;
        ok = end > i && have->compare(i, end - i, want) == 0;
        i = end + 1;
      }
      break;
    case '|':
      ok = *have == want || have->starts_with(want + "-");
      break;
    default:
      break;
    }
    if (!ok) return false;
  }
  return true;
}

// Whether the elements before the one at `element` of the path, which fits the
// compound, fit the compounds before it
bool StyleSheets::matches(const Selector &selector, size_t compound,
                          const std::vector<const Styled *> &path,
                          size_t element, int64_t &work) {
  if (compound == 0) return true;
  const bool child = selector.compounds[compound].child;
  const Compound &before = selector.compounds[compound - 1];
  for (size_t i = element; i-- > 0 && work > 0;) {
    if (fits(before, *path[i], work)) {
      if (matches(selector, compound - 1, path, i, work)) return true;
      // One further out has no more elements around it than this one
      if (!before.child) return false;
    }
    if (child) return false;
  }
  return false;
}

void StyleSheets::match(const std::vector<const Styled *> &path,
                        Cascade &cascade, int64_t &work) const {
  const Styled &element = *path.back();
  const auto offer = [&](const std::string &key) {
    const auto found = by_key_.find(key);
    if (found == by_key_.end()) return;
    for (const size_t i : found->second) {
      const Rule &rule = rules_[i];
      if (work <= 0) return;
      const size_t last = rule.selector.compounds.size() - 1;
      if (!fits(rule.selector.compounds[last], element, work) ||
          !matches(rule.selector, last, path, path.size() - 1, work))
        continue;
      for (size_t d = rule.first; d < rule.last; ++d) {
        --work;
        cascade.offer(declarations_[d], rule.weight, i + 1, rule.unsure);
      }
    }
  };
  offer("");
  offer(element.tag);
  for (const std::string &one : element.classes)
    offer("." + one);
  if (const std::string *id = element.attribute("id")) offer("#" + *id);
}

} // namespace ingest
