#include "hold.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "allowlist.h"
#include "api.h"
#include "ingest.h"
#include "outbox.h"
#include "owner.h"
#include "version.h"

namespace {

// Longer would only keep mail away: the check takes minutes
const uint64_t k_max_seconds = 1800;
// The mailbox files that a health call opens
const size_t k_max_opened = 32;

uint64_t g_until = 0; // when the hold ends by itself, 0 without one
uint64_t g_free_since = 0;
// The mailboxes that needed repair before this release started, and why
std::map<int64_t, std::string> g_repair_before;

void end() {
  if (g_until == 0) return;
  g_free_since = IC_API::time();
  g_until = 0;
  ingest::arm();
  outbox::arm();
}

// An upgrade without an argument sends no bytes, or an empty Candid message
bool no_argument(const std::vector<uint8_t> &bytes) {
  return bytes.empty() ||
         bytes == std::vector<uint8_t>{'D', 'I', 'D', 'L', 0, 0};
}

} // namespace

namespace hold {

void begin(IC_API &ic_api) {
  g_free_since = IC_API::time();
  for (const store::Entry &entry : store::list_entries())
    if (!entry.needs_repair.empty())
      g_repair_before[entry.id] = entry.needs_repair;
  if (no_argument(ic_api.get_B_in().vec_uint8_t())) return;
  uint64_t seconds = 0;
  CandidTypeRecord in;
  in.append("hold_seconds", CandidTypeNat64{&seconds});
  ic_api.from_wire(in);
  if (seconds > k_max_seconds)
    IC_API::trap("a hold lasts at most " + std::to_string(k_max_seconds) +
                 " seconds");
  if (seconds == 0) return;
  const uint64_t delay_ns = seconds * 1'000'000'000;
  g_until = IC_API::time() + delay_ns;
  IC_API::set_timer(delay_ns, end);
}

// By the time, not by the timer, which can run late
bool active() { return IC_API::time() < g_until; }

uint64_t free_since_ns() { return g_free_since; }

void refuse() {
  if (active() && IC_API::in_replicated_execution())
    IC_API::trap("busy: the mail server is being upgraded, try again");
}

} // namespace hold

// How the deployment is after an upgrade. It reads no mail.
void upgrade_health() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_controller(ic_api);
  ic_api.from_wire();
  std::vector<std::string> problems;
  uint64_t mailboxes = 0;
  uint64_t waiting = 0;
  uint64_t repair = 0;
  std::vector<int64_t> current;
  bool failed = false;
  const std::vector<store::Entry> entries = store::list_entries(&failed);
  if (failed) problems.emplace_back("the list of mailboxes cannot be read");
  for (const store::Entry &entry : entries) {
    if (entry.vacant || entry.purging) continue;
    ++mailboxes;
    if (!entry.needs_repair.empty()) {
      ++repair;
      const auto before = g_repair_before.find(entry.id);
      if (before == g_repair_before.end() ||
          before->second != entry.needs_repair)
        problems.push_back("a mailbox: " + entry.needs_repair);
    } else if (entry.schema < db::mailbox_version()) {
      ++waiting;
    } else if (entry.schema > db::mailbox_version()) {
      problems.emplace_back("a mailbox: its file needs a newer release");
    } else {
      current.push_back(entry.id);
    }
  }
  // Read in full once only: a caller asks again until no file waits
  if (waiting == 0) {
    for (std::string &problem : db::quick_check(db::control(), std::nullopt))
      problems.push_back(std::move(problem));
    if (current.size() > k_max_opened) current.resize(k_max_opened);
    for (const int64_t id : current) {
      if (db::mailbox(id) == nullptr)
        problems.emplace_back("a mailbox: its file cannot be opened");
    }
  }
  std::optional<uint64_t> until;
  if (hold::active()) until = g_until;
  CandidTypeRecord r;
  r.append("version", CandidTypeText{k_version});
  r.append("held_until_ns", CandidTypeOptNat64{until});
  r.append("problems", CandidTypeVecText{problems});
  r.append("mailboxes", CandidTypeNat64{mailboxes});
  r.append("waiting", CandidTypeNat64{waiting});
  r.append("need_repair", CandidTypeNat64{repair});
  ic_api.to_wire(r);
}

#ifdef EMAIL_CANISTER_TEST_HOOKS
// Holds the deployment for so many seconds, as an upgrade can
void dev_hold() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_controller(ic_api);
  uint64_t seconds = 0;
  ic_api.from_wire(CandidTypeNat64{&seconds});
  g_until = IC_API::time() + seconds * 1'000'000'000;
  ic_api.to_wire();
}
#endif

// Ends the hold: mail comes in again. Without one, it does nothing.
void upgrade_finish() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_controller(ic_api);
  ic_api.from_wire();
  end();
  ic_api.to_wire();
}
