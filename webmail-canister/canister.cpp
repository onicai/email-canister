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

bool is_controller(IC_API &ic_api) {
  return ic_api.is_controller(ic_api.get_caller());
}

void require_controller_or_backend(IC_API &ic_api) {
  if (is_controller(ic_api)) return;
  if (!g_settings.mail_domain) settings::fail("controllers only");
  if (ic_api.get_caller().get_text() != g_settings.backend)
    settings::fail("controllers and the backend only");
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
  // Before a call costs anything. It is not asked for a call by a canister,
  // such as the backend, and everyone else only needs the queries.
  if (!is_controller(ic_api)) settings::fail("controllers only");
  ic_api.accept_message();
}

void set_domains() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  if (!is_controller(ic_api)) settings::fail("controllers only");
  settings::keep_domains(ic_api.get_B_in());
  start(ic_api);
  ic_api.to_wire();
}

void set_look() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_controller_or_backend(ic_api);
  settings::keep_look(ic_api.get_B_in());
  start(ic_api);
  ic_api.to_wire();
}

void set_website() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_controller_or_backend(ic_api);
  settings::keep_website(ic_api.get_B_in());
  start(ic_api);
  ic_api.to_wire();
}

// How many cycles it has, and how many of them it can use: the backend tops it
// up when they run low
void cycles() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  if (ic_api.get_caller().get_text() != g_settings.backend)
    settings::fail("the backend only");
  CandidTypeRecord r;
  r.append("balance", CandidTypeNat{ic_api.get_canister_self_cycle_balance()});
  r.append("liquid", CandidTypeNat{ic_api.get_canister_liquid_cycle_balance()});
  ic_api.to_wire(r);
}

// The look in force, for whoever changes a part of it
void look() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  const settings::Settings s =
      settings::read(ic_api.get_canister_self().get_text());
  if (!s.look) settings::fail("a bare domain has no look");
  ic_api.to_wire(settings::to_candid(*s.look));
}

void info() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  CandidTypeRecord r;
  r.append("version", CandidTypeText{k_version});
  r.append("backend", CandidTypePrincipal{g_settings.backend});
  r.append("network", CandidTypeText{g_settings.network});
  r.append("domains", CandidTypeVecText{g_settings.domains});
  r.append("mail_domain", CandidTypeOptText{g_settings.mail_domain});
  r.append("website", CandidTypeOptText{g_settings.website});
  ic_api.to_wire(r);
}

void http_request() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  IC_HttpRequest request;
  ic_api.from_wire(request);
  ic_api.to_wire(g_assets->respond(ic_api, request));
}
