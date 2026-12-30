#include "domain_names.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

#include "allowlist.h"
#include "api.h"
#include "candid_decoder.h"
#include "candid_type_graph.h"
#include "candid_value.h"
#include "db.h"
#include "dns.h"
#include "hold.h"
#include "ic_api.h"
#include "ic_async.h"
#include "lines.h"
#include "mail_store.h"
#include "outbox_store.h"
#include "owner.h"
#include "setup.h"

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
const char *const k_failed = "failed";           // it refused, or gave up
const char *const k_records = "records";         // a DNS record is missing
const char *const k_website = "website";         // its website does not name us
const char *const k_preparing = "preparing";     // the bridge has yet to look
const char *const k_paused = "paused";           // the bridge sends nothing now
const char *const k_unknown = "unknown";         // no answer; asked again later

struct Name {
  std::string name;
  std::string canister; // that answers on it; empty for a website elsewhere
  std::string state = k_unknown;
  std::string problem;
  bool unsure = false; // it works, but no answer about its records
};

// A DNS record that the bridge needs, or advises, on the mail domain
struct SendingRecord {
  std::string name, kind, value;
  bool needed = false;
  bool found = false;
};
// What the bridge says of the mail domain, when it is one that can say it
struct Sending {
  bool ready = false;
  std::string state = k_unknown;
  std::string problem;
  std::vector<SendingRecord> records;
};
const size_t k_max_records = 20;
const size_t k_max_value = 1000; // of a record, in bytes

using Hosts = std::vector<std::string>; // as "<priority> <host>"

// Without the priority, which is the domain's own choice: some providers fix it
std::set<std::string> without_priority(const Hosts &hosts) {
  std::set<std::string> out;
  for (const std::string &host : hosts)
    out.insert(host.substr(host.find(' ') + 1));
  return out;
}

// Whether mail goes to the gateway and nowhere else: a domain needs three of
// its hosts, as it may add one at any time, or all when it has fewer. One that
// the gateway retired must go from the domain's records.
bool leads_to(const Hosts &found, const Hosts &gateway) {
  const std::set<std::string> has = without_priority(found);
  const std::set<std::string> can = without_priority(gateway);
  return !can.empty() && has.size() >= std::min<size_t>(3, can.size()) &&
         std::includes(can.begin(), can.end(), has.begin(), has.end());
}

// Whether a record or the website must be repaired: none when that is not known,
// as something did not answer or is under way. Not the opposite of ready, as
// the service can fail with records that are right.
std::optional<bool> is_wrong(const Name &n) {
  if (n.state == k_records || n.state == k_website) return true;
  if (n.state == k_unknown || n.state == k_registering || n.unsure)
    return std::nullopt;
  return false;
}

// Also while it is paused, as the record is still missing then
std::optional<bool> is_wrong(const Sending &s) {
  if (s.state == k_records || s.state == k_website ||
      (s.state == k_paused && std::any_of(s.records.begin(), s.records.end(),
                                          [](const SendingRecord &r) {
                                            return r.needed && !r.found;
                                          })))
    return true;
  if (s.state == k_unknown || s.state == k_preparing) return std::nullopt;
  return false;
}

// The parts that are no name, as a valid one has no space
const char *const k_mx = "MX records";
const char *const k_sending = "sending mail";

struct Found {
  std::vector<Name> names;
  std::optional<std::vector<std::string>> mx_wanted; // none: no answer
  std::optional<std::vector<std::string>> mx_found;
  std::string problem;            // why the webmail's addresses are not known
  std::optional<Sending> sending; // none: the bridge does not say
  uint64_t checked_ns = 0;

  [[nodiscard]] bool mx_ready() const {
    return mx_wanted && mx_found && leads_to(*mx_found, *mx_wanted);
  }
  [[nodiscard]] bool ready() const {
    return problem.empty() && mx_ready() && (!sending || sending->ready) &&
           std::all_of(names.begin(), names.end(),
                       [](const Name &n) { return n.state == k_ready; });
  }
  // Whether each part is wrong; a name is a part of its own
  [[nodiscard]] std::map<std::string, std::optional<bool>> parts() const {
    std::map<std::string, std::optional<bool>> out;
    out[k_mx] =
        mx_wanted && mx_found ? std::optional(!mx_ready()) : std::nullopt;
    if (sending) out[k_sending] = is_wrong(*sending);
    for (const Name &n : names)
      out[n.name] = is_wrong(n);
    return out;
  }
  // Something did not answer, or is under way: it can still turn out wrong
  [[nodiscard]] bool undecided() const {
    const auto all = parts();
    return !problem.empty() ||
           std::any_of(all.begin(), all.end(),
                       [](const auto &part) { return !part.second; });
  }
};

// Since when each part is wrong that is: "<ns> <part>", one to a line
const char *const k_wrong_since = "names_wrong_since_ns";

using Since = std::map<std::string, uint64_t>;

Since read_since() {
  Since out;
  for (const std::string &line : split_lines(db::setting(k_wrong_since)))
    out[line.substr(line.find(' ') + 1)] = std::stoull(line);
  return out;
}

bool keep_since(const Since &since) {
  std::vector<std::string> lines;
  for (const auto &[part, ns] : since)
    lines.push_back(std::to_string(ns) + " " + part);
  return db::set_setting(k_wrong_since, join_lines(lines));
}

const char *const k_not_told =
    "this deployment was not told the ids of its other canisters";

std::string g_self;
Found g_found;
uint64_t g_running_since = 0; // 0: none runs
uint64_t g_began_ns = 0;      // the last one
uint64_t g_check = 0;         // its number; one that is not the last is void
uint64_t g_timer = 0;
// When each name was last given to the service, for one that keeps failing
std::map<std::string, uint64_t> g_registered_ns;
// The gateway's mail hosts, and when they were read
std::vector<std::string> g_gateway;
uint64_t g_gateway_ns = 0;

std::string webmail() { return db::setting("webmail"); }

// A hosted deployment goes on for good, once a day: its operator tells the
// admins when a record was changed
bool daily() { return setup::managed() && !webmail().empty(); }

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
dns::Answer answer_of(const std::string &context, uint64_t status,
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

dns::Answer canned(const std::string &asked, const std::string &context) {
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
  co_return co_await dns::fetch(std::move(url), {}, "names_transform",
                                std::move(context));
}

IC_Task<dns::Answer> ask_mx(std::string name) {
#ifdef EMAIL_CANISTER_TEST_HOOKS
  if (!g_real) co_return canned("MX " + name, "mx");
#endif
  co_return co_await dns::ask(dns::query(name, dns::k_mx), "names_transform",
                              "mx");
}

// The mail hosts of the name; none when they cannot be had
IC_Task<std::optional<std::vector<std::string>>> hosts_of(std::string name) {
  if (!dns::valid_name(name)) co_return std::nullopt;
  const dns::Answer answer = co_await ask_mx(name);
  if (answer.status == 502) co_return std::nullopt;
  co_return split_lines(answer.text);
}

// The gateway's, which rarely change: read once a day, and when the domain's
// are others
IC_Task<std::optional<std::vector<std::string>>>
gateway_hosts(std::optional<std::vector<std::string>> found) {
  if (g_gateway.empty() || !found || !leads_to(*found, g_gateway) ||
      IC_API::time() - g_gateway_ns >= k_day_ns) {
    const std::optional<std::vector<std::string>> now =
        co_await hosts_of(k_gateway_name);
    if (now && !now->empty()) {
      g_gateway = *now;
      g_gateway_ns = IC_API::time();
    } else if (found && !leads_to(*found, g_gateway)) {
      // It may have others by now, so nothing says which records are wrong
      co_return std::nullopt;
    }
  }
  if (g_gateway.empty()) co_return std::nullopt;
  co_return g_gateway;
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

// What the service says of a name. status: 200, 404 for a name it does not
// know, 422 for one whose records are wrong, or 502 for no answer.
struct Said {
  uint16_t status;
  std::string state, canister, error;
};

IC_Task<Said> ask_service(std::string path) {
  const dns::Answer answer = co_await get(k_service + path, "service");
  std::vector<std::string> lines = split_lines(answer.text);
  lines.resize(3);
  co_return Said{answer.status, lines[0], lines[1], plain(lines[2])};
}

// The mail domain, when its website is not on a canister of the deployment:
// it registers its name itself, and must name this mail server
IC_Task<Name> look_at_website(std::string host) {
  Name out;
  out.name = host;
  const Said known = co_await ask_service(host);
  if (known.status != 200 && known.status != 404) co_return out;
  if (known.state == "registering") {
    out.state = k_registering;
    co_return out;
  }
  if (known.status == 404 || known.state != "registered") {
    out.state = k_website;
    out.problem = "The name is not registered with the Internet Computer's "
                  "custom-domain service.";
    co_return out;
  }
  const std::string url =
      "https://" + host + "/.well-known/ic-smtp-canister-id";
  const dns::Answer file = co_await get(url, "file");
  if (file.status == 200 && file.text == g_self) {
    out.state = k_ready;
  } else if (file.status == 200) {
    out.state = k_website;
    out.problem = url + " names another mail server: " + file.text;
  } else {
    // No answer is also one too long to read, as a page of the website is
    out.state = k_website;
    out.problem = url + " does not answer with a canister's id.";
  }
  co_return out;
}

// A name that a canister of the deployment answers on
IC_Task<Name> look(std::string host, std::string canister) {
  Name out;
  out.name = host;
  out.canister = canister;
  const Said known = co_await ask_service(host);
  if (known.status != 200 && known.status != 404) co_return out;
  const bool ours = known.canister == canister;
  const bool works = ours && known.state == "registered";
  if (works) g_registered_ns.erase(host);
  if (works && !daily()) {
    out.state = k_ready;
    co_return out;
  }
  if (ours && known.state == "registering") {
    out.state = k_registering;
    co_return out;
  }
  // The service keeps a name whose records went away, so a daily check asks
  // about one that works too
  const Said valid = co_await ask_service(host + "/validate");
  if (valid.status == 422) {
    out.state = k_records;
    out.problem = valid.error;
  } else if (valid.status == 200 && valid.canister != canister) {
    out.state = k_records;
    out.problem = "The TXT record _canister-id." + host +
                  " names another canister: " + valid.canister;
  } else if (works) {
    out.state = k_ready;
    out.unsure = valid.status != 200;
  } else if (valid.status == 200) {
    out.state = k_registering;
    const auto last = g_registered_ns.find(host);
    if (ours) {
      out.state = k_failed;
      out.problem = known.error.empty() ? known.state : known.error;
    } else if (last != g_registered_ns.end()) {
      out.state = k_failed;
      out.problem = "The Internet Computer's custom-domain service did not "
                    "take the registration.";
    }
    if (last == g_registered_ns.end() ||
        IC_API::time() - last->second >= k_retry_ns)
      co_await enter(host, !ours && known.state == "registered");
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

// The bridge's answer; none when it cannot be read
std::optional<Sending> read_sending(const VecBytes &reply) {
  const auto id = CandidTypeGraph::idl_hash;
  const int text = CandidTypeGraph::prim(CandidKind::Text);
  const int yes_no = CandidTypeGraph::prim(CandidKind::Bool);
  CandidTypeGraph graph;
  const int one = graph.record({{id("name"), text},
                                {id("kind"), text},
                                {id("value"), text},
                                {id("needed"), yes_no},
                                {id("found"), yes_no}});
  const std::vector<int> args{graph.record({{id("ready"), yes_no},
                                            {id("state"), text},
                                            {id("problem"), text},
                                            {id("records"), graph.vec(one)}})};
  std::vector<CandidValue> values;
  std::string error;
  const std::vector<uint8_t> &bytes = reply.vec_uint8_t();
  if (!CandidDecoder::decode(bytes.data(), bytes.size(), graph, args, values,
                             error))
    return std::nullopt;
  const CandidValue &said = values[0];
  Sending out;
  out.ready = said.field(id("ready"))->b;
  out.state = clip(said.field(id("state"))->text, k_max_text);
  out.problem = clip(said.field(id("problem"))->text, k_max_text);
  const CandidValue &records = *said.field(id("records"));
  for (size_t i = 0; i < std::min(records.vec_size(), k_max_records); ++i) {
    const CandidValue &r = records.at(i);
    out.records.push_back({clip(r.field(id("name"))->text, k_max_text),
                           clip(r.field(id("kind"))->text, k_max_text),
                           clip(r.field(id("value"))->text, k_max_value),
                           r.field(id("needed"))->b, r.field(id("found"))->b});
  }
  return out;
}

// Asks the bridge about the mail domain, which also tells it to look at the
// domain's records. None without a bridge, and with one that has no such
// method or does not exist: those need nothing here that anyone can name.
IC_Task<std::optional<Sending>> ask_bridge(std::string domain) {
  const std::string bridge = store::bridge();
  if (bridge.empty()) co_return std::nullopt;
  CandidTypeRecord in;
  in.append("domain", CandidTypeText{domain});
  IC_CallResult<IC_CallReply> reply =
      co_await IC_Call::bounded_wait(CandidTypePrincipal{bridge}, "relayDomain")
          .with_arg(in);
  std::optional<Sending> said;
  if (reply) said = read_sending(reply->bytes);
  else if (never_ran(reply.error(), "relayDomain")) co_return std::nullopt;
  if (said) co_return said;
  // The records that it named before are still a help
  Sending unknown = g_found.sending.value_or(Sending{});
  unknown.ready = false;
  unknown.state = k_unknown;
  unknown.problem = "The canister that sends the mail did not answer.";
  co_return unknown;
}

// A part that is wrong stays so until its own answer says that it is right
void keep_since_when() {
  const Since before = read_since();
  const auto parts = g_found.parts();
  Since now;
  for (const auto &[part, wrong] : parts) {
    const auto known = before.find(part);
    const bool was = known != before.end();
    if (wrong.value_or(was))
      now[part] = was ? known->second : g_found.checked_ns;
  }
  // Without the webmail's answer its names were not looked at
  if (!g_found.problem.empty()) {
    for (const auto &each : before)
      if (!parts.contains(each.first)) now.insert(each);
  }
  if (now != before) keep_since(now);
}

// One check of everything. Only one runs at a time, but for one that is void, as
// the domain changed meanwhile.
IC_Task<void> check() {
  const uint64_t mine = ++g_check;
  g_running_since = g_began_ns = IC_API::time();
  Found found;
  const std::string domain = store::domain();
  if (dns::valid_name(domain)) {
    const std::string canister = db::setting("domain_canister");
    if (canister.empty())
      found.names.push_back(co_await look_at_website(domain));
    else found.names.push_back(co_await look(domain, canister));
  }
  const std::optional<std::vector<std::string>> own = co_await addresses();
  if (!own) found.problem = "The webmail did not say which addresses it has.";
  for (const std::string &host : own.value_or(std::vector<std::string>{})) {
    if (host == domain || !dns::valid_name(host)) continue;
    found.names.push_back(co_await look(host, webmail()));
  }
  found.mx_found = co_await hosts_of(domain);
  found.mx_wanted = co_await gateway_hosts(found.mx_found);
  if (dns::valid_name(domain)) found.sending = co_await ask_bridge(domain);
  found.checked_ns = IC_API::time();
  // Another began meanwhile, as this one took very long, or the domain changed
  if (mine != g_check) co_return;
  g_found = std::move(found);
  g_running_since = 0;
  keep_since_when();
  // All works, and every answer came: nothing to look for any more
  if (g_found.ready() && !g_found.undecided())
    db::set_setting("names_since_ns", "");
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
  if ((since() != 0 || daily()) && !running() && !hold::active())
    co_await check();
}

void arm() {
  const uint64_t began = since();
  IC_API::cancel_timer(g_timer); // one series of checks, not two
  uint64_t wait = began == 0 ? 0 : pause(IC_API::time() - began);
  if (wait == 0 && daily()) wait = k_day_ns;
  if (wait != 0) g_timer = IC_API::set_timer(wait, [] { tick(); });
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
  const auto sending_record = [](const SendingRecord &s) -> CandidType {
    CandidTypeRecord r;
    r.append("name", CandidTypeText{s.name});
    r.append("kind", CandidTypeText{s.kind});
    r.append("value", CandidTypeText{s.value});
    r.append("needed", CandidTypeBool{s.needed});
    r.append("found", CandidTypeBool{s.found});
    return r;
  };
  const auto sending = [&](const Sending &s) -> CandidType {
    std::vector<CandidType> records;
    for (const SendingRecord &one : s.records)
      records.push_back(sending_record(one));
    CandidTypeRecord r;
    r.append("ready", CandidTypeBool{s.ready});
    r.append("state", CandidTypeText{s.state});
    r.append("problem", CandidTypeText{s.problem});
    r.append("records",
             CandidTypeVecOf(sending_record(SendingRecord{}), records));
    return r;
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
  r.append("ready", CandidTypeBool{g_found.ready()});
  r.append("problem", CandidTypeText{g_found.problem});
  r.append("checked_ns", CandidTypeOptNat64{checked});
  r.append("wrong_since_ns", CandidTypeOptNat64{names::wrong_since()});
  r.append("sending",
           g_found.sending
               ? CandidTypeOptOf(sending(Sending{}), sending(*g_found.sending))
               : CandidTypeOptOf(sending(Sending{})));
  return r;
}

IC_Async admin_names_check_async() {
  IC_API ic_api(CanisterUpdate{"admin_names_check"}, false);
  require_admin(ic_api);
  if (webmail().empty()) IC_API::trap(k_not_told);
  // Not "busy:", which the webmail tries again only for some seconds
  if (running()) IC_API::trap("checking: a check is running");
  if (IC_API::time() - std::max(g_began_ns, g_found.checked_ns) >= k_apart_ns)
    co_await check();
  else if (g_found.checked_ns == 0)
    IC_API::trap("checking: a check began just now, for another domain");
  ic_api.to_wire(record());
}

} // namespace

namespace names {

void start(const std::string &self) {
  g_self = self;
  if (since() == 0 && !daily()) return;
  g_timer = IC_API::set_timer(since() == 0 ? k_hour_ns : 60 * k_second_ns,
                              [] { tick(); });
}

std::optional<uint64_t> wrong_since() {
  std::optional<uint64_t> first;
  for (const auto &[part, ns] : read_since())
    first = std::min(first.value_or(ns), ns);
  return first;
}

bool count_anew(bool other_bridge) {
  Since since;
  if (other_bridge) {
    since = read_since();
    since.erase(k_sending);
  }
  return db::set_setting("names_since_ns", std::to_string(IC_API::time())) &&
         keep_since(since);
}

void begin(bool other_bridge) {
  // What was found, or is being asked, may be about another domain
  g_found = Found{};
  g_running_since = 0;
  ++g_check;
  if (webmail().empty()) return;
  if (!count_anew(other_bridge))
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
  dns::transform(ic_api, answer_of);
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
  g_gateway_ns = 0; // read again at the next check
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

// The check of the timer, now, and the last one forgotten. Replies how they
// still run by themselves: often, daily or not at all.
void dev_names_tick() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_controller(ic_api);
  g_began_ns = g_found.checked_ns = 0;
  tick();
  ic_api.to_wire(
      CandidTypeText{since() != 0 ? "often" : (daily() ? "daily" : "no")});
}

// How long the timer waits once the checks have gone on for so long
void dev_names_pause() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  uint64_t gone_on_ns = 0;
  ic_api.from_wire(CandidTypeNat64{&gone_on_ns});
  ic_api.to_wire(CandidTypeNat64{pause(gone_on_ns)});
}
#endif
