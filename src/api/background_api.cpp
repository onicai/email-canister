// The picture behind a person's webmail (see background_store.h). Each
// principal reads and sets only their own.

#include <cstdint>
#include <string>
#include <vector>

#include "allowlist.h"
#include "api.h"
#include "background_store.h"
#include "ic_api.h"
#include "owner.h"

void mail_background() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  const store::Background b = store::background(ic_api.get_caller().get_text());
  CandidTypeRecord r;
  r.append("kind", nat64(static_cast<int64_t>(b.kind)));
  r.append("mime", CandidTypeText{b.mime});
  r.append("data", CandidTypeVecNat8{b.data});
  ic_api.to_wire(r);
}

// Only a member keeps one, so that a removed member's goes with their last
// mailbox, and nobody else can fill the canister with pictures
void mail_background_set() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  uint64_t kind = 0;
  store::Background b;
  CandidTypeRecord in;
  in.append("kind", CandidTypeNat64{&kind});
  in.append("mime", CandidTypeText{&b.mime});
  in.append("data", CandidTypeVecNat8{&b.data});
  ic_api.from_wire(in);
  const std::string caller = ic_api.get_caller().get_text();
  if (store::member_mailboxes(caller).empty())
    IC_API::trap("only a member of a mailbox has a background");
  hold::refuse();
  if (kind > static_cast<uint64_t>(store::BackgroundKind::k_image))
    IC_API::trap("no such kind of background");
  b.kind = static_cast<store::BackgroundKind>(kind);
  const std::string problem = store::background_problem(b);
  if (!problem.empty()) IC_API::trap(problem);
  if (!store::set_background(caller, b))
    IC_API::trap("the background could not be stored");
  ic_api.to_wire();
}
