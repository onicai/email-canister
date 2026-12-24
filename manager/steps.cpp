// One upgrade, step by step. Each step first asks the IC how the canister is,
// and goes by that: a call's answer can be lost, and the manager can be
// upgraded between the call and its answer. So a command is only repeated or
// given up when the facts say that it did not happen.
//
//   look, send        the deployment still runs, nothing was touched
//   stop, snapshot    a failure starts the same version again (reopen)
//   install           upgraded with a hold: it refuses mail for a while
//   start, check      the new version runs, and still refuses mail
//   undo_stop, undo_load, undo_start
//                     back to the snapshot, only while no mail can have come in
//   finish, watch     mail comes in: from here on, only people can undo it

#include "steps.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <sstream>
#include <vector>

#include "api.h"
#include "candid_serialize.h"
#include "database.h"
#include "ic_api.h"
#include "ic_async.h"
#include "ic_management.h"
#include "jobs.h"
#include "rules.h"
#include "sha256.h"

using database::k_second_ns;
using database::now;
using database::number;
using database::Query;
using jobs::Job;

namespace {

const uint64_t k_every_ns = 60'000'000'000;

// A call without an answer can still take effect: for so long, the manager
// waits for that instead of deciding that it did not
int64_t g_grace_ns = 600 * k_second_ns;
// A run without a sign of life for so long has trapped. No call takes longer:
// the IC answers a bounded one within 5 minutes.
int64_t g_run_ns = 400 * k_second_ns;

// Mail can only be lost by a restore if it came in after the snapshot. The
// clocks of two subnets differ by seconds, so 2 minutes is far on the safe side.
const int64_t k_margin_ns = 120 * k_second_ns;
// What it leaves for stopping the canister before that
const int64_t k_stopping_ns = 120 * k_second_ns;

const int64_t k_max_tries = 5;
// Of a step back to the snapshot, 10 seconds apart: after a big install, the IC
// refuses a load for a while. One whose answer is lost waits longer and counts
// for more.
const int64_t k_max_undo_tries = 120;
const int64_t k_lost_undo = 30;
const size_t k_max_snapshots = 10; // the IC's, for one canister
const uint64_t k_health_seconds = 60;
const __uint128_t k_trillion = 1'000'000'000'000;
// For the upgrade in hand to end in any case. The freezing threshold in the
// manager's own settings is the reserve below it.
const __uint128_t k_own_cycles = k_trillion / 2;

std::string g_self;
uint64_t g_timer_id = 0;
uint64_t g_run = 0;      // the present run: one before it stops where it is
int64_t g_run_until = 0; // when it counts as trapped, 0 without one

// The manager's cycles above its own reserve, when the present step began
__uint128_t g_own_cycles = 0;

bool gone(uint64_t run) { return run != g_run; }

// Gives the present run its time again: a step can make several slow calls
void go_on() { g_run_until = now() + g_run_ns; }

// For the log and the pages, whatever another canister said
std::string plain(const std::string &text) {
  std::string out;
  for (const char c : text.substr(0, 300))
    out += c >= ' ' && c <= '~' ? c : '?';
  return out;
}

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

// Whether the call may still take effect: every other error says it did not
bool lost(const IC_CallError &error) {
  return error.kind == IC_CallError::Kind::CallRejected &&
         error.reject_code == IC_RejectCode::SysUnknown;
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
  return std::min(seconds, g_grace_ns / k_second_ns);
}

void on_timer() {
  // A trap in a timer's own callback would stop every timer of the canister
  // for good, so the work is a call to itself. The timer goes on whatever
  // becomes of that call.
  IC_CallResult<void> sent =
      IC_Call::bounded_wait(CandidTypePrincipal{g_self}, "work").oneway();
  (void)sent; // the next one makes up for it
}

#ifdef MANAGER_TEST_HOOKS
// What a test made of the next command of a step
std::string g_fail_step;
std::string g_fail_how;

bool injected(const std::string &step, const char *how) {
  if (step != g_fail_step || !g_fail_how.starts_with(how)) return false;
  const size_t next = g_fail_how.find(' '); // what the command after it does
  g_fail_how = next == std::string::npos ? "" : g_fail_how.substr(next + 1);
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
  if (injected(step, "refuse"))
    co_return injected_error(IC_RejectCode::CanisterReject);
  if (injected(step, "vanish"))
    co_return injected_error(IC_RejectCode::SysUnknown);
  if (injected(step, "late")) {
    // As if the calls before took all the time of this run
    g_run_until = 0;
    on_timer();
  }
#endif
  if (step != "health") go_on(); // that one has less
  IC_CallResult<T> result = co_await std::move(call);
#ifdef MANAGER_TEST_HOOKS
  if (injected(step, "trap")) {
    // The trap also undoes that this was used, so it goes on until a test sets
    // another one or upgrades the manager
    IC_API::trap("injected by a test");
  }
  if (injected(step, "lose"))
    co_return injected_error(IC_RejectCode::SysUnknown);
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

// Of the release's pieces, as the deployment's store names them
std::vector<IC_Blob> piece_hashes(int64_t release) {
  std::vector<IC_Blob> hashes;
  Query piece("SELECT data FROM release_pieces WHERE proposal = ? "
              "ORDER BY number",
              release);
  while (piece.next()) {
    const std::vector<uint8_t> data = piece.blob(0);
    const auto hash = sha256(data.data(), data.size());
    hashes.emplace_back(hash.begin(), hash.end());
  }
  return hashes;
}

// The post_upgrade argument that makes a deployment refuse mail for a while
IC_Blob hold_argument() {
  CandidTypeRecord hold;
  hold.append("hold_seconds", CandidTypeNat64{rules::present().hold_seconds});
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

// X.Y.Z as one number, each part below 10,000
int64_t order_of(const std::string &version) {
  int64_t order = 0;
  std::stringstream parts(version);
  for (std::string part; std::getline(parts, part, '.');)
    order = order * 10'000 + std::stoll(part);
  return order;
}

// Why this deployment is not upgraded now, or empty
std::string unfit(const Job &job, const IC_CanisterStatus &status) {
  const std::string present = runs(status);
  if (present == job.sha256) return "it runs this release already";
  Query known("SELECT version FROM known WHERE sha256 = ?", present);
  if (!known.next())
    return "it runs a wasm that is no approved release: " + present;
  if (order_of(known.text(0)) >= order_of(job.version))
    return "it runs " + known.text(0) + ", which is not older";
  if (status.status != IC_API::CanisterStatus::Running)
    return "it is not running";
  if (status.settings.snapshot_visibility.kind !=
      IC_Visibility::Kind::Controllers)
    return "others than its controllers can read its snapshots, and so its "
           "mail";
  // A snapshot can double what the canister pays for its memory
  const __uint128_t frozen =
      status.idle_cycles_burned_per_day * status.freezing_threshold / 86'400;
  if (status.cycles < 2 * frozen + k_trillion) return "it has too few cycles";
  if (g_own_cycles < k_own_cycles)
    return "the manager has too few cycles itself";
  return "";
}

// Puts on record what went wrong. While a failure is being undone, that failure
// is what people need to read, so it stays and the log gets the rest.
void blame(Job &job, const std::string &why) {
  const bool undoing = job.step.starts_with("undo_") || job.step == "reopen";
  if (undoing && !job.note.empty())
    database::log("", job.canister + ": " + plain(why));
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
  if (!approved(job)) return "the release was withdrawn";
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

// Asks the deployment how it is. Nothing when it gives no answer; an answer
// that is no health record traps, and the next run tries again.
IC_Task<std::optional<Health>> ask_health(Job &job, uint64_t run) {
  // Counted before the call, as a trap undoes what follows it
  ++job.tries;
  jobs::save(job);
  // So that a trap costs less of the time for which mail is refused
  g_run_until = now() + std::min<int64_t>(g_run_ns, 90 * k_second_ns);
  IC_CallResult<IC_CallReply> reply =
      co_await made("health", health_call(job.canister));
  if (gone(run)) co_return std::nullopt;
  if (!reply) {
    // The IC says so, not the version: the check has a limit of its own
    if (job.step == "check" && !refused(reply.error())) --job.tries;
    job.note = plain(job.step + ": " + reply.error().to_string());
    jobs::save(job);
    co_return std::nullopt;
  }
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

// The steps of a job. Each replies whether to go on at once.

IC_Task<bool> look(Job job, IC_CanisterStatus status, uint64_t run) {
  if (job.note = unfit(job, status); !job.note.empty()) {
    jobs::end(job, "failed");
    co_return false;
  }
  const CandidTypePrincipal canister{job.canister};
  auto snapshots =
      co_await made(job.step, IC_Management::list_canister_snapshots(canister));
  if (gone(run)) co_return false;
  if (snapshots && snapshots->size() >= k_max_snapshots) {
    job.note = "it has no room for a snapshot: delete one";
    jobs::end(job, "failed");
    co_return false;
  }
  // The store holds 100 pieces, of whatever was sent before
  std::optional<IC_CallError> error = error_of(snapshots);
  if (!error) {
    error = error_of(
        co_await made(job.step, IC_Management::clear_chunk_store(canister)));
    if (gone(run)) co_return false;
  }
  if (error) {
    retry(job, *error);
    co_return false;
  }
  job.old_sha256 = runs(status);
  jobs::go(job, "send");
  co_return true;
}

IC_Task<bool> send(Job job, uint64_t run) {
  IC_Blob piece;
  {
    Query row("SELECT data FROM release_pieces WHERE proposal = ? AND "
              "number = ?",
              job.proposal, job.sent);
    if (!row.next()) { // all of them are there
      jobs::go(job, "stop");
      co_return true;
    }
    piece = row.blob(0);
  }
  auto sent = co_await made(
      job.step, IC_Management::upload_chunk(CandidTypePrincipal{job.canister},
                                            std::move(piece)));
  if (gone(run)) co_return false;
  if (sent) {
    ++job.sent;
    job.tries = 0;
    jobs::save(job);
    co_return true;
  }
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
                        now() >= job.held_until_ns - k_margin_ns;
  if (too_late) {
    job.note = plain("too late to restore by itself: " + job.note);
    jobs::go(job, "reopen");
    co_return true;
  }
  if (undo && job.kind == jobs::k_upgrade && runs(status) != job.sha256) {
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
  auto result = co_await made(job.step, IC_Management::stop_canister(
                                            CandidTypePrincipal{job.canister}));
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
  const CandidTypePrincipal canister{job.canister};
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
  if (runs(status) == job.sha256) {
    jobs::go(job, "start");
    co_return true;
  }
  if (const auto reply = not_now(job, 20)) co_return *reply;
  if (job.note = barred(job, status); !job.note.empty()) {
    jobs::go(job, "reopen");
    co_return true;
  }
  const std::vector<IC_Blob> pieces = piece_hashes(job.proposal);
  asking(job, status);
  auto installed = co_await made(
      job.step, IC_Management::install_chunked_code(
                    CandidTypePrincipal{job.canister}, upgrade_mode(), pieces,
                    from_hex(job.sha256), hold_argument()));
  if (gone(run)) co_return false;
  answered(job, error_of(installed));
  co_return true;
}

// Starts the canister: the new version, the restored one, or the one that a
// failure stopped. A deployment that is down is the worst outcome, so this
// one never gives up.
IC_Task<bool> start_it(Job job, IC_CanisterStatus status, uint64_t run) {
  if (status.status == IC_API::CanisterStatus::Running) {
    // An error on the way to what people asked for is over; the log has it
    if (job.kind == jobs::k_restore && job.step == "undo_start")
      job.note.clear();
    // A release that people withdrew halfway is no failure
    const bool withdrawn = job.kind == jobs::k_upgrade && !approved(job) &&
                           runs(status) != job.sha256;
    if (job.step == "start") jobs::go(job, "check");
    else if (job.step == "undo_start") jobs::end(job, "restored");
    else jobs::end(job, withdrawn ? "cancelled" : "failed");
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
  if (job.tries == k_max_tries)
    rules::halt(job.canister + " does not start, still trying: " + job.note);
  const bool again = job.tries != 0;
  asking(job, status);
  auto result = co_await made(job.step, IC_Management::start_canister(
                                            CandidTypePrincipal{job.canister}));
  if (gone(run)) co_return false;
  answered(job, error_of(result));
  if (!result && again) {
    jobs::again(job, 60);
    co_return false;
  }
  co_return true;
}

IC_Task<bool> check(Job job, uint64_t run) {
  if (job.asked_ns == 0) job.asked_ns = now(); // since when it asks
  // Until when there is time to go back before mail comes in
  const int64_t until =
      (job.held_until_ns != 0
           ? job.held_until_ns
           : job.asked_ns +
                 static_cast<int64_t>(rules::present().hold_seconds) *
                     k_second_ns) -
      k_margin_ns - k_stopping_ns;
  const bool enough = job.tries >= k_max_tries || now() >= until;
  if (enough && job.held_until_ns != 0) {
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
    job.held_until_ns =
        std::min(static_cast<int64_t>(*health->held_until_ns),
                 now() + static_cast<int64_t>(rules::present().hold_seconds) *
                             k_second_ns);
  if (!job.note.empty()) {
    jobs::go(job, "undo_stop");
    co_return true;
  }
  if (health->waiting != 0) {
    // When there is no more time, the next look at `until` would only say that
    // it gives no answer
    if (now() + 5 * k_second_ns <
        job.held_until_ns - k_margin_ns - k_stopping_ns) {
      jobs::again(job, 5);
      co_return false;
    }
    job.note = "mailboxes that still wait for their conversion: " +
               std::to_string(health->waiting);
    jobs::go(job, "undo_stop");
    co_return true;
  }
  jobs::go(job, "finish");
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
  if (job.kind == jobs::k_upgrade && runs(status) != job.sha256 &&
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
  asking(job, status);
  if (runs(status) == job.old_sha256) {
    job.asked_at = std::numeric_limits<int64_t>::max();
    jobs::save(job);
  }
  auto loaded = co_await made(
      job.step, IC_Management::load_canister_snapshot(
                    CandidTypePrincipal{job.canister}, from_hex(job.snapshot)));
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
  co_return false;
}

IC_Task<bool> watch(Job job, IC_CanisterStatus status, uint64_t run) {
  if (job.tries < k_max_tries) {
    std::optional<Health> health = co_await ask_health(job, run);
    if (gone(run)) co_return false;
    if (!health) {
      jobs::again(job, 20);
      co_return false;
    }
    job.note = wrong(job, *health);
    job.tries = 0;
    jobs::save(job);
  } else {
    job.note = plain("it gives no answer: " + job.note);
  }
  if (job.note.empty() && !runs(status).empty() && runs(status) != job.sha256)
    job.note = "it runs another wasm by now";
  // The store costs the deployment cycles; what is left in it does no harm
  auto cleared = co_await made(
      job.step,
      IC_Management::clear_chunk_store(CandidTypePrincipal{job.canister}));
  if (gone(run)) co_return false;
  (void)cleared;
  jobs::end(job, job.note.empty() ? "done" : "failed");
  co_return true;
}

IC_Task<bool> look_back(Job job, uint64_t run) {
  auto snapshots =
      co_await made(job.step, IC_Management::list_canister_snapshots(
                                  CandidTypePrincipal{job.canister}));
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
  // An upgrade can be undone before its last look
  jobs::end_watch(job.canister);
  job.note.clear();
  jobs::go(job, "undo_stop");
  co_return true;
}

IC_Task<bool> hand_back(Job job, uint64_t run) {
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
  job.asked_ns = now();
  jobs::save(job);
  auto updated = co_await made(
      job.step, IC_Management::update_settings(
                    CandidTypePrincipal{job.canister}, std::move(settings)));
  if (gone(run)) co_return false;
  answered(job, error_of(updated));
  if (updated) {
    jobs::handed_back(job);
    co_return true;
  }
  jobs::again(job, 10);
  co_return false;
}

IC_Task<bool> delete_snapshot(jobs::Snapshot old, uint64_t run) {
  const CandidTypePrincipal canister{old.canister};
  auto deleted = co_await made(
      "delete",
      IC_Management::delete_canister_snapshot(canister, from_hex(old.id)));
  if (gone(run)) co_return false;
  if (deleted) {
    jobs::snapshot_deleted(old.job);
    co_return true;
  }
  // Another controller may have deleted it
  auto snapshots =
      co_await made("delete", IC_Management::list_canister_snapshots(canister));
  if (gone(run)) co_return false;
  const bool there = !snapshots || has(*snapshots, old.id);
  if (there) jobs::keep_snapshot(old.job, 86'400);
  else jobs::snapshot_deleted(old.job);
  co_return !there;
}

// Does the next thing there is to do, and replies whether to go on at once
IC_Task<bool> step(uint64_t run) {
  std::optional<Job> found = jobs::next();
  if (!found) {
    std::optional<jobs::Snapshot> old = jobs::old_snapshot();
    if (!old) co_return false;
    co_return co_await delete_snapshot(*old, run);
  }
  Job job = *found;
  if (job.next_ns > now()) co_return false;
  if (job.step == "queued") {
    jobs::go(job, job.kind == jobs::k_upgrade   ? "look"
                  : job.kind == jobs::k_restore ? "look_back"
                                                : "hand_back");
  }

  auto status = co_await made("status", IC_Management::canister_status(
                                            CandidTypePrincipal{job.canister}));
  if (gone(run)) co_return false;
  // With a public status, that alone does not say who controls it
  const bool dismissed =
      status ? !contains_text(status->settings.controllers, g_self)
             : not_ours(status.error());
  if (!status || dismissed) {
    // A hand-back whose answer was lost took effect
    if (job.step == "hand_back" && job.asked_ns > 1 && dismissed) {
      jobs::handed_back(job);
      co_return true;
    }
    const std::string why =
        "its status: " + (status ? "the manager is no controller of it"
                                 : status.error().to_string());
    if (job.unseen == 0) blame(job, why);
    const bool untouched = job.step == "look" || job.step == "look_back" ||
                           job.step == "send" || job.step == "hand_back" ||
                           job.step == "watch";
    if (++job.unseen >= k_max_tries && (untouched || dismissed)) {
      if (!job.note.starts_with("its status: "))
        job.note = plain(why + "; " + job.note);
      jobs::end(job, "failed");
      co_return true;
    }
    // It may be down, so the manager goes on trying
    if (job.unseen == k_max_tries)
      rules::halt(job.canister +
                  " cannot be reached, still trying: " + plain(why));
    jobs::again(job, soon(30));
    co_return false;
  }
  if (job.unseen != 0) {
    job.unseen = 0;
    jobs::save(job);
  }
  // After the status, as a release can be withdrawn while that is under way
  if ((job.step == "look" || job.step == "send") && !approved(job)) {
    job.note = "the release was withdrawn";
    jobs::end(job, "cancelled");
    co_return true;
  }

  if (job.step == "look") co_return co_await look(job, *status, run);
  if (job.step == "send") co_return co_await send(job, run);
  if (job.step == "stop" || job.step == "undo_stop")
    co_return co_await stop(job, *status, run);
  if (job.step == "snapshot") co_return co_await snapshot(job, *status, run);
  if (job.step == "install") co_return co_await install(job, *status, run);
  if (job.step == "check") co_return co_await check(job, run);
  if (job.step == "finish") co_return co_await finish(job, run);
  if (job.step == "watch") co_return co_await watch(job, *status, run);
  if (job.step == "look_back") co_return co_await look_back(job, run);
  if (job.step == "undo_load") co_return co_await load(job, *status, run);
  if (job.step == "hand_back") co_return co_await hand_back(job, run);
  co_return co_await start_it(job, *status, run); // start, undo_start, reopen
}

IC_Async work_async() {
  IC_API ic_api(CanisterUpdate{"work"}, false);
  if (ic_api.get_caller().get_text() != g_self)
    IC_API::trap("only this canister can call this method");
  ic_api.from_wire();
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
      if (job && job->next_ns > now())
        IC_API::set_timer(static_cast<uint64_t>(job->next_ns - now()),
                          on_timer);
    }
  }
  ic_api.to_wire();
}

} // namespace

namespace steps {

void start(const std::string &self) {
  g_self = self;
  g_timer_id = IC_API::set_timer_recurring(k_every_ns, on_timer);
}

void wake() {
  IC_API::cancel_timer(g_timer_id);
  start(g_self);
  on_timer();
}

} // namespace steps

void work() { work_async(); }

#ifdef MANAGER_TEST_HOOKS
// What becomes of the next commands of this step, a word for each: refuse,
// deny (refused, but its effect is there), vanish (no answer, no effect), lose
// (no answer, but its effect), late (the run's time is over before it) or trap
// (after its answer); and how long the manager waits for an effect and for a
// run, in seconds
void dev_fail() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  if (!rules::is_approver(ic_api.get_caller().get_text()))
    IC_API::trap("approvers only");
  uint64_t grace = 0;
  uint64_t run = 0;
  CandidArgs args;
  args.append(CandidTypeText{&g_fail_step});
  args.append(CandidTypeText{&g_fail_how});
  args.append(CandidTypeNat64{&grace});
  args.append(CandidTypeNat64{&run});
  ic_api.from_wire(args);
  g_grace_ns = static_cast<int64_t>(grace) * k_second_ns;
  g_run_ns = static_cast<int64_t>(run) * k_second_ns;
  ic_api.to_wire();
}
#endif
