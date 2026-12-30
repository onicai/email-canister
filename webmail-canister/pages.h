// Every address the canister answers on

#pragma once

#include <memory>
#include <string>

#include "certified_assets.h"
#include "settings.h"

namespace pages {

// The webmail: the files of the build, which are the same everywhere, and the
// ones that these settings make. `self` is the canister's own id.
// For a bare domain: only what the domain needs, and a page that sends the
// browser on to the website, or says that there is none yet.
std::unique_ptr<certified_assets::CertifiedAssets>
make(const settings::Settings &s, const std::string &self);

} // namespace pages
