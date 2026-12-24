// What a swipe across a message row does in a person's webmail (see
// swipe_store.h). Each principal reads and sets only their own.

#include <cstdint>
#include <string>

#include "allowlist.h"
#include "api.h"
#include "ic_api.h"
#include "owner.h"
#include "swipe_store.h"

void mail_swipes() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  store::Swipes swipes;
  // A read that fails is no answer, rather than the defaults: the webmail
  // then keeps its own copy of the choice
  if (!store::swipes(ic_api.get_caller().get_text(), swipes))
    IC_API::trap("the swipe actions could not be read");
  CandidTypeRecord r;
  r.append("left", nat64(static_cast<int64_t>(swipes.left)));
  r.append("right", nat64(static_cast<int64_t>(swipes.right)));
  ic_api.to_wire(r);
}

// Only a member keeps one, so that a removed member's goes with their last
// mailbox, and nobody else can fill the canister with rows
void mail_swipes_set() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  uint64_t left = 0;
  uint64_t right = 0;
  CandidTypeRecord in;
  in.append("left", CandidTypeNat64{&left});
  in.append("right", CandidTypeNat64{&right});
  ic_api.from_wire(in);
  const std::string caller = ic_api.get_caller().get_text();
  if (store::member_mailboxes(caller).empty())
    IC_API::trap("only a member of a mailbox has swipe actions");
  hold::refuse();
  const auto last = static_cast<uint64_t>(store::k_last_swipe_action);
  if (left > last || right > last) IC_API::trap("no such swipe action");
  const store::Swipes swipes{static_cast<store::SwipeAction>(left),
                             static_cast<store::SwipeAction>(right)};
  if (!store::set_swipes(caller, swipes))
    IC_API::trap("the swipe actions could not be stored");
  ic_api.to_wire();
}
