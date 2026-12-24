// Whether a person's webmail is light or dark (see theme_store.h). Each
// principal reads and sets only their own.

#include <cstdint>
#include <string>

#include "allowlist.h"
#include "api.h"
#include "hold.h"
#include "ic_api.h"
#include "theme_store.h"

void mail_theme() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  store::Theme theme;
  // A read that fails is no answer, rather than the system's: the webmail
  // then keeps its own copy of the choice
  if (!store::theme(ic_api.get_caller().get_text(), theme))
    IC_API::trap("the theme could not be read");
  ic_api.to_wire(CandidTypeNat64{static_cast<uint64_t>(theme)});
}

// Only a member keeps one, so that a removed member's goes with their last
// mailbox, and nobody else can fill the canister with rows
void mail_theme_set() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  uint64_t theme = 0;
  ic_api.from_wire(CandidTypeNat64{&theme});
  const std::string caller = ic_api.get_caller().get_text();
  if (store::member_mailboxes(caller).empty())
    IC_API::trap("only a member of a mailbox has a theme");
  hold::refuse();
  if (theme > static_cast<uint64_t>(store::Theme::k_dark))
    IC_API::trap("no such theme");
  if (!store::set_theme(caller, static_cast<store::Theme>(theme)))
    IC_API::trap("the theme could not be stored");
  ic_api.to_wire();
}
