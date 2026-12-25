// The canister's methods and entry points. It keeps the arguments it was given
// in stable memory, and makes every answer from them at once, so that a
// setting that is wrong ends the installation, change or upgrade that would
// use it.

#include "api.h"

#include <memory>
#include <string>
#include <vector>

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
  // One that was removed begins anew when it comes back
  settings::keep_sign_in(g_settings.sign_in);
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

void require_for_domain(IC_API &ic_api, const std::string &domain) {
  require_controller_or_backend(ic_api);
  if (!is_controller(ic_api) && !settings::is_backends(g_settings, domain))
    settings::fail("the backend may only change domains under " +
                   g_settings.mail_domain.value_or(""));
}

// One domain alone, so that two who change the list at once undo nothing of
// each other
void change_domain(const std::string &method, bool add) {
  IC_API ic_api(CanisterUpdate{method}, false);
  std::string domain;
  ic_api.from_wire(CandidTypeText{&domain});
  require_for_domain(ic_api, domain);
  std::vector<std::string> domains = g_settings.domains;
  if (add) domains.push_back(domain); // one given twice is refused below
  else if (std::erase(domains, domain) == 0)
    settings::fail("the webmail does not have the domain " + domain);
  settings::keep_domains(domains);
  start(ic_api);
  ic_api.to_wire();
}

} // namespace

void canister_init() {
  IC_API ic_api(CanisterInit{std::string(__func__)}, false);
  settings::keep_first(ic_api.get_B_in());
  start(ic_api);
}

void canister_post_upgrade() {
  IC_API ic_api(CanisterPostUpgrade{std::string(__func__)}, false);
  settings::keep_upgrade(ic_api.get_B_in());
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
  std::vector<std::string> domains;
  ic_api.from_wire(CandidTypeVecText{&domains});
  settings::keep_domains(domains);
  start(ic_api);
  ic_api.to_wire();
}

void add_domain() { change_domain(__func__, true); }
void remove_domain() { change_domain(__func__, false); }

void set_sign_in() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  std::string domain;
  bool allowed = false;
  CandidArgs args;
  args.append(CandidTypeText{&domain});
  args.append(CandidTypeBool{&allowed});
  ic_api.from_wire(args);
  require_for_domain(ic_api, domain);
  std::vector<std::string> domains = g_settings.sign_in;
  std::erase(domains, domain);
  if (allowed) domains.push_back(domain);
  settings::keep_sign_in(domains);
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

void info() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  CandidTypeRecord r;
  r.append("version", CandidTypeText{k_version});
  r.append("backend", CandidTypePrincipal{g_settings.backend});
  r.append("network", CandidTypeText{g_settings.network});
  r.append("domains", CandidTypeVecText{g_settings.domains});
  r.append("sign_in", CandidTypeVecText{g_settings.sign_in});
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
