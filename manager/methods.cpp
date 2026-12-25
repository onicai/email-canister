// The approvers' methods and the canister's entry points. Each checks its own
// caller: the inspection of a call runs on one node, and not for a call from
// another canister.

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include "api.h"
#include "database.h"
#include "ic_api.h"
#include "ic_async.h"
#include "jobs.h"
#include "rollout.h"
#include "rules.h"
#include "schema.h"
#include "setups.h"
#include "steps.h"
#include "uploads.h"
#include "version.h"

namespace {

// Fits a query's reply, with room for the rest of it
const int64_t k_max_backup = 1'900'000;
const char *const k_approvers_only = "approvers only";

std::string g_self;

// The caller, once it is an approver
std::string require_approver(IC_API &ic_api) {
  std::string caller = ic_api.get_caller().get_text();
  if (!rules::is_approver(caller)) IC_API::trap(k_approvers_only);
  return caller;
}

// The same, for the methods that decide something. What is due comes first, as
// it may change who the approvers are.
std::string deciding_approver(IC_API &ic_api) {
  rules::settle();
  return require_approver(ic_api);
}

// The caller, once it is an approver or an operator: what they may do decides
// nothing by itself
std::string require_member(IC_API &ic_api) {
  std::string caller = ic_api.get_caller().get_text();
  if (!rules::is_member(caller)) IC_API::trap(rules::k_members_only);
  return caller;
}

std::string preparing_member(IC_API &ic_api) {
  rules::settle();
  return require_member(ic_api);
}

CandidTypeRecord level(rules::Level &level) {
  CandidTypeRecord r;
  r.append("approvals", CandidTypeNat64{&level.approvals});
  r.append("wait_seconds", CandidTypeNat64{&level.wait_seconds});
  return r;
}

// Reads a Settings argument into `s`
CandidTypeRecord settings(rules::Settings &s) {
  CandidTypeRecord r;
  r.append("approvers", CandidTypeVecPrincipal{&s.approvers});
  r.append("group_1", CandidTypeVecPrincipal{&s.first});
  r.append("group_2", CandidTypeVecPrincipal{&s.second});
  r.append("routine", level(s.routine));
  r.append("release", level(s.release));
  r.append("urgent", level(s.urgent));
  r.append("restore", level(s.restore));
  r.append("settings", level(s.settings));
  r.append("expire_seconds", CandidTypeNat64{&s.expire_seconds});
  r.append("hold_seconds", CandidTypeNat64{&s.hold_seconds});
  r.append("look_again_seconds", CandidTypeNat64{&s.look_again_seconds});
  r.append("keep_seconds", CandidTypeNat64{&s.keep_seconds});
  r.append("operators", CandidTypeVecPrincipal{&s.operators});
  r.append("creator", CandidTypeOptPrincipal{&s.creator});
  r.append("new_per_day", CandidTypeNat64{&s.new_per_day});
  return r;
}

IC_Async remove_address_async() {
  IC_API ic_api(CanisterUpdate{"remove_address"}, false);
  const std::string who = deciding_approver(ic_api);
  std::string canister;
  std::string address;
  CandidArgs args;
  args.append(CandidTypePrincipal{&canister});
  args.append(CandidTypeText{&address});
  ic_api.from_wire(args);
  database::Query part(
      "SELECT canister FROM parts WHERE deployment = ? AND part = ?", canister,
      jobs::k_webmail);
  if (!part.next()) IC_API::trap("not a deployment of the manager");
  const std::string webmail = part.text(0);
  // Its snapshot could bring the address back, and nobody would know
  if (database::number("SELECT count(*) FROM jobs WHERE canister = ? AND "
                       "ended_ns = 0 AND step NOT IN ('queued', 'watch')",
                       canister) != 0)
    IC_API::trap("a job changes this deployment: try again once it is done");

  IC_CallResult<IC_CallReply> info =
      co_await IC_Call::bounded_wait(CandidTypePrincipal{webmail}, "info");
  if (!info) IC_API::trap("info: " + info.error().to_string());
  std::vector<std::string> domains;
  CandidTypeRecord r;
  r.append("domains", CandidTypeVecText{&domains});
  info->decode(r);
  if (std::erase(domains, address) == 0)
    IC_API::trap("the webmail does not have this address");
  IC_CallResult<IC_CallReply> set =
      co_await IC_Call::bounded_wait(CandidTypePrincipal{webmail},
                                     "set_domains")
          .with_arg(CandidTypeVecText{domains});
  if (!set) IC_API::trap("set_domains: " + set.error().to_string());
  database::log(who, "removed the address " + address + " of " + canister);
  ic_api.to_wire();
}

void start(IC_API &ic_api) {
  g_self = ic_api.get_canister_self().get_text();
  database::open("manager.db", k_schema);
  steps::start(g_self);
}

} // namespace

void canister_init() {
  IC_API ic_api(CanisterInit{std::string(__func__)}, false);
  rules::Settings first;
  ic_api.from_wire(settings(first));
  start(ic_api);
  rules::begin(first, g_self);
}

void canister_post_upgrade() {
  IC_API ic_api(CanisterPostUpgrade{std::string(__func__)}, false);
  start(ic_api);
  database::log("", std::string("the manager was upgraded to ") + k_version);
}

void canister_inspect_message() {
  IC_API ic_api(CanisterInspectMessage{std::string(__func__)}, false);
  // Before a call costs anything. No public method is an update.
  // The creator's calls come from a canister, and so not through here.
  require_member(ic_api);
  ic_api.accept_message();
}

void upload_start() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  const std::string who = require_member(ic_api);
  std::string program;
  uint64_t size = 0;
  CandidArgs args;
  args.append(CandidTypeText{&program});
  args.append(CandidTypeNat64{&size});
  ic_api.from_wire(args);
  uploads::start(who, program, size);
  ic_api.to_wire();
}

void upload_chunk() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  const std::string who = require_member(ic_api);
  std::string program;
  uint64_t number = 0;
  std::vector<uint8_t> data;
  CandidArgs args;
  args.append(CandidTypeText{&program});
  args.append(CandidTypeNat64{&number});
  args.append(CandidTypeVecNat8{&data});
  ic_api.from_wire(args);
  const int64_t left = uploads::add(who, program, number, data);
  ic_api.to_wire(CandidTypeNat64{static_cast<uint64_t>(left)});
}

void propose() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  const std::string who = preparing_member(ic_api);

  std::string kind;
  std::string canister;
  std::string version;
  std::string sha256;
  std::string webmail_sha256;
  rules::Deployment added;
  std::optional<std::string> domain;
  bool urgent = false;
  uint64_t upgrade = 0;
  std::vector<std::string> controllers;
  rules::Settings proposed;
  CandidTypeRecord release;
  release.append("version", CandidTypeText{&version});
  release.append("backend_sha256", CandidTypeText{&sha256});
  release.append("webmail_sha256", CandidTypeText{&webmail_sha256});
  release.append("urgent", CandidTypeBool{&urgent});
  CandidTypeRecord deployment;
  deployment.append("backend", CandidTypePrincipal{&added.backend});
  deployment.append("webmail", CandidTypePrincipal{&added.webmail});
  deployment.append("domain", CandidTypeOptPrincipal{&domain});
  CandidTypeRecord hand_back;
  hand_back.append("canister", CandidTypePrincipal{&canister});
  hand_back.append("controllers", CandidTypeVecPrincipal{&controllers});
  CandidTypeVariant action{&kind};
  action.append("add_deployment", deployment);
  action.append("resume", CandidTypeNull{});
  action.append("release", release);
  action.append("restore", CandidTypeNat64{&upgrade});
  action.append("hand_back", hand_back);
  action.append("settings", settings(proposed));
  ic_api.from_wire(action);

  int64_t id = 0;
  added.domain = domain.value_or("");
  if (kind == "add_deployment")
    id = rules::propose_deployment(who, g_self, added);
  else if (kind == "resume") id = rules::propose_resume(who, g_self);
  else if (kind == "release")
    id = rules::propose_release(who, g_self, version, sha256, webmail_sha256,
                                urgent);
  else if (kind == "restore")
    id = rules::propose_restore(who, g_self, static_cast<int64_t>(upgrade));
  else if (kind == "hand_back")
    id = rules::propose_hand_back(who, g_self, canister, controllers);
  else id = rules::propose_settings(who, g_self, proposed);
  ic_api.to_wire(CandidTypeNat64{static_cast<uint64_t>(id)});
}

void set_up() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  rules::settle();
  const std::string who = ic_api.get_caller().get_text();
  if (rules::present().creator != who) IC_API::trap("the creator only");
  setups::Setup asked;
  asked.creator = who;
  uint64_t number = 0;
  std::optional<std::string> domain;
  std::optional<std::string> website;
  CandidTypeRecord in;
  in.append("number", CandidTypeNat64{&number});
  in.append("backend", CandidTypePrincipal{&asked.backend});
  in.append("webmail", CandidTypePrincipal{&asked.webmail});
  in.append("domain", CandidTypeOptPrincipal{&domain});
  in.append("website", CandidTypeOptText{&website});
  in.append("mail_domain", CandidTypeText{&asked.mail_domain});
  in.append("addresses", CandidTypeVecText{&asked.addresses});
  in.append("claim_hash", CandidTypeVecNat8{&asked.claim_hash});
  ic_api.from_wire(in);
  if (number > static_cast<uint64_t>(INT64_MAX))
    IC_API::trap("the number is too large");
  if (domain.has_value() != website.has_value())
    IC_API::trap("a domain canister needs its website, and only that one");
  asked.number = static_cast<int64_t>(number);
  asked.domain = domain.value_or("");
  asked.website = website.value_or("");
  const std::string state = setups::request(
      asked, g_self,
      steps::can_pay(ic_api.get_canister_liquid_cycle_balance()));
  steps::wake();
  ic_api.to_wire(CandidTypeText{state});
}

void approve() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  const std::string who = deciding_approver(ic_api);
  uint64_t id = 0;
  std::string hash;
  CandidArgs args;
  args.append(CandidTypeNat64{&id});
  args.append(CandidTypeText{&hash});
  ic_api.from_wire(args);
  rules::approve(who, static_cast<int64_t>(id), hash);
  steps::wake(); // it may have taken effect
  ic_api.to_wire();
}

void confirm_check() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  const std::string who = deciding_approver(ic_api);
  std::string version;
  uint64_t group = 0;
  CandidArgs args;
  args.append(CandidTypeText{&version});
  args.append(CandidTypeNat64{&group});
  ic_api.from_wire(args);
  rollout::confirm(who, version, static_cast<int64_t>(group));
  steps::wake();
  ic_api.to_wire();
}

void try_again() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  const std::string who = preparing_member(ic_api);
  std::string canister;
  ic_api.from_wire(CandidTypePrincipal{&canister});
  rollout::try_again(who, canister);
  steps::wake();
  ic_api.to_wire();
}

void cancel() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  const std::string who = deciding_approver(ic_api);
  uint64_t id = 0;
  ic_api.from_wire(CandidTypeNat64{&id});
  rules::cancel(who, static_cast<int64_t>(id));
  ic_api.to_wire();
}

void pause_upgrades() {
  IC_API ic_api(CanisterUpdate{"pause"}, false);
  const std::string who = deciding_approver(ic_api);
  std::string why;
  ic_api.from_wire(CandidTypeText{&why});
  rules::pause(who, why);
  ic_api.to_wire();
}

void remove_address() { remove_address_async(); }

void wake() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  require_member(ic_api);
  ic_api.from_wire();
  rules::settle();
  steps::wake();
  ic_api.to_wire();
}

void backup() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  require_approver(ic_api);
  uint64_t offset = 0;
  std::optional<std::string> mark;
  CandidTypeRecord in;
  in.append("offset", CandidTypeNat64{&offset});
  in.append("mark", CandidTypeOptText{&mark});
  ic_api.from_wire(in);
  const std::string present = database::mark();
  if (mark.value_or(present) != present)
    IC_API::trap("the database changed meanwhile: start the backup again");
  if (!mark && offset != 0)
    IC_API::trap("name the mark that came with the first piece");
  std::vector<uint8_t> data;
  const int64_t size =
      database::read(static_cast<int64_t>(offset), k_max_backup, data);
  CandidTypeRecord r;
  r.append("mark", CandidTypeText{present});
  r.append("size", CandidTypeNat64{static_cast<uint64_t>(size)});
  r.append("data", CandidTypeVecNat8{data});
  ic_api.to_wire(r);
}
