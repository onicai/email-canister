#include "readable.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <map>
#include <optional>
#include <utility>

#include "html_reference.h"
#include "html_scan.h"
#include "style.h"

namespace ingest {

namespace {

// Elements in one another, as browsers have it
const size_t k_max_depth = 512;
// What one mail may take, in steps: tags, attributes and rules looked at
const int64_t k_max_work = 5'000'000;
const size_t k_max_address = 1000; // of a link, in bytes
const size_t k_max_quotes = 10;

// --- Characters ---

// Reads the character at `i` of valid UTF-8, and moves `i` past it
char32_t next_character(std::string_view s, size_t &i) {
  const auto lead = static_cast<unsigned char>(s[i++]);
  if (lead < 0x80) return lead;
  const int more = lead < 0xE0 ? 1 : lead < 0xF0 ? 2 : 3;
  char32_t c = lead & (0x3F >> more);
  for (int n = 0; n < more && i < s.size(); ++n)
    c = c << 6 | (static_cast<unsigned char>(s[i++]) & 0x3F);
  return c;
}

// White space of any width. The braille blank shows nothing either
bool is_blank(char32_t c) {
  return (c >= 0x09 && c <= 0x0D) || c == ' ' || c == 0x85 || c == 0xA0 ||
         c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 ||
         c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000 ||
         c == 0x2800;
}

// Shows nothing itself: controls, fillers, joiners, marks of direction, what
// chooses between the forms of a character, and Unicode's tags, with which a
// whole text can be written that no reader sees
bool is_unseen(char32_t c) {
  static constexpr std::pair<char32_t, char32_t> ranges[] = {
      {0x00, 0x1F},       {0x7F, 0x9F},       {0xAD, 0xAD},
      {0x34F, 0x34F},     {0x61C, 0x61C},     {0x115F, 0x1160},
      {0x17B4, 0x17B5},   {0x180B, 0x180F},   {0x200B, 0x200F},
      {0x202A, 0x202E},   {0x2060, 0x206F},   {0x3164, 0x3164},
      {0xFE00, 0xFE0F},   {0xFEFF, 0xFEFF},   {0xFFA0, 0xFFA0},
      {0xFFF0, 0xFFFB},   {0xFFFE, 0xFFFF},   {0x1BCA0, 0x1BCA3},
      {0x1D173, 0x1D17A}, {0xE0000, 0xE0FFF},
  };
  return std::any_of(
      std::begin(ranges), std::end(ranges),
      [c](const auto &range) { return c >= range.first && c <= range.second; });
}

// The two joiners, which some scripts and emoji of several parts need between
// their characters
bool is_joiner(char32_t c) { return c == 0x200C || c == 0x200D; }

// --- Elements ---

using Names = std::string_view;

template <size_t N> bool one_of(Names name, const Names (&names)[N]) {
  return std::binary_search(std::begin(names), std::end(names), name);
}

// Each list is in the order of its names

// The elements that the webmail keeps, those of its sanitizer's list. The text
// of any other is kept without the element, so without its styles.
constexpr Names k_kept[] = {
    "a",       "abbr",       "acronym",  "address",  "area",       "article",
    "aside",   "audio",      "b",        "bdi",      "bdo",        "big",
    "blink",   "blockquote", "body",     "br",       "button",     "canvas",
    "caption", "center",     "cite",     "code",     "col",        "colgroup",
    "content", "data",       "datalist", "dd",       "decorator",  "del",
    "details", "dfn",        "dialog",   "dir",      "div",        "dl",
    "dt",      "element",    "em",       "fieldset", "figcaption", "figure",
    "font",    "footer",     "form",     "h1",       "h2",         "h3",
    "h4",      "h5",         "h6",       "head",     "header",     "hgroup",
    "hr",      "html",       "i",        "img",      "input",      "ins",
    "kbd",     "label",      "legend",   "li",       "main",       "map",
    "mark",    "marquee",    "menu",     "menuitem", "meter",      "nav",
    "nobr",    "ol",         "optgroup", "option",   "output",     "p",
    "picture", "pre",        "progress", "q",        "rp",         "rt",
    "ruby",    "s",          "samp",     "search",   "section",    "select",
    "shadow",  "slot",       "small",    "source",   "spacer",     "span",
    "strike",  "strong",     "style",    "sub",      "summary",    "sup",
    "table",   "tbody",      "td",       "textarea", "tfoot",      "th",
    "thead",   "time",       "tr",       "track",    "tt",         "u",
    "ul",      "var",        "video",    "wbr"};

// What shows nothing of its content: what the webmail leaves out whole, what a
// browser shows only when it can't show the element itself, and lists a reader
// has to open
constexpr Names k_no_content[] = {
    "annotation-xml", "audio",   "canvas",   "datalist", "iframe",
    "meter",          "noembed", "noframes", "noscript", "plaintext",
    "progress",       "rp",      "script",   "select",   "style",
    "template",       "title",   "video",    "xmp"};

// Whose content is text up to the end tag
constexpr Names k_raw[] = {"iframe", "noembed", "noframes", "script",
                           "style",  "title",   "xmp"};

constexpr Names k_void[] = {"area",   "base",   "basefont", "bgsound", "br",
                            "col",    "embed",  "frame",    "hr",      "img",
                            "input",  "keygen", "link",     "meta",    "param",
                            "source", "track",  "wbr"};

// Those that go on past the end of the paragraph they began in
constexpr Names k_formatting[] = {"a",      "b",      "big",  "code", "em",
                                  "font",   "i",      "nobr", "s",    "small",
                                  "strike", "strong", "tt",   "u"};

constexpr Names k_special[] = {
    "address",    "applet",   "area",       "article",  "aside",   "base",
    "basefont",   "bgsound",  "blockquote", "body",     "br",      "button",
    "caption",    "center",   "col",        "colgroup", "dd",      "details",
    "dir",        "div",      "dl",         "dt",       "embed",   "fieldset",
    "figcaption", "figure",   "footer",     "form",     "frame",   "frameset",
    "h1",         "h2",       "h3",         "h4",       "h5",      "h6",
    "head",       "header",   "hgroup",     "hr",       "html",    "iframe",
    "img",        "input",    "keygen",     "li",       "link",    "listing",
    "main",       "marquee",  "menu",       "meta",     "nav",     "noembed",
    "noframes",   "noscript", "object",     "ol",       "p",       "param",
    "plaintext",  "pre",      "script",     "search",   "section", "select",
    "source",     "style",    "summary",    "table",    "tbody",   "td",
    "template",   "textarea", "tfoot",      "th",       "thead",   "title",
    "tr",         "track",    "ul",         "wbr",      "xmp"};

// Those that end the paragraph they begin in, and any of them ends what is
// open in it
constexpr Names k_blocks[] = {
    "address",  "article",    "aside",  "blockquote", "center", "dd",
    "details",  "dialog",     "dir",    "div",        "dl",     "dt",
    "fieldset", "figcaption", "figure", "footer",     "form",   "h1",
    "h2",       "h3",         "h4",     "h5",         "h6",     "header",
    "hgroup",   "hr",         "li",     "listing",    "main",   "menu",
    "nav",      "ol",         "p",      "plaintext",  "pre",    "search",
    "section",  "summary",    "table",  "ul",         "xmp"};

// Those with an empty line around them
constexpr Names k_apart[] = {"blockquote", "dl", "figure", "h1",    "h2",
                             "h3",         "h4", "h5",     "h6",    "hr",
                             "ol",         "p",  "pre",    "table", "ul"};

// No end tag reaches out of these, but for that of a table
constexpr Names k_scopes[] = {"applet",  "caption",  "html",
                              "marquee", "object",   "table",
                              "td",      "template", "th"};

// Formatting that began in one of these ends with it, and any other goes on
constexpr Names k_markers[] = {"applet", "caption",  "marquee", "object",
                               "td",     "template", "th"};

constexpr Names k_table_parts[] = {"caption", "col", "colgroup", "tbody", "td",
                                   "tfoot",   "th",  "thead",    "tr"};

// The HTML elements that end a drawing or a formula they are in
constexpr Names k_no_drawing[] = {
    "b",      "big",    "blockquote", "body",    "br",    "center", "code",
    "dd",     "div",    "dl",         "dt",      "em",    "embed",  "h1",
    "h2",     "h3",     "h4",         "h5",      "h6",    "head",   "hr",
    "i",      "img",    "li",         "listing", "menu",  "meta",   "nobr",
    "ol",     "p",      "pre",        "ruby",    "s",     "small",  "span",
    "strike", "strong", "sub",        "sup",     "table", "tt",     "u",
    "ul",     "var"};

// In a drawing: what the webmail does not take the text of, and where HTML may
// be in it
constexpr Names k_drawing_notes[] = {"desc", "script", "style", "title"};
constexpr Names k_drawing_html[] = {
    "annotation-xml", "desc", "foreignobject", "mi", "mn", "mo", "ms",
    "mtext",          "title"};

struct Element {
  Styled styled;
  bool kept{true};     // whether the webmail keeps it, and with it its styles
  bool nothing{false}; // shows nothing of its content, whatever its styles
  bool drawing{false}; // is a drawing or a formula, or in one
  std::array<Look, 2> look; // without the unsure rules, and with them
  std::string address;      // a link's
  size_t from{0};           // the length of the text where it began
};

bool is_heading(Names tag) {
  return tag.size() == 2 && tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6';
}

std::string lower(std::string_view s) {
  std::string out(s);
  for (char &c : out)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
  return out;
}

// --- The text ---

// Writes what a reader sees, white space and lines as a browser has them
class Writer {
public:
  std::string out;
  int64_t hidden{0};

  // At least `lines` line ends before the next text: 2 leave a line empty
  void end_line(int lines) {
    lines_ = std::max(lines_, lines);
    space_ = false;
    cell_ = false;
  }
  // The same after an element, whose item may have shown no text
  void end_block(int lines) {
    end_line(lines);
    item_.clear();
  }
  // A line end that is in the text itself
  void add_line_end() {
    indent_.clear();
    lines_ = std::min(lines_ + 1, 3);
    space_ = false;
  }
  // The next text is in another cell than the one before
  void next_cell() { cell_ = lines_ == 0 && !out.empty(); }
  void begin_item(size_t depth) {
    end_line(1);
    item_ =
        std::string(2 * std::min<size_t>(depth > 0 ? depth - 1 : 0, 10), ' ') +
        "- ";
  }
  void set_quotes(size_t quotes) { quotes_ = std::min(quotes, k_max_quotes); }

  void text(std::string_view s, bool shows, bool kept_spaces) {
    for (size_t i = 0; i < s.size();) {
      const size_t start = i;
      const char32_t c = next_character(s, i);
      if (is_blank(c)) {
        joins_ = false;
        if (!shows) continue;
        if (kept_spaces && c == '\n') {
          add_line_end();
        } else if (kept_spaces && (c == ' ' || c == '\t') && lines_ == 0 &&
                   !out.empty()) {
          write(c == '\t' ? "\t" : " ");
        } else if (kept_spaces && (c == ' ' || c == '\t')) {
          indent_ += static_cast<char>(c);
        } else if (c != '\r' || !kept_spaces) {
          space_ = true;
        }
        continue;
      }
      if (is_joiner(c) && joins_ && shows) {
        out.append(s, start, i - start);
        joins_ = false;
        continue;
      }
      if (is_unseen(c)) {
        // One that only shapes the text beside it is no text
        if (c >= 0xE0000) ++hidden;
        continue;
      }
      if (!shows) {
        ++hidden;
        continue;
      }
      write(s.substr(start, i - start));
      joins_ = c >= 0x300;
    }
  }

  // Our own words, as a picture's
  void words(std::string_view s) { text(s, true, false); }

private:
  void write(std::string_view s) {
    if (lines_ > 0 || out.empty()) {
      if (!out.empty()) {
        while (!out.empty() && (out.back() == ' ' || out.back() == '\t'))
          out.pop_back();
        for (int i = 0; i < lines_; ++i) {
          out += '\n';
          // An empty line between two quotes is in what both are in
          if (i + 1 < lines_) out.append(std::min(quotes_, last_quotes_), '>');
        }
      }
      for (size_t i = 0; i < quotes_; ++i)
        out += "> ";
      last_quotes_ = quotes_;
      out += item_;
      out += indent_.substr(0, 200);
    } else if (cell_) {
      out += " | ";
    } else if (space_) {
      out += ' ';
    }
    lines_ = 0;
    space_ = cell_ = false;
    item_.clear();
    indent_.clear();
    out += s;
  }

  int lines_{0};
  bool space_{false};
  bool cell_{false};
  bool joins_{false}; // whether a joiner here would shape what is before it
  size_t quotes_{0};
  size_t last_quotes_{0}; // of the line before
  std::string item_;
  std::string indent_;
};

// --- The document ---

// Goes through the document as a browser builds it (the HTML standard, 13.2.6),
// as far as it decides what element a text is in. Where it takes less care, a
// text stays in an element that a browser has ended, and not the reverse.
class Document {
public:
  explicit Document(std::string_view html) : html_(html) {
    for (const char *tag : {"html", "body"}) {
      Element element;
      element.styled.tag = tag;
      open_.push_back(std::move(element));
    }
  }

  // Collects the style sheets, which count for the text before them too
  bool collect(StyleSheets &sheets) {
    sheets_ = &sheets;
    collecting_ = true;
    run();
    return !failed_;
  }

  Readable read(const StyleSheets &sheets, int64_t work) {
    rules_ = &sheets;
    work_ = work;
    style_from(0);
    run();
    close_links(0);
    return {std::move(writer_.out), writer_.hidden, failed_ || work_ <= 0};
  }

  int64_t work() const { return work_; }

private:
  std::string_view html_;
  std::vector<Element> open_;
  Writer writer_;
  StyleSheets *sheets_{nullptr};
  const StyleSheets *rules_{nullptr};
  bool collecting_{false};
  bool failed_{false};
  int64_t work_{k_max_work};

  Element &current() { return open_.back(); }

  bool in(Names tag) const {
    return std::any_of(open_.begin(), open_.end(),
                       [&](const Element &e) { return e.styled.tag == tag; });
  }

  // --- Styles ---

  // The look of the element at `i` in the one before it
  void style(size_t i) {
    Element &element = open_[i];
    const std::array<Look, 2> parent =
        i > 0 ? open_[i - 1].look : std::array<Look, 2>{};
    element.look = parent;
    // The webmail shows the text of a drawing without the elements in it
    const bool drawn = std::any_of(
        open_.begin(), open_.begin() + static_cast<ptrdiff_t>(i) + 1,
        [](const Element &e) { return e.drawing; });
    if (!element.kept || drawn) return;
    const std::vector<Declaration> hints = hints_of(element.styled);
    std::vector<Declaration> own;
    if (const std::string *css = element.styled.attribute("style")) {
      own = read_declarations(*css);
      work_ -= static_cast<int64_t>(css->size() / 16);
    }
    const bool rules = rules_ != nullptr && !rules_->empty();
    if (!rules && hints.empty() && own.empty()) return;
    std::array<Cascade, 2> cascades;
    if (rules) {
      std::vector<const Styled *> path;
      for (size_t n = 0; n <= i; ++n)
        if (open_[n].kept) path.push_back(&open_[n].styled);
      work_ -= static_cast<int64_t>(path.size() / 8);
      rules_->match(path, cascades[0], cascades[1], work_);
    }
    for (size_t n = 0; n < 2; ++n) {
      for (const Declaration &d : hints)
        cascades[n].offer(d, 0);
      for (const Declaration &d : own)
        cascades[n].offer(d, StyleSheets::k_inline_weight);
      element.look[n] = look_of(parent[n], cascades[n]);
    }
  }

  void style_from(size_t i) {
    if (collecting_) return;
    for (; i < open_.size(); ++i) {
      --work_;
      style(i);
    }
  }

  // What the attributes from before CSS ask for, and a browser itself
  static std::vector<Declaration> hints_of(const Styled &element) {
    std::string css;
    std::vector<Declaration> out;
    const auto color = [&](const char *name, Property property) {
      const std::string *value = element.attribute(name);
      if (value == nullptr) return;
      if (const auto one = attribute_color(*value)) {
        Declaration d;
        d.property = property;
        d.kind = Declaration::Kind::Colors;
        d.colors = {*one};
        out.push_back(std::move(d));
      }
    };
    const std::string &tag = element.tag;
    if (tag == "a" && element.attribute("href") != nullptr)
      css += "color:#0000ee;";
    if (element.attribute("hidden") != nullptr ||
        element.attribute("popover") != nullptr ||
        (tag == "dialog" && element.attribute("open") == nullptr))
      css += "display:none;";
    for (const char *name : {"width", "height"}) {
      const std::string *value = element.attribute(name);
      // As a browser reads "0" and "0px" there
      if (value != nullptr && !value->empty() && (*value)[0] == '0' &&
          (value->size() == 1 || (*value)[1] < '0' || (*value)[1] > '9'))
        css += std::string(name) + ":0;";
    }
    if (tag == "font") {
      color("color", Property::Color);
      if (const std::string *size = element.attribute("size");
          size != nullptr && !size->empty())
        css += "font-size:13px;"; // any size of these can be read
    }
    if (tag == "body") color("text", Property::Color);
    if (tag == "body" || tag == "table" || tag == "thead" || tag == "tbody" ||
        tag == "tfoot" || tag == "tr" || tag == "td" || tag == "th")
      color("bgcolor", Property::Background);
    if (!css.empty()) {
      std::vector<Declaration> read = read_declarations(css);
      std::move(read.begin(), read.end(), std::back_inserter(out));
    }
    return out;
  }

  bool shows_text() {
    if (std::any_of(open_.begin(), open_.end(),
                    [](const Element &e) { return e.nothing; }))
      return false;
    return current().look[0].shows_text() && current().look[1].shows_text();
  }

  // --- Opening and closing ---

  // Writes the address of the link at `i`, when a reader sees a text of it
  void end_link(size_t i) {
    const std::string address = std::move(open_[i].address);
    open_[i].address.clear();
    if (address.empty() || writer_.out.size() <= open_[i].from) return;
    std::string text = writer_.out.substr(open_[i].from);
    text.erase(0, text.find_first_not_of(" \n>|-"));
    if (text.empty() || text == address || "https://" + text == address ||
        "http://" + text == address || text + "/" == address)
      return;
    writer_.out += " <" + address + ">";
  }

  void close_links(size_t from) {
    if (collecting_) return;
    for (size_t i = open_.size(); i-- > from;)
      end_link(i);
  }

  // Closes the element at `i`, and what is in it. Formatting that is still open
  // in it goes on after it, unless it began in a cell or the like
  void close(size_t i) {
    close_links(i);
    const int lines = ends_line(i);
    std::vector<Element> formatting;
    for (size_t n = i; n < open_.size(); ++n) {
      const std::string &tag = open_[n].styled.tag;
      if (one_of(tag, k_markers)) break;
      if (n > i && one_of(tag, k_formatting))
        formatting.push_back(std::move(open_[n]));
    }
    open_.erase(open_.begin() + static_cast<ptrdiff_t>(i), open_.end());
    for (Element &element : formatting)
      open_.push_back(std::move(element));
    style_from(i);
    if (lines > 0) writer_.end_block(lines);
    writer_.set_quotes(quotes());
  }

  // The line ends after the elements from `i` on
  int ends_line(size_t i) const {
    int lines = 0;
    for (; i < open_.size(); ++i)
      lines = std::max(lines, lines_around(open_[i].styled.tag));
    return lines;
  }

  static int lines_around(Names tag) {
    if (one_of(tag, k_apart)) return 2;
    return one_of(tag, k_blocks) || tag == "tr" || tag == "caption" ? 1 : 0;
  }

  size_t quotes() const {
    return static_cast<size_t>(
        std::count_if(open_.begin(), open_.end(), [](const Element &e) {
          return e.styled.tag == "blockquote";
        }));
  }

  // The innermost open element that `wanted` takes, unless `stops` takes one
  // before it. The first two, html and body, are never closed.
  template <typename Wanted, typename Stops>
  std::optional<size_t> find(Wanted wanted, Stops stops) const {
    for (size_t i = open_.size(); i-- > 2;) {
      if (wanted(open_[i].styled.tag)) return i;
      if (stops(open_[i].styled.tag)) return std::nullopt;
    }
    return std::nullopt;
  }

  template <typename Wanted, typename Stops>
  void close_open(Wanted wanted, Stops stops) {
    if (const auto i = find(wanted, stops)) close(*i);
  }

  static bool is_scope(Names tag) { return one_of(tag, k_scopes); }
  static bool is_table(Names tag) {
    return tag == "table" || tag == "template";
  }

  void close_paragraph() {
    close_open([](Names tag) { return tag == "p"; },
               [](Names tag) { return is_scope(tag) || tag == "button"; });
  }

  // Ends what the start tag `tag` ends without an end tag of its own. False
  // when a browser ignores the tag.
  bool make_room(Names tag) {
    if (one_of(tag, k_table_parts)) {
      if (!find([](Names t) { return t == "table"; },
                [](Names t) { return t == "template"; }))
        return false;
      // A cell ends the cell before it, a row that and the row, and so on
      const bool cell = tag == "td" || tag == "th";
      const bool row = tag == "tr";
      while (const auto i = find(
                 [&](Names t) {
                   return one_of(t, k_table_parts) &&
                          (t == "td" || t == "th" || t == "caption" ||
                           t == "colgroup" || (!cell && t == "tr") ||
                           (!cell && !row));
                 },
                 is_table))
        close(*i);
      return true;
    }
    if (one_of(tag, k_blocks)) close_paragraph();
    if (is_heading(tag) && is_heading(current().styled.tag))
      close(open_.size() - 1);
    const auto ends_items = [](Names t) {
      return one_of(t, k_special) && t != "address" && t != "div" && t != "p";
    };
    if (tag == "li") close_open([](Names t) { return t == "li"; }, ends_items);
    if (tag == "dd" || tag == "dt")
      close_open([](Names t) { return t == "dd" || t == "dt"; }, ends_items);
    if (tag == "option" || tag == "optgroup") {
      if (current().styled.tag == "option") close(open_.size() - 1);
    }
    if (tag == "button")
      close_open([](Names t) { return t == "button"; }, is_scope);
    if (tag == "a" || tag == "nobr") end_formatting(tag);
    return tag != "form" || !in("form");
  }

  // The end tag of an element that goes on past the blocks around it: the
  // blocks that began in it stay
  void end_formatting(Names tag) {
    const auto i = find([&](Names t) { return t == tag; }, is_scope);
    if (!i) return;
    const bool block = std::any_of(
        open_.begin() + static_cast<ptrdiff_t>(*i) + 1, open_.end(),
        [](const Element &e) { return one_of(e.styled.tag, k_special); });
    if (!block) return close(*i);
    if (!collecting_) end_link(*i);
    open_.erase(open_.begin() + static_cast<ptrdiff_t>(*i));
    style_from(*i);
  }

  void end_tag(const std::string &tag) {
    if (current().drawing) {
      if (tag != "p" && tag != "br") {
        // Of the drawing's own, or of what the drawing is in
        for (size_t i = open_.size(); i-- > 2;) {
          if (open_[i].styled.tag == tag) return close(i);
          if (!open_[i].drawing) break;
        }
      } else {
        leave_drawing();
      }
    }
    if (tag == "html" || tag == "body") return;
    if (tag == "br") return line_break();
    if (one_of(tag, k_formatting)) return end_formatting(tag);
    if (tag == "p") {
      close_paragraph();
      return writer_.end_line(2);
    }
    const auto same = [&](Names t) { return t == tag; };
    if (tag == "table" || one_of(tag, k_table_parts))
      return close_open(same, [&](Names t) {
        return t == "template" || (tag != "table" && t == "table");
      });
    if (is_heading(tag)) return close_open(is_heading, is_scope);
    if (one_of(tag, k_special) || tag == "dialog")
      return close_open(same, is_scope);
    close_open(same, [](Names t) { return one_of(t, k_special); });
  }

  // Closes the drawings that the current element is in, up to HTML in one
  void leave_drawing() {
    size_t i = open_.size();
    while (i > 2 && open_[i - 1].drawing &&
           !one_of(open_[i - 1].styled.tag, k_drawing_html))
      --i;
    if (i < open_.size()) close(i);
  }

  void line_break() {
    if (shows_text()) writer_.add_line_end();
  }

  // An attribute that a later html or body tag brings counts only when the
  // first had none by its name
  void merge(size_t i, std::vector<Attribute> attributes) {
    Styled &styled = open_[i].styled;
    for (Attribute &one : attributes)
      if (styled.attribute(one.name) == nullptr)
        styled.attributes.push_back(std::move(one));
    set_classes(styled);
    style_from(0);
  }

  static void set_classes(Styled &styled) {
    styled.classes.clear();
    const std::string *classes = styled.attribute("class");
    if (classes == nullptr) return;
    for (size_t i = 0; i < classes->size();) {
      size_t end = i;
      while (end < classes->size() && !is_html_space((*classes)[end]))
        ++end;
      if (end > i) styled.classes.push_back(classes->substr(i, end - i));
      i = end + 1;
    }
  }

  static bool is_web_address(const std::string &address) {
    const std::string start = lower(address.substr(0, 8));
    return start.compare(0, 7, "http://") == 0 || start == "https://";
  }

  void image(const Styled &styled) {
    const std::string *alt = styled.attribute("alt");
    if (alt == nullptr) return;
    const std::string line = read_line(*alt, 500);
    if (line.empty()) return;
    // A look of its own, in the place of the element it is in
    Element element;
    element.styled = styled;
    open_.push_back(std::move(element));
    style(open_.size() - 1);
    const bool shows = shows_text() && !is_dot(styled);
    open_.pop_back();
    if (shows) writer_.words("[Image: " + line + "]");
    else writer_.text(line, false, false);
  }

  // One pixel, with which a sender counts who reads the mail
  static bool is_dot(const Styled &styled) {
    for (const char *name : {"width", "height"}) {
      const std::string *value = styled.attribute(name);
      if (value != nullptr && (*value == "0" || *value == "1")) return true;
    }
    return false;
  }

  // Opens the element whose tag ends at `i`, and returns where to go on: after
  // its content, when that is text
  size_t start_tag(std::string tag, std::vector<Attribute> attributes,
                   bool ends, size_t i) {
    if (tag == "image") tag = "img";
    if (current().drawing) {
      if (!one_of(current().styled.tag, k_drawing_html) &&
          (one_of(tag, k_no_drawing) || (tag == "font" && !attributes.empty())))
        leave_drawing();
    }
    const bool in_drawing =
        current().drawing && !one_of(current().styled.tag, k_drawing_html);
    if (in_drawing || tag == "svg" || tag == "math") {
      if (ends) return i;
      Element element;
      element.drawing = true;
      element.nothing = one_of(tag, k_drawing_notes);
      element.styled.tag = std::move(tag);
      return push(std::move(element), i);
    }
    if (tag == "html" || tag == "body") {
      merge(tag == "html" ? 0 : 1, std::move(attributes));
      return i;
    }
    if (tag == "head" || tag == "frameset") return i;
    if (!make_room(tag)) return i;

    Element element;
    element.kept = one_of(tag, k_kept);
    element.nothing = one_of(tag, k_no_content);
    element.styled.tag = tag;
    element.styled.attributes = std::move(attributes);
    set_classes(element.styled);
    if (!collecting_) {
      if (const int lines = lines_around(tag); lines > 0)
        writer_.end_line(lines);
      if (tag == "br") line_break();
      if (tag == "hr" && shows_text()) {
        writer_.words("---");
        writer_.end_line(2);
      }
      if (tag == "img") image(element.styled);
      if (tag == "td" || tag == "th") writer_.next_cell();
      if (tag == "li") writer_.begin_item(lists());
      if (tag == "a") {
        if (const std::string *href = element.styled.attribute("href")) {
          std::string address = read_line(*href, k_max_address);
          address.erase(std::remove_if(address.begin(), address.end(),
                                       [](char c) {
                                         return c == '<' || c == '>' ||
                                                c == ' ';
                                       }),
                        address.end());
          if (is_web_address(address)) element.address = std::move(address);
        }
        element.from = writer_.out.size();
      }
    }
    if (one_of(tag, k_void)) return i;
    if (tag == "plaintext") i = html_.size(); // nothing ends it
    if (one_of(tag, k_raw)) {
      const size_t end =
          after_element(html_.data(), i, html_.size(), tag.data(), tag.size());
      if (tag == "style" && collecting_ && !failed_) {
        // One in what the webmail leaves out is no style sheet
        const bool counts =
            std::none_of(open_.begin(), open_.end(),
                         [](const Element &e) { return e.nothing; });
        const size_t text = html_.substr(0, end).rfind("</");
        const std::string *media = element.styled.attribute("media");
        if (counts)
          failed_ = !sheets_->add(
              std::string(html_.substr(
                  i, text == std::string_view::npos || text < i ? end - i
                                                                : text - i)),
              media == nullptr ? "" : *media);
      } else if (tag == "title" || tag == "noembed" || tag == "noframes" ||
                 tag == "xmp") {
        writer_.text(html_.substr(i, end - i), false, false);
      }
      return end;
    }
    if (tag == "textarea") {
      const size_t end =
          after_element(html_.data(), i, html_.size(), tag.data(), tag.size());
      const size_t text = html_.substr(0, end).rfind("</");
      i = push(std::move(element), i);
      if (failed_) return i;
      add_text(html_.substr(
          i, (text == std::string_view::npos || text < i ? end : text) - i));
      close(open_.size() - 1);
      return end;
    }
    return push(std::move(element), i);
  }

  size_t lists() const {
    return static_cast<size_t>(
        std::count_if(open_.begin(), open_.end(), [](const Element &e) {
          return e.styled.tag == "ul" || e.styled.tag == "ol" ||
                 e.styled.tag == "menu" || e.styled.tag == "dir";
        }));
  }

  size_t push(Element element, size_t i) {
    if (open_.size() >= k_max_depth) {
      failed_ = true;
      return i;
    }
    open_.push_back(std::move(element));
    style_from(open_.size() - 1);
    if (current().styled.tag == "blockquote") writer_.set_quotes(quotes());
    return i;
  }

  // --- The tags ---

  // The text with its character references as what they stand for. In an
  // attribute, one without its ";" is none before a letter, a digit or "=", as
  // in "?a=1&copy=2".
  static std::string decoded(std::string_view s, bool attribute) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
      if (s[i] == '\0') {
        ++i;
        continue;
      }
      char text[HTML_REFERENCE_SIZE];
      const size_t length =
          s[i] == '&' ? html_reference(s.data() + i, s.size() - i, text) : 0;
      const bool open = length > 0 && s[i + length - 1] != ';' &&
                        s[i + 1] != '#' && i + length < s.size() &&
                        (is_letter(s[i + length]) || s[i + length] == '=' ||
                         (s[i + length] >= '0' && s[i + length] <= '9'));
      if (length == 0 || (attribute && open)) {
        out += s[i++];
        continue;
      }
      out += text;
      i += length;
    }
    return out;
  }

  // Reads the attributes from `i` on, and moves it past the tag's end, as
  // after_tag does. `ends` is whether the tag ends in "/>".
  std::vector<Attribute> read_attributes(size_t &i, bool &ends) {
    std::vector<Attribute> out;
    const size_t size = html_.size();
    ends = false;
    while (i < size) {
      const char c = html_[i];
      if (c == '>') {
        ++i;
        return out;
      }
      if (is_html_space(c) || c == '/') {
        ends = c == '/';
        ++i;
        continue;
      }
      ends = false;
      const size_t name = i++;
      while (i < size && !is_html_space(html_[i]) && html_[i] != '/' &&
             html_[i] != '>' && html_[i] != '=')
        ++i;
      Attribute one{lower(html_.substr(name, i - name)), ""};
      while (i < size && is_html_space(html_[i]))
        ++i;
      if (i < size && html_[i] == '=') {
        ++i;
        while (i < size && is_html_space(html_[i]))
          ++i;
        size_t from = i;
        if (i < size && (html_[i] == '"' || html_[i] == '\'')) {
          const char quote = html_[i];
          from = ++i;
          while (i < size && html_[i] != quote)
            ++i;
          one.value = decoded(html_.substr(from, i - from), true);
          if (i < size) ++i;
        } else {
          while (i < size && !is_html_space(html_[i]) && html_[i] != '>')
            ++i;
          one.value = decoded(html_.substr(from, i - from), true);
        }
      }
      work_ -= 1 + static_cast<int64_t>(out.size());
      // The first of a name counts
      if (std::none_of(out.begin(), out.end(),
                       [&](const Attribute &a) { return a.name == one.name; }))
        out.push_back(std::move(one));
      if (work_ <= 0) return out;
    }
    // A tag that the mail ends in is none
    return out;
  }

  void add_text(std::string_view raw) {
    if (collecting_ || raw.empty()) return;
    const bool pre =
        std::any_of(open_.begin(), open_.end(), [](const Element &e) {
          return e.styled.tag == "pre" || e.styled.tag == "listing" ||
                 e.styled.tag == "textarea";
        });
    writer_.text(decoded(raw, false), shows_text(), pre);
  }

  void run() {
    const char *html = html_.data();
    const size_t size = html_.size();
    size_t i = 0;
    while (i < size && !failed_ && work_ > 0) {
      size_t start = i;
      // Up to the next '<' that begins something: "1 < 2" is text
      for (; i < size; ++i) {
        if (html[i] != '<') continue;
        const char next = i + 1 < size ? html[i + 1] : '\0';
        if (next == '!' || next == '?' || next == '/' || is_letter(next)) break;
      }
      add_text(html_.substr(start, i - start));
      if (i >= size) return;
      --work_;
      const char next = html[i + 1];
      if (next == '!' || next == '?') {
        i = html_.substr(i, 4) == "<!--" ? after_comment(html, i + 4, size)
                                         : after_bracket(html, i, size);
        continue;
      }
      const size_t name = i + (next == '/' ? 2 : 1);
      if (name >= size || !is_letter(html[name])) {
        if (name >= size) {
          add_text(html_.substr(i));
          return;
        }
        i = after_bracket(html, i, size); // "</>" and "</ p>"
        continue;
      }
      const size_t length = tag_name_length(html, name, size);
      std::string tag = lower(html_.substr(name, length));
      i = name + length;
      bool ends = false;
      std::vector<Attribute> attributes = read_attributes(i, ends);
      if (next == '/') end_tag(tag);
      else i = start_tag(std::move(tag), std::move(attributes), ends, i);
    }
  }
};

std::string escaped(std::string_view text) {
  std::string out;
  out.reserve(text.size() + text.size() / 8);
  for (const char c : text) {
    if (c == '&') out += "&amp;";
    else if (c == '<') out += "&lt;";
    else if (c == '>') out += "&gt;";
    else if (c == '\n') out += "<br>";
    else out += c;
  }
  return out;
}

} // namespace

Readable read_html(std::string_view html) {
  StyleSheets sheets;
  int64_t work = k_max_work;
  if (lower(html).find("<style") != std::string::npos) {
    Document first(html);
    if (!first.collect(sheets)) return {"", 0, true};
    work = first.work();
  }
  return Document(html).read(sheets, work);
}

Readable read_plain(std::string_view text) {
  Writer writer;
  writer.text(text, true, true);
  return {std::move(writer.out), writer.hidden, false};
}

Readable read_parts(const std::vector<TextPart> &parts) {
  // Whether each group has HTML. A part without any text is none.
  std::map<int, bool> has_html;
  bool html = false;
  for (const TextPart &part : parts) {
    bool &has = has_html[part.group];
    const bool counts = part.html && !part.text.empty();
    has = has || counts;
    html = html || counts;
  }
  std::string all;
  for (const TextPart &part : parts) {
    if (part.html != has_html[part.group]) continue;
    if (!all.empty()) all += html ? "<br>\n" : "\n";
    if (html && !part.html) all += "<div>" + escaped(part.text) + "</div>";
    else all += part.text;
  }
  return html ? read_html(all) : read_plain(all);
}

std::string read_line(std::string_view text, size_t bytes) {
  Writer writer;
  writer.text(text, true, false);
  std::string out = std::move(writer.out);
  if (out.size() > bytes) {
    while (bytes > 0 && (static_cast<unsigned char>(out[bytes]) & 0xC0) == 0x80)
      --bytes;
    out.resize(bytes);
    out += "...";
  }
  return out;
}

std::string page_of(const std::string &text, size_t bytes, uint64_t number,
                    uint64_t &pages) {
  std::string out;
  pages = 0;
  size_t from = 0;
  do {
    size_t end = std::min(text.size(), from + bytes);
    if (end < text.size()) {
      // In the last quarter of the page, or else between any two characters
      const size_t least = from + bytes - bytes / 4;
      size_t cut = text.rfind('\n', end);
      if (cut == std::string::npos || cut < least) cut = text.rfind(' ', end);
      if (cut != std::string::npos && cut >= least) end = cut;
      while (end > from &&
             (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80)
        --end;
    }
    if (++pages == number) out = text.substr(from, end - from);
    from = end;
    // The line end or the space that the page is cut at is in neither
    if (from < text.size() && (text[from] == '\n' || text[from] == ' ')) ++from;
  } while (from < text.size());
  return out;
}

} // namespace ingest
