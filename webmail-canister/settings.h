// The deployment's settings: how they are kept, read and checked

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "vec_bytes.h"

namespace settings {

struct Role {
  std::string name, light, dark;
};
struct Family {
  std::string name, fonts;
};
struct Font {
  std::string family, file, weight, style;
};
struct Logo {
  std::string light, dark, alt;
};
struct Background {
  std::string light, dark, fit;
};
struct Icon {
  std::string file, sizes;
};
struct File {
  std::string name;
  std::vector<uint8_t> content;
};

struct Look {
  std::string name, label, tagline;
  bool dark = false;
  std::vector<Role> roles;      // all of them, once read
  std::vector<Family> families; // the same
  std::vector<Font> fonts;
  std::optional<Logo> logo;
  std::optional<Background> background;
  std::vector<Icon> icons;
  std::optional<std::string> apple_touch;
  std::vector<File> files;
};

struct Settings {
  std::string backend, network;
  std::vector<std::string> domains;
  // Those of the domains where people can sign in
  std::vector<std::string> sign_in;
  std::optional<std::string> mail_domain;
  // One of the two
  std::optional<Look> look;
  std::optional<std::string> website;
};

// Ends the message, and undoes what it did
[[noreturn]] void fail(const std::string &message);

// The type a browser is told, by the end of the file's name; empty for a file
// that a look cannot have
std::string content_type(const std::string &file);

// Keep the first installation's argument, as it came over the wire, and what
// takes the place of its parts: the look of set_look, the domains, and those of
// them where people can sign in. Nothing is checked before read().
void keep_first(const VecBytes &argument);
void keep_look(const VecBytes &argument);
void keep_domains(const std::vector<std::string> &domains);
void keep_sign_in(const std::vector<std::string> &domains);

// An upgrade's argument: its replace_domains take the place of all domains
// before, as with set_domains. Without that field, as in the settings of the
// first installation, everything stays.
void keep_upgrade(const VecBytes &argument);

// The settings in force. Fails when one is missing or wrong, so that the
// installation, change or upgrade that asks for it fails.
Settings read(const std::string &self);

// Whether the backend may change this domain: one under the mail domain. The
// others are the controllers' alone, and people can always sign in there.
bool is_backends(const Settings &s, const std::string &host);

} // namespace settings
