// One upgrade, step by step. Each step first asks the IC how the canister is,
// and goes by that: a call's answer can be lost, and the manager can be
// upgraded between the call and its answer. So a command is only repeated or
// given up when the facts say that it did not happen.
//
//   look, reserve, send
//                     the deployment still runs. Its reserve of cycles is
//                     lowered while it has a snapshot, as that counts double
//   stop, snapshot    a failure starts the same version again (reopen)
//   install           upgraded with a hold: it refuses mail for a while
//   start, check      the new version runs, and still refuses mail
//   undo_stop, undo_load, undo_start
//                     back to the snapshot, only while no mail can have come in
//   finish, watch     mail comes in: from here on, only people can undo it
//   own               the backend becomes a controller of itself, if it needs
//                     that and the manager alone controls it
//
// A new deployment (setups.h) has steps of its own, for canisters that never
// held anything:
//
//   vet               each part is new, and only the manager's
//   send, found, try  one part after the other: its wasm, the first
//                     installation, and whether it answers well
//
// Only found installs without an upgrade. It asks for the history again right
// before, and the IC refuses it for a canister that has a program. A later
// attempt can meet a part that an earlier one installed: found then leaves it,
// or upgrades it when there is a newer release since.
//
// A deployment has more than one part (jobs.h). look asks all of them, then
// reserve and send make all of them ready. stop to check changes one part after
// the other, the backend first: it refuses mail until all are well. When one
// fails, it goes back, then those before it, the backend last. The webmail parts
// hold no mail, so they can go back at any time. The parts can only differ when
// it is too late for the backend, which then stays new, or when a part cannot go
// back at all: people decide then, as after every failure.

#include "steps.h"

#include <algorithm>
#include <limits>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "api.h"
#include "candid_serialize.h"
#include "database.h"
#include "ic_api.h"
#include "ic_async.h"
#include "ic_management.h"
#include "jobs.h"
#include "rollout.h"
#include "rules.h"
#include "setups.h"
#include "sha256.h"
#include "texts.h"
#include "uploads.h"

using database::k_second_ns;
using database::now;
using database::number;
using database::Query;
using jobs::Job;
using texts::lost;
using texts::plain;

namespace {

const uint64_t k_every_ns = 60'000'000'000;

// A call without an answer can still take effect: for so long, the manager
// waits for that instead of deciding that it did not
const int64_t k_grace_ns = 600 * k_second_ns;
int64_t g_grace_ns = k_grace_ns;
// A run without a sign of life for so long has trapped. No call takes longer:
// the IC answers a bounded one within 5 minutes.
int64_t g_run_ns = 400 * k_second_ns;

// Mail can only be lost by a restore if it came in after the snapshot. The
// clocks of two subnets differ by seconds, so 2 minutes is far on the safe side.
const int64_t k_margin_ns = 120 * k_second_ns;
// What it leaves for stopping the canister before that
const int64_t k_stopping_ns = 120 * k_second_ns;
const int64_t k_way_back_ns = k_margin_ns + k_stopping_ns;
// And for each part that goes back before the backend
const int64_t k_part_back_ns = 60 * k_second_ns;

const int64_t k_max_tries = 5;
// Of a step back to the snapshot, 10 seconds apart: after a big install, the IC
// refuses a load for a while. One whose answer is lost waits longer and counts
// for more.
const int64_t k_max_undo_tries = 120;
const int64_t k_lost_undo = 30;
const char *const k_withdrawn = "the release was withdrawn";
const size_t k_max_snapshots = 10; // the IC's, for one canister
// The IC keeps at least so many changes of a canister. A new one with more was
// tried often enough.
const uint64_t k_max_changes = 20;
const uint64_t k_health_seconds = 60;
const __uint128_t k_trillion = 1'000'000'000'000;
// The freezing threshold, in seconds, of a deployment with a snapshot: at more,
// a snapshot would need cycles for twice that time
const __uint128_t k_low_reserve = 30 * 86'400;
const __uint128_t k_least_memory = 3'221'225'472; // the IC's default, 3 GiB
// A new deployment that has nothing yet waits up to an hour between two tries,
// and gives up after so many hours of trouble
const int64_t k_hours_of_trouble = 24;
// A deployment that cannot be reached or started for so long is set aside
const int64_t k_aside_seconds = 1800;
// For the upgrade in hand to end in any case. The freezing threshold in the
// manager's own settings is the reserve below it.
const __uint128_t k_own_cycles = k_trillion / 2;

const IC_Blob k_no_argument = {'D', 'I', 'D', 'L', 0, 0};

std::string g_self;
uint64_t g_again_id = 0; // the timer that a run sets for the next one
uint64_t g_run = 0;      // the present run: one before it stops where it is
int64_t g_run_until = 0; // when it counts as trapped, 0 without one

// The manager's cycles above its own reserve, when the present step began
__uint128_t g_own_cycles = 0;

bool gone(uint64_t run) { return run != g_run; }

// Gives the present run its time again: a step can make several slow calls
void go_on() { g_run_until = now() + g_run_ns; }

std::string hex(const IC_Blob &bytes) {
  static const char *const digits = "0123456789abcdef";
  std::string text;
  for (const uint8_t byte : bytes) {
    text += digits[byte >> 4];
    text += digits[byte & 15];
  }
  return text;
}

IC_Blob from_hex(const std::string &text) {
  IC_Blob bytes;
  for (size_t at = 0; at + 1 < text.size(); at += 2)
    bytes.push_back(
        static_cast<uint8_t>(std::stoi(text.substr(at, 2), nullptr, 16)));
  return bytes;
}

bool refused(const IC_CallError &error) {
  return error.kind == IC_CallError::Kind::CallRejected &&
         (error.reject_code == IC_RejectCode::CanisterReject ||
          error.reject_code == IC_RejectCode::CanisterError);
}

// Whether the canister is not the manager's to change, or not there
bool not_ours(const IC_CallError &error) {
  return refused(error) ||
         (error.kind == IC_CallError::Kind::CallRejected &&
          error.reject_code == IC_RejectCode::DestinationInvalid);
}

// Between two tries, less in a test that waits less for an effect
int64_t soon(int64_t seconds) {
  if (g_grace_ns >= k_grace_ns) return seconds;
  return std::min(seconds, g_grace_ns / k_second_ns);
}

// For how long the backend refuses mail
int64_t hold_ns() {
  return static_cast<int64_t>(rules::present().hold_seconds) * k_second_ns;
}

// What the timers run, each time in a call of its own: when it traps, the
// timers go on
IC_Async work();
void on_timer() { work(); }

#ifdef MANAGER_TEST_HOOKS
// What a test made of the next commands of each step
std::map<std::string, std::string> g_fail;
std::string g_in_hand; // the canister of the present step

bool injected(const std::string &step, const char *how) {
  auto found = g_fail.find(step + " " + g_in_hand);
  if (found == g_fail.end()) found = g_fail.find(step);
  if (found == g_fail.end() || !found->second.starts_with(how)) return false;
  const size_t next = found->second.find(' '); // of the command after it
  if (next == std::string::npos) g_fail.erase(found);
  else found->second.erase(0, next + 1);
  return true;
}

IC_CallError injected_error(IC_RejectCode code) {
  IC_CallError error;
  error.reject_code = code;
  error.reject_message = "injected by a test";
  return error;
}
#endif

// Makes the call of a step. All of them go through here.
template <class T>
IC_Task<IC_CallResult<T>> made(std::string step,
                               IC_Task<IC_CallResult<T>> call) {
#ifdef MANAGER_TEST_HOOKS
  if (injected(step, "ok")) co_return co_await std::move(call);
  if (injected(step, "refuse"))
    co_return injected_error(IC_RejectCode::CanisterReject);
  if (injected(step, "vanish"))
    co_return injected_error(IC_RejectCode::SysUnknown);
  if (injected(step, "late")) {
    // As if the calls before took all the time of this run
    g_run_until = 0;
    IC_API::set_timer(0, on_timer);
  }
#endif
  if (step != "health" && step != "info") go_on(); // those have less
  IC_CallResult<T> result = co_await std::move(call);
#ifdef MANAGER_TEST_HOOKS
  if (injected(step, "trap")) {
    // The trap also undoes that this was used, so it goes on until a test sets
    // another one or upgrades the manager
    IC_API::trap("injected by a test");
  }
  if (injected(step, "lose"))
    co_return injected_error(IC_RejectCode::SysUnknown);
  if (injected(step, "crash"))
    co_return injected_error(IC_RejectCode::CanisterError);
  // As if somebody else did the same right after a refusal
  if (injected(step, "deny"))
    co_return injected_error(IC_RejectCode::CanisterReject);
#endif
  co_return result;
}

bool contains_text(const std::vector<std::string> &texts,
                   const std::string &text) {
  return std::find(texts.begin(), texts.end(), text) != texts.end();
}

bool contains(const std::string &ids, const std::string &id) {
  return ids.find(id + " ") != std::string::npos;
}

IC_InstallMode upgrade_mode() {
  IC_InstallMode mode;
  mode.kind = IC_InstallMode::Kind::Upgrade;
  return mode;
}

IC_InstallMode first_mode() {
  IC_InstallMode mode;
  mode.kind = IC_InstallMode::Kind::Install;
  return mode;
}

// Of the release's pieces, as the deployment's store names them
std::vector<IC_Blob> piece_hashes(int64_t release, int64_t part) {
  std::vector<IC_Blob> hashes;
  Query piece("SELECT data FROM release_pieces WHERE proposal = ? AND "
              "program = ? ORDER BY number",
              release, jobs::program_of(part));
  while (piece.next()) {
    const std::vector<uint8_t> data = piece.blob(0);
    const auto hash = sha256(data.data(), data.size());
    hashes.emplace_back(hash.begin(), hash.end());
  }
  return hashes;
}

// The post_upgrade argument: the deployment refuses mail for so long, if at all,
// and from then on leaves its releases to the manager. It also learns the ids of its
// other canisters.
IC_Blob upgrade_argument(const Job &job, uint64_t hold_seconds) {
  // The webmail refuses nothing, and keeps its settings
  if (job.part != jobs::k_backend) return k_no_argument;
  CandidTypeRecord hold;
  hold.append("hold_seconds", CandidTypeNat64{hold_seconds});
  hold.append("managed", CandidTypeOptBool{std::optional<bool>{true}});
  // None leaves the backend what it has
  const rules::Settings settings = rules::present();
  hold.append("bridge", CandidTypeOptPrincipal{settings.sender});
  hold.append("payer", CandidTypeOptPrincipal{settings.payer});
  hold.append("excess_to", CandidTypeOptPrincipal{settings.excess_to});
  for (const auto &[name, part] :
       {std::pair{"webmail", jobs::k_webmail},
        std::pair{"domain_canister", jobs::k_domain}}) {
    Query found("SELECT target FROM job_parts WHERE job = ? AND part = ?",
                job.id, part);
    std::optional<std::string> id;
    if (found.next()) id = found.text(0);
    hold.append(name, CandidTypeOptPrincipal{id});
  }
  CandidArgs args;
  args.append(hold);
  return CandidSerialize(args).get_B().vec_uint8_t();
}

// The hash of the wasm that the canister runs, empty without one
std::string runs(const IC_CanisterStatus &status) {
  return status.module_hash ? hex(*status.module_hash) : "";
}

bool has(const std::vector<IC_Snapshot> &snapshots, const std::string &id) {
  return std::any_of(snapshots.begin(), snapshots.end(),
                     [&id](const IC_Snapshot &s) { return hex(s.id) == id; });
}

bool approved(const Job &job) {
  return number("SELECT count(*) FROM releases WHERE proposal = ? AND "
                "approved_ns != 0",
                job.proposal) != 0;
}

// Whether nothing was done yet to the deployment that people would notice
bool before_stop(const Job &job) {
  return job.step == "look" || job.step == "reserve" || job.step == "send";
}

// Why this deployment is not upgraded now, and how its job then ends:
// cancelled or failed. Or "check" when it runs the release already, and an
// empty `how` when it can be upgraded.
struct Unfit {
  std::string how;
  std::string why;
};

// The approved release whose wasm for this part the canister runs, or empty
std::string known_version(const Job &job, const IC_CanisterStatus &status) {
  Query row("SELECT version FROM known WHERE sha256 = ? AND program = ?",
            runs(status), jobs::program_of(job.part));
  return row.next() ? row.text(0) : "";
}

// Why the job's release does not take the place of this one, or empty
std::string newer(const Job &job, const std::string &version) {
  if (uploads::order_of(version) <= uploads::order_of(job.version)) return "";
  return "it runs " + version + ", which is newer";
}

Unfit unfit(const Job &job, const IC_CanisterStatus &status) {
  const std::optional<rollout::Release> release = rollout::present();
  if (!release || release->proposal != job.proposal)
    return {"cancelled", "a newer release took its place"};
  if (status.status != IC_API::CanisterStatus::Running)
    return {"failed", "it is not running"};
  const std::string present = runs(status);
  if (present == job.wanted()) return {"check", ""};
  const std::string version = known_version(job, status);
  if (version.empty())
    return {"failed", "it runs a wasm that is no approved release: " + present};
  if (const std::string why = newer(job, version); !why.empty())
    return {"cancelled", why};
  if (status.settings.snapshot_visibility.kind !=
      IC_Visibility::Kind::Controllers)
    return {"failed", "others than its controllers can read its snapshots, and "
                      "so its mail"};
  if (!steps::can_pay(g_own_cycles))
    return {"failed", "the manager has too few cycles itself"};
  return {};
}

// Whether it can pay for the upgrade. A snapshot can double what the canister
// pays for its memory. The reserve is the lowered one by then.
bool enough_cycles(const IC_CanisterStatus &status) {
  const __uint128_t frozen =
      status.idle_cycles_burned_per_day *
      std::min(status.settings.freezing_threshold, k_low_reserve) / 86'400;
  return status.cycles >= 2 * frozen + k_trillion;
}

// Whether it has no more than its reserve, or so little more that the IC refuses
// a call to it, as that is paid in advance
bool frozen(const IC_CanisterStatus &status) {
  return status.cycles + status.reserved_cycles <=
         status.idle_cycles_burned_per_day *
                 status.settings.freezing_threshold / 86'400 +
             k_trillion / 10;
}

// Not upgraded now, which stops nobody else: it is looked at again in a day,
// as people may have changed that
void skip(Job &job, const std::string &why) {
  job.note = why;
  jobs::end(job, "skipped");
  jobs::again(job, soon(86'400));
}

// "it", or which of the other parts, at the start of a note
std::string subject(const Job &job) {
  if (job.part == jobs::k_backend) return "it";
  return "its " + std::string(jobs::name_of_part(job.part));
}

// Puts on record what went wrong. While a failure is being undone, that failure
// is what people need to read, so it stays and the log gets the rest.
void blame(Job &job, const std::string &why) {
  const bool undoing = job.step.starts_with("undo_") || job.step == "reopen";
  if (undoing && !job.note.empty())
    database::log("", job.on + ": " + plain(why));
  else job.note = plain(why);
}

// The step's command got its answer. An error that says it did not happen ends
// the wait for it: the next look at the facts then decides.
void answered(Job &job, const std::optional<IC_CallError> &error) {
  if (error) {
    blame(job, job.step + ": " + error->to_string());
    if (!lost(*error)) job.asked_ns = 1;
  }
  jobs::save(job);
}

// A step that changed nothing yet failed: tries again, a few times
void retry(Job &job, const IC_CallError &error) {
  job.note = plain(job.step + ": " + error.to_string());
  if (++job.tries >= k_max_tries) jobs::end(job, "failed");
  else jobs::again(job, soon(30));
}

// Why the version that runs is not touched any further, or empty: what
// happened since the look, asked right before a command goes out
std::string barred(const Job &job, const IC_CanisterStatus &status) {
  if (!approved(job)) return k_withdrawn;
  if (runs(status) != job.old_sha256)
    return "somebody else installed another wasm";
  if (job.step != "stop" && status.status != IC_API::CanisterStatus::Stopped)
    return "somebody else started it";
  return "";
}

template <class T>
std::optional<IC_CallError> error_of(const IC_CallResult<T> &result) {
  if (result) return std::nullopt;
  return result.error();
}

// What to do about a command whose effect the facts do not show
enum class Next { Ask, Wait, GiveUp };
Next next_of(const Job &job) {
  if (job.asked_ns == 0) return Next::Ask;
  return now() - job.asked_ns < g_grace_ns ? Next::Wait : Next::GiveUp;
}

// Whether a step back to the snapshot has tried often enough
bool undone_enough(Job &job) {
  job.tries += job.asked_ns == 1 ? 1 : k_lost_undo;
  return job.tries >= k_max_undo_tries;
}

// What a step replies while its command cannot go out: it waits for the one
// before, or goes back to the version that ran. Nothing when it can.
std::optional<bool> not_now(Job &job, int64_t seconds) {
  switch (next_of(job)) {
  case Next::Wait:
    jobs::again(job, seconds);
    return false;
  case Next::GiveUp:
    jobs::go(job, "reopen");
    return true;
  case Next::Ask:
    break;
  }
  return std::nullopt;
}

void asking(Job &job, const IC_CanisterStatus &status) {
  job.asked_ns = now();
  job.asked_at = static_cast<int64_t>(status.version);
  jobs::save(job);
}

struct Health {
  std::string version;
  std::optional<uint64_t> held_until_ns;
  std::vector<std::string> problems;
  uint64_t waiting{0};
};

IC_Task<IC_CallResult<IC_CallReply>> health_call(std::string canister) {
  co_return co_await IC_Call::bounded_wait(CandidTypePrincipal{canister},
                                           "upgrade_health")
      .change_timeout(k_health_seconds);
}

IC_Task<IC_CallResult<IC_CallReply>> info_call(std::string canister) {
  co_return co_await IC_Call::bounded_wait(CandidTypePrincipal{canister},
                                           "info")
      .change_timeout(k_health_seconds);
}

// Asks a part how it is. Nothing when it gives no answer, and `none` then
// replies whether it has no such method, or refuses. An answer that cannot be
// decoded traps, and the next run tries again.
IC_Task<std::optional<IC_CallReply>>
answer_of(Job &job, uint64_t run, std::string method,
          IC_Task<IC_CallResult<IC_CallReply>> call, bool *none = nullptr) {
  // Counted before the call, as a trap undoes what follows it
  ++job.tries;
  jobs::save(job);
  // So that a trap costs less of the time for which mail is refused
  g_run_until = now() + std::min<int64_t>(g_run_ns, 90 * k_second_ns);
  IC_CallResult<IC_CallReply> reply =
      co_await made(std::move(method), std::move(call));
  if (gone(run)) co_return std::nullopt;
  if (reply) co_return std::move(*reply);
  const bool refuses = refused(reply.error());
  if (none) *none = refuses;
  // The IC says so, not the version: the check has a limit of its own
  if ((job.step == "check" || job.step == "try") && !refuses) --job.tries;
  job.note = plain(job.step + ": " + reply.error().to_string());
  jobs::save(job);
  co_return std::nullopt;
}

IC_Task<std::optional<Health>> ask_health(Job &job, uint64_t run) {
  std::optional<IC_CallReply> reply =
      co_await answer_of(job, run, "health", health_call(job.canister));
  if (!reply) co_return std::nullopt;
  Health health;
  uint64_t mailboxes = 0;
  uint64_t need_repair = 0;
  CandidTypeRecord r;
  r.append("version", CandidTypeText{&health.version});
  r.append("held_until_ns", CandidTypeOptNat64{&health.held_until_ns});
  r.append("problems", CandidTypeVecText{&health.problems});
  r.append("mailboxes", CandidTypeNat64{&mailboxes});
  r.append("waiting", CandidTypeNat64{&health.waiting});
  r.append("need_repair", CandidTypeNat64{&need_repair});
  reply->decode(r);
  go_on();
  co_return health;
}

// What the answer has against the new version, or empty
std::string wrong(const Job &job, const Health &health) {
  if (health.version != job.version)
    return plain("it says that it is version " + health.version);
  if (!health.problems.empty()) return plain(health.problems.front());
  return "";
}

// What the webmail, or the canister of a bare domain, says of itself
struct Info {
  std::string version;
  std::string backend;
  std::optional<std::string> website; // only a bare domain's has one
};

IC_Task<std::optional<Info>> ask_info(Job &job, uint64_t run,
                                      bool *none = nullptr) {
  std::optional<IC_CallReply> reply =
      co_await answer_of(job, run, "info", info_call(job.on), none);
  if (!reply) co_return std::nullopt;
  Info info;
  std::string network;
  std::vector<std::string> domains;
  std::optional<std::string> mail_domain;
  CandidTypeRecord r;
  r.append("version", CandidTypeText{&info.version});
  r.append("backend", CandidTypePrincipal{&info.backend});
  r.append("network", CandidTypeText{&network});
  r.append("domains", CandidTypeVecText{&domains});
  r.append("mail_domain", CandidTypeOptText{&mail_domain});
  r.append("website", CandidTypeOptText{&info.website});
  reply->decode(r);
  go_on();
  co_return info;
}

// Whether it belongs to this deployment, as this part. Its settings never
// change this, so a release cannot either.
std::string misplaced(const Job &job, const Info &info) {
  if (info.backend != job.canister)
    return plain(subject(job) + " belongs to another backend: " + info.backend);
  if (job.part == jobs::k_webmail && info.website)
    return subject(job) + " only sends browsers on to a website";
  if (job.part == jobs::k_domain && !info.website)
    return subject(job) + " shows a webmail, not a website's address";
  return "";
}

std::string wrong(const Job &job, const Info &info) {
  if (info.version != job.version)
    return plain(subject(job) + " says that it is version " + info.version);
  return misplaced(job, info);
}

const std::string k_still_wait =
    "mailboxes that still wait for their conversion: ";

std::string still_wait(const Health &health) {
  return k_still_wait + std::to_string(health.waiting);
}

// The steps of a job. Each replies whether to go on at once.

// After the look at a part: the next one, or the first that is to be changed
bool looked(Job &job) {
  jobs::save(job); // whether it is to be changed
  const int64_t next = jobs::part_after(job, job.part, jobs::Among::All);
  if (next >= 0) {
    jobs::turn_to(job, next, "look");
    return true;
  }
  const int64_t first = jobs::part_after(job, -1, jobs::Among::Changed);
  if (first >= 0) jobs::turn_to(job, first, "reserve");
  else jobs::turn_to(job, jobs::k_backend, "watch");
  return true;
}

IC_Task<bool> look(Job job, IC_CanisterStatus status, uint64_t run) {
  if (runs(status).empty()) {
    const std::string why = subject(job) + " has no program";
    skip(job, why + ": the IC removes it once the cycles are gone");
    rollout::leave(job.canister, why);
    co_return true;
  }
  // Whoever installed it, and when: it only counts once it says that it is well
  const Unfit found = unfit(job, status);
  if (!found.how.empty() && found.how != "check") {
    job.note = found.why;
    if (job.part != jobs::k_backend) job.note = subject(job) + ": " + job.note;
    jobs::end(job, found.how);
    co_return true;
  }
  if (job.part != jobs::k_backend) {
    // It would give no answer, which is no fault of the release
    if (frozen(status)) {
      skip(job, subject(job) + " has too few cycles");
      co_return true;
    }
    // Before it asks once more: an answer that traps never gets further
    bool none = job.tries >= k_max_tries;
    std::optional<Info> info;
    if (!none) {
      info = co_await ask_info(job, run, &none);
      if (gone(run)) co_return false;
    }
    if (!info && !none) {
      jobs::again(job, soon(30));
      co_return false;
    }
    job.note = info ? misplaced(job, *info)
                    : plain(subject(job) +
                            " says nothing of itself that can be read, as an "
                            "asset canister: " +
                            job.note);
    if (!job.note.empty()) {
      jobs::end(job, "failed");
      co_return false;
    }
  }
  if (found.how == "check") co_return looked(job);
  const CandidTypePrincipal canister{job.on};
  auto snapshots =
      co_await made(job.step, IC_Management::list_canister_snapshots(canister));
  if (gone(run)) co_return false;
  // Without those that the next step deletes
  const std::vector<jobs::Snapshot> old = jobs::kept_snapshots(job.on);
  if (snapshots && snapshots->size() >=
                       k_max_snapshots +
                           std::count_if(old.begin(), old.end(),
                                         [&snapshots](const jobs::Snapshot &s) {
                                           return has(*snapshots, s.id);
                                         })) {
    job.note = subject(job) + " has no room for a snapshot: delete one";
    jobs::end(job, "failed");
    co_return false;
  }
  if (!snapshots) {
    retry(job, snapshots.error());
    co_return false;
  }
  job.old_sha256 = runs(status);
  co_return looked(job);
}

// Deletes a snapshot whose time is over, and replies whether it is gone
IC_Task<bool> delete_snapshot(jobs::Snapshot old, uint64_t run) {
  const CandidTypePrincipal canister{old.canister};
  auto deleted = co_await made(
      "delete",
      IC_Management::delete_canister_snapshot(canister, from_hex(old.id)));
  if (gone(run)) co_return false;
  if (deleted) {
    jobs::snapshot_deleted(old);
    co_return true;
  }
  // Another controller may have deleted it
  auto snapshots =
      co_await made("delete", IC_Management::list_canister_snapshots(canister));
  if (gone(run)) co_return false;
  const bool there = !snapshots || has(*snapshots, old.id);
  if (there) jobs::keep_snapshot(old.job, old.part, 86'400);
  else jobs::snapshot_deleted(old);
  co_return !there;
}

IC_Task<IC_CallResult<void>> set_threshold(std::string canister,
                                           __uint128_t seconds) {
  IC_CanisterSettings settings;
  settings.freezing_threshold = seconds;
  co_return co_await IC_Management::update_settings(
      CandidTypePrincipal{canister}, std::move(settings));
}

// Makes room for the snapshot: deletes the one of the release before, lowers
// the reserve, and clears the store that the wasm goes to
IC_Task<bool> reserve(Job job, IC_CanisterStatus status, uint64_t run) {
  if (const std::vector<jobs::Snapshot> kept = jobs::kept_snapshots(job.on);
      !kept.empty()) {
    const jobs::Snapshot &old = kept.front();
    // Counted before the call, as a trap undoes what follows it
    if (++job.tries > k_max_tries) {
      job.note = "the snapshot of job " + std::to_string(old.job) +
                 " cannot be deleted";
      jobs::end(job, "failed");
      co_return false;
    }
    jobs::save(job);
    const bool deleted = co_await delete_snapshot(old, run);
    if (gone(run)) co_return false;
    if (deleted) job.tries = 0;
    jobs::again(job, deleted ? 0 : soon(30));
    co_return deleted;
  }
  // Only now, as that snapshot cost it cycles as well
  if (!enough_cycles(status)) {
    skip(job, subject(job) + " has too few cycles");
    co_return true;
  }
  const __uint128_t present = status.settings.freezing_threshold;
  if (present > k_low_reserve) {
    // Written down first: whatever becomes of the answer, it is put back
    jobs::set_reserve(job.on,
                      static_cast<int64_t>(std::min<__uint128_t>(
                          present, std::numeric_limits<int64_t>::max())));
    auto lowered =
        co_await made(job.step, set_threshold(job.on, k_low_reserve));
    if (gone(run)) co_return false;
    if (lowered) co_return true; // the next look at the facts goes on
    retry(job, lowered.error());
    co_return false;
  }
  // The store holds 100 pieces, of whatever was sent before
  auto cleared = co_await made(
      job.step, IC_Management::clear_chunk_store(CandidTypePrincipal{job.on}));
  if (gone(run)) co_return false;
  if (!cleared) {
    retry(job, cleared.error());
    co_return false;
  }
  job.note.clear();
  jobs::go(job, "send");
  co_return true;
}

// The setup of a new deployment ends here. Its canisters stay as they are, and
// nobody uses them.
bool given_up(Job &job, const std::string &why) {
  job.note = plain(subject(job) + ": " + why);
  jobs::end(job, "failed");
  return true;
}

// A call of a setup failed. Until it installs something it goes back to the
// queue, and holds nobody up. After that it goes on like an upgrade, so that no
// deployment stays half done for long. Time alone ends neither: the last call
// failed too.
bool trouble(Job &job, const std::string &why) {
  job.note = plain(why);
  if (job.trouble_ns == 0) job.trouble_ns = now();
  const int64_t since =
      now() - (job.asked_ns != 0 ? job.asked_ns : job.trouble_ns);
  if (jobs::begun(job)) {
    if (since >= hold_ns()) return given_up(job, job.note);
    jobs::again(job, soon(20));
    return true;
  }
  if (since >= k_hours_of_trouble * soon(3600) * k_second_ns)
    return given_up(job, job.note);
  job.step = "queued";
  jobs::again(job, soon(std::clamp<int64_t>(since / k_second_ns, 60, 3600)));
  return true;
}

IC_Task<bool> send(Job job, uint64_t run) {
  IC_Blob piece;
  {
    Query row("SELECT data FROM release_pieces WHERE proposal = ? AND "
              "program = ? AND number = ?",
              job.proposal, jobs::program_of(job.part), job.sent);
    if (!row.next()) { // all of them are there
      if (job.kind == jobs::k_setup) {
        jobs::go(job, "found");
        co_return true;
      }
      const int64_t next =
          jobs::part_after(job, job.part, jobs::Among::Changed);
      if (next >= 0) jobs::turn_to(job, next, "reserve");
      else
        jobs::turn_to(job, jobs::part_after(job, -1, jobs::Among::Changed),
                      "stop");
      co_return true;
    }
    piece = row.blob(0);
  }
  auto sent = co_await made(
      job.step, IC_Management::upload_chunk(CandidTypePrincipal{job.on},
                                            std::move(piece)));
  if (gone(run)) co_return false;
  if (sent) {
    ++job.sent;
    job.tries = 0;
    jobs::save(job);
    co_return true;
  }
  if (job.kind == jobs::k_setup)
    co_return trouble(job, "send: " + sent.error().to_string());
  retry(job, sent.error()); // sent twice, a piece is there once
  co_return false;
}

IC_Task<bool> stop(Job job, IC_CanisterStatus status, uint64_t run) {
  const bool undo = job.step == "undo_stop";
  // A stop that is still on its way could land after the job ended, and nobody
  // would start the canister again
  if (status.status == IC_API::CanisterStatus::Running &&
      next_of(job) == Next::Wait) {
    jobs::again(job, soon(10));
    co_return false;
  }
  // Until when the backend refused mail for certain: from then on, a restore
  // could lose some. A restore that people approved accepts that.
  const bool too_late = undo && job.kind == jobs::k_upgrade &&
                        job.part == jobs::k_backend &&
                        now() >= job.held_until_ns - k_margin_ns;
  if (too_late) {
    job.note = plain("too late to restore by itself: " + job.note);
    jobs::go(job, "reopen");
    co_return true;
  }
  if (undo && job.kind == jobs::k_upgrade && runs(status) != job.wanted()) {
    job.note = plain("somebody else installed another wasm: " + job.note);
    jobs::go(job, "reopen");
    co_return true;
  }
  if (status.status == IC_API::CanisterStatus::Stopped) {
    jobs::go(job, undo ? "undo_load" : "snapshot");
    co_return true;
  }
  // An upgrade is undone until it is too late
  if (!undo || next_of(job) != Next::GiveUp || undone_enough(job))
    if (const auto reply = not_now(job, 10)) co_return *reply;
  if (!undo) {
    if (job.note = barred(job, status); !job.note.empty()) {
      jobs::go(job, "reopen");
      co_return true;
    }
  }
  asking(job, status);
  auto result = co_await made(
      job.step, IC_Management::stop_canister(CandidTypePrincipal{job.on}));
  if (gone(run)) co_return false;
  answered(job, error_of(result));
  if (undo && !result) {
    jobs::again(job, soon(10));
    co_return false;
  }
  co_return true;
}

IC_Task<bool> snapshot(Job job, IC_CanisterStatus status, uint64_t run) {
  if (job.asked_ns == 0) {
    if (job.note = barred(job, status); !job.note.empty()) {
      jobs::go(job, "reopen");
      co_return true;
    }
  }
  const CandidTypePrincipal canister{job.on};
  auto snapshots =
      co_await made("list", IC_Management::list_canister_snapshots(canister));
  if (gone(run)) co_return false;
  if (!snapshots) {
    job.note = plain("its snapshots: " + snapshots.error().to_string());
    if (++job.tries >= k_max_tries) {
      jobs::go(job, "reopen");
      co_return true;
    }
    jobs::again(job, soon(10));
    co_return false;
  }
  // The answer was lost: a new one is the manager's. After a refusal, it is
  // somebody else's.
  for (const IC_Snapshot &found : *snapshots) {
    if (job.asked_ns <= 1 || contains(job.snapshots_before, hex(found.id)))
      continue;
    job.snapshot = hex(found.id);
    jobs::go(job, "install");
    co_return true;
  }
  if (const auto reply = not_now(job, 20)) co_return *reply;
  // Now that it is stopped: one from before could lack mail
  job.snapshots_before.clear();
  for (const IC_Snapshot &found : *snapshots)
    job.snapshots_before += hex(found.id) + " ";
  asking(job, status);
  auto taken =
      co_await made(job.step, IC_Management::take_canister_snapshot(canister));
  if (gone(run)) co_return false;
  if (taken) {
    job.snapshot = hex(taken->id);
    jobs::go(job, "install");
    co_return true;
  }
  answered(job, error_of(taken));
  co_return true; // the list then has it, or not
}

IC_Task<bool> install(Job job, IC_CanisterStatus status, uint64_t run) {
  if (runs(status) == job.wanted()) {
    jobs::go(job, "start");
    co_return true;
  }
  if (const auto reply = not_now(job, 20)) co_return *reply;
  if (job.note = barred(job, status); !job.note.empty()) {
    jobs::go(job, "reopen");
    co_return true;
  }
  const std::vector<IC_Blob> pieces = piece_hashes(job.proposal, job.part);
  rollout::changes(job.canister);
  asking(job, status);
  auto installed = co_await made(
      job.step, IC_Management::install_chunked_code(
                    CandidTypePrincipal{job.on}, upgrade_mode(), pieces,
                    from_hex(job.wanted()),
                    upgrade_argument(job, rules::present().hold_seconds)));
  if (gone(run)) co_return false;
  answered(job, error_of(installed));
  co_return true;
}

// Sets the job aside once its deployment gave trouble for long enough, and
// pauses the queue. When people let it go on, the others do not wait for this
// one any more, and the manager tries it between them.
void set_aside(Job &job) {
  if (job.trouble_ns == 0) job.trouble_ns = now();
  if (job.aside != 0 ||
      now() - job.trouble_ns < soon(k_aside_seconds) * k_second_ns)
    return;
  job.aside = 1;
  const std::string what = job.canister + " is set aside, still trying";
  if (rules::paused().empty()) rules::halt(what);
  else database::log("", what);
}

// Until the next try of a deployment that gives trouble
int64_t patience(const Job &job, int64_t seconds) {
  return soon(job.aside != 0 ? 600 : seconds);
}

// When another part than the backend cannot go back, the backend stays new. It
// passed its check, so mail comes in, and only the last look ends the job.
// Replies false when it refuses none any more.
bool opened(Job &job) {
  if (job.held_until_ns <= now()) return false;
  rules::halt(job.on + " cannot go back: " + job.note);
  jobs::turn_to(job, jobs::k_backend, "finish");
  return true;
}

// A part runs again after a failure or for a restore, with this wasm: the one
// before it goes back too, or the job ends
void settled(Job &job, const std::string &present) {
  const bool upgrade = job.kind == jobs::k_upgrade;
  const bool undone = job.step == "undo_start";
  const bool old = present == job.old_sha256;
  // It runs what it ran before, so there is nothing to go back from
  if (upgrade && old && !job.snapshot.empty()) jobs::went_back(job);
  // When this one could not go back, the others stay as well
  const int64_t before = jobs::part_before(job, job.part, jobs::Among::Kept);
  if (before >= 0 && (undone || (upgrade && old))) {
    jobs::turn_to(job, before, "undo_stop");
    return;
  }
  if (upgrade && before >= 0 && opened(job)) return;
  // A release that people withdrew halfway is no failure
  const bool withdrawn =
      upgrade && !approved(job) &&
      (undone ? job.note == k_withdrawn : present != job.wanted());
  jobs::end(job, withdrawn ? "cancelled" : undone ? "restored" : "failed");
}

// Starts the canister: the new version, the restored one, or the one that a
// failure stopped. A deployment that is down is the worst outcome, so this
// one never gives up.
IC_Task<bool> start_it(Job job, IC_CanisterStatus status, uint64_t run) {
  if (status.status == IC_API::CanisterStatus::Running) {
    // An error on the way to what people asked for is over; the log has it
    if (job.kind == jobs::k_restore && job.step == "undo_start")
      job.note.clear();
    if (job.step == "start") jobs::go(job, "check");
    else settled(job, runs(status));
    co_return true;
  }
  // To start it twice does no harm, so this waits less for a lost answer
  if (job.asked_ns != 0) {
    if (now() - job.asked_ns < soon(30) * k_second_ns) {
      jobs::again(job, soon(10));
      co_return false;
    }
    ++job.tries;
  }
  if (job.tries == k_max_tries && job.aside == 0)
    rules::halt(job.on + " does not start, still trying: " + job.note);
  if (job.tries != 0) set_aside(job);
  const bool again = job.tries != 0;
  asking(job, status);
  auto result = co_await made(
      job.step, IC_Management::start_canister(CandidTypePrincipal{job.on}));
  if (gone(run)) co_return false;
  answered(job, error_of(result));
  if (!result && again) {
    jobs::again(job, patience(job, 60));
    co_return false;
  }
  co_return true;
}

// After the check of a part: the next one, or mail comes in
void checked(Job &job) {
  const int64_t next = jobs::part_after(job, job.part, jobs::Among::Changed);
  if (next >= 0) {
    jobs::turn_to(job, next, "stop");
    return;
  }
  // A backend that had the release already refuses no mail
  jobs::turn_to(job, jobs::k_backend,
                job.held_until_ns != 0 ? "finish" : "watch");
}

IC_Task<bool> check_webmail(Job job, uint64_t run) {
  const bool first = job.asked_ns == 0;
  if (first) job.asked_ns = now(); // since when it asks
  // The IC can be slow, so it has as long as a hold, but not longer than the
  // backend can still go back with it. It is asked at least once.
  int64_t until = job.asked_ns + hold_ns();
  if (job.held_until_ns != 0)
    until = std::min(until, job.held_until_ns - k_way_back_ns -
                                job.part * k_part_back_ns);
  if (job.tries >= k_max_tries || (!first && now() >= until)) {
    job.note = plain(subject(job) + " gives no answer: " + job.note);
    jobs::go(job, "undo_stop");
    co_return true;
  }
  const std::optional<Info> info = co_await ask_info(job, run);
  if (gone(run)) co_return false;
  if (!info) {
    jobs::again(job, soon(10));
    co_return false;
  }
  job.note = wrong(job, *info);
  if (job.note.empty()) checked(job);
  else jobs::go(job, "undo_stop");
  co_return true;
}

IC_Task<bool> check(Job job, uint64_t run) {
  if (job.asked_ns == 0) job.asked_ns = now(); // since when it asks
  // Until when there is time to go back before mail comes in
  const int64_t until =
      (job.held_until_ns != 0 ? job.held_until_ns : job.asked_ns + hold_ns()) -
      k_way_back_ns;
  const bool enough = job.tries >= k_max_tries || now() >= until;
  if (enough && job.held_until_ns != 0) {
    // Unless the last look had an answer: mailboxes that wait
    if (job.tries != 0 || !job.note.starts_with(k_still_wait))
      job.note = plain("the new version gives no answer any more: " + job.note);
    jobs::go(job, "undo_stop");
    co_return true;
  }
  if (enough) {
    // It never said that it refuses mail, so some may have come in
    job.note = plain("the new version gives no answer, so it stays as it is: " +
                     job.note);
    jobs::end(job, "failed");
    co_return false;
  }
  std::optional<Health> health = co_await ask_health(job, run);
  if (gone(run)) co_return false;
  if (!health) {
    jobs::again(job, soon(10));
    co_return false;
  }
  job.tries = 0;
  job.note = wrong(job, *health);
  if (!health->held_until_ns ||
      static_cast<int64_t>(*health->held_until_ns) <= now()) {
    job.note = plain("mail came in before the check was over" +
                     (job.note.empty() ? "" : ": " + job.note));
    jobs::end(job, "failed");
    co_return false;
  }
  // The first time only: a hold does not get longer, nor is it longer than
  // what the manager asked for
  if (job.held_until_ns == 0)
    job.held_until_ns = std::min(static_cast<int64_t>(*health->held_until_ns),
                                 now() + hold_ns());
  if (!job.note.empty()) {
    jobs::go(job, "undo_stop");
    co_return true;
  }
  if (health->waiting != 0) {
    // Also for the next look, when there is no more time then
    job.note = still_wait(*health);
    if (now() + 5 * k_second_ns < job.held_until_ns - k_way_back_ns) {
      jobs::again(job, 5);
      co_return false;
    }
    jobs::go(job, "undo_stop");
    co_return true;
  }
  checked(job);
  co_return true;
}

IC_Task<bool> load(Job job, IC_CanisterStatus status, uint64_t run) {
  // The version number counts the canister's changes. Of a refused load, or
  // when the old wasm ran already, neither says that it was loaded.
  if (job.asked_ns > 1 && static_cast<int64_t>(status.version) > job.asked_at &&
      runs(status) == job.old_sha256) {
    jobs::go(job, "undo_start");
    co_return true;
  }
  // Started since, by somebody else or by a call whose answer was lost
  if (status.status != IC_API::CanisterStatus::Stopped) {
    jobs::go(job, "undo_stop");
    co_return true;
  }
  const Next next = next_of(job);
  if (next == Next::Wait) {
    jobs::again(job, 20);
    co_return false;
  }
  if (job.kind == jobs::k_upgrade && runs(status) != job.wanted() &&
      runs(status) != job.old_sha256) {
    job.note = plain("somebody else installed another wasm: " + job.note);
    jobs::go(job, "reopen");
    co_return true;
  }
  if (next == Next::GiveUp && undone_enough(job)) {
    job.note = plain("the snapshot cannot be loaded: " + job.note);
    jobs::go(job, "reopen");
    co_return true;
  }
  rollout::goes_back(job.canister);
  asking(job, status);
  if (runs(status) == job.old_sha256) {
    job.asked_at = std::numeric_limits<int64_t>::max();
    jobs::save(job);
  }
  auto loaded = co_await made(
      job.step, IC_Management::load_canister_snapshot(
                    CandidTypePrincipal{job.on}, from_hex(job.snapshot)));
  if (gone(run)) co_return false;
  answered(job, error_of(loaded));
  if (loaded) {
    jobs::go(job, "undo_start");
    co_return true;
  }
  jobs::again(job, 10);
  co_return false;
}

IC_Task<bool> finish(Job job, uint64_t run) {
  go_on();
  auto finished = co_await IC_Call::bounded_wait(
      CandidTypePrincipal{job.canister}, "upgrade_finish");
  if (gone(run)) co_return false;
  if (!finished && ++job.tries < k_max_tries) {
    job.note = plain(job.step + ": " + finished.error().to_string());
    jobs::again(job, 10);
    co_return false;
  }
  // Without an answer the hold ends by itself, before the look is due
  const int64_t held = finished ? 0 : job.held_until_ns - now();
  job.note.clear();
  jobs::go(job, "watch");
  jobs::again(job, static_cast<int64_t>(rules::present().look_again_seconds) +
                       std::max<int64_t>(held, 0) / k_second_ns);
  co_return true; // the next deployment may not have to wait for the look
}

IC_Task<bool> watch(Job job, IC_CanisterStatus status, uint64_t run) {
  bool silent = false;
  if (job.tries < k_max_tries && job.part != jobs::k_backend) {
    const std::optional<Info> info = co_await ask_info(job, run);
    if (gone(run)) co_return false;
    if (!info) {
      jobs::again(job, soon(20));
      co_return false;
    }
    job.note = wrong(job, *info);
    job.tries = 0;
    jobs::save(job);
  } else if (job.tries < k_max_tries) {
    std::optional<Health> health = co_await ask_health(job, run);
    if (gone(run)) co_return false;
    if (!health) {
      jobs::again(job, soon(20));
      co_return false;
    }
    job.note = wrong(job, *health);
    // The backend looks at its databases only once all of them are converted
    if (job.note.empty() && health->waiting != 0) {
      job.note = still_wait(*health);
      if (job.asked_ns == 0) job.asked_ns = now(); // since when it waits
      job.tries = 0;
      // As long as it has during an upgrade
      const auto most = static_cast<int64_t>(rules::present().hold_seconds);
      if (now() - job.asked_ns < soon(most) * k_second_ns) {
        jobs::again(job, soon(20));
        co_return false;
      }
    }
    job.tries = 0;
    jobs::save(job);
  } else {
    job.note = plain(subject(job) + " gives no answer: " + job.note);
    silent = true;
  }
  if (job.note.empty() && runs(status) != job.wanted())
    job.note = subject(job) + " runs another wasm by now";
  // The store costs the deployment cycles; what is left in it does no harm
  auto cleared = co_await made(
      job.step, IC_Management::clear_chunk_store(CandidTypePrincipal{job.on}));
  if (gone(run)) co_return false;
  (void)cleared;
  const bool well = job.note.empty();
  if (const int64_t next = jobs::part_after(job, job.part, jobs::Among::All);
      well && next >= 0) {
    jobs::turn_to(job, next, "watch");
    co_return true;
  }
  if (well) rollout::passes(job);
  if (well && rules::present().payer) {
    jobs::turn_to(job, jobs::k_backend, "own");
    co_return true;
  }
  // One that ran the release before the manager came, and that is too old for
  // the check, says nothing about the others: it does not pass, nor pause them
  const bool untouched = jobs::part_after(job, -1, jobs::Among::Changed) < 0;
  jobs::end(job, well ? "done" : silent && untouched ? "cancelled" : "failed");
  co_return true;
}

// The backend stays as it is, which is no fault of the release: that has passed
bool not_own(Job &job, const std::string &why) {
  database::log("", job.on +
                        " is no controller of itself, so it counts no "
                        "cycles: " +
                        plain(why));
  job.note.clear();
  jobs::end(job, "done");
  return true;
}

// The IC tells what a canister has used only to its controllers, and a backend
// with a payer goes by that. Where people control the backend too, they decide
// whether it gets this.
IC_Task<bool> own(Job job, IC_CanisterStatus status, uint64_t run) {
  const std::vector<std::string> only = {g_self};
  if (status.settings.controllers != only) {
    job.note.clear();
    jobs::end(job, "done");
    co_return true;
  }
  if (job.tries >= k_max_tries) co_return not_own(job, job.note);
  // Counted before the call, as a trap undoes what follows it
  ++job.tries;
  jobs::save(job);
  IC_CanisterSettings settings;
  settings.controllers = {g_self, job.on};
  auto given = co_await made(
      job.step, IC_Management::update_settings(CandidTypePrincipal{job.on},
                                               std::move(settings)));
  if (gone(run)) co_return false;
  if (given) co_return true; // the next look at the facts goes on
  job.note = plain(given.error().to_string());
  jobs::again(job, soon(30));
  co_return false;
}

IC_Task<bool> look_back(Job job, uint64_t run) {
  auto snapshots = co_await made(
      job.step,
      IC_Management::list_canister_snapshots(CandidTypePrincipal{job.on}));
  if (gone(run)) co_return false;
  if (!snapshots) {
    retry(job, snapshots.error());
    co_return false;
  }
  if (!has(*snapshots, job.snapshot)) {
    job.note = "the snapshot is gone";
    jobs::end(job, "failed");
    co_return false;
  }
  job.note.clear();
  // Each of them, before the first one is stopped
  if (const int64_t next = jobs::part_after(job, job.part, jobs::Among::All);
      next >= 0) {
    jobs::turn_to(job, next, "look_back");
    co_return true;
  }
  // An upgrade can be undone before its last look
  jobs::end_watch(job.canister);
  jobs::go(job, "undo_stop"); // from the last part on
  co_return true;
}

// A part has its other controllers: the one before it is next
void given(Job &job) {
  const int64_t before = jobs::part_before(job, job.part, jobs::Among::All);
  if (before >= 0) jobs::turn_to(job, before, "hand_back");
  else jobs::handed_back(job);
}

IC_Task<bool> hand_back(Job job, IC_CanisterStatus status, uint64_t run) {
  const Next next = next_of(job);
  if (next == Next::Wait) {
    jobs::again(job, 20);
    co_return false;
  }
  if (next == Next::GiveUp && ++job.tries >= k_max_tries) {
    jobs::end(job, "failed");
    co_return false;
  }
  IC_CanisterSettings settings;
  settings.controllers.emplace();
  {
    Query row("SELECT principal FROM controllers WHERE proposal = ? "
              "ORDER BY principal",
              job.proposal);
    while (row.next())
      settings.controllers->push_back(row.text(0));
  }
  // As it was before the manager lowered it, unless somebody else set another
  // one. With its snapshots, it may not have the cycles for that: it would
  // freeze.
  if (const auto reserve = static_cast<__uint128_t>(jobs::reserve_of(job.on));
      reserve != 0 && status.settings.freezing_threshold == k_low_reserve) {
    if (status.cycles >
        status.idle_cycles_burned_per_day * reserve / 86'400 + k_trillion)
      settings.freezing_threshold = reserve;
    else
      database::log("", job.on + " keeps a reserve of 30 days, as it has "
                                 "too few cycles for its own");
  }
  job.asked_ns = now();
  jobs::save(job);
  auto updated = co_await made(
      job.step, IC_Management::update_settings(CandidTypePrincipal{job.on},
                                               std::move(settings)));
  if (gone(run)) co_return false;
  answered(job, error_of(updated));
  if (updated) {
    given(job);
    co_return true;
  }
  jobs::again(job, 10);
  co_return false;
}

bool called_off(Job &job) {
  job.note = k_withdrawn;
  jobs::end(job, "cancelled");
  return true;
}

// Why this is no canister that the creator made for the manager alone, and that
// nobody but the manager's own setup touched since, or empty when it is one
std::string not_new(const Job &job, const setups::Setup &setup,
                    const IC_CanisterInfo &info,
                    const IC_CanisterStatus &status) {
  if (rules::present().creator != setup.creator)
    return "the settings name another creator by now";
  if (number("SELECT count(*) FROM parts WHERE canister = ?", job.on) != 0)
    return "it is part of a deployment";
  if (info.recent_changes.empty() ||
      info.recent_changes.size() != info.total_num_changes)
    return "too much was done to it since it was made";
  const IC_Change &made = info.recent_changes.front();
  // Whatever an earlier attempt installed: no other change is the manager's
  if (!std::all_of(info.recent_changes.begin() + 1, info.recent_changes.end(),
                   [](const IC_Change &change) {
                     return change.details.kind ==
                                IC_ChangeDetails::Kind::CodeDeployment &&
                            change.origin.kind ==
                                IC_ChangeOrigin::Kind::FromCanister &&
                            change.origin.canister_id == g_self;
                   }))
    return "something was done to it since it was made";
  if (made.details.kind != IC_ChangeDetails::Kind::Creation ||
      made.origin.kind != IC_ChangeOrigin::Kind::FromCanister ||
      made.origin.canister_id != setup.creator)
    return "the creator did not make it";
  const std::vector<std::string> only = {g_self};
  if (made.details.controllers != only || info.controllers != only ||
      status.settings.controllers != only)
    return "the manager is not its only controller";
  const auto closed = [](const IC_Visibility &visibility) {
    return visibility.kind == IC_Visibility::Kind::Controllers;
  };
  if (!closed(status.settings.snapshot_visibility) ||
      !closed(status.settings.status_visibility) ||
      !closed(status.settings.log_visibility))
    return "others can read its snapshots, its status or its log";
  if (!status.settings.environment_variables.empty())
    return "it has environment variables";
  if (status.settings.freezing_threshold < texts::k_new_reserve ||
      status.settings.freezing_threshold > 4 * texts::k_new_reserve)
    return "its freezing threshold is not from 90 to 360 days";
  // Too tight a limit could let this pass and make a later release fail there,
  // which would pause the releases of all others
  if (status.settings.compute_allocation != 0 ||
      status.settings.memory_allocation != 0 ||
      status.settings.minimum_incoming_canister_call_cycles != 0 ||
      status.settings.reserved_cycles_limit < k_trillion ||
      (status.settings.wasm_memory_limit != 0 &&
       status.settings.wasm_memory_limit < k_least_memory))
    return "it has limits of its own";
  if (status.cycles < texts::k_new_cycles) return "it has too few cycles";
  return "";
}

// Asks for the canister's history, and replies whether it is a new one. When it
// is not, or cannot be asked, the job is dealt with already.
IC_Task<bool> is_new(Job &job, const setups::Setup &setup,
                     const IC_CanisterStatus &status, uint64_t run) {
  // Counted before the call, as a trap undoes what follows it
  if (++job.tries > k_max_tries) {
    given_up(job, "it cannot be set up: " + job.note);
    co_return false;
  }
  jobs::save(job);
  auto info = co_await made(
      "history",
      IC_Management::canister_info(CandidTypePrincipal{job.on}, k_max_changes));
  if (gone(run)) co_return false;
  --job.tries; // it only counts traps
  if (!info) {
    trouble(job, "its history: " + info.error().to_string());
    co_return false;
  }
  if (const std::string why = not_new(job, setup, *info, status);
      !why.empty()) {
    given_up(job, why);
    co_return false;
  }
  co_return true;
}

IC_Task<bool> vet(Job job, IC_CanisterStatus status, uint64_t run) {
  const setups::Setup setup = setups::of(job.of);
  const bool fresh = co_await is_new(job, setup, status, run);
  if (gone(run)) co_return false;
  if (!fresh) co_return true;
  job.note.clear();
  const int64_t next = jobs::part_after(job, job.part, jobs::Among::All);
  if (next >= 0) jobs::turn_to(job, next, "vet");
  else jobs::turn_to(job, jobs::k_backend, "send");
  co_return true;
}

// Why the program of an earlier attempt cannot be upgraded to this release, or
// empty. A canister without one is new.
std::string not_older(const Job &job, const IC_CanisterStatus &status) {
  if (!status.module_hash) return "";
  const std::string version = known_version(job, status);
  if (version.empty()) return "it runs a wasm that is no approved release";
  return newer(job, version);
}

// The first installation, or the upgrade of what an earlier attempt installed.
// Only the manager controls the canister, so it installed what runs there.
IC_Task<bool> first_install(Job job, IC_CanisterStatus status, uint64_t run) {
  if (runs(status) == job.wanted()) {
    job.note.clear();
    jobs::go(job, "try");
    co_return true;
  }
  if (next_of(job) == Next::Wait) {
    jobs::again(job, 20);
    co_return false;
  }
  if (job.asked_ns != 0) { // it had no effect, which would show by now
    job.asked_ns = 0;
    co_return trouble(job, job.note);
  }
  if (!approved(job)) co_return called_off(job);
  const setups::Setup setup = setups::of(job.of);
  const bool fresh = co_await is_new(job, setup, status, run);
  if (gone(run)) co_return false;
  if (!fresh) co_return true;
  if (!approved(job)) co_return called_off(job);
  if (const std::string why = not_older(job, status); !why.empty())
    co_return given_up(job, why);
  const std::vector<IC_Blob> pieces = piece_hashes(job.proposal, job.part);
  asking(job, status);
  // An upgrade keeps the settings of the first installation, but for a new
  // sending canister, and holds nothing: nobody uses it yet
  const bool first = !status.module_hash;
  auto installed =
      co_await made(job.step, IC_Management::install_chunked_code(
                                  CandidTypePrincipal{job.on},
                                  first ? first_mode() : upgrade_mode(), pieces,
                                  from_hex(job.wanted()),
                                  first ? setups::argument(setup, job.part)
                                        : upgrade_argument(job, 0)));
  if (gone(run)) co_return false;
  answered(job, error_of(installed));
  if (installed) co_return true;
  // The program itself refused what it was given, and would again. Not so an
  // upgrade, which it also refuses while one of its own calls is open.
  if (first && installed.error().kind == IC_CallError::Kind::CallRejected &&
      installed.error().reject_code == IC_RejectCode::CanisterError)
    co_return given_up(job, job.note);
  if (lost(installed.error())) { // the next look at the facts tells
    jobs::again(job, soon(20));
    co_return true;
  }
  job.asked_ns = 0;
  co_return trouble(job, job.note);
}

IC_Task<bool> try_it(Job job, uint64_t run) {
  if (job.tries >= k_max_tries)
    co_return given_up(job, "it gives no answer: " + job.note);
  bool answers = false;
  if (job.part == jobs::k_backend) {
    const std::optional<Health> health = co_await ask_health(job, run);
    if (gone(run)) co_return false;
    if (health) job.note = wrong(job, *health);
    answers = health.has_value();
  } else {
    const std::optional<Info> info = co_await ask_info(job, run);
    if (gone(run)) co_return false;
    if (info) job.note = wrong(job, *info);
    answers = info.has_value();
  }
  if (!answers) co_return trouble(job, job.note);
  if (!job.note.empty()) co_return given_up(job, job.note);
  // What is left in the store costs cycles, and does no harm
  auto cleared = co_await made(
      job.step, IC_Management::clear_chunk_store(CandidTypePrincipal{job.on}));
  if (gone(run)) co_return false;
  (void)cleared;
  if (const int64_t next = jobs::part_after(job, job.part, jobs::Among::All);
      next >= 0) {
    jobs::turn_to(job, next, "send");
    co_return true;
  }
  // From here on it is a deployment like the others, of the last group. An
  // upgrade to the same release follows, whose last look lets it pass, or one to
  // a newer release that is on its way.
  const setups::Setup setup = setups::of(job.of);
  // First, as a canister of a setup under way cannot be added
  jobs::end(job, "done");
  if (!rules::enroll({setup.backend, setup.webmail, setup.domain}))
    co_return given_up(job, "the deployment cannot be added");
  co_return true;
}

// Puts a deployment's own reserve back, and replies whether that is settled
IC_Task<bool> raise(jobs::Reserve reserve, uint64_t run) {
  // First, as a trap undoes what follows a call
  jobs::keep_reserve(reserve.canister, soon(3600));
  auto status = co_await made(
      "status",
      IC_Management::canister_status(CandidTypePrincipal{reserve.canister}));
  if (gone(run) || !status) co_return false;
  // Unless somebody else set another one meanwhile. Also when it freezes the
  // deployment: with so few cycles it would be frozen without the upgrade too,
  // and that protects its mail.
  if (status->settings.freezing_threshold == k_low_reserve) {
    auto raised = co_await made(
        "raise", set_threshold(reserve.canister,
                               static_cast<__uint128_t>(reserve.seconds)));
    if (gone(run) || !raised) co_return false;
    database::log("", reserve.canister + " has its reserve of " +
                          std::to_string(reserve.seconds) + " s again");
  }
  jobs::set_reserve(reserve.canister, 0);
  co_return true;
}

// What there is to do while no deployment is in hand
IC_Task<bool> tidy(uint64_t run) {
  if (const std::optional<jobs::Snapshot> old = jobs::old_snapshot())
    co_return co_await delete_snapshot(*old, run);
  // A command that lowered it and whose answer was lost has landed by then
  if (const std::optional<jobs::Reserve> reserve = jobs::lowered(g_grace_ns))
    co_return co_await raise(*reserve, run);
  co_return false;
}

// Does the next thing there is to do, and replies whether to go on at once
IC_Task<bool> step(uint64_t run) {
  std::optional<Job> found = jobs::next();
  if (!found || jobs::waits(*found)) co_return co_await tidy(run);
  Job job = *found;
  if (job.id == 0) {
    job = jobs::add(job);
    rollout::begins(job.canister);
  }
  if (job.next_ns > now()) co_return false;
  if (job.step == "queued") jobs::begin(job);
#ifdef MANAGER_TEST_HOOKS
  g_in_hand = job.on;
#endif

  auto status = co_await made(
      "status", IC_Management::canister_status(CandidTypePrincipal{job.on}));
  if (gone(run)) co_return false;
  // With a public status, that alone does not say who controls it
  const bool dismissed =
      status ? !contains_text(status->settings.controllers, g_self)
             : not_ours(status.error());
  if (job.kind == jobs::k_setup && dismissed)
    co_return given_up(job, status
                                ? "the manager is no controller of it"
                                : "its status: " + status.error().to_string());
  if (job.kind == jobs::k_setup && !status)
    co_return trouble(job, "its status: " + status.error().to_string());
  if (!status || dismissed) {
    // A hand-back whose answer was lost took effect
    if (job.step == "hand_back" && dismissed && job.asked_ns > 1) {
      given(job);
      co_return true;
    }
    const std::string why =
        "its status: " + (status ? "the manager is no controller of it"
                                 : status.error().to_string());
    if (job.unseen == 0) blame(job, why);
    const bool untouched = before_stop(job) || job.step == "look_back" ||
                           job.step == "hand_back" || job.step == "watch" ||
                           job.step == "own";
    if (++job.unseen >= k_max_tries && (untouched || dismissed)) {
      if (job.step == "own" && !dismissed) co_return not_own(job, why);
      // A webmail that is not the manager's any more cannot keep the backend
      // from being handed back
      if (job.step == "hand_back" && dismissed && job.part != jobs::k_backend) {
        database::log("", job.on + " is not handed back: " + plain(why));
        job.unseen = 0;
        jobs::left_out(job);
        given(job);
        co_return true;
      }
      if (!job.note.starts_with("its status: "))
        job.note = plain(why + "; " + job.note);
      if (dismissed)
        rollout::leave(job.canister,
                       "the manager is no controller of " + subject(job));
      // The parts before it do as this one did: they go back when it has the
      // old version, and else stay. A public status tells which it has. Else,
      // without the answer to an install or a load, that is not known, and
      // going back is the safer guess.
      const int64_t before =
          jobs::part_before(job, job.part, jobs::Among::Kept);
      const bool changed =
          status ? runs(*status) != job.old_sha256
                 : job.step == "start" || job.step == "check" ||
                       job.step == "undo_stop" ||
                       (job.step == "undo_load" && job.asked_ns <= 1);
      job.unseen = 0;
      if (job.kind != jobs::k_upgrade || untouched || before < 0)
        jobs::end(job, "failed");
      else if (!changed) jobs::turn_to(job, before, "undo_stop");
      else if (!opened(job)) jobs::end(job, "failed");
      co_return true;
    }
    // It may be down, so the manager goes on trying
    if (job.unseen == k_max_tries && job.aside == 0)
      rules::halt(job.on + " cannot be reached, still trying: " + plain(why));
    if (job.unseen >= k_max_tries) set_aside(job);
    else if (job.trouble_ns == 0) job.trouble_ns = now();
    jobs::again(job, patience(job, 30));
    co_return false;
  }
  if (job.unseen != 0) {
    job.unseen = 0;
    // Not when its start failed before that: only a start ends that trouble
    const bool starting =
        job.step == "start" || job.step == "undo_start" || job.step == "reopen";
    if (!starting || job.tries == 0) job.trouble_ns = job.aside = 0;
    jobs::save(job);
  }
  // After the status, as a release can be withdrawn while that is under way
  if (before_stop(job) && !approved(job)) {
    job.note = k_withdrawn;
    jobs::end(job, "cancelled");
    co_return true;
  }
  if (job.step == "vet") co_return co_await vet(job, *status, run);
  if (job.step == "found") co_return co_await first_install(job, *status, run);
  if (job.step == "try") co_return co_await try_it(job, run);
  if (job.step == "look") co_return co_await look(job, *status, run);
  if (job.step == "reserve") co_return co_await reserve(job, *status, run);
  // What an earlier attempt installed needs no wasm: found leaves it
  if (job.step == "send" && job.kind == jobs::k_setup &&
      runs(*status) == job.wanted()) {
    jobs::go(job, "found");
    co_return true;
  }
  if (job.step == "send") co_return co_await send(job, run);
  if (job.step == "stop" || job.step == "undo_stop")
    co_return co_await stop(job, *status, run);
  if (job.step == "snapshot") co_return co_await snapshot(job, *status, run);
  if (job.step == "install") co_return co_await install(job, *status, run);
  if (job.step == "check" && job.part != jobs::k_backend)
    co_return co_await check_webmail(job, run);
  if (job.step == "check") co_return co_await check(job, run);
  if (job.step == "finish") co_return co_await finish(job, run);
  if (job.step == "watch") co_return co_await watch(job, *status, run);
  if (job.step == "own") co_return co_await own(job, *status, run);
  if (job.step == "look_back") co_return co_await look_back(job, run);
  if (job.step == "undo_load") co_return co_await load(job, *status, run);
  if (job.step == "hand_back") co_return co_await hand_back(job, *status, run);
  co_return co_await start_it(job, *status, run); // start, undo_start, reopen
}

IC_Async work() {
  IC_API ic_api(CanisterGlobalTimer{std::string(__func__)}, false);
#ifdef MANAGER_TEST_HOOKS
  if (injected("timer", "trap")) IC_API::trap("injected by a test");
#endif
  rules::settle();
  if (g_run_until <= now()) {
    const uint64_t run = ++g_run;
    bool more = true;
    while (more && !gone(run)) {
      go_on();
      g_own_cycles = ic_api.get_canister_liquid_cycle_balance();
      more = co_await step(run);
    }
    if (!gone(run)) {
      g_run_until = 0;
      // The step may have set when to look again
      const std::optional<Job> job = jobs::next();
      if (job && job->next_ns > now()) {
        // In the place of an earlier run's, or one would add up each minute
        IC_API::cancel_timer(g_again_id);
        g_again_id = IC_API::set_timer(
            static_cast<uint64_t>(job->next_ns - now()), on_timer);
      }
    }
  }
}

} // namespace

namespace steps {

void start(const std::string &self) {
  g_self = self;
  IC_API::set_timer_recurring(k_every_ns, on_timer);
}

void wake() { IC_API::set_timer(0, on_timer); }

bool can_pay(__uint128_t own_cycles) { return own_cycles >= k_own_cycles; }

} // namespace steps

namespace {

// The backend itself refuses it once it has had an admin or has a mailbox
IC_Async new_link_async() {
  IC_API ic_api(CanisterUpdate{"new_link"}, false);
  rules::settle();
  const std::string who = ic_api.get_caller().get_text();
  if (rules::present().creator != who) IC_API::trap("the creator only");
  uint64_t number_of = 0;
  std::vector<uint8_t> claim_hash;
  CandidArgs args;
  args.append(CandidTypeNat64{&number_of});
  args.append(CandidTypeVecNat8{&claim_hash});
  ic_api.from_wire(args);
  if (number_of > static_cast<uint64_t>(INT64_MAX))
    IC_API::trap("the number is too large");
  const std::string wrong_hash = texts::wrong_hash(claim_hash);
  database::require(wrong_hash.empty(), wrong_hash);
  const std::string canister =
      setups::backend_of(who, static_cast<int64_t>(number_of));
  IC_CallResult<IC_CallReply> reply =
      co_await IC_Call::bounded_wait(CandidTypePrincipal{canister},
                                     "claim_renew")
          .with_arg(CandidTypeVecNat8{claim_hash});
  if (!reply)
    IC_API::trap("try again later: " + plain(reply.error().to_string()));
  bool opened = false;
  reply->decode(CandidTypeBool{&opened});
  if (opened) database::log(who, "gave " + canister + " a new first link");
  ic_api.to_wire(CandidTypeBool{opened});
}

} // namespace

void new_link() { new_link_async(); }

#ifdef MANAGER_TEST_HOOKS
// What becomes of the next commands of this step, or of this step on one
// canister ("start <its id>"), a word for each: refuse,
// deny (refused, but its effect is there), crash (the canister trapped), vanish (no answer, no effect), lose
// (no answer, but its effect), ok (nothing), late (the run's time is over before it) or trap
// (after its answer); and how long the manager waits for an effect and for a
// run, in seconds. The step "timer" can only trap: at the start of a run. An
// empty step takes everything back.
void dev_fail() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  if (!rules::is_approver(ic_api.get_caller().get_text()))
    IC_API::trap("approvers only");
  uint64_t grace = 0;
  uint64_t run = 0;
  std::string step;
  std::string how;
  CandidArgs args;
  args.append(CandidTypeText{&step});
  args.append(CandidTypeText{&how});
  args.append(CandidTypeNat64{&grace});
  args.append(CandidTypeNat64{&run});
  ic_api.from_wire(args);
  if (step.empty()) g_fail.clear();
  else g_fail[step] = how;
  g_grace_ns = static_cast<int64_t>(grace) * k_second_ns;
  g_run_ns = static_cast<int64_t>(run) * k_second_ns;
  ic_api.to_wire();
}
#endif
