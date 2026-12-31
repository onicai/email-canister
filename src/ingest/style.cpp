#include "style.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iterator>

namespace ingest {

namespace {

using Kind = Declaration::Kind;

const int k_max_nesting = 8;       // of blocks in a style sheet
const size_t k_max_rules = 5000;   // those with a declaration that matters
const size_t k_max_compounds = 50; // of a selector, and of the tests in one
const double k_min_font_px = 4;
const double k_min_opacity = 0.1;
// Two colors no further apart than this in any of red, green and blue are one
const double k_same_color = 24;
// The page a mail is judged on
const double k_page_width = 800;
const double k_screen_width = 1280;
// A box moved this far is off the page
const double k_far_back = -200;
const double k_far_ahead = 1000;

const uint64_t k_important_weight = 1ULL << 62;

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

void put_utf8(std::string &out, uint32_t cp) {
  if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000)) cp = 0xFFFD;
  if (cp < 0x80) {
    put_plain(out, static_cast<char>(cp));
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
    if (css.substr(i, 2) == "\r\n") return i + 2;
    const bool space =
        i < css.size() && (css[i] == ' ' || css[i] == '\t' || css[i] == '\n' ||
                           css[i] == '\r' || css[i] == '\f');
    return space ? i + 1 : i;
  }
  put_plain(out, css[i]);
  return i + 1;
}

// The CSS without comments, its white space as single spaces, and its strings,
// addresses and escapes such that no character in them reads as a part of CSS.
// The value of a string stays, between double quotes
std::string normalize(std::string_view css) {
  std::string out;
  out.reserve(css.size());
  size_t i = 0;
  const auto space = [&out]() {
    if (!out.empty() && out.back() != ' ') out += ' ';
  };
  while (i < css.size()) {
    const char c = css[i];
    if (c == '/' && css.substr(i, 2) == "/*") {
      // A name ends at a comment, so that it is no part of one word
      const size_t end = css.find("*/", i + 2);
      i = end == std::string_view::npos ? css.size() : end + 2;
      if (!out.empty() && is_name(out.back()) && i < css.size() &&
          is_name(css[i]))
        out += ' ';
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
    } else if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f') {
      space();
      ++i;
    } else if (css.substr(i, 4) == "<!--" || css.substr(i, 3) == "-->") {
      space(); // left from when a page hid its styles from old browsers
      i += c == '<' ? 4 : 3;
    } else if (c == '(' && out.size() >= 3 &&
               lower(std::string_view(out).substr(out.size() - 3)) == "url") {
      // An address without quotes may hold any character but these. One in
      // quotes has nothing after it either.
      out += '(';
      for (++i; i < css.size() && css[i] != ')';) {
        if (css[i] == '\\') i = read_escape(css, i, out);
        else put_plain(out, css[i++]);
      }
      out += ')';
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

// The parts of a value between spaces, commas and slashes that are in no
// bracket
std::vector<std::string_view> words_of(std::string_view value) {
  std::vector<std::string_view> out;
  for (size_t i = 0; i < value.size();) {
    const size_t end = find_end(value, i, " ,/");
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
  return std::isfinite(value) ? value : 1e9;
}

struct Length {
  Kind kind; // Px, Em, Percent, Unknown
  double number;
};

// Of `word`, in lower case; nullopt when it is no length, and a browser would
// take none of the declaration
std::optional<Length> length_of(std::string_view word) {
  if (const size_t open = word.find('('); open != std::string_view::npos) {
    const std::string_view name = word.substr(0, open);
    if (name != "calc" && name != "min" && name != "max" && name != "clamp")
      return Length{Kind::Unknown, 0};
    // The furthest from nothing of the lengths in it
    std::optional<Length> most;
    for (size_t i = open; i < word.size();) {
      if (!is_name(word[i]) && word[i] != '.') {
        ++i;
        continue;
      }
      size_t end = i;
      while (end < word.size() && (is_name(word[end]) || word[end] == '.'))
        ++end;
      const std::optional<Length> one = length_of(word.substr(i, end - i));
      if (one && one->kind != Kind::Unknown &&
          (!most || std::abs(one->number) > std::abs(most->number) ||
           most->kind == Kind::Percent))
        most = one;
      i = end;
    }
    return most ? *most : Length{Kind::Unknown, 0};
  }
  std::string_view unit = word;
  const std::optional<double> number = take_number(unit);
  if (!number) return std::nullopt;
  if (unit.empty())
    return *number == 0 ? std::optional(Length{Kind::Px, 0}) : std::nullopt;
  if (unit == "%") return Length{Kind::Percent, *number};
  if (unit == "em") return Length{Kind::Em, *number};
  if (unit == "ex" || unit == "ch") return Length{Kind::Em, *number / 2};
  const std::pair<std::string_view, double> units[] = {
      {"px", 1},    {"pt", 4.0 / 3}, {"pc", 16},  {"in", 96}, {"cm", 37.8},
      {"mm", 3.78}, {"q", 0.945},    {"rem", 16}, {"vw", 8},  {"vh", 6},
      {"vmin", 6},  {"vmax", 8},     {"dvw", 8},  {"dvh", 6}, {"svw", 8},
      {"svh", 6},   {"lvw", 8},      {"lvh", 6},
  };
  for (const auto &[name, px] : units)
    if (unit == name) return Length{Kind::Px, *number * px};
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
  const size_t open = word.find('(');
  if (open == std::string_view::npos) return named_color(word);
  const std::string_view name = word.substr(0, open);
  const bool rgb = name == "rgb" || name == "rgba";
  if ((!rgb && name != "hsl" && name != "hsla") || word.back() != ')') {
    unknown = true;
    return std::nullopt;
  }
  const std::string_view inside = word.substr(open + 1, word.size() - open - 2);
  // With commas each part has a kind, and a browser takes no other
  const auto commas = std::count(inside.begin(), inside.end(), ',');
  double values[4] = {0, 0, 0, 1};
  size_t count = 0;
  size_t percents = 0;
  for (std::string_view part : words_of(inside)) {
    const std::optional<double> number = take_number(part);
    if (!number && part != "none") {
      unknown = true; // as calc() and "from"
      return std::nullopt;
    }
    if (count == 4) return std::nullopt;
    double value = number.value_or(0);
    if (part == "%") {
      if (count < 3) ++percents;
      value *= rgb && count < 3 ? 2.55 : 0.01;
    } else if (!part.empty() && (rgb || count > 0)) {
      return std::nullopt;
    } else if (!rgb && (count == 1 || count == 2)) {
      value *= 0.01;
    } else if (part == "turn") {
      value *= 360;
    } else if (part == "rad") {
      value *= 57.29578;
    } else if (part == "grad") {
      value *= 0.9;
    } else if (!part.empty() && part != "deg") {
      return std::nullopt;
    }
    values[count++] = value;
  }
  if (count < 3) return std::nullopt;
  if (commas > 0 && (static_cast<size_t>(commas) != count - 1 ||
                     (rgb ? percents != 0 && percents != 3 : percents != 2)))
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

bool same_color(const Color &a, const Color &b) {
  return std::abs(a.red - b.red) <= k_same_color &&
         std::abs(a.green - b.green) <= k_same_color &&
         std::abs(a.blue - b.blue) <= k_same_color;
}

// --- Declarations ---

bool is_inherited(Property property) {
  return property == Property::Visibility || property == Property::FontSize ||
         property == Property::Color || property == Property::Fill ||
         property == Property::TextIndent;
}

// Collects the declarations of one block
struct Reader {
  std::vector<Declaration> out;
  bool important{false};

  void add(Property property, Kind kind, double number = 0,
           std::vector<Color> colors = {}) {
    Declaration d;
    d.property = property;
    d.kind = kind;
    d.number = number;
    d.colors = std::move(colors);
    d.important = important;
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

  void font_size(std::string_view word) {
    static constexpr std::pair<std::string_view, double> sizes[] = {
        {"xx-small", 9}, {"x-small", 10}, {"small", 13},    {"medium", 16},
        {"large", 18},   {"x-large", 24}, {"xx-large", 32}, {"xxx-large", 48}};
    for (const auto &[name, px] : sizes)
      if (word == name) return add(Property::FontSize, Kind::Px, px);
    if (word == "smaller") return add(Property::FontSize, Kind::Em, 0.83);
    if (word == "larger") return add(Property::FontSize, Kind::Em, 1.2);
    if (word.substr(0, 5) == "calc(")
      return add(Property::FontSize, Kind::Unknown);
    if (const auto length = length_of(word); length && length->number >= 0)
      add(Property::FontSize, length->kind, length->number);
  }

  // "italic bold 12px/1.4 Arial": what comes before the size is of a fixed
  // list, and a family comes after it
  void font(std::string_view value) {
    static constexpr std::string_view before[] = {
        "normal",         "italic",          "oblique",       "bold",
        "bolder",         "lighter",         "small-caps",    "condensed",
        "expanded",       "semi-condensed",  "semi-expanded", "extra-condensed",
        "extra-expanded", "ultra-condensed", "ultra-expanded"};
    size_t i = 0;
    while (i < value.size()) {
      const size_t end = find_end(value, i, " /");
      const std::string_view word = value.substr(i, end - i);
      std::string_view weight = word;
      const std::optional<double> number = take_number(weight);
      if (!one_of(word, before) &&
          !(number && weight.empty() && *number >= 1)) {
        std::string_view rest = trim(value.substr(std::min(end, value.size())));
        if (!rest.empty() && rest.front() == '/') {
          rest = trim(rest.substr(1));
          const size_t line = find_end(rest, 0, " ");
          std::string_view height = rest.substr(0, line);
          const bool plain_number = [&]() {
            std::string_view unit = height;
            return take_number(unit).has_value() && unit.empty();
          }();
          if (height != "normal" && !plain_number && !length_of(height)) return;
          rest = trim(rest.substr(std::min(line, rest.size())));
        }
        if (!rest.empty()) font_size(word);
        return;
      }
      i = end;
      while (i < value.size() && value[i] == ' ')
        ++i;
      if (i < value.size() && value[i] == '/') return;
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
          words_of(inside.substr(i, end - i));
      i = end + 1;
      if (words.empty()) return {};
      bool other = false;
      if (const auto color = color_of(words.front(), other)) {
        if (words.size() > 3) return {};
        for (size_t w = 1; w < words.size(); ++w)
          if (!length_of(words[w])) return {};
        out.push_back(*color);
      } else if (words.front().find('(') != std::string_view::npos) {
        unknown = unknown || other;
      } else if (part > 0 && !(words.size() == 1 && length_of(words[0]))) {
        return {};
      }
    }
    return out.size() < 2 ? std::vector<Color>{} : out;
  }

  void color(Property property, std::string_view word) {
    if (word == "currentcolor") return add(property, Kind::Inherit);
    bool unknown = false;
    if (const auto color = color_of(word, unknown))
      add(property, Kind::Colors, 0, {*color});
    else if (unknown) add(property, Kind::Unknown);
  }

  // The colors and pictures behind the text. A picture counts for none: until
  // the reader asks for them, no picture from the web is shown.
  void background(std::string_view value, bool shorthand) {
    static constexpr std::string_view keywords[] = {
        "none",        "repeat",      "no-repeat",  "repeat-x", "repeat-y",
        "space",       "round",       "scroll",     "fixed",    "local",
        "top",         "bottom",      "left",       "right",    "center",
        "cover",       "contain",     "border-box", "auto",     "padding-box",
        "content-box", "transparent", "text"};
    std::vector<Color> color;
    std::vector<Color> image;
    bool unknown = false;
    for (const std::string_view word : words_of(value)) {
      const std::string_view name = word.substr(0, word.find('('));
      if (name == "url" || name == "image-set" || name == "-webkit-image-set")
        continue;
      if (name.size() >= 8 && name.substr(name.size() - 8) == "gradient" &&
          name.size() < word.size()) {
        const std::string_view stops = word.substr(name.size() + 1);
        image = gradient(stops.substr(0, stops.size() - 1), unknown);
        continue;
      }
      bool other = false;
      if (const auto one = color_of(word, other)) {
        if (!color.empty()) return;
        color = {*one};
      } else if (!one_of(word, keywords) && !length_of(word) && !other) {
        return; // a browser takes none of it
      }
      unknown = unknown || (other && !length_of(word));
    }
    if (unknown) return add(Property::Background, Kind::Unknown);
    if (shorthand) add(Property::Background, Kind::Colors, 0, color);
    add(Property::BackgroundImage, Kind::Colors, 0, image);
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
                                                 "contents",
                                                 "flow-root",
                                                 "table-footer-group",
                                                 "-webkit-box",
                                                 "-webkit-flex",
                                                 "-webkit-inline-box",
                                                 "-webkit-inline-flex"};
    if (one_of(value, gone)) add(Property::Display, Kind::Hides);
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
    for (const std::string_view word : words_of(value))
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

  // The functions of a transform: whether one makes the element nothing or
  // moves it off the page
  void transform(std::string_view value) {
    bool hides = false;
    for (const std::string_view word : words_of(value)) {
      const size_t open = word.find('(');
      if (open == std::string_view::npos) continue;
      const std::string_view name = word.substr(0, open);
      for (std::string_view part : words_of(word.substr(open + 1))) {
        if (!part.empty() && part.back() == ')' &&
            part.find('(') == std::string_view::npos)
          part.remove_suffix(1);
        const std::optional<double> number = [&]() {
          std::string_view rest = part;
          return take_number(rest);
        }();
        if (name.substr(0, 5) == "scale" && number && std::abs(*number) < 0.1)
          hides = true;
        if (name.substr(0, 9) == "translate") {
          const auto length = length_of(part);
          hides = hides || (length && is_far(*length));
        }
        if (name == "matrix") { // the first is how wide it gets
          hides = hides || (number && std::abs(*number) < 0.1);
          break;
        }
      }
    }
    // Any other is not checked, so it undoes no transform that hides
    if (hides) add(Property::Transform, Kind::Hides);
    else if (value == "none") add(Property::Transform, Kind::Shows);
  }

  static bool is_far(const Length &length) {
    if (length.kind == Kind::Percent) return std::abs(length.number) >= 100;
    const double px = length.number * (length.kind == Kind::Em ? 16 : 1);
    return px <= k_far_back || px >= k_far_ahead;
  }

  // One to four values: top, right, bottom, left
  void sides(std::string_view value, std::optional<Property> top,
             std::optional<Property> right, std::optional<Property> bottom,
             std::optional<Property> left) {
    const auto words = words_of(value);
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

  void read(const std::string &name, std::string_view value) {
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
        {"margin-inline-start", Property::MarginLeft},
        {"margin-block-start", Property::MarginTop},
        {"text-indent", Property::TextIndent}};
    static constexpr std::pair<std::string_view, Property> others[] = {
        {"display", Property::Display},
        {"content-visibility", Property::ContentVisibility},
        {"visibility", Property::Visibility},
        {"opacity", Property::Opacity},
        {"font-size", Property::FontSize},
        {"font", Property::FontSize},
        {"color", Property::Color},
        {"-webkit-text-fill-color", Property::Fill},
        {"background", Property::Background},
        {"background-color", Property::Background},
        {"background-image", Property::BackgroundImage},
        {"overflow", Property::Overflow},
        {"position", Property::Position},
        {"clip", Property::Clip},
        {"clip-path", Property::ClipPath},
        {"-webkit-clip-path", Property::ClipPath},
        {"transform", Property::Transform},
        {"-webkit-transform", Property::Transform},
        {"filter", Property::Filter},
        {"-webkit-filter", Property::Filter}};

    std::optional<Property> property;
    for (const auto &[known, one] : others)
      if (name == known) property = one;
    for (const auto &[known, one] : lengths)
      if (name == known) property = one;
    if (property) {
      const bool unset =
          value == "unset" || value == "revert" || value == "revert-layer";
      if (value == "inherit" || (unset && is_inherited(*property)))
        return add(*property, Kind::Inherit);
      if (value == "initial" || unset) {
        if (name == "background") add(Property::BackgroundImage, Kind::Initial);
        return add(*property, Kind::Initial);
      }
    }
    for (const auto &[known, one] : lengths)
      if (name == known) return add_length(one, value);

    static constexpr std::string_view hidden[] = {"hidden", "collapse"};
    static constexpr std::string_view moved[] = {"absolute", "fixed",
                                                 "relative", "sticky"};
    if (name == "display") display(value);
    else if (name == "visibility")
      keyword(Property::Visibility, value, "visible", hidden);
    else if (name == "content-visibility")
      keyword(Property::ContentVisibility, value, "visible", hidden);
    else if (name == "opacity") number(Property::Opacity, value);
    else if (name == "font-size") font_size(value);
    else if (name == "font") font(value);
    else if (name == "color") color(Property::Color, value);
    else if (name == "-webkit-text-fill-color") color(Property::Fill, value);
    else if (name == "background-color") color(Property::Background, value);
    else if (name == "background") background(value, true);
    else if (name == "background-image") background(value, false);
    else if (name == "overflow" || name == "overflow-x" ||
             name == "overflow-y" || name == "overflow-inline" ||
             name == "overflow-block")
      overflow(name, value);
    else if (name == "position")
      keyword(Property::Position, value, "static", moved);
    else if (name == "inset")
      sides(value, Property::Top, Property::Right, Property::Bottom,
            Property::Left);
    else if (name == "inset-inline")
      sides(value, Property::Left, Property::Right, {}, {});
    else if (name == "inset-block")
      sides(value, Property::Top, Property::Bottom, {}, {});
    else if (name == "margin")
      sides(value, Property::MarginTop, {}, {}, Property::MarginLeft);
    else if (name == "margin-inline")
      sides(value, Property::MarginLeft, {}, {}, {});
    else if (name == "margin-block")
      sides(value, Property::MarginTop, {}, {}, {});
    else if (name == "clip" || name == "clip-path" ||
             name == "-webkit-clip-path") {
      if (value.find('(') != std::string_view::npos)
        add(*property, Kind::Hides);
      else if (value == (name == "clip" ? "auto" : "none"))
        add(*property, Kind::Shows);
    } else if (name == "transform" || name == "-webkit-transform") {
      transform(value);
    } else if (name == "scale") {
      transform("scale(" + std::string(value) + ")");
    } else if (name == "translate") {
      transform("translate(" + std::string(value) + ")");
    } else if (name == "filter" || name == "-webkit-filter") {
      const size_t at = value.find("opacity(");
      std::string_view rest =
          at == std::string_view::npos ? "" : value.substr(at + 8);
      const std::optional<double> number = take_number(rest);
      const bool percent = !rest.empty() && rest.front() == '%';
      const double part = number.value_or(1) * (percent ? 0.01 : 1);
      if (part < k_min_opacity) add(Property::Filter, Kind::Hides);
      else if (value == "none") add(Property::Filter, Kind::Shows);
    }
  }
};

// Adds the declaration "name: value" to the reader's
void read_declaration(std::string_view text, Reader &reader) {
  const size_t colon = text.find(':');
  if (colon == std::string_view::npos) return;
  const std::string name = lower(trim(text.substr(0, colon)));
  std::string value = lower(trim(text.substr(colon + 1)));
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
  std::vector<std::string_view> words;
  for (size_t i = 0; i < text.size();) {
    const size_t end = find_end(text, i, " ");
    if (end > i) words.push_back(text.substr(i, end - i));
    i = end + 1;
  }
  size_t i = 0;
  const bool negated = !words.empty() && words[0] == "not";
  if (negated || (!words.empty() && words[0] == "only")) ++i;
  if (i == words.size()) return Truth::Unsure;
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
    if (one.name == name) return &one.value;
  return nullptr;
}

void Cascade::offer(const Declaration &declaration, uint64_t weight) {
  if (declaration.important) weight |= k_important_weight;
  const auto i = static_cast<size_t>(declaration.property);
  if (weight < weights_[i]) return;
  weights_[i] = weight;
  best_[i] = &declaration;
}

// --- How it looks ---

bool Look::shows_text() const {
  if (gone || invisible || opacity < k_min_opacity || font_px < k_min_font_px)
    return false;
  const Color &ink = fill ? *fill : color;
  return std::any_of(behind.begin(), behind.end(), [&](const Color &under) {
    return !same_color(blend(ink, under), under);
  });
}

Look look_of(const Look &parent, const Cascade &cascade) {
  Look out = parent;
  if (out.gone) return out; // nothing in it shows again
  for (size_t i = 0; i < static_cast<size_t>(Property::Count); ++i) {
    const Declaration *d = cascade.of(static_cast<Property>(i));
    if (d != nullptr && d->kind == Kind::Unknown) out.gone = true;
  }
  const auto hides = [&](Property property) {
    const Declaration *d = cascade.of(property);
    return d != nullptr && d->kind == Kind::Hides;
  };
  if (const Declaration *d = cascade.of(Property::Visibility);
      d != nullptr && d->kind != Kind::Inherit)
    out.invisible = d->kind == Kind::Hides;
  if (const Declaration *d = cascade.of(Property::Opacity);
      d != nullptr && d->kind == Kind::Px)
    out.opacity *= std::clamp(d->number, 0.0, 1.0);
  if (const Declaration *d = cascade.of(Property::FontSize)) {
    if (d->kind == Kind::Px) out.font_px = d->number;
    else if (d->kind == Kind::Em) out.font_px *= d->number;
    else if (d->kind == Kind::Percent) out.font_px *= d->number / 100;
    else if (d->kind == Kind::Initial) out.font_px = 16;
  }
  if (const Declaration *d = cascade.of(Property::Color)) {
    if (d->kind == Kind::Colors) out.color = d->colors.front();
    else if (d->kind == Kind::Initial) out.color = Color{};
  }
  if (const Declaration *d = cascade.of(Property::Fill)) {
    if (d->kind == Kind::Colors) out.fill = d->colors.front();
    else if (d->kind == Kind::Initial) out.fill.reset();
  }
  if (const Declaration *d = cascade.of(Property::Background);
      d != nullptr && d->kind == Kind::Colors && !d->colors.empty()) {
    for (Color &under : out.behind)
      under = blend(d->colors.front(), under);
  }
  if (const Declaration *d = cascade.of(Property::BackgroundImage);
      d != nullptr && !d->colors.empty()) {
    const Color under = out.behind.front();
    out.behind.clear();
    for (const Color &stop : d->colors)
      if (out.behind.size() < 8) out.behind.push_back(blend(stop, under));
  }

  const auto small = [&](Property property) {
    const Declaration *d = cascade.of(property);
    if (d == nullptr) return false;
    return (d->kind == Kind::Px && d->number <= 2) ||
           (d->kind == Kind::Em && d->number <= 0.12) ||
           (d->kind == Kind::Percent && d->number <= 0.5);
  };
  const auto far = [&](Property property) {
    const Declaration *d = cascade.of(property);
    return d != nullptr &&
           (d->kind == Kind::Px || d->kind == Kind::Em ||
            d->kind == Kind::Percent) &&
           Reader::is_far({d->kind, d->number});
  };
  out.gone = out.gone || hides(Property::Display) ||
             hides(Property::ContentVisibility) || hides(Property::Clip) ||
             hides(Property::ClipPath) || hides(Property::Transform) ||
             hides(Property::Filter) || far(Property::TextIndent) ||
             far(Property::MarginLeft) || far(Property::MarginTop) ||
             (hides(Property::Overflow) &&
              (small(Property::Width) || small(Property::Height) ||
               small(Property::MaxWidth) || small(Property::MaxHeight))) ||
             (hides(Property::Position) &&
              (far(Property::Left) || far(Property::Top) ||
               far(Property::Right) || far(Property::Bottom)));
  return out;
}

// --- Style sheets ---

bool StyleSheets::add(const std::string &css, const std::string &media_text) {
  const Truth applies = media(lower(normalize(media_text)));
  if (applies == Truth::No) return true;
  return read_block(normalize(css), applies == Truth::Unsure, nullptr, 0);
}

// The rules of a sheet or, with `parents`, of a block in a rule for them, which
// has declarations too
bool StyleSheets::read_block(std::string_view css, bool unsure,
                             const Selectors *parents, int depth) {
  Reader own;
  size_t i = 0;
  while (i < css.size()) {
    if (css[i] == ' ' || css[i] == ';') {
      ++i;
      continue;
    }
    const bool at = css[i] == '@';
    const size_t end = find_end(css, i, at || parents != nullptr ? ";{" : "{");
    const std::string_view head = trim(css.substr(i, end - i));
    if (end == css.size() || css[end] == ';') {
      if (!at && parents != nullptr) read_declaration(head, own);
      i = end + 1;
      continue;
    }
    const size_t close = find_end(css, end + 1, "}");
    const std::string_view body = css.substr(end + 1, close - end - 1);
    i = close + 1;
    if (depth == k_max_nesting) return false;
    if (at) {
      const std::string rule = lower(head);
      const std::string name = rule.substr(0, rule.find_first_of(" (\""));
      Truth applies = Truth::No; // as @font-face, @keyframes and @page
      if (name == "@media") applies = media(std::string_view(rule).substr(6));
      else if (name == "@supports" || name == "@layer" ||
               name == "@container" || name == "@scope" ||
               name == "@starting-style" || name == "@document" ||
               name == "@-moz-document")
        applies = Truth::Unsure;
      if (applies != Truth::No &&
          !read_block(body, unsure || applies == Truth::Unsure, parents,
                      depth + 1))
        return false;
      continue;
    }
    if (parents == nullptr) {
      const Selectors selectors = read_selectors(head);
      if (selectors.complex || !read_block(body, unsure, &selectors, depth + 1))
        return false;
      continue;
    }
    // A rule in a rule: for what it names, wherever that is
    std::string nested(head);
    nested.erase(std::remove(nested.begin(), nested.end(), '&'), nested.end());
    const Selectors selectors =
        trim(nested).empty() ? *parents : read_selectors(nested);
    if (selectors.complex || !read_block(body, true, &selectors, depth + 1))
      return false;
  }
  if (parents != nullptr && !own.out.empty())
    add_rules(*parents, std::move(own.out), unsure);
  return rules_.size() <= k_max_rules;
}

void StyleSheets::add_rules(const Selectors &selectors,
                            std::vector<Declaration> declarations,
                            bool unsure) {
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
    const uint64_t weight = selector.specificity << 24 | (rules_.size() + 1);
    rules_.push_back({selector, first, declarations_.size(), weight,
                      unsure || selectors.unsure});
  }
}

// One selector that a browser does not know takes the others of its list with
// it, so the whole list is unsure then
StyleSheets::Selectors StyleSheets::read_selectors(std::string_view text) {
  Selectors out;
  for (size_t i = 0; i <= text.size();) {
    const size_t end = find_end(text, i, ",");
    Selector one;
    if (read_selector(trim(text.substr(i, end - i)), one, out))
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
  static constexpr std::string_view pieces[] = {
      "before", "after",       "first-line", "first-letter",
      "marker", "placeholder", "selection"};
  // The attributes that a mail keeps as they were
  static constexpr std::string_view kept[] = {
      "class", "align",  "valign", "width", "height", "bgcolor",
      "color", "dir",    "lang",   "title", "alt",    "border",
      "size",  "hidden", "role",   "face",  "style"};
  bool selects = true;
  bool fresh = true; // whether the next piece begins a compound
  bool child = false;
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
      fresh = child = false;
    }
    Compound &compound = out.compounds.back();
    if (out.compounds.size() > k_max_compounds ||
        compound.classes.size() + compound.tests.size() > k_max_compounds) {
      list.complex = true;
      return false;
    }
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
      const size_t equals = test.find('=');
      if (equals != std::string_view::npos && equals > 0) {
        const char before = test[equals - 1];
        const bool plain_equals = is_name(before) || before == ' ';
        out_test.compare = plain_equals ? '=' : before;
        std::string_view value = trim(test.substr(equals + 1));
        if (!value.empty() && value.front() == '"') {
          const size_t quote = value.find('"', 1);
          unsure = unsure || quote + 1 != value.size();
          value = value.substr(1, quote == std::string_view::npos ? quote
                                                                  : quote - 1);
        }
        static constexpr std::string_view kinds = "=^$*~|";
        unsure = unsure ||
                 kinds.find(out_test.compare) == std::string_view::npos ||
                 value.find(' ') != std::string_view::npos;
        out_test.value = plain(value);
        test = trim(test.substr(0, plain_equals ? equals : equals - 1));
      }
      out_test.name = lower(plain(test));
      unsure = unsure || (!one_of(out_test.name, kept) &&
                          out_test.name.compare(0, 5, "data-") != 0);
      compound.tests.push_back(std::move(out_test));
      ++b;
    } else if (next == ':') {
      const bool element = text.substr(i, 2) == "::";
      const std::string name = lower(name_at(i + (element ? 2 : 1)));
      const bool call = i < text.size() && text[i] == '(';
      if (call) i = std::min(find_end(text, i + 1, ")") + 1, text.size());
      if (one_of(name, pieces) || (!element && one_of(name, never)))
        selects = false;
      else if (name == "link" || name == "any-link") compound.link = true;
      else if (name == "root") compound.tag = "html";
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
  out.specificity = most(a) << 16 | most(b) << 8 | most(c);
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
    if (have == nullptr) return false;
    if (test.compare == 0) continue;
    work -= static_cast<int64_t>(have->size() / 64);
    const std::string &want = test.value;
    const size_t at = have->find(want);
    const bool ends =
        have->size() >= want.size() &&
        have->compare(have->size() - want.size(), want.size(), want) == 0;
    const std::string listed = " " + *have + " ";
    const bool ok =
        test.compare == '='   ? *have == want
        : test.compare == '^' ? !want.empty() && at == 0
        : test.compare == '$' ? !want.empty() && ends
        : test.compare == '*' ? !want.empty() && at != std::string::npos
        : test.compare == '~'
            ? listed.find(" " + want + " ") != std::string::npos
        : test.compare == '|' ? *have == want || have->find(want + "-") == 0
                              : false;
    if (!ok) return false;
  }
  return true;
}

// Whether the element at `element` of the path fits the compound, and those
// before it the compounds before
bool StyleSheets::matches(const Selector &selector, size_t compound,
                          const std::vector<const Styled *> &path,
                          size_t element, int64_t &work) {
  const Compound &own = selector.compounds[compound];
  if (work <= 0 || !fits(own, *path[element], work)) return false;
  if (compound == 0) return true;
  for (size_t i = element; i-- > 0;) {
    if (matches(selector, compound - 1, path, i, work)) return true;
    if (own.child || work <= 0) return false;
  }
  return false;
}

void StyleSheets::match(const std::vector<const Styled *> &path, Cascade &sure,
                        Cascade &all, int64_t &work) const {
  const Styled &element = *path.back();
  const auto offer = [&](const std::string &key) {
    const auto found = by_key_.find(key);
    if (found == by_key_.end()) return;
    for (const size_t i : found->second) {
      const Rule &rule = rules_[i];
      if (work <= 0) return;
      if (!matches(rule.selector, rule.selector.compounds.size() - 1, path,
                   path.size() - 1, work))
        continue;
      for (size_t d = rule.first; d < rule.last; ++d) {
        --work;
        if (!rule.unsure) sure.offer(declarations_[d], rule.weight);
        all.offer(declarations_[d], rule.weight);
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
