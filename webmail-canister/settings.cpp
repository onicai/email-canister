#include "settings.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <initializer_list>
#include <memory>
#include <string_view>
#include <utility>

#include "candid_deserialize.h"
#include "ic_api.h"

namespace settings {

namespace {

// In stable memory, so that they are still there after an upgrade
const char *const k_first = "settings";
const char *const k_domains = "domains";
const char *const k_look = "look";
const char *const k_website = "website";

const size_t k_max_domains = 10; // Internet Identity reads no more of them
const size_t k_max_text = 200;
const size_t k_max_items = 50; // fonts, icons and files, of each
const size_t k_max_files = 1'500'000;

// The look's roles and families, and what one left out is: those of
// webmail/brand/default.json (test/test_webmail_canister.py)
const std::vector<Role> k_roles = {
    {"surface", "#ffffff", "#161616"},
    {"surface-muted", "#f4f4f4", "#1f1f1f"},
    {"surface-raised", "#ffffff", "#262626"},
    {"ink", "#1a1a1a", "#ededed"},
    {"ink-muted", "#5c5c5c", "#a8a8a8"},
    {"border", "#dddddd", "#3a3a3a"},
    {"border-strong", "#767676", "#8a8a8a"},
    {"action", "#262626", "#e6e6e6"},
    {"action-hover", "#000000", "#ffffff"},
    {"on-action", "#ffffff", "#161616"},
    {"action-text", "#262626", "#e6e6e6"},
    {"selected", "#e6e6e6", "#333333"},
    {"focus-ring", "#1a1a1a", "#ededed"},
    {"danger", "#1a1a1a", "#ededed"},
    {"warning", "#1a1a1a", "#ededed"},
    {"warning-surface", "#f4f4f4", "#1f1f1f"},
    {"radius-sm", "4px", "4px"},
    {"radius-md", "6px", "6px"},
    {"radius-lg", "10px", "10px"},
    {"shadow-dialog", "0 10px 40px #00000040", "0 10px 40px #000000a0"},
    {"control-height", "32px", "32px"},
    {"button-weight", "400", "400"},
};
const std::vector<Family> k_families = {
    {"heading", R"(system-ui, -apple-system, "Segoe UI", sans-serif)"},
    {"body", R"(system-ui, -apple-system, "Segoe UI", sans-serif)"},
    {"mono", "ui-monospace, monospace"},
};

bool is_letter(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}
bool is_digit(char c) { return c >= '0' && c <= '9'; }
bool is_one_of(char c, std::string_view set) {
  return set.find(c) != std::string_view::npos;
}
// Part of a character outside ASCII. Candid's text is always valid UTF-8.
bool is_wide(char c) { return static_cast<unsigned char>(c) >= 0x80; }

// ---------------------------------------------------------------------------
// Keeping them

void keep(const char *name, const VecBytes &argument) {
  const std::vector<uint8_t> &bytes = argument.vec_uint8_t();
  FILE *file = fopen(name, "wb");
  const bool written =
      file && fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
  if (!file || fclose(file) != 0 || !written)
    fail(std::string("cannot write ") + name);
}

std::optional<VecBytes> kept(const char *name) {
  FILE *file = fopen(name, "rb");
  if (!file) return std::nullopt;
  std::vector<uint8_t> bytes;
  std::vector<uint8_t> piece(65'536);
  size_t n = 0;
  while ((n = fread(piece.data(), 1, piece.size(), file)) > 0)
    bytes.insert(bytes.end(), piece.begin(),
                 piece.begin() + static_cast<std::ptrdiff_t>(n));
  const bool failed = ferror(file) != 0;
  fclose(file);
  if (failed) fail(std::string("cannot read ") + name);
  VecBytes out;
  out.store(std::move(bytes));
  return out;
}

// ---------------------------------------------------------------------------
// Reading them. A type below is filled while Candid is decoded, so what it
// points to stays where it is until then.

class LookReader {
public:
  LookReader() = default;
  LookReader(const LookReader &) = delete;
  LookReader &operator=(const LookReader &) = delete;

  CandidTypeRecord type() {
    m_logo_type.append("light", CandidTypeText{&m_logo.light});
    m_logo_type.append("dark", CandidTypeText{&m_logo.dark});
    m_logo_type.append("alt", CandidTypeText{&m_logo.alt});
    m_background_type.append("light", CandidTypeText{&m_background.light});
    m_background_type.append("dark", CandidTypeText{&m_background.dark});
    m_background_type.append("fit", CandidTypeText{&m_background.fit});

    CandidTypeRecord r;
    r.append("name", CandidTypeText{&m_look.name});
    r.append("label", CandidTypeText{&m_look.label});
    r.append("tagline", CandidTypeText{&m_look.tagline});
    r.append("dark", CandidTypeBool{&m_look.dark});
    r.append("roles", list(m_look.roles, [](Role &role) {
               return texts({{"name", &role.name},
                             {"light", &role.light},
                             {"dark", &role.dark}});
             }));
    r.append("families", list(m_look.families, [](Family &family) {
               return texts({{"name", &family.name}, {"fonts", &family.fonts}});
             }));
    r.append("fonts", list(m_look.fonts, [](Font &font) {
               return texts({{"family", &font.family},
                             {"file", &font.file},
                             {"weight", &font.weight},
                             {"style", &font.style}});
             }));
    r.append("logo", CandidTypeOptRecord{&m_logo_type, &m_has_logo});
    r.append("background",
             CandidTypeOptRecord{&m_background_type, &m_has_background});
    r.append("icons", list(m_look.icons, [](Icon &icon) {
               return texts({{"file", &icon.file}, {"sizes", &icon.sizes}});
             }));
    r.append("apple_touch", CandidTypeOptText{&m_look.apple_touch});
    r.append("files", list(m_look.files, [](File &file) {
               CandidTypeRecord type = texts({{"name", &file.name}});
               type.append("content", CandidTypeVecNat8{&file.content});
               return type;
             }));
    return r;
  }

  Look take() {
    if (m_has_logo) m_look.logo = m_logo;
    if (m_has_background) m_look.background = m_background;
    return std::move(m_look);
  }

private:
  using Fields = std::vector<std::pair<const char *, std::string *>>;

  static CandidTypeRecord texts(const Fields &fields) {
    CandidTypeRecord r;
    for (const auto &[name, value] : fields)
      r.append(name, CandidTypeText{value});
    return r;
  }

  // A list whose items are read into one place, one after the other
  template <typename T, typename Type>
  static CandidTypeVecOf list(std::vector<T> &items, Type type) {
    const auto item = std::make_shared<T>();
    return CandidTypeVecOf(
        [item, type]() -> CandidType {
          *item = {};
          return type(*item);
        },
        [item, &items]() { items.push_back(std::move(*item)); });
  }

  Look m_look;
  Logo m_logo;
  Background m_background;
  CandidTypeRecord m_logo_type, m_background_type;
  bool m_has_logo = false, m_has_background = false;
};

void decode(const VecBytes &argument, const CandidType &type) {
  CandidArgs args;
  args.append(type);
  CandidDeserialize::decode(argument, args);
}

// ---------------------------------------------------------------------------
// Checking the domains

// A name within DNS's limits, not an IP address: the last label holds a
// letter. The same check as brand.mjs and domain.mjs.
bool is_domain(std::string_view name) {
  if (name.size() > 253) return false;
  size_t labels = 0;
  bool letter = false;
  while (true) {
    const size_t dot = name.find('.');
    const std::string_view label = name.substr(0, dot);
    if (label.empty() || label.size() > 63 || label.front() == '-' ||
        label.back() == '-')
      return false;
    letter = false;
    for (const char c : label) {
      if (!(c >= 'a' && c <= 'z') && !is_digit(c) && c != '-') return false;
      letter = letter || is_letter(c);
    }
    ++labels;
    if (dot == std::string_view::npos) return labels > 1 && letter;
    name.remove_prefix(dot + 1);
  }
}

bool is_canister_address(std::string_view host) {
  for (const std::string_view domain : {"icp0.io", "ic0.app", "icp-api.io"}) {
    if (host == domain || host.ends_with("." + std::string(domain)))
      return true;
  }
  return false;
}

void check_domains(const std::vector<std::string> &domains) {
  if (domains.size() > k_max_domains)
    fail("at most " + std::to_string(k_max_domains) + " domains");
  for (size_t i = 0; i < domains.size(); ++i) {
    const std::string &host = domains[i];
    if (!is_domain(host))
      fail("domain " + host + ": give a lower-case host, mail.example.com");
    if (is_canister_address(host))
      fail("domain " + host + " is a canister address, not a custom domain");
    if (std::find(domains.begin(), domains.begin() + i, host) !=
        domains.begin() + i)
      fail("domain " + host + " is given twice");
  }
}

void check_website(const std::string &website,
                   const std::vector<std::string> &domains) {
  if (domains.empty()) fail("a website needs the domain it is reached from");
  if (website.empty()) return; // there is none yet
  const std::string scheme = "https://";
  const std::string host =
      website.starts_with(scheme) ? website.substr(scheme.size()) : "";
  if (!is_domain(host))
    fail("website " + website + ": give one like https://www.example.com");
  if (std::find(domains.begin(), domains.end(), host) != domains.end())
    fail("website " + website + " is one of the domains: browsers would loop");
}

// ---------------------------------------------------------------------------
// Checking the look. Its values go into a style sheet, so each is checked to
// be one value: nothing in it can end the rule it is in, start another one or
// load anything. The rules are those of brand.mjs, and stricter on functions.

void check_text(const std::string &what, const std::string &value) {
  if (value.size() > k_max_text) fail(what + " is too long");
  for (const char c : value) {
    if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f)
      fail(what + " has a control character");
  }
}

bool is_function(std::string_view name) {
  for (const std::string_view known :
       {"rgb", "rgba", "hsl", "hsla", "hwb", "lab", "lch", "oklab", "oklch",
        "color", "color-mix", "calc", "min", "max", "clamp"}) {
    if (name == known) return true;
  }
  return false;
}

// A colour, length or shadow
bool is_role_value(const std::string &value) {
  if (value.empty() || value.size() > k_max_text) return false;
  int depth = 0;
  size_t word = 0; // where the last word begins
  for (size_t i = 0; i < value.size(); ++i) {
    const char c = value[i];
    if (is_letter(c) || is_digit(c) || c == '-') continue;
    if (!is_one_of(c, "#%.,() /*_+")) return false;
    if (c == '/' && i + 1 < value.size() && value[i + 1] == '*') return false;
    if (c == '*' && i + 1 < value.size() && value[i + 1] == '/') return false;
    if (c == '(') {
      // A bare bracket, within calc(), or a function that loads nothing
      const std::string_view name(value.data() + word, i - word);
      if (!name.empty() && !is_function(name)) return false;
      ++depth;
    }
    if (c == ')' && --depth < 0) return false;
    word = i + 1;
  }
  return depth == 0;
}

// Names of fonts, bare or in quotes, with a comma between them
bool is_font_list(const std::string &value) {
  if (value.size() > k_max_text || value.find("/*") != std::string::npos ||
      value.find("*/") != std::string::npos)
    return false;
  size_t at = 0;
  const auto skip_spaces = [&] {
    while (at < value.size() && value[at] == ' ')
      ++at;
  };
  while (true) {
    skip_spaces();
    if (at == value.size()) return false;
    if (is_one_of(value[at], "\"'")) {
      const size_t end = value.find(value[at], at + 1);
      if (end == std::string::npos) return false;
      for (++at; at < end; ++at) {
        if (static_cast<unsigned char>(value[at]) < 0x20 ||
            is_one_of(value[at], "\\;{}<>"))
          return false;
      }
      ++at;
    } else {
      // Words, each a CSS identifier
      if (value[at] == ',') return false;
      while (at < value.size() && value[at] != ',') {
        if (value[at] == '-') ++at;
        if (at == value.size() ||
            !(is_letter(value[at]) || is_wide(value[at]) || value[at] == '_'))
          return false;
        while (at < value.size() &&
               (is_letter(value[at]) || is_digit(value[at]) ||
                is_wide(value[at]) || is_one_of(value[at], "_-")))
          ++at;
        skip_spaces();
      }
    }
    skip_spaces();
    if (at == value.size()) return true;
    if (value[at++] != ',') return false;
  }
}

// A plain relative path. No part starts with a dot, which rules out ".." too.
bool is_file_name(const std::string &name) {
  if (name.empty() || name.size() > k_max_text) return false;
  bool first = true; // of its part
  for (const char c : name) {
    if (c == '/' ? first
                 : !(is_letter(c) || is_digit(c) || c == '_' ||
                     (!first && is_one_of(c, ".-"))))
      return false;
    first = c == '/';
  }
  return !first;
}

// Three digits, or two times three with a space between them; or nothing
bool is_weight(const std::string &value) {
  if (value.empty()) return true;
  if (value.size() != 3 && value.size() != 7) return false;
  for (size_t i = 0; i < value.size(); ++i) {
    if (i == 3 ? value[i] != ' ' : !is_digit(value[i])) return false;
  }
  return true;
}

// "any", or sizes such as "16x16 32x32"; or nothing
bool is_sizes(const std::string &value) {
  if (value.empty() || value == "any") return true;
  if (value.size() > k_max_text) return false;
  size_t at = 0;
  const auto number = [&] {
    const size_t start = at;
    while (at < value.size() && is_digit(value[at]))
      ++at;
    return at > start;
  };
  while (true) {
    if (!number() || at == value.size() || value[at++] != 'x' || !number())
      return false;
    if (at == value.size()) return true;
    if (value[at++] != ' ') return false;
  }
}

bool is_image(const std::string &file) {
  return content_type(file).starts_with("image/");
}

class LookCheck {
public:
  explicit LookCheck(Look &look) : m_look(look) {}

  void run() {
    check_text("name", m_look.name);
    check_text("label", m_look.label);
    check_text("tagline", m_look.tagline);
    if (m_look.name.empty()) fail("the look needs a name");
    check_files();
    fill(m_look.roles, k_roles, "role", [](const Role &role) {
      return is_role_value(role.light) && is_role_value(role.dark);
    });
    fill(m_look.families, k_families, "font family",
         [](const Family &family) { return is_font_list(family.fonts); });
    for (const Font &font : m_look.fonts) {
      if (font.family.empty() || font.family.size() > k_max_text ||
          !std::all_of(font.family.begin(), font.family.end(), [](char c) {
            return is_letter(c) || is_digit(c) || is_one_of(c, " _-");
          }))
        fail("font family name " + font.family);
      if (!is_weight(font.weight)) fail("font weight " + font.weight);
      if (!font.style.empty() && font.style != "normal" &&
          font.style != "italic")
        fail("font style " + font.style);
      need(font.file, content_type(font.file).starts_with("font/"));
    }
    if (m_look.logo) {
      check_text("logo alt", m_look.logo->alt);
      need_picture(m_look.logo->light);
      need_picture(m_look.logo->dark);
    }
    if (m_look.background) {
      if (m_look.background->fit != "cover" &&
          m_look.background->fit != "contain")
        fail("background fit " + m_look.background->fit);
      need_picture(m_look.background->light);
      need_picture(m_look.background->dark);
    }
    for (const Icon &icon : m_look.icons) {
      if (!is_sizes(icon.sizes)) fail("icon sizes " + icon.sizes);
      need(icon.file, is_image(icon.file));
    }
    if (m_look.apple_touch)
      need(*m_look.apple_touch, m_look.apple_touch->ends_with(".png"));
  }

private:
  void check_files() {
    if (m_look.files.size() > k_max_items ||
        m_look.fonts.size() > k_max_items || m_look.icons.size() > k_max_items)
      fail("at most " + std::to_string(k_max_items) +
           " files, fonts and icons, of each");
    size_t total = 0;
    for (size_t i = 0; i < m_look.files.size(); ++i) {
      const File &file = m_look.files[i];
      if (!is_file_name(file.name) || content_type(file.name).empty())
        fail("file " + file.name +
             ": must be a picture, a font or a .txt, under a plain name");
      if (std::any_of(
              m_look.files.begin(),
              m_look.files.begin() + static_cast<std::ptrdiff_t>(i),
              [&](const File &other) { return other.name == file.name; }))
        fail("file " + file.name + " is given twice");
      total += file.content.size();
    }
    if (total > k_max_files)
      fail("the files have more than " + std::to_string(k_max_files) +
           " bytes together");
  }

  void need(const std::string &file, bool right_type) const {
    if (!right_type) fail("file " + file + " has the wrong type");
    if (std::none_of(m_look.files.begin(), m_look.files.end(),
                     [&](const File &f) { return f.name == file; }))
      fail("file " + file + " is missing");
  }
  void need_picture(const std::string &file) const {
    need(file, is_image(file) && !file.ends_with(".ico"));
  }

  // The defaults, with the items given in their place
  template <typename T, typename Right>
  static void fill(std::vector<T> &given, std::vector<T> all,
                   const std::string &what, Right right) {
    for (T &item : given) {
      const auto place = std::find_if(all.begin(), all.end(), [&](const T &t) {
        return t.name == item.name;
      });
      if (place == all.end()) fail("unknown " + what + " " + item.name);
      if (!right(item)) fail(what + " " + item.name);
      *place = std::move(item);
    }
    given = std::move(all);
  }

  Look &m_look;
};

} // namespace

void fail(const std::string &message) { IC_API::trap("webmail: " + message); }

std::string content_type(const std::string &file) {
  // Lower case only, so that no two names differ in nothing else
  for (const auto &[end, type] :
       std::initializer_list<std::pair<std::string_view, const char *>>{
           {".svg", "image/svg+xml"},
           {".png", "image/png"},
           {".jpg", "image/jpeg"},
           {".jpeg", "image/jpeg"},
           {".webp", "image/webp"},
           {".ico", "image/x-icon"},
           {".woff2", "font/woff2"},
           {".woff", "font/woff"},
           {".txt", "text/plain; charset=utf-8"}}) {
    if (file.ends_with(end)) return type;
  }
  return "";
}

void keep_first(const VecBytes &argument) { keep(k_first, argument); }
void keep_domains(const VecBytes &argument) { keep(k_domains, argument); }
void keep_look(const VecBytes &argument) { keep(k_look, argument); }
void keep_website(const VecBytes &argument) { keep(k_website, argument); }

CandidTypeRecord to_candid(const Look &look) {
  using Fields = std::vector<std::pair<const char *, std::string>>;
  const auto texts = [](const Fields &fields) {
    CandidTypeRecord r;
    for (const auto &[name, value] : fields)
      r.append(name, CandidTypeText{value});
    return r;
  };
  // The first is only for its type, which an empty list has too
  const auto list = [](const auto &items, const auto &type) {
    std::vector<CandidType> values;
    for (const auto &item : items)
      values.push_back(type(item));
    return CandidTypeVecOf(type({}), values);
  };
  const auto optional = [](const auto &item, const auto &type) {
    return item ? CandidTypeOptOf(type({}), type(*item))
                : CandidTypeOptOf(type({}));
  };

  CandidTypeRecord r;
  r.append("name", CandidTypeText{look.name});
  r.append("label", CandidTypeText{look.label});
  r.append("tagline", CandidTypeText{look.tagline});
  r.append("dark", CandidTypeBool{look.dark});
  r.append("roles", list(look.roles, [&](const Role &role) {
             return texts({{"name", role.name},
                           {"light", role.light},
                           {"dark", role.dark}});
           }));
  r.append("families", list(look.families, [&](const Family &family) {
             return texts({{"name", family.name}, {"fonts", family.fonts}});
           }));
  r.append("fonts", list(look.fonts, [&](const Font &font) {
             return texts({{"family", font.family},
                           {"file", font.file},
                           {"weight", font.weight},
                           {"style", font.style}});
           }));
  r.append("logo", optional(look.logo, [&](const Logo &logo) {
             return texts({{"light", logo.light},
                           {"dark", logo.dark},
                           {"alt", logo.alt}});
           }));
  r.append("background",
           optional(look.background, [&](const Background &background) {
             return texts({{"light", background.light},
                           {"dark", background.dark},
                           {"fit", background.fit}});
           }));
  r.append("icons", list(look.icons, [&](const Icon &icon) {
             return texts({{"file", icon.file}, {"sizes", icon.sizes}});
           }));
  r.append("apple_touch", CandidTypeOptText{look.apple_touch});
  r.append("files", list(look.files, [&](const File &file) {
             CandidTypeRecord item = texts({{"name", file.name}});
             item.append("content", CandidTypeVecNat8{file.content});
             return item;
           }));
  return r;
}

Settings read(const std::string &self) {
  const std::optional<VecBytes> first = kept(k_first);
  if (!first) fail("no settings: install it with them, do not upgrade to it");
  Settings s;
  LookReader look;
  std::string shows, website;
  CandidTypeVariant shows_type{&shows};
  shows_type.append("webmail", look.type());
  shows_type.append("website", CandidTypeText{&website});
  CandidTypeRecord r;
  r.append("backend", CandidTypePrincipal{&s.backend});
  r.append("network", CandidTypeText{&s.network});
  r.append("domains", CandidTypeVecText{&s.domains});
  r.append("mail_domain", CandidTypeOptText{&s.mail_domain});
  r.append("shows", shows_type);
  decode(*first, r);
  if (shows == "webmail") s.look = look.take();
  else s.website = website;

  if (const std::optional<VecBytes> domains = kept(k_domains)) {
    s.domains.clear();
    decode(*domains, CandidTypeVecText{&s.domains});
  }
  if (const std::optional<VecBytes> own = kept(k_look)) {
    if (s.website) fail("a bare domain has no look");
    LookReader reader;
    decode(*own, reader.type());
    s.look = reader.take();
  }
  if (const std::optional<VecBytes> own = kept(k_website)) {
    if (!s.website) fail("only a bare domain has a website");
    decode(*own, CandidTypeText{&*s.website});
  }

  if (s.backend == self || !s.backend.ends_with("-cai"))
    fail("backend " + s.backend + ": give the mail backend's canister id");
  if (s.network != "ic" && s.network != "local")
    fail("network " + s.network + ": give ic or local");
  check_domains(s.domains);
  if (s.mail_domain && !is_domain(*s.mail_domain))
    fail("mail_domain " + *s.mail_domain + ": give one like example.com");
  if (s.look) LookCheck(*s.look).run();
  else check_website(*s.website, s.domains);
  return s;
}

} // namespace settings
