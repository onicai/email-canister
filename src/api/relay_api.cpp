// What the bridge tells by itself: how a message ended that it was still
// sending or had lost, and the addresses a sent message did not reach.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "api.h"
#include "hold.h"
#include "ic_api.h"
#include "outbox_store.h"
#include "owner.h"

namespace {

const size_t k_max_reports = 50;
const size_t k_max_reason = 1000; // bytes

} // namespace

// Replies the positions of the reports to bring again, whose mailboxes cannot
// be written to now. Each report is stored on its own, and one that comes again
// changes nothing.
void relay_report() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  // The bridge before this one still has mail of its own to tell about
  const std::string caller = ic_api.get_caller().get_text();
  if (!store::known_bridge(caller))
    IC_API::trap("only the bridge can call this method");
  hold::refuse();

  store::OutboxReport report;
  uint64_t at_ns = 0;
  std::vector<store::OutboxReport> reports;
  ic_api.from_wire(CandidTypeVecOf(
      [&]() -> CandidType {
        report = {};
        CandidTypeRecord r;
        r.append("outboxId", CandidTypeText{&report.key});
        r.append("kind", CandidTypeText{&report.kind});
        r.append("recipients", CandidTypeVecText{&report.recipients});
        r.append("reason", CandidTypeText{&report.reason});
        r.append("at_ns", CandidTypeNat64{&at_ns});
        return r;
      },
      [&]() {
        report.reason = clip(report.reason, k_max_reason);
        report.at_ns = static_cast<int64_t>(
            std::min<uint64_t>(at_ns, std::numeric_limits<int64_t>::max()));
        reports.push_back(report);
      }));
  if (reports.size() > k_max_reports) IC_API::trap("too many reports at once");

  const auto now = static_cast<int64_t>(IC_API::time());
  std::vector<uint64_t> again;
  for (size_t i = 0; i < reports.size(); ++i) {
    if (!store::outbox_report(caller, reports[i], now)) again.push_back(i);
  }
  ic_api.to_wire(CandidTypeVecNat64{again});
}
