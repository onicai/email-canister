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

#include "address_store.h"
#include "allowlist.h"
#include "api.h"
#include "db.h"
#include "dns.h"
#include "hold.h"
#include "ic_api.h"
#include "ic_async.h"
#include "lines.h"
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
// How often it looks whether the addresses still lead to the webmail, for good
const uint64_t k_watch_ns = k_hour_ns;
// Sign-in ends at an address when a second look, so much later, still finds that
// it leads elsewhere: a record that is being changed can be wrong for a moment
const uint64_t k_sure_ns = k_hour_ns / 6;
const size_t k_max_addresses = 10; // Internet Identity reads no more of them
// Where an address leads, as <address>.icp1.io
const char *const k_edge = ".icp1.io";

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
const char *const k_unknown = "unknown";         // no answer; asked again later

struct Name {
  std::string name;
  std::string canister; // that answers on it; empty for a website elsewhere
  std::string state = k_unknown;
  std::string problem;
};

using Hosts = std::vector<std::string>; // as "<priority> <host>"

// The priority is the domain's own choice: some providers fix it
bool same_hosts(const Hosts &a, const Hosts &b) {
  const auto names = [](const Hosts &hosts) {
    std::set<std::string> out;
    for (const std::string &host : hosts)
      out.insert(host.substr(host.find(' ') + 1));
    return out;
  };
  return names(a) == names(b);
}

struct Found {
  std::vector<Name> names;
  std::optional<std::vector<std::string>> mx_wanted; // none: no answer
  std::optional<std::vector<std::string>> mx_found;
  std::string problem; // why the webmail's addresses are not known
  std::optional<std::string> mail_domain; // as in Webmail below
  uint64_t checked_ns = 0;

  [[nodiscard]] bool mx_ready() const {
    return mx_wanted && mx_found && !mx_wanted->empty() &&
           same_hosts(*mx_wanted, *mx_found);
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
uint64_t g_began_ns = 0;      // the last one
uint64_t g_check = 0;         // its number; one that is not the last is void
uint64_t g_timer = 0;
// Since when an address where people sign in leads elsewhere, for one that did
// not lead here again since
std::map<std::string, uint64_t> g_wrong_ns;
// When each name was last given to the service, for one that keeps failing
std::map<std::string, uint64_t> g_registered_ns;
// The gateway's mail hosts, and when they were read
std::vector<std::string> g_gateway;
uint64_t g_gateway_ns = 0;

std::string webmail() { return db::setting("webmail"); }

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
  if (context == "cname") return dns::cname_answer(status, body);
  const std::string_view text(reinterpret_cast<const char *>(body.data()),
                              body.size());
  return context == "file" ? file_answer(status, text)
                           : service_answer(status, text);
}

#ifdef EMAIL_CANISTER_TEST_HOOKS
// The answers a test gave, by "GET <url>", "MX <name>" or "CNAME <name>", and
// what was asked. The test build asks nobody else, unless a test says so.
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

// The name's CNAME or MX records
IC_Task<dns::Answer> ask_dns(std::string name, uint16_t type) {
  const std::string context = type == dns::k_mx ? "mx" : "cname";
#ifdef EMAIL_CANISTER_TEST_HOOKS
  if (!g_real)
    co_return canned((type == dns::k_mx ? "MX " : "CNAME ") + name, context);
#endif
  co_return co_await dns::ask(dns::query(name, type), "names_transform",
                              context);
}

// The mail hosts of the name; none when they cannot be had
IC_Task<std::optional<std::vector<std::string>>> hosts_of(std::string name) {
  if (!dns::valid_name(name)) co_return std::nullopt;
  const dns::Answer answer = co_await ask_dns(name, dns::k_mx);
  if (answer.status == 502) co_return std::nullopt;
  co_return split_lines(answer.text);
}

// The gateway's, which rarely change: read once a day, and when the domain's
// are others
IC_Task<std::optional<std::vector<std::string>>>
gateway_hosts(std::optional<std::vector<std::string>> found) {
  if (g_gateway.empty() || !found || !same_hosts(*found, g_gateway) ||
      IC_API::time() - g_gateway_ns >= k_day_ns) {
    const std::optional<std::vector<std::string>> now =
        co_await hosts_of(k_gateway_name);
    if (now && !now->empty()) {
      g_gateway = *now;
      g_gateway_ns = IC_API::time();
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

// Whether the name's records lead to the canister now: ready, records or
// unknown. For an address where people sign in, also its CNAME record, which
// the service does not read: whoever answers there acts as those who sign in.
IC_Task<Name> records_of(std::string host, std::string canister,
                         bool signs_in) {
  Name out;
  out.name = host;
  out.canister = canister;
  const Said valid = co_await ask_service(host + "/validate");
  if (valid.status == 422) {
    out.state = k_records;
    out.problem = valid.error;
  } else if (valid.status == 200 && valid.canister != canister) {
    out.state = k_records;
    out.problem = "The TXT record _canister-id." + host +
                  " names another canister: " + valid.canister;
  } else if (valid.status == 200) {
    out.state = k_ready;
  }
  if (!signs_in || out.state != k_ready) co_return out;
  const dns::Answer cname = co_await ask_dns(host, dns::k_cname);
  if (cname.status == 502) {
    out.state = k_unknown;
  } else if (cname.text != host + k_edge) {
    out.state = k_records;
    out.problem = "The CNAME record of " + host + " does not lead to " + host +
                  k_edge + ", so nobody can sign in there. A proxy in front " +
                  "of it hides the record too.";
  }
  co_return out;
}

// A name that a canister of the deployment answers on
IC_Task<Name> look(std::string host, std::string canister, bool signs_in) {
  Name out;
  out.name = host;
  out.canister = canister;
  const Said known = co_await ask_service(host);
  if (known.status != 200 && known.status != 404) co_return out;
  const bool ours = known.canister == canister;
  if (ours && known.state == "registered") {
    g_registered_ns.erase(host);
    if (signs_in) co_return co_await records_of(host, canister, true);
    out.state = k_ready;
    co_return out;
  }
  if (ours && known.state == "registering") {
    out.state = k_registering;
    co_return out;
  }
  out = co_await records_of(host, canister, signs_in);
  if (out.state == k_ready) {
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

void run_from_now();

// What the webmail says of itself
struct Webmail {
  std::vector<std::string> domains; // the addresses that it answers on
  std::vector<std::string> sign_in; // those of them where people can sign in
  std::optional<std::string> mail_domain; // none: only controllers change them

  // The backend adds and removes it, and says whether people sign in there
  [[nodiscard]] bool ours(const std::string &host) const {
    return mail_domain && host.ends_with("." + *mail_domain);
  }
};

bool in(const std::vector<std::string> &all, const std::string &one) {
  return std::find(all.begin(), all.end(), one) != all.end();
}

IC_Task<std::optional<Webmail>> ask_webmail() {
  IC_CallResult<IC_CallReply> reply =
      co_await IC_Call::bounded_wait(CandidTypePrincipal{webmail()}, "info");
  if (!reply) co_return std::nullopt;
  Webmail out;
  CandidTypeRecord r;
  r.append("domains", CandidTypeVecText{&out.domains});
  r.append("sign_in", CandidTypeVecText{&out.sign_in});
  r.append("mail_domain", CandidTypeOptText{&out.mail_domain});
  reply->decode(r);
  co_return out;
}

// Calls one of the webmail's methods that change an address. Replies why it
// was refused, or empty.
IC_Task<std::string> tell_webmail(std::string method, CandidArgs args) {
  IC_CallResult<IC_CallReply> reply =
      co_await IC_Call::bounded_wait(CandidTypePrincipal{webmail()}, method)
          .with_args(args);
  co_return reply ? "" : reply.error().to_string();
}

void note(const Webmail &present) {
  if (!store::see_addresses(present.domains,
                            static_cast<int64_t>(IC_API::time())))
    IC_API::trap("could not store the webmail's addresses");
}

// Whether people can sign in at an address, where they could or could not until
// now, once a look found that its records lead here or not
bool allowed_now(const std::string &host, bool before, bool right) {
  if (right || !before) {
    g_wrong_ns.erase(host);
    return right;
  }
  const auto [since, first] = g_wrong_ns.emplace(host, IC_API::time());
  // The checks tell the admins what is wrong, and are the second look
  if (first) run_from_now();
  return IC_API::time() - since->second < k_sure_ns;
}

// Looks at the webmail's addresses, but not at a controller's that is the mail
// domain, which check() looks at itself, and has it allow or end the
// sign-in at those that are ours; the others only when `all`. Adds what it
// finds to `found`, which the caller keeps until this is done.
IC_Task<void> check_addresses(std::string domain, bool all, Found *found) {
  const std::optional<Webmail> own = co_await ask_webmail();
  if (!own) {
    found->problem = "The webmail did not say which addresses it has.";
    co_return;
  }
  note(*own);
  found->mail_domain = own->mail_domain;
  for (const std::string &host : own->domains) {
    const bool ours = own->ours(host);
    // One of ours is never left out: an admin can make it the mail domain too
    if (!dns::valid_name(host) || !(ours || (all && host != domain))) continue;
    const Name name = co_await look(host, webmail(), ours);
    std::erase_if(found->names, [&](const Name &n) { return n.name == host; });
    found->names.push_back(name);
    if (!ours || name.state == k_unknown) continue; // no answer changes nothing
    const bool before = in(own->sign_in, host);
    const bool now = allowed_now(host, before, name.state == k_ready);
    if (now == before) continue;
    CandidArgs args;
    args.append(CandidTypeText{host});
    args.append(CandidTypeBool{now});
    if (!(co_await tell_webmail("set_sign_in", args)).empty())
      found->problem =
          "The webmail did not take whether people can sign in at " + host +
          ". It is told again.";
  }
}

// One check of everything. Only one runs at a time.
IC_Task<void> check() {
  const uint64_t mine = ++g_check;
  g_running_since = g_began_ns = IC_API::time();
  Found found;
  const std::string domain = store::domain();
  if (dns::valid_name(domain)) {
    const std::string canister = db::setting("domain_canister");
    if (canister.empty())
      found.names.push_back(co_await look_at_website(domain));
    else found.names.push_back(co_await look(domain, canister, false));
  }
  co_await check_addresses(domain, true, &found);
  found.mx_found = co_await hosts_of(domain);
  found.mx_wanted = co_await gateway_hosts(found.mx_found);
  found.checked_ns = IC_API::time();
  // Another began meanwhile, as this one took very long, or the domain changed
  if (mine != g_check) co_return;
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
  IC_API::cancel_timer(g_timer); // one series of checks, not two
  if (began == 0) return;
  if (const uint64_t wait = pause(IC_API::time() - began))
    g_timer = IC_API::set_timer(wait, [] { tick(); });
}

// From now on the checks run by themselves, the first one in 10 minutes
void run_from_now() {
  if (!db::set_setting("names_since_ns", std::to_string(IC_API::time())))
    IC_API::trap("could not begin the checks of the domain's records");
  arm();
}

// The addresses alone, also when all works, and when the checks above ended or
// are begun again and again: an address whose records lead elsewhere since
// gives no sign-in any more, and one that is right again does.
IC_Async watch() {
  if (webmail().empty() || hold::active()) co_return;
  Found found;
  co_await check_addresses(store::domain(), false, &found);
}

// The checks above look at them too
void watch_by_timer() {
  if (!running() && IC_API::time() - g_found.checked_ns >= k_watch_ns / 2)
    watch();
}

// Without the results of a name that is gone, and of a check that runs
void forget(const std::string &name) {
  ++g_check;
  g_running_since = 0;
  std::erase_if(g_found.names, [&](const Name &n) { return n.name == name; });
  g_wrong_ns.erase(name);
  // Unless they are the second look at another one, which g_found does not know
  if (g_found.checked_ns != 0 && g_found.ready() && g_wrong_ns.empty())
    db::set_setting("names_since_ns", "");
}

IC_Async admin_address_async(std::string method, bool add) {
  IC_API ic_api(CanisterUpdate{method}, false);
  require_admin(ic_api);
  const std::string caller = ic_api.get_caller().get_text();
  std::string address;
  ic_api.from_wire(CandidTypeText{&address});
  if (webmail().empty()) IC_API::trap(k_not_told);
  address = lower(address);
  if (!dns::valid_name(address)) IC_API::trap("give one like mail.example.com");

  std::optional<Webmail> present = co_await ask_webmail();
  if (!present) IC_API::trap("the webmail does not answer, try again");
  if (!present->mail_domain)
    IC_API::trap("only controllers change this webmail's addresses");
  if (!present->ours(address))
    IC_API::trap("give an address under " + *present->mail_domain);
  const std::vector<std::string> &all = present->domains;
  if (add && address == store::domain())
    IC_API::trap("the mail domain cannot be a web address too");
  if (add && in(all, address))
    IC_API::trap("the webmail has this address already");
  if (add && all.size() >= k_max_addresses)
    IC_API::trap("at most " + std::to_string(k_max_addresses) + " addresses");
  note(*present);
  CandidArgs args;
  args.append(CandidTypeText{address});
  const std::string refused =
      co_await tell_webmail(add ? "add_domain" : "remove_domain", args);
  if (!refused.empty()) IC_API::trap("the webmail did not take it: " + refused);
  const auto now = static_cast<int64_t>(IC_API::time());
  if (!(add ? store::address_added(address, caller, now)
            : store::address_removed(address, now)))
    IC_API::trap("could not store the webmail's addresses");
  if (add) names::begin();
  else forget(address);
  ic_api.to_wire();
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
  r.append("ready", CandidTypeBool{g_found.ready()});
  r.append("problem", CandidTypeText{g_found.problem});
  r.append("mail_domain", CandidTypeOptText{g_found.mail_domain});
  r.append("checked_ns", CandidTypeOptNat64{checked});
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
  if (since() != 0)
    g_timer = IC_API::set_timer(60 * k_second_ns, [] { tick(); });
  if (webmail().empty()) return;
  IC_API::set_timer(90 * k_second_ns, watch_by_timer);
  IC_API::set_timer_recurring(k_watch_ns, watch_by_timer);
}

void begin() {
  // What was found, or is being asked, may be about another domain
  g_found = Found{};
  g_running_since = 0;
  ++g_check;
  if (!webmail().empty()) run_from_now();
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

// Another address for the webmail, or one less. People can sign in at a new one
// once the checks found that its DNS records lead to the webmail.
void admin_add_address() { admin_address_async("admin_add_address", true); }
void admin_remove_address() {
  admin_address_async("admin_remove_address", false);
}

// Checks them now
void admin_names_check() { admin_names_check_async(); }

void names_transform() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  dns::transform(ic_api, answer_of);
}

#ifdef EMAIL_CANISTER_TEST_HOOKS
// The answer to "GET <url>", "MX <name>" or "CNAME <name>", from now on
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
  g_gateway.clear(); // read again at the next check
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
  g_began_ns = g_found.checked_ns = 0;
  tick();
  ic_api.to_wire(CandidTypeBool{since() != 0});
}

// The hourly look at the addresses, now, or as if it were 10 minutes later
void dev_names_watch() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_controller(ic_api);
  bool later = false;
  ic_api.from_wire(CandidTypeBool{&later});
  if (later)
    for (auto &[host, since] : g_wrong_ns)
      since -= k_sure_ns;
  watch();
  ic_api.to_wire();
}

// How long the timer waits once the checks have gone on for so long
void dev_names_pause() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  uint64_t gone_on_ns = 0;
  ic_api.from_wire(CandidTypeNat64{&gone_on_ns});
  ic_api.to_wire(CandidTypeNat64{pause(gone_on_ns)});
}
#endif
