#include "readable.h"

#include <algorithm>
#include <cstdlib>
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
const int64_t k_max_work = 1'500'000;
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
constexpr Names k_no_content[] = {"annotation-xml",
                                  "audio",
                                  "canvas",
                                  "datalist",
                                  "desc",
                                  "foreignobject",
                                  "iframe",
                                  "meter",
                                  "mi",
                                  "mn",
                                  "mo",
                                  "ms",
                                  "mtext",
                                  "noembed",
                                  "noframes",
                                  "noscript",
                                  "plaintext",
                                  "progress",
                                  "rp",
                                  "script",
                                  "select",
                                  "selectedcontent",
                                  "style",
                                  "template",
                                  "title",
                                  "video",
                                  "xmp"};

// What the webmail's sanitizer asks a form for. It leaves a form out whole that
// has a field of such a name, which would answer in the form's place.
constexpr Names k_form_names[] = {"attributes",       "childNodes",
                                  "getAttributeNode", "hasChildNodes",
                                  "insertBefore",     "namespaceURI",
                                  "nodeName",         "nodeType",
                                  "removeAttribute",  "removeAttributeNode",
                                  "removeChild",      "setAttribute",
                                  "textContent"};

// What is directly in one of these, and is no part of a table, a browser puts
// in front of the table
constexpr Names k_table_boxes[] = {"table", "tbody", "tfoot", "thead", "tr"};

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

constexpr Names k_collected[] = {"id", "media", "name", "title", "type"};

struct Element {
  Styled styled;
  bool kept{true};     // whether the webmail keeps it, and with it its styles
  bool nothing{false}; // shows nothing of its content, whatever its styles
  bool drawing{false}; // is a drawing or a formula, or a part of one
  bool closed{false};  // details, of which only the summary shows
  bool had_summary{false}; // details, which show only their first
  bool summary{false};     // that one
  // Of what it is in, too:
  bool drawn{false}; // is in a drawing, and has no style there
  Look look;
  std::string address; // a link's
  size_t from{0};      // the length of the text where it began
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
      while (i < s.size() && s[i] > ' ' && s[i] <= '~')
        ++i;
      if (i > start) { // plain letters, most of any mail
        if (shows) {
          write(s.substr(start, i - start));
          joins_ = false;
        } else {
          hidden += static_cast<int64_t>(i - start);
        }
        continue;
      }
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
    run();
    return !failed_;
  }

  // What collect told of the document is for the next, which reads it
  void continue_from(const Document &first) {
    work_ = first.work_;
    no_forms_ = first.no_forms_;
  }

  Readable read(const StyleSheets &sheets) {
    rules_ = &sheets;
    style_from(0);
    run();
    close_links(0);
    return {std::move(writer_.out), writer_.hidden, failed_ || work_ <= 0};
  }

private:
  std::string_view html_;
  std::vector<Element> open_;
  Writer writer_;
  StyleSheets *sheets_{nullptr}; // to collect, or null while it is read
  const StyleSheets *rules_{nullptr};
  bool failed_{false};
  bool no_forms_{false}; // a field has one of k_form_names
  int64_t work_{k_max_work};

  bool collecting() const { return sheets_ != nullptr; }

  Element &current() { return open_.back(); }

  bool in(Names tag) const {
    return std::any_of(open_.begin(), open_.end(),
                       [&](const Element &e) { return e.styled.tag == tag; });
  }

  // --- Styles ---

  // The element that the one at `i` is in: the one before it, or what is around
  // the table that a browser puts it in front of
  size_t parent_of(size_t i) const {
    const std::string &tag = open_[i].styled.tag;
    if (one_of(tag, k_table_parts) || tag == "form") return i - 1;
    return outside_table(i - 1);
  }

  // The element at `i`, or the one around its table when it is a table's box
  size_t outside_table(size_t i) const {
    if (!one_of(open_[i].styled.tag, k_table_boxes)) return i;
    for (size_t n = i; n > 1; --n)
      if (open_[n].styled.tag == "table") return n - 1;
    return i;
  }

  // The look of the element at `i` in the one it is in
  void style(size_t i) {
    Element &element = open_[i];
    size_t parent = 0;
    if (i == 0) element.look = Look{};
    element.drawn = element.drawing;
    if (i > 0) {
      parent = parent_of(i);
      const Element &before = open_[i - 1];
      element.look = open_[parent].look;
      element.look.tiny = false;
      element.drawn = element.drawing || before.drawn;
      element.look.gone = element.look.gone || before.look.gone ||
                          (open_[parent].closed && !element.summary);
    }
    element.look.gone = element.look.gone || element.nothing;
    // The webmail shows the text of a drawing without the elements in it
    if (!element.kept || element.drawn || element.look.gone) return;
    const std::vector<Declaration> hints = hints_of(element.styled);
    std::vector<Declaration> own;
    if (const std::string *css = element.styled.attribute("style")) {
      own = read_declarations(*css);
      work_ -= static_cast<int64_t>(css->size() / 16);
    }
    if (rules_->empty() && hints.empty() && own.empty()) return;
    Cascade cascade;
    for (const Declaration &d : hints)
      cascade.offer(d, 0);
    if (!rules_->empty()) {
      std::vector<const Styled *> path{&element.styled};
      for (size_t n = i; n > 0;) {
        n = parent_of(n);
        if (open_[n].kept) path.push_back(&open_[n].styled);
      }
      std::reverse(path.begin(), path.end());
      work_ -= static_cast<int64_t>(path.size() / 8);
      rules_->match(path, cascade, work_);
    }
    for (const Declaration &d : own)
      cascade.offer(d, StyleSheets::k_inline_weight);
    const Look around = element.look;
    const std::string &tag = element.styled.tag;
    element.look =
        look_of(around, cascade, tag == "table" || one_of(tag, k_table_parts));
  }

  void style_from(size_t i) {
    if (collecting()) return;
    for (; i < open_.size(); ++i) {
      --work_;
      style(i);
    }
  }

  // What the attributes from before CSS ask for, and a browser itself
  std::vector<Declaration> hints_of(const Styled &element) const {
    std::string css;
    std::vector<Declaration> out;
    const auto color = [&](const Styled &from, const char *name,
                           Property property) {
      const std::string *value = from.attribute(name);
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
    bool link = false;
    if (tag == "a" && element.attribute("href") != nullptr) {
      css += "color:#0000ee;";
      link = true;
    }
    if (tag == "mark") css += "background:#ff0;color:#000;";
    if (tag == "button") css += "background:#efefef;color:#000;font-size:13px;";
    if (tag == "textarea")
      css += "background:#fff;color:#000;font-size:13px;white-space:pre-wrap;";
    if (tag == "pre") css += "white-space:pre;";
    if (tag == "small" || tag == "sub" || tag == "sup")
      css += "font-size:smaller;";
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
      color(element, "color", Property::Color);
      if (const std::string *size = element.attribute("size");
          size != nullptr && !size->empty())
        css += "font-size:13px;"; // any size of these can be read
    }
    if (tag == "body") color(element, "text", Property::Color);
    if (tag == "body" || tag == "table" || tag == "thead" || tag == "tbody" ||
        tag == "tfoot" || tag == "tr" || tag == "td" || tag == "th")
      color(element, "bgcolor", Property::Background);
    if (!css.empty()) {
      std::vector<Declaration> read = read_declarations(css);
      std::move(read.begin(), read.end(), std::back_inserter(out));
    }
    // The body's color for all links
    if (link) color(open_[1].styled, "link", Property::Color);
    return out;
  }

  bool shows_text() const {
    const Element &in = open_.back();
    // With no work left, its style may not have been read to the end
    return work_ > 0 && in.look.shows_text() && !in.closed;
  }

  // --- Opening and closing ---

  // Writes the address of the link at `i`, when a reader sees a text of it
  void end_link(size_t i) {
    const std::string &address = open_[i].address;
    if (address.empty() || writer_.out.size() <= open_[i].from) return;
    std::string text = writer_.out.substr(open_[i].from);
    text.erase(0, text.find_first_not_of(" \n>|-"));
    if (text.empty() || text == address || "https://" + text == address ||
        "http://" + text == address || text + "/" == address)
      return;
    // A link in many blocks is written at the end of each
    work_ -= static_cast<int64_t>(address.size());
    writer_.out += " <" + address + ">";
  }

  void close_links(size_t from) {
    if (collecting()) return;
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
    for (Element &element : formatting) {
      element.from = writer_.out.size(); // a link goes on with its address
      open_.push_back(std::move(element));
    }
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
  // before it. The first two, html and body, are never closed. Nothing reaches
  // out of HTML in a drawing, or takes a part of the drawing for its own.
  template <typename Wanted, typename Stops>
  std::optional<size_t> find(Wanted wanted, Stops stops) const {
    for (size_t i = open_.size(); i-- > 2;) {
      if (open_[i].drawing) {
        if (one_of(open_[i].styled.tag, k_drawing_html)) break;
        continue;
      }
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
    if (!collecting()) end_link(*i);
    open_.erase(open_.begin() + static_cast<ptrdiff_t>(*i));
    style_from(*i);
  }

  void end_tag(const std::string &tag) {
    if (current().drawing) {
      if (tag != "p" && tag != "br") {
        // Of the drawing's own, or of what the drawing is in
        for (size_t i = open_.size(); i-- > 2 && open_[i].drawing;)
          if (open_[i].styled.tag == tag) return close(i);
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
    const size_t had = styled.attributes.size();
    work_ -= static_cast<int64_t>(had * attributes.size());
    for (Attribute &one : attributes)
      if (std::none_of(
              styled.attributes.begin(), styled.attributes.end(),
              [&](const Attribute &have) { return have.name == one.name; }))
        styled.attributes.push_back(std::move(one));
    if (styled.attributes.size() == had) return;
    if (const std::string *classes = styled.attribute("class"))
      work_ -= static_cast<int64_t>(classes->size());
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

  // Whether a link goes there: to an address over http or https with a name of a
  // host, where a browser leaves out line ends and tabs
  static bool is_web_address(std::string address) {
    std::erase_if(address,
                  [](char c) { return c == '\t' || c == '\n' || c == '\r'; });
    while (!address.empty() &&
           static_cast<unsigned char>(address.back()) <= ' ')
      address.pop_back();
    size_t from = 0;
    while (from < address.size() &&
           static_cast<unsigned char>(address[from]) <= ' ')
      ++from;
    const std::string start = lower(address.substr(from, 8));
    if (start.compare(0, 7, "http://") != 0 && start != "https://")
      return false;
    from =
        std::min(address.find_first_not_of("/\\", address.find(':', from) + 1),
                 address.size());
    std::string host =
        address.substr(from, address.find_first_of("/?#\\", from) - from);
    host.erase(0, host.rfind('@') + 1); // a name to sign in with
    for (size_t i = 0; i < host.size(); ++i) {
      unsigned int c = static_cast<unsigned char>(host[i]);
      if (c == '%') {
        const std::string code = host.substr(i + 1, 2);
        if (code.size() < 2 ||
            code.find_first_not_of("0123456789abcdefABCDEF") !=
                std::string::npos)
          return false;
        c = static_cast<unsigned int>(std::strtoul(code.c_str(), nullptr, 16));
        i += 2;
      }
      if (c <= ' ' || c == 0x7f ||
          (c < 0x80 &&
           std::strchr("#%/<>?@\\^|", static_cast<int>(c)) != nullptr))
        return false;
    }
    return !host.empty() && host.front() != ':';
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
    const bool shows = shows_text() && !current().look.tiny && !is_dot(styled);
    open_.pop_back();
    if (shows) writer_.words("[Image: " + line + "]");
    else writer_.text(line, false, false);
  }

  // One pixel, with which a sender counts who reads the mail
  static bool is_dot(const Styled &styled) {
    for (const char *name : {"width", "height"}) {
      const std::string *value = styled.attribute(name);
      if (value == nullptr) continue;
      // As HTML reads it: a number, and "%" or anything else after it
      size_t i = 0;
      while (i < value->size() && is_html_space((*value)[i]))
        ++i;
      const auto is_number = [&] {
        return i < value->size() && (*value)[i] >= '0' && (*value)[i] <= '9';
      };
      if (!is_number()) continue;
      int whole = 0;
      for (; is_number(); ++i)
        whole = std::min(whole * 10 + ((*value)[i] - '0'), 1000);
      if (i < value->size() && (*value)[i] == '.')
        for (++i; is_number();)
          ++i;
      if (whole <= 2 && (i == value->size() || (*value)[i] != '%')) return true;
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
      push(std::move(element));
      return i;
    }
    if (tag == "html" || tag == "body") {
      merge(tag == "html" ? 0 : 1, std::move(attributes));
      return i;
    }
    if (tag == "head" || tag == "frameset") return i;
    if (!make_room(tag)) return i;

    Element element;
    element.kept = one_of(tag, k_kept);
    element.nothing = one_of(tag, k_no_content) || (tag == "form" && no_forms_);
    element.styled.tag = tag;
    element.styled.attributes = std::move(attributes);
    set_classes(element.styled);
    element.closed =
        tag == "details" && element.styled.attribute("open") == nullptr;
    if (tag == "summary" && current().closed) {
      element.summary = !current().had_summary;
      current().had_summary = true;
    }
    if (collecting()) {
      for (const char *name : {"id", "name"}) {
        const std::string *value = element.styled.attribute(name);
        no_forms_ =
            no_forms_ || (value != nullptr && one_of(*value, k_form_names));
      }
    } else {
      // The webmail takes the address off a link that it does not open
      if (const std::string *href = element.styled.attribute("href");
          tag == "a" && href != nullptr && !is_web_address(*href))
        std::erase_if(element.styled.attributes,
                      [](const Attribute &one) { return one.name == "href"; });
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
          if (is_web_address(*href)) element.address = std::move(address);
        }
        element.from = writer_.out.size();
      }
    }
    if (one_of(tag, k_void)) return i;
    if (tag == "plaintext") i = html_.size(); // nothing ends it
    if (one_of(tag, k_raw)) {
      const size_t content = content_end(tag, i);
      const size_t end = after_content(tag, content);
      if (tag == "style" && collecting()) {
        // One in what the webmail leaves out is no style sheet
        const bool counts =
            std::none_of(open_.begin(), open_.end(),
                         [](const Element &e) { return e.nothing; });
        const std::string *media = element.styled.attribute("media");
        const std::string *type = element.styled.attribute("type");
        const bool css =
            type == nullptr || type->empty() || lower(*type) == "text/css";
        if (counts && css)
          failed_ = !sheets_->add(std::string(html_.substr(i, content - i)),
                                  media == nullptr ? "" : *media,
                                  // One of several that a reader may choose
                                  element.styled.attribute("title") != nullptr);
      } else if (tag == "title" || tag == "noembed" || tag == "noframes" ||
                 tag == "xmp") {
        writer_.text(html_.substr(i, content - i), false, false);
      }
      return end;
    }
    push(std::move(element));
    if (tag != "textarea" || failed_) return i;
    const size_t content = content_end(tag, i);
    add_text(html_.substr(i, content - i));
    close(open_.size() - 1);
    return after_content(tag, content);
  }

  // Of an element whose content is text
  size_t content_end(const std::string &tag, size_t i) const {
    return end_of_content(html_.data(), i, html_.size(), tag.data(),
                          tag.size());
  }
  size_t after_content(const std::string &tag, size_t end) const {
    return end == html_.size()
               ? end
               : after_tag(html_.data(), end + 2 + tag.size(), html_.size());
  }

  size_t lists() const {
    return static_cast<size_t>(
        std::count_if(open_.begin(), open_.end(), [](const Element &e) {
          return e.styled.tag == "ul" || e.styled.tag == "ol" ||
                 e.styled.tag == "menu" || e.styled.tag == "dir";
        }));
  }

  void push(Element element) {
    if (open_.size() >= k_max_depth) {
      failed_ = true;
      return;
    }
    open_.push_back(std::move(element));
    style_from(open_.size() - 1);
    if (current().styled.tag == "blockquote") writer_.set_quotes(quotes());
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

  // Whether the webmail's sanitizer leaves the attribute out for its value,
  // which reads as an address of a kind that a mail may not have
  static bool is_refused(const Attribute &one) {
    static constexpr Names any[] = {
        "alt",         "class", "for",   "id",      "label", "name",  "pattern",
        "placeholder", "role",  "style", "summary", "title", "value", "xmlns"};
    if (one_of(one.name, any) || one.name.compare(0, 5, "data-") == 0 ||
        one.name.compare(0, 5, "aria-") == 0)
      return false;
    static constexpr std::string_view spaces[] = {
        "\xC2\xA0", "\xE1\x9A\x80", "\xE1\xA0\x8E", "\xE2\x81\x9F",
        "\xE3\x80\x80"};
    std::string value;
    for (size_t i = 0; i < one.value.size();) {
      const std::string_view rest = std::string_view(one.value).substr(i);
      size_t skip = static_cast<unsigned char>(rest[0]) <= ' ' ? 1 : 0;
      for (const std::string_view space : spaces)
        if (rest.starts_with(space)) skip = space.size();
      if (rest.size() > 2 && rest.starts_with("\xE2\x80") &&
          static_cast<unsigned char>(rest[2]) <= 0xA9)
        skip = 3;
      if (skip == 0) value += one.value[i];
      i += std::max<size_t>(skip, 1);
    }
    if (value.empty() || !is_letter(value[0])) return false;
    const auto end = std::find_if(value.begin(), value.end(), [](char c) {
      return !is_letter(c) && c != '+' && c != '.' && c != '-';
    });
    if (end == value.end() || *end != ':') return false;
    value =
        lower(value.substr(0, std::max<size_t>(end - value.begin() + 1, 30)));
    for (const char *kind :
         {"http:", "https:", "cid:", "data:image/png;base64,",
          "data:image/jpg;base64,", "data:image/jpeg;base64,",
          "data:image/gif;base64,", "data:image/webp;base64,"})
      if (value.starts_with(kind)) return false;
    return true;
  }

  // Reads the attributes from `i` on, and moves it past the tag's end. `ends`
  // is whether the tag ends in "/>".
  // Of the tag, or nullopt when the mail ends before it does
  std::optional<std::vector<Attribute>> read_attributes(size_t &i, bool &ends) {
    std::vector<Attribute> out;
    HtmlAttribute at{};
    int slash = 0;
    while (work_ > 0 &&
           next_attribute(html_.data(), &i, html_.size(), &at, &slash) != 0) {
      if (at.value_end == html_.size()) return std::nullopt;
      work_ -= 1 + static_cast<int64_t>(out.size());
      Attribute one{lower(html_.substr(at.name, at.name_end - at.name)), ""};
      // The first of a name counts
      if (std::any_of(out.begin(), out.end(),
                      [&](const Attribute &a) { return a.name == one.name; }))
        continue;
      // No other value matters before the text is read
      if (!collecting() || one_of(one.name, k_collected))
        one.value =
            decoded(html_.substr(at.value, at.value_end - at.value), true);
      one.refused = is_refused(one);
      out.push_back(std::move(one));
    }
    if (i >= html_.size() && html_.back() != '>') return std::nullopt;
    ends = slash != 0;
    return out;
  }

  void add_text(std::string_view raw) {
    if (collecting() || raw.empty()) return;
    // Text in a table and in no cell of it is in front of the table
    const Element &around = open_[outside_table(open_.size() - 1)];
    writer_.text(decoded(raw, false),
                 shows_text() && around.look.shows_text() && !around.closed,
                 current().look.pre);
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
      // Each tag is held against the elements that are open, more than once
      work_ -= 1 + static_cast<int64_t>(open_.size() / 8);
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
      std::optional<std::vector<Attribute>> attributes =
          read_attributes(i, ends);
      if (!attributes) return;
      if (next == '/') end_tag(tag);
      else i = start_tag(std::move(tag), std::move(*attributes), ends, i);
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

bool has_tag(std::string_view html, std::string_view name) {
  for (size_t i = html.find('<'); i != std::string_view::npos;
       i = html.find('<', i + 1))
    if (is_tag(html.data(), i, html.size(), name.data(), name.size(), 0) != 0)
      return true;
  return false;
}

} // namespace

Readable read_html(std::string_view html) {
  StyleSheets sheets;
  Document document(html);
  if (has_tag(html, "style") || has_tag(html, "form")) {
    Document first(html);
    if (!first.collect(sheets)) return {"", 0, true};
    document.continue_from(first);
  }
  return document.read(sheets);
}

Readable read_plain(std::string_view text) {
  Writer writer;
  writer.text(text, true, true);
  return {std::move(writer.out), writer.hidden, false};
}

Readable read_parts(const std::vector<TextPart> &parts) {
  // Whether each group has HTML. When the mail has no text then, none counts.
  std::map<int, bool> has_html;
  for (const TextPart &part : parts)
    has_html[part.group] = has_html[part.group] || part.html;
  const bool html =
      std::any_of(parts.begin(), parts.end(),
                  [](const TextPart &part) { return part.html; }) &&
      std::any_of(parts.begin(), parts.end(), [&](const TextPart &part) {
        return part.html == has_html[part.group] && !part.text.empty();
      });
  if (!html) has_html.clear();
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
  bytes = std::max<size_t>(bytes, 4); // one character fits
  std::string out;
  pages = 0;
  size_t from = 0;
  do {
    size_t end = std::min(text.size(), from + bytes);
    if (end < text.size()) {
      // In the last quarter of the page, or else between any two characters
      const size_t least = from + bytes - bytes / 4;
      const std::string_view last =
          std::string_view(text).substr(least, end - least + 1);
      size_t cut = last.rfind('\n');
      if (cut == std::string_view::npos) cut = last.rfind(' ');
      if (cut != std::string_view::npos) end = least + cut;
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
