#include "api.h"
#include "db.h"
#include "dev_hooks.h"
#include "domain_names.h"
#include "hold.h"
#include "ic_api.h"
#include "ingest.h"
#include "outbox.h"
#include "release.h"
#include "setup.h"

// Timers and the heap do not survive an upgrade: the backlog and the outbox
// are in control.db, and the two starts pick them up again without opening a
// mailbox file.

void canister_init() {
  IC_API ic_api(CanisterInit{std::string(__func__)}, false);
  db::open();
  setup::install(ic_api);
  ingest::start(ic_api.get_canister_self().get_text());
  outbox::start(ic_api.get_canister_self().get_text());
  release::start();
  names::start(ic_api.get_canister_self().get_text());
}

void canister_post_upgrade() {
  IC_API ic_api(CanisterPostUpgrade{std::string(__func__)}, false);
  db::open();                          // refuses a v0.1.x mail.db
  hold::begin(setup::upgrade(ic_api)); // before the pumps start
  ingest::start(ic_api.get_canister_self().get_text());
  outbox::start(ic_api.get_canister_self().get_text());
  release::start();
  names::start(ic_api.get_canister_self().get_text());
  dev_record_cost(__func__);
}
