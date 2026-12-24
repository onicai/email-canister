// The canister's methods and entry points. It keeps the arguments it was given
// in stable memory, and makes every answer from them at once, so that a
// setting that is wrong ends the installation, change or upgrade that would
// use it.

#include "api.h"

#include <memory>
#include <string>

#include "certified_assets.h"
#include "ic_api.h"
#include "pages.h"
#include "settings.h"
#include "version.h"

namespace {

std::unique_ptr<certified_assets::CertifiedAssets> g_assets;
settings::Settings g_settings; // without the look, whose files are in g_assets

void start(IC_API &ic_api) {
  const std::string self = ic_api.get_canister_self().get_text();
  g_settings = settings::read(self);
  g_assets = pages::make(g_settings, self);
  g_assets->certify(ic_api);
  g_settings.look.reset();
}

void require_controller(IC_API &ic_api) {
  if (!ic_api.is_controller(ic_api.get_caller()))
    settings::fail("controllers only");
}

} // namespace

void canister_init() {
  IC_API ic_api(CanisterInit{std::string(__func__)}, false);
  settings::keep_first(ic_api.get_B_in());
  start(ic_api);
}

void canister_post_upgrade() {
  IC_API ic_api(CanisterPostUpgrade{std::string(__func__)}, false);
  start(ic_api);
}

void canister_inspect_message() {
  IC_API ic_api(CanisterInspectMessage{std::string(__func__)}, false);
  // Before a call costs anything. Everyone else only needs the queries.
  require_controller(ic_api);
  ic_api.accept_message();
}

void set_domains() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_controller(ic_api);
  settings::keep_domains(ic_api.get_B_in());
  start(ic_api);
  ic_api.to_wire();
}

void set_look() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_controller(ic_api);
  settings::keep_look(ic_api.get_B_in());
  start(ic_api);
  ic_api.to_wire();
}

void info() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  CandidTypeRecord r;
  r.append("version", CandidTypeText{k_version});
  r.append("backend", CandidTypePrincipal{g_settings.backend});
  r.append("network", CandidTypeText{g_settings.network});
  r.append("domains", CandidTypeVecText{g_settings.domains});
  r.append("website", CandidTypeOptText{g_settings.website});
  ic_api.to_wire(r);
}

void http_request() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  IC_HttpRequest request;
  ic_api.from_wire(request);
  ic_api.to_wire(g_assets->respond(ic_api, request));
}
