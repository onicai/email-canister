#include "domain_names.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "allowlist.h"
#include "api.h"
#include "db.h"
#include "dns.h"
#include "hold.h"
#include "ic_api.h"
#include "ic_async.h"
#include "owner.h"

namespace {

const uint64_t k_second_ns = 1'000'000'000;
const uint64_t k_hour_ns = 3600 * k_second_ns;
const uint64_t k_day_ns = 24 * k_hour_ns;

// How long the checks go on by themselves
const uint64_t k_for_ns = 28 * k_day_ns;
// An admin who asks again sooner is shown the last result
const uint64_t k_apart_ns = 15 * k_second_ns;
// A check that runs longer than this trapped on the way
const uint64_t k_stuck_ns = 15 * 60 * k_second_ns;
// Before a registration that failed is asked for again
const uint64_t k_retry_ns = k_hour_ns;

// The IC's custom-domain service, which knows no login: a name's DNS records
// say whose it is
const char *const k_service = "https://icp0.io/custom-domains/v1/";
const uint64_t k_max_bytes = 8192; // of an answer, its headers included
const size_t k_max_text = 300;     // of what it says is wrong
const size_t k_max_id = 63;        // of a canister's id, in characters
// Whose MX records are the mail gateway's hosts
const char *const k_gateway_name = "boundary.dfinity.network";

// How far a name is
const char *const k_ready = "ready";             // it works
const char *const k_registering = "registering"; // the service is at it
const char *const k_records = "records";         // a DNS record is missing
const char *const k_website = "website";         // its website does not name us
const char *const k_unknown = "unknown";         // no answer; asked again later

struct Name {
  std::string name;
  std::string canister; // that answers on it; empty for a website elsewhere
  std::string state = k_unknown;
  std::string problem;
};

struct Found {
  std::vector<Name> names;
  std::optional<std::vector<std::string>> mx_wanted; // none: no answer
  std::optional<std::vector<std::string>> mx_found;
  std::string problem; // why the webmail's addresses are not known
  uint64_t checked_ns = 0;

  [[nodiscard]] bool mx_ready() const {
    return mx_wanted && !mx_wanted->empty() && mx_wanted == mx_found;
  }
  [[nodiscard]] bool ready() const {
    return problem.empty() && mx_ready() &&
           std::all_of(names.begin(), names.end(),
                       [](const Name &n) { return n.state == k_ready; });
  }
};

const char *const k_not_told =
    "this deployment was not told the ids of its other canisters";

std::string g_self;
Found g_found;
uint64_t g_running_since = 0; // 0: none runs
// When each name was last given to the service, for one that keeps failing
std::map<std::string, uint64_t> g_registered_ns;

std::string webmail() { return db::setting("webmail"); }

std::vector<std::string> lines(const std::string &text) {
  std::vector<std::string> out;
  size_t at = 0;
  while (at < text.size()) {
    const size_t end = std::min(text.find('\n', at), text.size());
    out.push_back(text.substr(at, end - at));
    at = end + 1;
  }
  return out;
}

// The text of a field in the service's JSON, wherever it is, printable and
// cut short; empty without one. Its fields' names do not come twice, and a
// quote inside a text is escaped, so none can look like a field.
std::string field(std::string_view json, const std::string &name) {
  const std::string key = '"' + name + '"';
  size_t at = json.find(key);
  if (at == std::string_view::npos) return "";
  at = json.find_first_not_of(" \n\r\t", at + key.size());
  if (at == std::string_view::npos || json[at] != ':') return "";
  at = json.find_first_not_of(" \n\r\t", at + 1);
  if (at == std::string_view::npos || json[at] != '"') return "";
  std::string text;
  for (++at; at < json.size() && json[at] != '"'; ++at) {
    if (json[at] == '\\' && ++at == json.size()) break;
    if (text.size() < k_max_text)
      text += json[at] >= ' ' && json[at] < 0x7f ? json[at] : ' ';
  }
  return text;
}

// What an answer of the service says, in lines: how the registration is, the
// canister, and what is wrong
dns::Answer service_answer(uint64_t status, std::string_view json) {
  dns::Answer out;
  if (status != 200 && status != 404 && status != 422) return out;
  if (field(json, "status").empty()) return out; // not the service's
  out.status = static_cast<uint16_t>(status);
  std::string state = field(json, "registration_status");
  if (state.empty()) state = field(json, "validation_status");
  out.text =
      state + "\n" + field(json, "canister_id") + "\n" + field(json, "errors");
  return out;
}

// The canister's id in a website's file, or 404
dns::Answer file_answer(uint64_t status, std::string_view text) {
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
    text.remove_suffix(1);
  dns::Answer out;
  if (status >= 500) return out;
  out.status = 404;
  if (status != 200 || text.empty() || text.size() > k_max_id ||
      text.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") !=
          std::string_view::npos)
    return out;
  out.status = 200;
  out.text = text;
  return out;
}

// By the context of the request: what every node agrees on
dns::Answer answer_of(std::string_view context, uint64_t status,
                      const std::vector<uint8_t> &body) {
  if (context == "mx") return dns::mx_answer(status, body);
  const std::string_view text(reinterpret_cast<const char *>(body.data()),
                              body.size());
  return context == "file" ? file_answer(status, text)
                           : service_answer(status, text);
}

#ifdef EMAIL_CANISTER_TEST_HOOKS
// The answers a test gave, by "GET <url>" or "MX <name>", and what was asked.
// The test build asks nobody else, unless a test says so.
struct Canned {
  uint64_t status;
  std::vector<uint8_t> body;
};
std::map<std::string, Canned> g_canned;
std::vector<std::string> g_asked;
bool g_real = false;

dns::Answer canned(const std::string &asked, std::string_view context) {
  g_asked.push_back(asked);
  const auto found = g_canned.find(asked);
  return found == g_canned.end()
             ? dns::Answer{}
             : answer_of(context, found->second.status, found->second.body);
}
#endif

IC_Task<dns::Answer> get(std::string url, std::string context) {
#ifdef EMAIL_CANISTER_TEST_HOOKS
  if (!g_real) co_return canned("GET " + url, context);
#endif
  IC_HttpOutcallRequest request;
  request.url = std::move(url);
  request.max_response_bytes = k_max_bytes;
  request.transform_method = "names_transform";
  request.transform_context.assign(context.begin(), context.end());
  request.pricing_version = 2;
  IC_CallResult<IC_HttpOutcallResponse> result =
      co_await IC_Management::http_request(std::move(request));
  dns::Answer answer;
  if (result) {
    answer.status = static_cast<uint16_t>(result->status);
    answer.text.assign(result->body.begin(), result->body.end());
  }
  co_return answer;
}

// The mail hosts of the name; none when they cannot be had
IC_Task<std::optional<std::vector<std::string>>> hosts_of(std::string name) {
  std::optional<dns::Answer> answer;
#ifdef EMAIL_CANISTER_TEST_HOOKS
  if (!g_real) {
    answer = canned("MX " + name, "mx");
    if (answer->status == 502) co_return std::nullopt;
    co_return lines(answer->text);
  }
#endif
  if (dns::valid_name(name))
    answer =
        co_await dns::ask(dns::query(name, dns::k_mx), "names_transform", "mx");
  if (!answer) co_return std::nullopt;
  co_return lines(answer->text);
}

// Asks the service to register the name, or to move it to the canister that
// its records name now. One node asks: the service takes the first request
// and refuses the same one of the other nodes. The next check sees what came
// of it, so the answer does not count.
IC_Task<void> enter(std::string name, bool move) {
  g_registered_ns[name] = IC_API::time();
#ifdef EMAIL_CANISTER_TEST_HOOKS
  if (!g_real) {
    canned((move ? "PATCH " : "POST ") + (k_service + name), "service");
    co_return;
  }
#endif
  IC_HttpOutcallRequest request;
  request.url = k_service + name;
  request.method = move ? IC_HttpMethod::Patch : IC_HttpMethod::Post;
  request.max_response_bytes = k_max_bytes;
  request.transform_method = "names_transform";
  request.is_replicated = false;
  request.pricing_version = 2;
  co_await IC_Management::http_request(std::move(request));
}

// Without what kind of error it is, which the service puts first
std::string plain(const std::string &error) {
  const size_t colon = error.find(": ");
  return colon == std::string::npos || error.find(' ') < colon
             ? error
             : error.substr(colon + 2);
}

IC_Task<Name> look(std::string host, std::string canister) {
  Name out;
  out.name = host;
  out.canister = canister;
  const dns::Answer known = co_await get(k_service + host, "service");
  if (known.status != 200 && known.status != 404) co_return out;
  std::vector<std::string> said = lines(known.text);
  said.resize(3);
  const bool registered = known.status == 200;

  // The website of the domain is elsewhere: it registers its name itself
  if (canister.empty()) {
    if (!registered || said[0] != "registered") {
      out.state = k_website;
      out.problem = "The name is not registered with the Internet Computer's "
                    "custom-domain service.";
      co_return out;
    }
    const dns::Answer file = co_await get(
        "https://" + host + "/.well-known/ic-smtp-canister-id", "file");
    if (file.status != 200 && file.status != 404) co_return out;
    if (file.text == g_self) {
      out.state = k_ready;
    } else {
      out.state = k_website;
      out.problem =
          file.status == 404
              ? "https://" + host +
                    "/.well-known/ic-smtp-canister-id does not answer with a "
                    "canister's id."
              : "https://" + host +
                    "/.well-known/ic-smtp-canister-id names another mail "
                    "server: " +
                    file.text;
    }
    co_return out;
  }

  const bool ours = registered && said[1] == canister;
  if (ours && said[0] == "registered") {
    out.state = k_ready;
    co_return out;
  }
  if (ours && said[0] == "registering") {
    out.state = k_registering;
    co_return out;
  }
  const dns::Answer valid =
      co_await get(k_service + host + "/validate", "service");
  std::vector<std::string> checked = lines(valid.text);
  checked.resize(3);
  if (valid.status == 422) {
    out.state = k_records;
    out.problem = plain(checked[2]);
  } else if (valid.status == 200 && checked[1] != canister) {
    out.state = k_records;
    out.problem = "The TXT record _canister-id." + host +
                  " names another canister: " + checked[1];
  } else if (valid.status == 200) {
    out.state = k_registering;
    const auto last = g_registered_ns.find(host);
    if (last == g_registered_ns.end() ||
        IC_API::time() - last->second >= k_retry_ns)
      co_await enter(host, !ours && said[0] == "registered");
  }
  co_return out;
}

// The webmail's addresses, as it lists them itself
IC_Task<std::optional<std::vector<std::string>>> addresses() {
  IC_CallResult<IC_CallReply> reply =
      co_await IC_Call::bounded_wait(CandidTypePrincipal{webmail()}, "info");
  if (!reply) co_return std::nullopt;
  std::vector<std::string> domains;
  CandidTypeRecord r;
  r.append("domains", CandidTypeVecText{&domains});
  reply->decode(r);
  co_return domains;
}

// One check of everything. Only one runs at a time.
IC_Task<void> check() {
  const uint64_t began = IC_API::time();
  g_running_since = began;
  Found found;
  const std::string domain = store::domain();
  if (!domain.empty())
    found.names.push_back(
        co_await look(domain, db::setting("domain_canister")));
  const std::optional<std::vector<std::string>> own = co_await addresses();
  if (!own) found.problem = "The webmail did not say which addresses it has.";
  for (const std::string &host : own.value_or(std::vector<std::string>{})) {
    if (host == domain || !dns::valid_name(host)) continue;
    found.names.push_back(co_await look(host, webmail()));
  }
  found.mx_wanted = co_await hosts_of(k_gateway_name);
  if (!domain.empty()) found.mx_found = co_await hosts_of(domain);
  found.checked_ns = IC_API::time();
  // Another began meanwhile, as this one took very long
  if (g_running_since != began) co_return;
  g_found = std::move(found);
  g_running_since = 0;
  // All works: nothing to look for any more
  if (g_found.ready()) db::set_setting("names_since_ns", "");
}

bool running() {
  return g_running_since != 0 && IC_API::time() - g_running_since < k_stuck_ns;
}

// 0 when the checks do not run by themselves
uint64_t since() {
  const std::string text = db::setting("names_since_ns");
  return text.empty() ? 0 : std::stoull(text);
}

// How long to wait for the next one, by how long they have gone on; 0 to stop
uint64_t pause(uint64_t gone_on_ns) {
  if (gone_on_ns >= k_for_ns) return 0;
  if (gone_on_ns < k_day_ns) return k_hour_ns / 6;
  return gone_on_ns < 7 * k_day_ns ? k_hour_ns : 6 * k_hour_ns;
}

void arm();

IC_Async tick() {
  arm(); // first, so that a trap below ends one check and not all of them
  if (since() != 0 && !running() && !hold::active()) co_await check();
}

void arm() {
  const uint64_t began = since();
  if (began == 0) return;
  if (const uint64_t wait = pause(IC_API::time() - began))
    IC_API::set_timer(wait, [] { tick(); });
}

CandidTypeRecord record() {
  const auto value = [](const Name &n) -> CandidType {
    CandidTypeRecord r;
    r.append("name", CandidTypeText{n.name});
    r.append("canister",
             CandidTypeOptPrincipal{
                 n.canister.empty() ? std::nullopt
                                    : std::optional<std::string>{n.canister}});
    r.append("state", CandidTypeText{n.state});
    r.append("problem", CandidTypeText{n.problem});
    return r;
  };
  const auto hosts = [](const std::optional<std::vector<std::string>> &list) {
    const CandidType none = CandidTypeVecText{std::vector<std::string>{}};
    return list ? CandidTypeOptOf(none, CandidTypeVecText{*list})
                : CandidTypeOptOf(none);
  };
  std::vector<CandidType> all;
  for (const Name &n : g_found.names)
    all.push_back(value(n));
  std::optional<uint64_t> checked;
  if (g_found.checked_ns != 0) checked = g_found.checked_ns;
  CandidTypeRecord r;
  r.append("names", CandidTypeVecOf(value(Name{}), all));
  r.append("mx_wanted", hosts(g_found.mx_wanted));
  r.append("mx_found", hosts(g_found.mx_found));
  r.append("mx_ready", CandidTypeBool{g_found.mx_ready()});
  r.append("problem", CandidTypeText{g_found.problem});
  r.append("checked_ns", CandidTypeOptNat64{checked});
  return r;
}

IC_Async admin_names_check_async() {
  IC_API ic_api(CanisterUpdate{"admin_names_check"}, false);
  require_admin(ic_api);
  if (webmail().empty()) IC_API::trap(k_not_told);
  // The page asks again by itself after "busy:"
  if (running()) IC_API::trap("busy: a check is running");
  if (IC_API::time() - g_found.checked_ns >= k_apart_ns) co_await check();
  ic_api.to_wire(record());
}

} // namespace

namespace names {

void start(const std::string &self) {
  g_self = self;
  if (since() != 0) IC_API::set_timer(60 * k_second_ns, [] { tick(); });
}

void begin() {
  if (webmail().empty()) return;
  if (!db::set_setting("names_since_ns", std::to_string(IC_API::time())))
    IC_API::trap("could not begin the checks of the domain's records");
  arm();
}

} // namespace names

// Whether the names of this deployment work, by the last check: null when it
// was not told the ids of its other canisters, and so checks nothing
void admin_names() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  require_admin(ic_api);
  const CandidType now = record();
  ic_api.to_wire(webmail().empty() ? CandidTypeOptOf(now)
                                   : CandidTypeOptOf(now, now));
}

// Checks them now
void admin_names_check() { admin_names_check_async(); }

void names_transform() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  IC_HttpTransformArgs args;
  ic_api.from_wire(args);
  const __uint128_t status = args.response.status;
  const dns::Answer answer = answer_of(
      std::string(args.context.begin(), args.context.end()),
      status > 999 ? 0 : static_cast<uint64_t>(status), args.response.body);
  IC_HttpOutcallResponse out;
  out.status = answer.status;
  out.body.assign(answer.text.begin(), answer.text.end());
  ic_api.to_wire(out);
}

#ifdef EMAIL_CANISTER_TEST_HOOKS
// The answer to "GET <url>" or "MX <name>", from now on
void dev_names_answer() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_controller(ic_api);
  std::string asked;
  Canned answer{};
  CandidArgs args;
  args.append(CandidTypeText{&asked});
  args.append(CandidTypeNat64{&answer.status});
  args.append(CandidTypeVecNat8{&answer.body});
  ic_api.from_wire(args);
  g_canned[asked] = std::move(answer);
  ic_api.to_wire();
}

// What was asked since the last call of this
void dev_names_asked() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_controller(ic_api);
  ic_api.to_wire(CandidTypeVecText{std::exchange(g_asked, {})});
}

// Whether to ask the internet instead
void dev_names_real() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_controller(ic_api);
  ic_api.from_wire(CandidTypeBool{&g_real});
  ic_api.to_wire();
}

// The check of the timer, now, and the last one forgotten. Replies whether
// they still run by themselves.
void dev_names_tick() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_controller(ic_api);
  g_found.checked_ns = 0;
  tick();
  ic_api.to_wire(CandidTypeBool{since() != 0});
}

// How long the timer waits once the checks have gone on for so long
void dev_names_pause() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  uint64_t gone_on_ns = 0;
  ic_api.from_wire(CandidTypeNat64{&gone_on_ns});
  ic_api.to_wire(CandidTypeNat64{pause(gone_on_ns)});
}
#endif
