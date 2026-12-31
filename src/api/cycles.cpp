#include "cycles.h"

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

#include "api.h"
#include "candid_decoder.h"
#include "candid_type_graph.h"
#include "candid_value.h"
#include "cycles_use.h"
#include "db.h"
#include "domain_names.h"
#include "hold.h"
#include "ic_api.h"
#include "ic_async.h"
#include "lines.h"
#include "owner.h"
#include "reminder_store.h"
#include "setup.h"

namespace {

using cycles::Cycles;
using cycles::Used;

const Cycles k_trillion = 1'000'000'000'000;
// The least that goes to another canister of the deployment, and what stays
// above the reserve when cycles go back to the payer: the call is paid from it
const Cycles k_least = k_trillion / 10;
// No real total comes near it, and sums of a few such fit in 128 bits
const Cycles k_most = k_trillion * k_trillion;
const Cycles k_day_s = 86'400;
const Cycles k_reserve_s = 90 * k_day_s;
const size_t k_max_url = 500;
const size_t k_max_problem = 300;

// The most that goes back to the payer in 24 hours, in at most so many returns.
// These are the ones that are kept, so that none is missing in the sum.
const Cycles k_most_returned = 75 * k_trillion;
const size_t k_kept_returns = 20;

const char *const k_payer = "payer";
const char *const k_count = "cycles_count";
const char *const k_returns = "cycles_returns";
const char *const k_last_return = "cycles_last_return";
const char *const k_url = "top_up_url";
const char *const k_given = "cycles_given";
const char *const k_status = "cycles_status";
const char *const k_problem = "cycles_problem";

// The webmail and the domain canister get cycles from here, once a day. A
// canister that has less than k_low above twice what it has to keep gets
// k_full above three times that. An upgrade needs 1T above twice it.
const Cycles k_low = k_trillion * 5 / 4;
const Cycles k_full = k_trillion * 3 / 2;
// The most for each of them in k_given_ns, so that a fault there cannot drain
// this canister
const Cycles k_most_given = k_trillion;
const uint64_t k_given_ns = cycles::k_month_ns;

// What came in another way is worked out from these. Stored as one text, so that
// a part of it can never be missing.
struct Count {
  Cycles total = 0;    // what the payer says it sent, in all
  Cycles returned = 0; // what went back to it, in all
  Cycles given = 0;    // to the webmail and the domain canister since the start
  // What there was without these at the first reading, none until then
  std::optional<__int128_t> start;
};

Count read_count() {
  const auto n = numbers_of(db::setting(k_count));
  Count out;
  if (n.size() < 3) return out;
  out.total = static_cast<Cycles>(n[0]);
  out.returned = static_cast<Cycles>(n[1]);
  out.given = static_cast<Cycles>(n[2]);
  if (n.size() > 3) out.start = n[3];
  return out;
}

bool keep_count(const Count &c) {
  return db::set_setting(
      k_count, c.start ? line_of(c.total, c.returned, c.given, *c.start)
                       : line_of(c.total, c.returned, c.given));
}

// Cycles that went back to the payer
struct Return {
  uint64_t at_ns = 0;
  Cycles cycles = 0;
};

// The oldest first
std::vector<Return> read_returns() {
  std::vector<Return> out;
  for (const std::string &line : split_lines(db::setting(k_returns))) {
    const auto n = numbers_of(line);
    if (n.size() == 2)
      out.push_back({static_cast<uint64_t>(n[0]), static_cast<Cycles>(n[1])});
  }
  return out;
}

bool keep_returns(std::vector<Return> all) {
  if (all.size() > k_kept_returns)
    all.erase(all.begin(), all.end() - k_kept_returns);
  std::vector<std::string> lines;
  for (const Return &r : all)
    lines.push_back(line_of(r.at_ns, r.cycles));
  return db::set_setting(k_returns, join_lines(lines));
}

// How much may go back now, by the returns of the last 24 hours
Cycles left_of_day(const std::vector<Return> &all) {
  const uint64_t now = IC_API::time();
  Cycles sum = 0;
  size_t n = 0;
  for (const Return &r : all) {
    if (now - r.at_ns >= cycles::k_day_ns) continue;
    sum += r.cycles;
    ++n;
  }
  return n >= k_kept_returns || sum >= k_most_returned ? 0
                                                       : k_most_returned - sum;
}

// The payer's last request that was dealt with
struct Request {
  uint64_t id = 0;
  Cycles sent = 0;
};

// None for a payer that made none, whatever the one before it asked for
std::optional<Request> read_request(const std::string &payer) {
  const std::string text = db::setting(k_last_return);
  if (!text.starts_with(payer + " ")) return std::nullopt;
  const auto n = numbers_of(text.substr(payer.size()));
  if (n.size() != 2) return std::nullopt;
  return Request{static_cast<uint64_t>(n[0]), static_cast<Cycles>(n[1])};
}

bool keep_request(const std::string &payer, const Request &r) {
  return db::set_setting(k_last_return, payer + " " + line_of(r.id, r.sent));
}

// Cycles that went to the webmail or the domain canister
struct Given {
  uint64_t at_ns = 0;
  Cycles amount = 0;
  std::string canister;
};

// Those of the last k_given_ns, the oldest first
std::vector<Given> read_given() {
  std::vector<Given> out;
  const uint64_t now = IC_API::time();
  for (const std::string &line : split_lines(db::setting(k_given))) {
    const size_t space = line.find(' ');
    if (space == std::string::npos) continue;
    const auto n = numbers_of(line.substr(space));
    if (n.size() == 2 && now - static_cast<uint64_t>(n[0]) < k_given_ns)
      out.push_back({static_cast<uint64_t>(n[0]), static_cast<Cycles>(n[1]),
                     line.substr(0, space)});
  }
  return out;
}

// The sum of the last k_given_ns
Cycles given_lately() {
  Cycles sum = 0;
  for (const Given &g : read_given())
    sum += g.amount;
  return sum;
}

// What the webmail or the domain canister says it has
struct Has {
  Cycles balance = 0;
  Cycles liquid = 0; // what it can use, down to its freezing threshold
};

// None when it cannot be read: a wrong answer must not stop the report
std::optional<Has> read_has(const VecBytes &reply) {
  const auto id = CandidTypeGraph::idl_hash;
  const int nat = CandidTypeGraph::prim(CandidKind::Nat);
  CandidTypeGraph graph;
  const std::vector<int> args{
      graph.record({{id("balance"), nat}, {id("liquid"), nat}})};
  std::vector<CandidValue> values;
  std::string error;
  const std::vector<uint8_t> &bytes = reply.vec_uint8_t();
  Has out;
  if (!CandidDecoder::decode(bytes.data(), bytes.size(), graph, args, values,
                             error) ||
      !values[0].field(id("balance"))->n.to_u128(out.balance) ||
      !values[0].field(id("liquid"))->n.to_u128(out.liquid) ||
      out.balance > k_most || out.liquid > out.balance)
    return std::nullopt;
  return out;
}

// total: of all that was given
bool keep_given(const std::vector<Given> &all, Cycles total) {
  Count count = read_count();
  count.given = total;
  std::vector<std::string> lines;
  for (const Given &g : all)
    lines.push_back(g.canister + " " + line_of(g.at_ns, g.amount));
  db::Transaction write(db::control());
  return write && keep_count(count) &&
         db::set_setting(k_given, join_lines(lines)) && write.commit();
}

// What the last report that could count found
struct Status {
  uint64_t at_ns = 0; // 0: there was none
  std::optional<Cycles> came_in;
  Cycles reserve = 0;
  Cycles idle_day = 0;
};

bool keep_status(const Status &s, const std::string &problem) {
  return db::set_setting(
             k_status,
             line_of(s.at_ns,
                     s.came_in ? static_cast<__int128_t>(*s.came_in) : -1,
                     s.reserve, s.idle_day)) &&
         db::set_setting(k_problem, problem);
}

Status read_status() {
  const auto n = numbers_of(db::setting(k_status));
  Status s;
  if (n.size() != 4) return s;
  s.at_ns = static_cast<uint64_t>(n[0]);
  if (n[1] >= 0) s.came_in = static_cast<Cycles>(n[1]);
  s.reserve = static_cast<Cycles>(n[2]);
  s.idle_day = static_cast<Cycles>(n[3]);
  return s;
}

// Another one when the count was given up, for a call that is still under way
uint64_t g_epoch = 0;
// The g_epoch of a return that is under way. The next one waits: a request that
// comes again must not be told an amount that the network then sends back.
std::optional<uint64_t> g_returning;

// Ends it, also when the call traps
struct Returning {
  const uint64_t epoch = g_epoch;
  Returning() { g_returning = epoch; }
  Returning(const Returning &) = delete;
  Returning &operator=(const Returning &) = delete;
  ~Returning() {
    if (g_returning == epoch) g_returning.reset();
  }
};

bool forget() {
  ++g_epoch;
  for (const char *key :
       {k_count, k_returns, k_last_return, k_url, k_given, k_status, k_problem})
    if (!db::set_setting(key, "")) return false;
  return cycles::forget_use();
}

struct Reading {
  std::string problem; // why there is none
  Cycles used = 0;
  Cycles https = 0; // more that was used, for HTTPS outcalls
  Cycles storage = 0;
  Cycles reserved = 0;
  Cycles idle_day = 0; // what a day costs without any use
  Cycles reserve = 0;  // of the balance: what 90 such days cost
};

// Before the balance is read: what is used meanwhile then makes what came in
// smaller, and never larger than it is
IC_Task<Reading> read_network(std::string self) {
  Reading out;
  if (IC_API::cost_create_canister() == 0) {
    out.problem = "cycles cost nothing on this subnet, so they do not count";
    co_return out;
  }
  auto metrics =
      co_await IC_Management::canister_metrics(CandidTypePrincipal{self});
  if (!metrics) {
    out.problem = clip(metrics.error().to_string(), k_max_problem);
    co_return out;
  }
  auto status =
      co_await IC_Management::canister_status(CandidTypePrincipal{self});
  if (!status) {
    out.problem = clip(status.error().to_string(), k_max_problem);
    co_return out;
  }
  // Without the HTTPS outcalls, of which the network may count more than it
  // charged: what came in must never be too large
  const IC_CyclesConsumed &c = metrics->cycles_consumed;
  out.used = c.memory + c.compute_allocation + c.ingress_induction +
             c.instructions + c.request_and_response_transmission +
             c.uninstall + c.canister_creation + c.burned_cycles;
  out.https = c.http_outcalls;
  out.storage = c.memory;
  out.reserved = status->reserved_cycles;
  out.idle_day = status->idle_cycles_burned_per_day;
  out.reserve = out.idle_day *
                std::max(status->freezing_threshold, k_reserve_s) / k_day_s;
  co_return out;
}

// The balance as it would be without the payer, and with what was given. No
// top-up and no return changes it.
__int128_t own_balance(IC_API &ic_api, const Count &count) {
  return static_cast<__int128_t>(ic_api.get_canister_self_cycle_balance() +
                                 count.returned + count.given) -
         static_cast<__int128_t>(count.total);
}

// What came in another way since the start; none when the start could not be
// stored. The first reading is the start. before: own_balance before the
// reading.
std::optional<Cycles> count_came_in(IC_API &ic_api, const Reading &reading,
                                    __int128_t before) {
  Count count = read_count(); // a report may have come during the reading
  const __int128_t now = own_balance(ic_api, count);
  const auto used = static_cast<__int128_t>(reading.reserved + reading.used);
  if (!count.start) {
    // What was used while the network was read is in neither number, and would
    // look as if it came in, for good. So the start takes the higher balance.
    // Calls that are open at this moment hold cycles, which come back when
    // they end and would look the same. So as much as several of them can
    // hold, which like all prices goes by the size of the subnet, is let
    // through once.
    count.start = std::max(before, now) + used +
                  static_cast<__int128_t>(IC_API::cost_create_canister() / 2);
    if (!keep_count(count)) return std::nullopt;
  }
  const __int128_t came_in = now + used - *count.start;
  return came_in > 0 ? static_cast<Cycles>(came_in) : 0;
}

// Reads the network, counts and stores the status. What follows it, up to the
// next call, is one step with it: nothing comes between. It never traps.
IC_Task<Reading> look(IC_API &ic_api) {
  const uint64_t epoch = g_epoch;
  const std::string self = ic_api.get_canister_self().get_text();
  const __int128_t before = own_balance(ic_api, read_count());
  Reading out = co_await read_network(self);
  if (epoch != g_epoch) {
    out.problem = "the deployment has another payer since";
    co_return out;
  }
  // One that could not count leaves what the last one found
  Status status = read_status();
  if (out.problem.empty()) {
    const std::optional<Cycles> came_in = count_came_in(ic_api, out, before);
    if (came_in) status = {IC_API::time(), came_in, out.reserve, out.idle_day};
    else out.problem = "could not store the count";
  }
  if (!keep_status(status, out.problem))
    out.problem = "could not store the status";
  co_return out;
}

// Brings the webmail or the domain canister up to what it needs. It is only
// asked how much it has: one that does not answer, as a webmail of an earlier
// release, is left alone. But one that has no cycles left to answer with gets
// what it may.
IC_Task<void> top_up(IC_API &ic_api, std::string canister, uint64_t epoch) {
  IC_CallResult<IC_CallReply> reply =
      co_await IC_Call::bounded_wait(CandidTypePrincipal{canister}, "cycles");
  if (epoch != g_epoch || hold::active()) co_return;
  std::vector<Given> all = read_given();
  Cycles before = 0;
  for (const Given &g : all)
    if (g.canister == canister) before += g.amount;
  Cycles amount = before < k_most_given ? k_most_given - before : 0;
  if (reply) {
    const std::optional<Has> has = read_has(reply->bytes);
    if (!has) co_return;
    const Cycles frozen = has->balance - has->liquid;
    if (has->balance >= 2 * frozen + k_low) co_return;
    amount = std::min(amount, 3 * frozen + k_full - has->balance);
  } else if (reply.error().reject_message.find("out of cycles") ==
             std::string::npos) {
    co_return;
  }
  // This canister goes first: it gives a third of what is above its own reserve
  // at most, also after what it used since the report. And it keeps enough for
  // an upgrade of its own with a snapshot: twice what 30 days cost,
  // which is a third of the reserve at most.
  const Cycles own = ic_api.get_canister_self_cycle_balance();
  const Cycles reserve = read_status().reserve;
  const Cycles keep = std::max(reserve, 2 * reserve / 3 + k_low);
  if (own <= keep) co_return;
  amount = std::min({amount, (own - reserve) / 3, own - keep});
  if (amount < k_least) co_return;
  const Given given{IC_API::time(), amount, canister};
  all.push_back(given);
  if (!keep_given(all, read_count().given + amount)) co_return;
  IC_CallResult<void> sent = co_await IC_Management::deposit_cycles(
      CandidTypePrincipal{canister}, amount);
  if (sent || epoch != g_epoch) co_return;
  // The network sent them back
  all = read_given();
  std::erase_if(all, [&](const Given &g) {
    return g.at_ns == given.at_ns && g.canister == canister;
  });
  keep_given(all, read_count().given - amount);
}

// A link that a page can show: https, printable and without quotes or spaces
bool valid_url(const std::string &url) {
  return url.size() <= k_max_url && url.starts_with("https://") &&
         std::all_of(url.begin(), url.end(), [](unsigned char c) {
           return c > ' ' && c < 0x7f && c != '"' && c != '\'' && c != '<' &&
                  c != '>' && c != '\\';
         });
}

void require_payer(IC_API &ic_api) {
  const std::string payer = db::setting(k_payer);
  if (payer.empty() || !setup::managed() ||
      ic_api.get_caller().get_text() != payer)
    IC_API::trap("only the canister that pays for this deployment");
}

CandidTypeRecord record(const Return &x) {
  CandidTypeRecord r;
  r.append("at_ns", CandidTypeNat64{x.at_ns});
  r.append("cycles", CandidTypeNat{x.cycles});
  return r;
}

CandidTypeRecord record(const Given &g) {
  CandidTypeRecord r;
  r.append("at_ns", CandidTypeNat64{g.at_ns});
  r.append("canister", CandidTypePrincipal{g.canister});
  r.append("amount", CandidTypeNat{g.amount});
  return r;
}

CandidTypeRecord record(const Used &u) {
  const Cycles named = u.storage + u.receiving + u.sending;
  CandidTypeRecord r;
  r.append("since_ns", CandidTypeNat64{u.since_ns});
  r.append("total", CandidTypeNat{u.total});
  r.append("storage", CandidTypeNat{u.storage});
  r.append("receiving", CandidTypeNat{u.receiving});
  r.append("sending", CandidTypeNat{u.sending});
  r.append("sending_fee", CandidTypeNat{Cycles{0}}); // no bridge asks for one
  r.append("other", CandidTypeNat{u.total > named ? u.total - named : 0});
  r.append("received", CandidTypeNat64{u.received});
  r.append("sent", CandidTypeNat64{u.sent});
  r.append("receiving_last_day", CandidTypeNat{u.received_day});
  r.append("per_day", CandidTypeNat{u.per_day});
  return r;
}

// Everything the last reports found, and the balance now
CandidTypeRecord status_now(IC_API &ic_api, const std::string &problem) {
  std::vector<CandidType> returns;
  for (const Return &x : read_returns())
    returns.push_back(record(x));
  std::vector<CandidType> given;
  for (const Given &g : read_given())
    given.push_back(record(g));
  const Status s = read_status();
  const Used used = cycles::use(given_lately());
  const Cycles balance = ic_api.get_canister_self_cycle_balance();
  const Count count = read_count();
  CandidTypeRecord r;
  r.append("at_ns", CandidTypeNat64{s.at_ns});
  r.append("total", CandidTypeNat{count.total});
  r.append("returned", CandidTypeNat{count.returned});
  r.append("balance", CandidTypeNat{balance});
  r.append("reserve", CandidTypeNat{s.reserve});
  r.append("came_in", CandidTypeOptNat{s.came_in});
  r.append("days_left", CandidTypeOptNat64{cycles::days_left(
                            balance > s.reserve ? balance - s.reserve : 0,
                            used.per_day, s.idle_day)});
  r.append("problem", CandidTypeText{problem});
  r.append("used", record(used));
  r.append("returns", CandidTypeVecOf(record(Return{}), returns));
  r.append("given", CandidTypeVecOf(record(Given{0, 0, "aaaaa-aa"}), given));
  r.append("top_up_url", CandidTypeText{db::setting(k_url)});
  std::vector<std::string> reminders = store::reminder_mailboxes();
  for (std::string &local : reminders)
    local += "@" + mail_domain(ic_api);
  r.append("reminders_to", CandidTypeVecText{reminders});
  r.append("dns_wrong_since_ns", CandidTypeOptNat64{names::wrong_since()});
  return r;
}

IC_Async add_cycles_async() {
  IC_API ic_api(CanisterUpdate{"add_cycles"}, false);
  require_payer(ic_api);
  hold::refuse();
  Cycles total = 0;
  std::optional<Cycles> returned;
  std::optional<std::string> url;
  CandidTypeRecord in;
  in.append("total", CandidTypeNat{&total});
  in.append("returned", CandidTypeOptNat{&returned});
  in.append("top_up_url", CandidTypeOptText{&url});
  ic_api.from_wire(in);
  if (total > k_most || returned.value_or(0) > k_most)
    IC_API::trap("the total is too large");
  if (url && !url->empty() && !valid_url(*url))
    IC_API::trap("top_up_url is no https:// address");
  Count count = read_count();
  if (total < count.total)
    IC_API::trap("the total is lower than the one before");
  // The same report again brings nothing new, so its cycles go back
  ic_api.accept_msg_cycles(
      std::min(ic_api.get_msg_cycles_available(), total - count.total));
  count.total = total;
  // A snapshot that was restored does not know of the last returns
  count.returned = std::max(count.returned, returned.value_or(0));
  if (!keep_count(count) || (url && !db::set_setting(k_url, *url)))
    IC_API::trap("could not store the report");

  const uint64_t epoch = g_epoch;
  Reading reading = co_await look(ic_api);
  // From here on nothing traps: the cycles were accepted, and an error would
  // make the payer send them again
  bool first_of_day = false; // a top-up goes by what is stored
  if (reading.problem.empty()) {
    const std::optional<bool> first = cycles::keep_reading(
        IC_API::time(), reading.used + reading.https, reading.storage);
    first_of_day = first.value_or(false);
    if (!first) {
      reading.problem = "could not store the day's reading";
      db::set_setting(k_problem, reading.problem);
    }
  }
  if (first_of_day) {
    const std::string self = ic_api.get_canister_self().get_text();
    for (const char *key : {"webmail", "domain_canister"}) {
      const std::string canister = db::setting(key);
      if (!canister.empty() && canister != self && epoch == g_epoch)
        co_await top_up(ic_api, canister, epoch);
    }
  }
  ic_api.to_wire(status_now(ic_api, reading.problem));
}

// Writes the return down before its cycles go, and its request also when none
// do. The amount that may go; none when it could not be stored.
std::optional<Cycles> begin_return(const std::string &payer, uint64_t id,
                                   Cycles amount) {
  std::vector<Return> all = read_returns();
  amount = std::min(amount, left_of_day(all));
  Count count = read_count();
  count.returned += amount;
  if (amount > 0) all.push_back({IC_API::time(), amount});
  db::Transaction write(db::control());
  if (!write || !keep_count(count) || !keep_returns(all) ||
      !keep_request(payer, {id, amount}) || !write.commit())
    return std::nullopt;
  return amount;
}

// The network sent the cycles back. The return is the last one still, as there
// is only one at a time.
bool undo_return(const std::string &payer, uint64_t id, Cycles amount,
                 const std::string &problem) {
  std::vector<Return> all = read_returns();
  if (!all.empty()) all.pop_back();
  Count count = read_count();
  count.returned -= std::min(count.returned, amount);
  db::Transaction write(db::control());
  return write && keep_count(count) && keep_returns(all) &&
         keep_request(payer, {id, 0}) && db::set_setting(k_problem, problem) &&
         write.commit();
}

CandidTypeRecord answer(IC_API &ic_api, const Request &request,
                        const std::string &problem) {
  CandidTypeRecord r;
  r.append("id", CandidTypeNat64{request.id});
  r.append("sent", CandidTypeNat{request.sent});
  r.append("status", status_now(ic_api, problem));
  return r;
}

IC_Async return_cycles_async() {
  IC_API ic_api(CanisterUpdate{"return_cycles"}, false);
  require_payer(ic_api);
  hold::refuse();
  Request request;
  Cycles wanted = 0;
  CandidTypeRecord in;
  in.append("id", CandidTypeNat64{&request.id});
  in.append("cycles", CandidTypeNat{&wanted});
  ic_api.from_wire(in);
  if (g_returning == g_epoch)
    IC_API::trap("busy: another return is under way, try again");
  // The start of a count has to know the payer's numbers, which a report brings
  if (!read_count().start) IC_API::trap("no report could count the cycles yet");
  const std::string payer = ic_api.get_caller().get_text();
  if (const std::optional<Request> last = read_request(payer)) {
    if (request.id < last->id)
      IC_API::trap("the id is lower than the one before");
    if (request.id == last->id) {
      ic_api.to_wire(answer(ic_api, *last, db::setting(k_problem)));
      co_return;
    }
  }

  const Returning returning;
  Reading reading = co_await look(ic_api);
  // From here to the transfer is one step: the balance, the reserve and what
  // went back today are of this moment
  if (returning.epoch != g_epoch || db::setting(k_payer) != payer) {
    ic_api.to_wire(
        answer(ic_api, request, "the deployment has another payer since"));
    co_return;
  }
  // An upgrade that began meanwhile may still be taken back
  if (hold::active())
    reading.problem = "busy: the mail server is being upgraded";
  Cycles amount = 0;
  if (reading.problem.empty()) {
    const Cycles balance = ic_api.get_canister_self_cycle_balance();
    const Cycles keep = reading.reserve + k_least;
    amount = std::min(wanted, balance > keep ? balance - keep : 0);
  }
  const std::optional<Cycles> begun = begin_return(payer, request.id, amount);
  if (!begun) reading.problem = "could not store the return";
  request.sent = begun.value_or(0);
  if (request.sent > 0) {
    // It has no time limit, so its answer says for sure whether they went
    IC_CallResult<void> sent = co_await IC_Management::deposit_cycles(
        CandidTypePrincipal{payer}, request.sent);
    if (!sent) {
      reading.problem = clip(sent.error().to_string(), k_max_problem);
      // Unless the count was given up meanwhile
      if (returning.epoch == g_epoch &&
          !undo_return(payer, request.id, request.sent, reading.problem))
        reading.problem += "; could not store that the cycles came back";
      request.sent = 0;
    }
  }
  ic_api.to_wire(answer(ic_api, request, reading.problem));
}

} // namespace

namespace cycles {

bool keep(const std::optional<std::string> &payer) {
  return !payer || db::set_setting(k_payer, *payer);
}

bool end() { return keep("") && forget(); }

} // namespace cycles

// For the payer: how many cycles it has sent in all, this call's included
void add_cycles() { add_cycles_async(); }

// For the payer: sends cycles back to it, and to nobody else
void return_cycles() { return_cycles_async(); }

// For the admins: what the last report found. Null without a payer.
void admin_cycles() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  require_admin(ic_api);
  const CandidType now = status_now(ic_api, db::setting(k_problem));
  ic_api.to_wire(db::setting(k_payer).empty() || !setup::managed()
                     ? CandidTypeOptOf(now)
                     : CandidTypeOptOf(now, now));
}

// Controllers only: who pays decides what counts as official
void set_payer() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_controller(ic_api);
  hold::refuse();
  std::optional<std::string> payer;
  CandidTypeRecord in;
  in.append("payer", CandidTypeOptPrincipal{&payer});
  ic_api.from_wire(in);
  if (payer && !setup::managed())
    IC_API::trap("only a managed deployment has a payer");
  if ((!payer && !cycles::end()) || !cycles::keep(payer.value_or("")))
    IC_API::trap("could not store the settings");
  ic_api.to_wire();
}
