// The creator's methods and entry points. Each checks its own caller: the
// inspection of a call runs on one node, and not for a call from another
// canister.

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include "api.h"
#include "database.h"
#include "ic_api.h"
#include "orders.h"
#include "schema.h"
#include "version.h"
#include "work.h"

using database::Query;
using orders::Order;

namespace {

const uint64_t k_max_page = 100;

std::string g_self;

std::string require_controller(IC_API &ic_api) {
  if (!ic_api.is_controller(ic_api.get_caller()))
    IC_API::trap("controllers only");
  return ic_api.get_caller().get_text();
}

bool is_staff(IC_API &ic_api) {
  return ic_api.is_controller(ic_api.get_caller()) ||
         orders::is_operator(ic_api.get_caller().get_text());
}

std::string require_staff(IC_API &ic_api) {
  if (!is_staff(ic_api)) IC_API::trap("controllers and operators only");
  return ic_api.get_caller().get_text();
}

CandidTypeRecord settings(orders::Settings &s) {
  CandidTypeRecord r;
  r.append("operators", CandidTypeVecPrincipal{&s.operators});
  r.append("per_day", CandidTypeNat64{&s.per_day});
  return r;
}

CandidTypeNat64 nat64(int64_t value) {
  return CandidTypeNat64{static_cast<uint64_t>(value)};
}

std::optional<std::string> given(const std::string &text) {
  if (text.empty()) return std::nullopt;
  return text;
}

CandidTypeRecord order_value(const Order &o, bool staff) {
  std::optional<uint64_t> ended;
  if (o.ended_ns != 0) ended = static_cast<uint64_t>(o.ended_ns);
  CandidTypeRecord r;
  r.append("id", nat64(o.id));
  r.append("person", CandidTypePrincipal{o.person});
  r.append("mail_domain", CandidTypeText{o.mail_domain});
  r.append("addresses", CandidTypeVecText{o.addresses});
  r.append("website", CandidTypeOptText{given(o.website)});
  r.append("claim_hash", CandidTypeVecNat8{o.claim_hash});
  r.append("backend", CandidTypeOptPrincipal{given(o.backend)});
  r.append("webmail", CandidTypeOptPrincipal{given(o.webmail)});
  r.append("domain", CandidTypeOptPrincipal{given(o.domain)});
  r.append("step", CandidTypeText{o.step});
  r.append("note", CandidTypeOptText{staff ? given(o.note) : std::nullopt});
  r.append("created_ns", nat64(o.created_ns));
  r.append("ended_ns", CandidTypeOptNat64{ended});
  return r;
}

// For the type of an empty list
Order no_order() {
  Order order;
  order.person = "aaaaa-aa";
  return order;
}

void reply_orders(IC_API &ic_api, const std::vector<Order> &found, bool staff) {
  std::vector<CandidType> values;
  for (const Order &order : found)
    values.push_back(order_value(order, staff));
  ic_api.to_wire(CandidTypeVecOf(order_value(no_order(), staff), values));
}

struct Page {
  int64_t before{INT64_MAX};
  int64_t limit{0};
};

Page read_page(IC_API &ic_api) {
  std::optional<uint64_t> before;
  uint64_t limit = 0;
  CandidTypeRecord in;
  in.append("before", CandidTypeOptNat64{&before});
  in.append("limit", CandidTypeNat64{&limit});
  ic_api.from_wire(in);
  Page page;
  if (before && *before < static_cast<uint64_t>(INT64_MAX))
    page.before = static_cast<int64_t>(*before);
  page.limit = static_cast<int64_t>(std::min(limit, k_max_page));
  return page;
}

void start(IC_API &ic_api) {
  g_self = ic_api.get_canister_self().get_text();
  database::open("creator.db", k_schema);
  work::start();
}

} // namespace

void canister_init() {
  IC_API ic_api(CanisterInit{std::string(__func__)}, false);
  std::string manager;
  orders::Settings first;
  CandidTypeRecord in;
  in.append("manager", CandidTypePrincipal{&manager});
  in.append("settings", settings(first));
  ic_api.from_wire(in);
  start(ic_api);
  orders::begin(g_self, manager, first);
}

void canister_post_upgrade() {
  IC_API ic_api(CanisterPostUpgrade{std::string(__func__)}, false);
  start(ic_api);
  database::log("", std::string("the creator was upgraded to ") + k_version);
}

void canister_inspect_message() {
  IC_API ic_api(CanisterInspectMessage{std::string(__func__)}, false);
  // Before a call costs anything. No public method is an update.
  if (!is_staff(ic_api) && orders::allowed(ic_api.get_caller().get_text()) == 0)
    IC_API::trap("you are not on the list of people who may order");
  ic_api.accept_message();
}

void change_settings() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  const std::string who = require_controller(ic_api);
  orders::Settings wanted;
  ic_api.from_wire(settings(wanted));
  orders::change(who, g_self, wanted);
  ic_api.to_wire();
}

void allow() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  const std::string who = require_staff(ic_api);
  std::string person;
  uint64_t deployments = 0;
  CandidArgs args;
  args.append(CandidTypePrincipal{&person});
  args.append(CandidTypeNat64{&deployments});
  ic_api.from_wire(args);
  orders::allow(who, person, deployments);
  ic_api.to_wire();
}

void order() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  Order wanted;
  wanted.person = ic_api.get_caller().get_text();
  if (orders::allowed(wanted.person) == 0)
    IC_API::trap("you are not on the list of people who may order");
  std::optional<std::string> website;
  CandidTypeRecord in;
  in.append("mail_domain", CandidTypeText{&wanted.mail_domain});
  in.append("addresses", CandidTypeVecText{&wanted.addresses});
  in.append("website", CandidTypeOptText{&website});
  in.append("claim_hash", CandidTypeVecNat8{&wanted.claim_hash});
  ic_api.from_wire(in);
  if (website && website->empty())
    IC_API::trap("give a website like https://www.example.com");
  wanted.website = website.value_or("");
  const Order placed = orders::place(wanted);
  work::wake();
  ic_api.to_wire(order_value(placed, false));
}

void my_orders() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  ic_api.from_wire();
  reply_orders(ic_api, orders::of(ic_api.get_caller().get_text()), false);
}

void all_orders() {
  IC_API ic_api(CanisterQuery{"orders"}, false);
  require_staff(ic_api);
  const Page page = read_page(ic_api);
  reply_orders(ic_api, orders::list(page.before, page.limit), true);
}

void people() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  require_staff(ic_api);
  ic_api.from_wire();
  const auto value = [](const std::string &person, int64_t may, int64_t did) {
    CandidTypeRecord r;
    r.append("person", CandidTypePrincipal{person});
    r.append("deployments", nat64(may));
    r.append("ordered", nat64(did));
    return r;
  };
  std::vector<CandidType> values;
  Query row("SELECT principal, deployments, (SELECT count(*) FROM orders WHERE "
            "person = principal) FROM people ORDER BY allowed_ns DESC");
  while (row.next())
    values.push_back(value(row.text(0), row.integer(1), row.integer(2)));
  ic_api.to_wire(CandidTypeVecOf(value("aaaaa-aa", 0, 0), values));
}

void events() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  require_staff(ic_api);
  const Page page = read_page(ic_api);
  const auto value = [](int64_t id, int64_t at_ns, const std::string &who,
                        const std::string &what) {
    CandidTypeRecord r;
    r.append("id", nat64(id));
    r.append("at_ns", nat64(at_ns));
    r.append("who", CandidTypeOptPrincipal{given(who)});
    r.append("what", CandidTypeText{what});
    return r;
  };
  std::vector<CandidType> values;
  Query row("SELECT id, at_ns, who, what FROM events WHERE id < ? "
            "ORDER BY id DESC LIMIT ?",
            page.before, page.limit);
  while (row.next())
    values.push_back(
        value(row.integer(0), row.integer(1), row.text(2), row.text(3)));
  ic_api.to_wire(CandidTypeVecOf(value(0, 0, "", ""), values));
}

void status() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  ic_api.from_wire();
  const orders::Settings present = orders::settings();
  CandidTypeRecord shown;
  shown.append("operators", CandidTypeVecPrincipal{present.operators});
  shown.append("per_day", CandidTypeNat64{present.per_day});
  CandidTypeRecord r;
  r.append("version", CandidTypeText{k_version});
  r.append("manager", CandidTypePrincipal{orders::manager()});
  r.append("settings", shown);
  r.append("left_today", nat64(orders::left_today()));
  r.append("cycles", CandidTypeNat{ic_api.get_canister_self_cycle_balance()});
  ic_api.to_wire(r);
}
