#include "pages.h"

#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

using certified_assets::CertifiedAssets;
using certified_assets::EmbeddedFile;
using certified_assets::Headers;
using settings::Look;
using settings::Settings;

// Made from the webmail's build (make build-webmail)
extern const std::span<const EmbeddedFile> webmail_files;

namespace pages {

namespace {

// The headers of the asset canister, from webmail/public/.ic-assets.json5 and
// domain/domain.mjs, which say why. webmail/e2e/wasm.spec.ts compares them.
const char *const k_webmail_policy =
    "default-src 'none'; script-src 'self'; style-src 'self' 'unsafe-inline'; "
    "img-src 'self' data: https:; font-src 'self'; connect-src 'self' "
    "https://icp0.io; frame-src 'none'; base-uri 'none'; form-action 'none'; "
    "frame-ancestors 'none'";
const char *const k_redirect_policy =
    "default-src 'none'; script-src 'self'; base-uri 'none'; form-action "
    "'none'; frame-ancestors 'none'";
const char *const k_plain_policy =
    "default-src 'none'; base-uri 'none'; form-action 'none'; "
    "frame-ancestors 'none'";
// A picture is no page: one that is opened by itself runs and loads nothing
const char *const k_file_policy =
    "default-src 'none'; style-src 'unsafe-inline'; sandbox";

const char *const k_check_each_time = "no-cache";
const char *const k_keep_for_good = "public, max-age=31536000, immutable";
// The address of a look's file changes with its content. Not for good, as an
// open page can ask for an old address and get the new file.
const char *const k_keep_for_a_week = "public, max-age=604800";

Headers headers(const char *policy, const std::string &type = "",
                const char *cache = nullptr) {
  Headers h = {
      {"Content-Security-Policy", policy},
      {"Cross-Origin-Opener-Policy", "same-origin-allow-popups"},
      {"Permissions-Policy",
       "camera=(), microphone=(), geolocation=(), payment=()"},
      {"Referrer-Policy", "no-referrer"},
      {"Strict-Transport-Security", "max-age=31536000; includeSubDomains"},
      {"X-Content-Type-Options", "nosniff"},
      {"X-Frame-Options", "DENY"},
      {"X-XSS-Protection", "1; mode=block"},
  };
  if (!type.empty()) h.push_back({"Content-Type", type});
  if (cache) h.push_back({"Cache-Control", cache});
  return h;
}

// For Internet Identity and the IC's own services, which read these files
// from other addresses
void set_well_known(CertifiedAssets &assets, const char *policy,
                    const std::string &name, const std::string &type,
                    std::string body) {
  Headers h = headers(policy, type);
  h.push_back({"Access-Control-Allow-Origin", "*"});
  assets.set("/.well-known/" + name, {200, std::move(h), std::move(body)});
}

void set_backend_and_domains(CertifiedAssets &assets, const Settings &s,
                             const char *policy) {
  const std::string type = "application/octet-stream";
  // The SMTP gateway delivers the domain's mail to this canister
  set_well_known(assets, policy, "ic-smtp-canister-id", type, s.backend);
  if (s.domains.empty()) return;
  // The IC's custom-domain service registers only these
  std::string lines;
  for (const std::string &domain : s.domains)
    lines += domain + "\n";
  set_well_known(assets, policy, "ic-domains", type, lines);
}

std::string quoted(const std::string &text) { // as JSON
  std::string out = "\"";
  for (const char c : text) {
    if (c == '"' || c == '\\') out += '\\';
    out += c; // a control character is refused in the settings
  }
  return out + "\"";
}

// ---------------------------------------------------------------------------
// The look, as brand.mjs writes it

class LookFiles {
public:
  LookFiles(CertifiedAssets &assets, const Look &look)
      : m_assets(assets), m_look(look) {}

  void set_all() const {
    for (const settings::File &file : m_look.files)
      set("/brand/" + file.name, file, k_keep_for_a_week);
    m_assets.set("/brand.css",
                 {200,
                  headers(k_webmail_policy, "text/css; charset=utf-8",
                          k_check_each_time),
                  style_sheet()});
    // The addresses that a browser asks for by itself
    const settings::Icon *icon = icon_of_type(".ico");
    if (!icon) icon = icon_of_type(".png");
    if (icon) set("/favicon.ico", file(icon->file), k_check_each_time);
    if (m_look.apple_touch)
      set("/apple-touch-icon.png", file(*m_look.apple_touch),
          k_check_each_time);
  }

  std::string brand_json() const {
    std::string out = "{\"name\":" + quoted(m_look.name) +
                      ",\"label\":" + quoted(m_look.label) +
                      ",\"tagline\":" + quoted(m_look.tagline) + ",\"logo\":";
    if (m_look.logo)
      out += pictures(m_look.logo->light, m_look.logo->dark) +
             ",\"alt\":" + quoted(m_look.logo->alt) + "}";
    else out += "null";
    out += ",\"background\":";
    if (m_look.background)
      out += pictures(m_look.background->light, m_look.background->dark) +
             ",\"fit\":" + quoted(m_look.background->fit) + "}";
    else out += "null";
    out += std::string(",\"dark\":") + (m_look.dark ? "true" : "false");
    out += ",\"icons\":[";
    bool first = true;
    for (const settings::Icon &icon : m_look.icons) {
      if (!first) out += ",";
      first = false;
      out +=
          "{\"href\":" + quoted(address(icon.file)) +
          ",\"type\":" + quoted(settings::content_type(icon.file)) +
          ",\"sizes\":" + (icon.sizes.empty() ? "null" : quoted(icon.sizes)) +
          "}";
    }
    out += "],\"appleTouch\":";
    out += m_look.apple_touch ? quoted(address(*m_look.apple_touch)) : "null";
    return out + "}";
  }

private:
  const settings::File &file(const std::string &name) const {
    for (const settings::File &f : m_look.files) {
      if (f.name == name) return f;
    }
    settings::fail("no file " + name); // the settings were checked for it
  }

  const settings::Icon *icon_of_type(std::string_view end) const {
    for (const settings::Icon &icon : m_look.icons) {
      if (icon.file.ends_with(end)) return &icon;
    }
    return nullptr;
  }

  static std::string_view content(const settings::File &file) {
    return {reinterpret_cast<const char *>(file.content.data()),
            file.content.size()};
  }

  void set(const std::string &path, const settings::File &file,
           const char *cache) const {
    m_assets.set(
        path,
        {200, headers(k_file_policy, settings::content_type(file.name), cache),
         std::string(content(file))});
  }

  // With a part of the content's hash, so that a browser can keep the file
  std::string address(const std::string &name) const {
    static const char *const digits = "0123456789abcdef";
    const certified_assets::Hash hash =
        certified_assets::sha256({content(file(name))});
    std::string out = "/brand/" + name + "?v=";
    for (size_t i = 0; i < 8; ++i) {
      out += digits[hash[i] >> 4];
      out += digits[hash[i] & 15];
    }
    return out;
  }

  // The start of an object, which stays open
  std::string pictures(const std::string &light,
                       const std::string &dark) const {
    return "{\"light\":" + quoted(address(light)) +
           ",\"dark\":" + quoted(address(dark));
  }

  std::string roles(bool dark, const char *indent) const {
    std::string out;
    for (const settings::Role &role : m_look.roles) {
      if (dark && role.dark == role.light) continue;
      out += indent;
      out += "--" + role.name + ": " + (dark ? role.dark : role.light) + ";\n";
    }
    return out;
  }

  std::string style_sheet() const {
    std::string out;
    for (const settings::Font &font : m_look.fonts) {
      out += "@font-face {\n  font-family: \"" + font.family +
             "\";\n  src: url(\"" + address(font.file) + "\") format(\"" +
             (font.file.ends_with(".woff2") ? "woff2" : "woff") + "\");\n";
      if (!font.weight.empty()) out += "  font-weight: " + font.weight + ";\n";
      if (!font.style.empty()) out += "  font-style: " + font.style + ";\n";
      out += "  font-display: swap;\n}\n";
    }
    out += std::string(":root {\n  color-scheme: ") +
           (m_look.dark ? "light dark" : "light") + ";\n" + roles(false, "  ");
    for (const settings::Family &family : m_look.families)
      out += "  --font-" + family.name + ": " + family.fonts + ";\n";
    out += "}\n";
    // The dark theme as the system is set, unless the member chose light, or
    // as they chose it (the webmail's theme.ts sets data-theme)
    if (m_look.dark)
      out += "@media (prefers-color-scheme: dark) {\n"
             "  :root:not([data-theme='light']) {\n" +
             roles(true, "    ") +
             "  }\n}\n"
             ":root[data-theme='light'] {\n  color-scheme: light;\n}\n"
             ":root[data-theme='dark'] {\n  color-scheme: dark;\n" +
             roles(true, "  ") + "}\n";
    return out;
  }

  CertifiedAssets &m_assets;
  const Look &m_look;
};

// ---------------------------------------------------------------------------

void add_webmail(CertifiedAssets &assets, const Settings &s,
                 const std::string &self) {
  assets.add(webmail_files, [](const EmbeddedFile &file) {
    // The build puts a hash of the content into the names under /assets/
    return headers(k_webmail_policy, "",
                   file.path.starts_with("/assets/") ? k_keep_for_good
                                                     : k_check_each_time);
  });
  const LookFiles look(assets, *s.look);
  look.set_all();
  // Every user's principal follows from this address: it must never change
  const std::string origin =
      s.network == "ic" ? quoted("https://" + self + ".icp0.io") : "null";
  assets.set("/settings.json",
             {200,
              headers(k_webmail_policy, "application/json", k_check_each_time),
              "{\"backend\":" + quoted(s.backend) + ",\"network\":" +
                  quoted(s.network) + ",\"derivationOrigin\":" + origin +
                  ",\"brand\":" + look.brand_json() + "}\n"});
  assets.set_fallback({404,
                       headers(k_webmail_policy, "text/plain; charset=utf-8"),
                       "Not found\n"});
  if (s.domains.empty()) return;
  // Internet Identity gives a page on these domains the principals of the
  // address above, where it reads this list
  std::string origins;
  for (const std::string &domain : s.domains)
    origins += (origins.empty() ? "" : ",") + quoted("https://" + domain);
  set_well_known(assets, k_webmail_policy, "ii-alternative-origins",
                 "application/json",
                 "{\"alternativeOrigins\":[" + origins + "]}\n");
}

// The page of domain.mjs, at every address. The script keeps the path, query
// and fragment; without scripts the browser goes to the home page.
void add_redirect(CertifiedAssets &assets, const std::string &website) {
  const std::string home = website + "/";
  const std::string host = website.substr(website.find("//") + 2);
  assets.set("/redirect.js",
             {200, headers(k_redirect_policy, "text/javascript; charset=utf-8"),
              "location.replace(" + quoted(website) +
                  " + location.pathname + location.search + "
                  "location.hash);\n"});
  assets.set_fallback(
      {200, headers(k_redirect_policy, "text/html; charset=utf-8"),
       "<!doctype html>\n<html lang=\"en\">\n<head>\n<meta "
       "charset=\"utf-8\">\n<title>" +
           host +
           "</title>\n<script src=\"/redirect.js\"></script>\n<noscript><meta "
           "http-equiv=\"refresh\" content=\"0; url=" +
           home + "\"></noscript>\n<link rel=\"canonical\" href=\"" + home +
           "\">\n</head>\n<body>\n<p>This site is at <a href=\"" + home +
           "\">" + home + "</a>.</p>\n</body>\n</html>\n"});
}

// A bare domain without a website yet: plain, and for no search engine. The
// host was checked, so it is safe in the page.
void add_coming_soon(CertifiedAssets &assets, const std::string &host) {
  assets.set(
      "/",
      {200,
       headers(k_plain_policy, "text/html; charset=utf-8", k_check_each_time),
       "<!doctype html>\n<html lang=\"en\">\n<head>\n<meta "
       "charset=\"utf-8\">\n<meta name=\"viewport\" "
       "content=\"width=device-width, initial-scale=1\">\n<meta "
       "name=\"robots\" content=\"noindex\">\n<title>" +
           host + "</title>\n</head>\n<body>\n<h1>" + host +
           "</h1>\n<p>Website coming soon</p>\n</body>\n</html>\n"});
  assets.set_fallback({404,
                       headers(k_plain_policy, "text/plain; charset=utf-8"),
                       "Not found\n"});
}

} // namespace

std::unique_ptr<CertifiedAssets> make(const Settings &s,
                                      const std::string &self) {
  auto assets = std::make_unique<CertifiedAssets>();
  if (!s.website) add_webmail(*assets, s, self);
  else if (s.website->empty()) add_coming_soon(*assets, s.domains.front());
  else add_redirect(*assets, *s.website);
  set_backend_and_domains(*assets, s,
                          s.website ? k_redirect_policy : k_webmail_policy);
  return assets;
}

} // namespace pages
