// Whether a reader of an HTML mail sees a text: what the styles of the mail
// (CSS) make of it, as far as that decides whether text shows. It knows the
// properties with which a sender hides text, and errs on the side of hiding:
// what it does not understand counts for hiding a text and not for showing it.
//
// It is hostile input. Nothing here traps, and the work is counted.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ingest {

struct Color {
  double red{0}, green{0}, blue{0}; // 0 to 255
  double alpha{1};
  bool current{false}; // "currentcolor": the element's own, and not these

  bool operator==(const Color &) const = default;
};

enum class Property : uint8_t {
  // Each of these hides the text by itself
  Display,
  ContentVisibility,
  Clip,
  ClipPath,
  Transform,
  Scale,
  Translate,
  Rotate,
  Filter,
  Mask,
  Blend,
  Masking, // of the characters, as in a password
  OffsetPath,
  Animation,
  ColorScheme,
  LetterSpacing,
  FontSizeAdjust,
  Stroke,
  Contain,
  Content,
  All,
  // These with others, or by how much
  Visibility,
  Opacity,
  Zoom,
  FontSize,
  LineHeight,
  WhiteSpace,
  Color,
  Fill, // of the text, in place of its color
  Background,
  BackgroundImage,
  BackgroundSize,
  BackgroundPosition,
  BackgroundClip,
  Width,
  Height,
  MaxWidth,
  MaxHeight,
  Overflow,
  Position,
  Left,
  Top,
  Right,
  Bottom,
  MarginLeft,
  MarginTop,
  MarginRight,
  TextIndent,
  Count
};

struct Declaration {
  enum class Kind : uint8_t {
    Shows,   // a keyword that hides nothing, as display:block
    Hides,   // one that hides, or takes part in it, as overflow:hidden
    Unknown, // a value that is not understood
    Inherit,
    Initial,
    Px, // `number` of them, or a plain number
    Em,
    Percent,
    Colors, // no color is transparent
  };
  Property property{Property::Display};
  Kind kind{Kind::Shows};
  double number{0};
  std::vector<Color> colors;
  bool important{false};
  bool unsure{false}; // whether a browser takes it can't be told
};

// The declarations of a style attribute that matter here
std::vector<Declaration> read_declarations(std::string_view css);

// A color as an attribute has it, as in bgcolor="ffffff", which may be any text
// (the HTML standard, 2.4.6); nullopt when it has none
std::optional<Color> attribute_color(std::string_view text);

struct Attribute {
  std::string name; // in lower case
  std::string value;
  bool refused{false}; // the webmail leaves it out for its value
};

// An element as a selector sees it
struct Styled {
  std::string tag; // in lower case
  std::vector<Attribute> attributes;
  std::vector<std::string> classes;

  const std::string *attribute(std::string_view name) const;
};

// What is declared for one element, from the weakest to the strongest of equal
// weight. Whatever is unsure is held against the text both ways: it counts
// beside what it may override, and beside anything else that is unsure.
class Cascade {
public:
  // `rule` tells the rules apart: what one of them declares goes together
  void offer(const Declaration &declaration, uint64_t weight, size_t rule = 0,
             bool unsure = false);

  struct Offer {
    const Declaration *declaration;
    uint64_t weight;
    size_t rule;
    bool unsure;
  };
  // Those that may count, in the order they were offered
  std::vector<Offer> candidates() const;

private:
  std::vector<Offer> offers_;
};

// The colors of a text, and behind it
struct Palette {
  Color color;
  std::optional<Color> fill;
  std::vector<Color> behind{{255, 255, 255, 1}}; // any of these

  // `part` is how much of the text's color is seen, from 0 to 1
  bool shows(double part) const;
  bool operator==(const Palette &) const = default;
};

// How the text in an element looks, at its worst
struct Look {
  bool gone{false};      // and so is all in it, whatever its own style
  bool invisible{false}; // unless an element in it is visible again
  bool cut{false};       // what does not fit in a box around it is not shown
  bool flat{false};      // its lines have no height
  bool pre{false};       // its spaces and line ends are kept
  bool tiny{false};      // the element itself, and not what is in it
  double opacity{1};
  double scale{1}; // of its size
  double font_px{16};
  std::vector<Palette> palettes{Palette{}}; // each that it may have

  bool shows_text() const;
};

// `grows` is for a part of a table, which is never smaller than what is in it
Look look_of(const Look &parent, const Cascade &cascade, bool grows);

// The style sheets of a mail. A rule whose selector or condition is not
// understood is unsure.
class StyleSheets {
public:
  // `media` is the element's attribute, and `unsure` whether a browser may
  // leave the sheet out. False when the sheet is too complex to be read: the
  // mail's text can't be told from what it hides then.
  bool add(const std::string &css, const std::string &media, bool unsure);
  bool empty() const { return rules_.empty(); }

  // Offers what the rules say of the last element of `path`, which goes from
  // the root down. Takes what it did from `work`, and stops when none is left.
  void match(const std::vector<const Styled *> &path, Cascade &cascade,
             int64_t &work) const;

  // Stronger than any rule but an important one
  static constexpr uint64_t k_inline_weight = 1ULL << 61;

private:
  struct Test { // of an attribute
    std::string name, value;
    char compare{0};  // as the character before '=', '=' for the whole, or 0
    bool fold{false}; // capitals are as small letters
  };
  struct Compound { // as in td.wide[align]
    std::string tag;
    std::string id;
    std::vector<std::string> classes;
    std::vector<Test> tests;
    bool link{false};
    bool child{false}; // of the one before it, and not further down
  };
  struct Selector {
    std::vector<Compound> compounds; // the element's own is the last
    uint64_t specificity{0};
  };
  struct Selectors {
    std::vector<Selector> list;
    bool unsure{false};
    bool complex{false}; // too much to be read
  };
  struct Rule {
    Selector selector;
    size_t first{0}, last{0}; // its declarations in declarations_
    uint64_t weight{0};
    bool unsure{false};
  };

  // How far a rule is understood. One that is Ahead is unsure, and so is what
  // it is stronger than
  enum class Trust : uint8_t { Sure, Unsure, Ahead };
  bool read_block(std::string_view css, Trust trust, const Selectors *parents,
                  int depth);
  void add_rules(const Selectors &selectors,
                 std::vector<Declaration> declarations, Trust trust);
  static Selectors read_selectors(std::string_view css);
  static bool read_selector(std::string_view text, Selector &out,
                            Selectors &list);
  static bool fits(const Compound &compound, const Styled &element,
                   int64_t &work);
  static bool matches(const Selector &selector, size_t compound,
                      const std::vector<const Styled *> &path, size_t element,
                      int64_t &work);

  std::vector<Declaration> declarations_;
  std::vector<Rule> rules_;
  // The rules by what the element itself must be: "#id", ".class", "tag" or ""
  std::unordered_map<std::string, std::vector<size_t>> by_key_;
};

} // namespace ingest
