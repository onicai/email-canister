#include "rules.h"

#include <algorithm>
#include <set>
#include <utility>

#include "database.h"
#include "ic_api.h"
#include "jobs.h"
#include "rollout.h"
#include "setups.h"
#include "sha256.h"
#include "uploads.h"
#include "texts.h"

using database::k_second_ns;
using database::log;
using database::now;
using database::number;
using database::Query;
using database::require;
using database::run;

namespace {

const uint64_t k_max_approvers = 20;
const uint64_t k_max_group = 100;
const uint64_t k_max_new_per_day = 100;
const uint64_t k_max_wait_seconds = 30 * 86'400;
const int64_t k_max_open = 5; // proposals of one approver

// Principals that are no approver and no deployment: everyone, the IC itself,
// and this canister
bool reserved(const std::string &principal, const std::string &self) {
  return texts::nobody(principal) || principal == self;
}

std::string state(const char *name) {
  Query query("SELECT value FROM state WHERE name = ?", name);
  return query.next() ? query.text(0) : "";
}

void set_state(const char *name, const std::string &value) {
  run("INSERT INTO state VALUES(?1, ?2) ON CONFLICT(name) DO UPDATE SET "
      "value = ?2",
      name, value);
}

int64_t present_id() { return std::stoll(state("settings")); }

// Since when they hold, 0 for those of the installation
int64_t settings_since() {
  return number("SELECT coalesce(max(ended_ns), 0) FROM proposals "
                "WHERE kind = 'settings' AND state = 'done'");
}

std::string text_of(const std::string &name, const rules::Level &level) {
  return "; " + name + ": " + std::to_string(level.approvals) +
         " approvals, then " + std::to_string(level.wait_seconds) + " s";
}

std::string text_of(const std::string &name,
                    const std::vector<std::string> &canisters) {
  std::string text = "; " + name + ":";
  for (const std::string &canister : canisters)
    text += " " + canister;
  return canisters.empty() ? text + " none" : text;
}

std::string text_of(const std::string &name, uint64_t seconds) {
  return "; " + name + ": " + std::to_string(seconds) + " s";
}

// What the settings are, in full and in one order only: a proposal's hash
// covers it
std::string text_of(const rules::Settings &s) {
  std::string text = "settings: approvers";
  for (const std::string &approver : s.approvers)
    text += " " + approver;
  text += text_of("operators", s.operators) +
          "; creator: " + s.creator.value_or("none") +
          "; new deployments: " + std::to_string(s.new_per_day) + " a day" +
          "; sending canister: " + s.sender.value_or("none") +
          "; payer: " + s.payer.value_or("none") +
          "; excess to: " + s.excess_to.value_or("none");
  return text + text_of("group 1", s.first) + text_of("group 2", s.second) +
         text_of("routine", s.routine) + text_of("release", s.release) +
         text_of("urgent", s.urgent) + text_of("restore", s.restore) +
         text_of("settings", s.settings) + text_of("expire", s.expire_seconds) +
         text_of("hold", s.hold_seconds) +
         text_of("look again", s.look_again_seconds) +
         text_of("keep snapshots", s.keep_seconds);
}

void require_valid(const rules::Settings &s, const std::string &self) {
  require(!s.approvers.empty() && s.approvers.size() <= k_max_approvers,
          "there are 1 to 20 approvers");
  std::set<std::string> known;
  for (const std::string &approver : s.approvers) {
    require(!reserved(approver, self), approver + " cannot be an approver");
    require(known.insert(approver).second, approver + " is named twice");
  }
  // Whoever prepares does not decide
  require(s.operators.size() <= k_max_approvers,
          "there are at most 20 operators");
  for (const std::string &name : s.operators) {
    require(!reserved(name, self), name + " cannot be an operator");
    require(known.insert(name).second, name + " is named twice");
  }
  if (s.creator)
    require(!reserved(*s.creator, self) && !known.contains(*s.creator),
            *s.creator + " cannot be the creator");
  if (s.sender)
    require(!reserved(*s.sender, self) && s.sender->ends_with("-cai") &&
                !known.contains(*s.sender) && s.sender != s.creator,
            *s.sender + " cannot be the sending canister");
  // The payer can be the creator, or the one that gets the excess
  for (const auto &[canister, name] :
       {std::pair{s.payer, "the payer"},
        std::pair{s.excess_to, "the canister that gets the excess"}})
    if (canister)
      require(!reserved(*canister, self) && canister->ends_with("-cai") &&
                  !known.contains(*canister),
              *canister + " cannot be " + name);
  require(s.payer || !s.excess_to, "without a payer there is no excess");
  require(s.new_per_day <= k_max_new_per_day,
          "there are at most 100 new deployments a day");
  std::set<std::string> placed;
  for (const std::vector<std::string> &group : {s.first, s.second}) {
    require(group.size() <= k_max_group, "a group names at most 100");
    for (const std::string &canister : group) {
      require(!reserved(canister, self), canister + " is no deployment");
      require(placed.insert(canister).second, canister + " is in two groups");
    }
  }
  for (const rules::Level &level :
       {s.routine, s.release, s.urgent, s.restore, s.settings}) {
    // More than there are would refuse everything for ever, these settings'
    // own change included
    require(level.approvals >= 1 && level.approvals <= s.approvers.size(),
            "an action needs 1 approval up to every approver's");
    require(level.wait_seconds <= k_max_wait_seconds,
            "an action waits at most 30 days");
  }
  require(s.urgent.approvals >= s.release.approvals &&
              s.restore.approvals >= s.release.approvals,
          "an urgent release and a restore need at least the approvals of a "
          "release");
  // Or new settings would be a way around the other numbers and waits
  for (const rules::Level &level : {s.routine, s.release, s.urgent, s.restore})
    require(s.settings.approvals >= level.approvals &&
                s.settings.wait_seconds >= level.wait_seconds,
            "new settings need at least the approvals and the wait of every "
            "other action");
  require(s.expire_seconds >= 60 && s.expire_seconds <= 2 * k_max_wait_seconds,
          "a proposal expires after a minute to 60 days");
  // Less leaves no time to restore a bad version before mail comes in
  require(s.hold_seconds >= 600 && s.hold_seconds <= 1800,
          "a hold takes 10 to 30 minutes");
  require(s.look_again_seconds <= 86'400, "the last look is within a day");
  require(s.keep_seconds <= 3 * k_max_wait_seconds,
          "a snapshot is kept for at most 90 days");
}

int64_t store(const rules::Settings &settings) {
  run("INSERT INTO settings(routine_approvals, routine_wait, "
      "release_approvals, release_wait, urgent_approvals, urgent_wait, "
      "restore_approvals, restore_wait, settings_approvals, settings_wait, "
      "expire, hold, look_again, keep, creator, new_per_day, sender, payer, "
      "excess_to) "
      "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
      settings.routine.approvals, settings.routine.wait_seconds,
      settings.release.approvals, settings.release.wait_seconds,
      settings.urgent.approvals, settings.urgent.wait_seconds,
      settings.restore.approvals, settings.restore.wait_seconds,
      settings.settings.approvals, settings.settings.wait_seconds,
      settings.expire_seconds, settings.hold_seconds,
      settings.look_again_seconds, settings.keep_seconds,
      settings.creator.value_or(""), settings.new_per_day,
      settings.sender.value_or(""), settings.payer.value_or(""),
      settings.excess_to.value_or(""));
  const int64_t id = db::last_insert_id(database::connection());
  for (const std::string &approver : settings.approvers)
    run("INSERT INTO approvers VALUES(?, ?)", id, approver);
  for (const std::string &name : settings.operators)
    run("INSERT INTO operators VALUES(?, ?)", id, name);
  for (const std::string &canister : settings.first)
    run("INSERT INTO groups VALUES(?, ?, 1)", id, canister);
  for (const std::string &canister : settings.second)
    run("INSERT INTO groups VALUES(?, ?, 2)", id, canister);
  return id;
}

rules::Settings load(int64_t id) {
  Query row("SELECT routine_approvals, routine_wait, release_approvals, "
            "release_wait, urgent_approvals, urgent_wait, restore_approvals, "
            "restore_wait, settings_approvals, settings_wait, expire, hold, "
            "look_again, keep, creator, new_per_day, sender, payer, excess_to "
            "FROM settings WHERE id = ?",
            id);
  require(row.next(), "no such settings");
  const auto value = [&row](int column) {
    return static_cast<uint64_t>(row.integer(column));
  };
  rules::Settings s;
  s.routine = {value(0), value(1)};
  s.release = {value(2), value(3)};
  s.urgent = {value(4), value(5)};
  s.restore = {value(6), value(7)};
  s.settings = {value(8), value(9)};
  s.expire_seconds = value(10);
  s.hold_seconds = value(11);
  s.look_again_seconds = value(12);
  s.keep_seconds = value(13);
  const auto named = [&row](int column) {
    const std::string canister = row.text(column);
    return canister.empty() ? std::nullopt : std::optional{canister};
  };
  s.creator = named(14);
  s.new_per_day = value(15);
  s.sender = named(16);
  s.payer = named(17);
  s.excess_to = named(18);
  Query approvers(
      "SELECT principal FROM approvers WHERE settings = ? ORDER BY principal",
      id);
  while (approvers.next())
    s.approvers.push_back(approvers.text(0));
  Query operators(
      "SELECT principal FROM operators WHERE settings = ? ORDER BY principal",
      id);
  while (operators.next())
    s.operators.push_back(operators.text(0));
  Query groups("SELECT canister, number FROM groups WHERE settings = ? "
               "ORDER BY canister",
               id);
  while (groups.next())
    (groups.integer(1) == 1 ? s.first : s.second).push_back(groups.text(0));
  return s;
}

// Whether a job of it is open still, which looks at the parts it had then
bool in_hand(const std::string &deployment) {
  return number("SELECT count(*) FROM jobs WHERE canister = ? AND "
                "ended_ns = 0",
                deployment) != 0;
}

// Whether the canister is part of another deployment than this one. A webmail
// can go to another backend once its own deployment ended and no job of that
// can touch it any more, but a backend names its deployment until it is handed
// back. One that is being handed back by itself is taken too.
bool taken(const std::string &canister, const std::string &deployment) {
  if (setups::holds(canister) || (canister != deployment && in_hand(canister)))
    return true;
  Query row("SELECT d.canister, d.ended_ns = 0 OR p.part = 0 FROM parts p "
            "JOIN deployments d ON d.canister = p.deployment "
            "WHERE p.canister = ? AND d.canister != ?",
            canister, deployment);
  return row.next() && (row.integer(1) != 0 || in_hand(row.text(0)));
}

// Whether a deployment or a setup under way has it
bool in_use(const std::string &canister) {
  return setups::holds(canister) ||
         number("SELECT count(*) FROM parts WHERE canister = ? AND "
                "deployment != ''",
                canister) != 0;
}

// Whether it is the backend of a deployment, also of one that ended
bool is_deployment(const std::string &canister) {
  return number("SELECT count(*) FROM deployments WHERE canister = ?",
                canister) != 0;
}

// Adds the deployment, or begins anew with one that had ended. Replies false
// when something changed since the proposal, so that it cannot.
bool add_deployment(const rules::Deployment &added) {
  const std::vector<std::string> parts = {added.backend, added.webmail,
                                          added.domain};
  // Another proposal may have taken one of them meanwhile
  for (const std::string &canister : parts)
    if (!canister.empty() && taken(canister, added.backend)) {
      log("", added.backend + " is not added: " + canister +
                  " is part of another deployment, or is being handed back");
      return false;
    }
  if (in_hand(added.backend)) {
    log("", added.backend + " is not added: its last job has not ended yet");
    return false;
  }
  if (run("INSERT INTO deployments(canister, added_ns) VALUES(?, ?) "
          "ON CONFLICT(canister) DO UPDATE SET added_ns = excluded.added_ns, "
          "ended_ns = 0, passed = '', again = 0 WHERE ended_ns != 0",
          added.backend, now()) == 0) {
    log("", added.backend + " is not added: the manager has it already");
    return false;
  }
  // An approval of going back or of handing it back was for the parts it had
  rules::drop_proposals(added.backend);
  // One that is no part any more is kept until it has its own reserve again
  run("UPDATE parts SET deployment = '' WHERE deployment = ? AND "
      "canister NOT IN (?, ?, ?)",
      added.backend, added.backend, added.webmail, added.domain);
  run("DELETE FROM parts WHERE deployment = '' AND reserve = 0");
  for (size_t part = 0; part < parts.size(); ++part)
    if (!parts[part].empty())
      run("INSERT INTO parts(canister, deployment, part) VALUES(?, ?, ?) "
          "ON CONFLICT(canister) DO UPDATE SET part = excluded.part, "
          "deployment = excluded.deployment",
          parts[part], added.backend, part);
  return true;
}

std::string name_of(int64_t id) { return "proposal " + std::to_string(id); }

int64_t add(const std::string &who, const std::string &self,
            const std::string &kind, const std::string &text,
            const std::string &canister = "", int64_t settings = 0) {
  require(number("SELECT count(*) FROM proposals WHERE state = 'open' AND "
                 "proposed_by = ?",
                 who) < k_max_open,
          "you have 5 proposals open: cancel one first");
  run("INSERT INTO proposals(kind, canister, settings, present, text, hash, "
      "proposed_by, created_ns) VALUES(?, ?, ?, ?, ?, '', ?, ?)",
      kind, canister, settings, present_id(), text, who, now());
  const int64_t id = db::last_insert_id(database::connection());
  // The id and the canister too, so that an approval is for this one proposal
  const std::string covered = self + "\n" + std::to_string(id) + "\n" + text;
  run("UPDATE proposals SET hash = ? WHERE id = ?",
      sha256_hex(reinterpret_cast<const uint8_t *>(covered.data()),
                 covered.size()),
      id);
  log(who, "proposed " + name_of(id) + ": " + text);
  return id;
}

void end(int64_t id, const char *state) {
  run("UPDATE proposals SET state = ?, ended_ns = ? WHERE id = ?", state, now(),
      id);
  // A release that was not approved leaves nothing behind
  if (std::string(state) != "done") uploads::drop_release(id);
}

void void_resumes() {
  run("UPDATE proposals SET state = 'void', ended_ns = ? "
      "WHERE state = 'open' AND kind = 'resume'",
      now());
}

void carry_out(int64_t id) {
  Query row("SELECT kind, canister, settings, text, upgrade, webmail, domain "
            "FROM proposals WHERE id = ?",
            id);
  require(row.next(), "no such proposal");
  const std::string kind = row.text(0);
  // By the settings that decided it, which it may be about to change
  run("UPDATE proposals SET needed = ? WHERE id = ?",
      rules::level_of(rules::present(), kind).approvals, id);
  if (kind == "deployment") {
    const rules::Deployment added = {row.text(1), row.text(5), row.text(6)};
    // First, as the other open ones for this deployment end with it
    end(id, "done");
    if (!add_deployment(added)) {
      end(id, "void");
      return;
    }
  } else if (kind == "resume") {
    set_state("paused", "");
    // The time of the pause was no trouble of a new deployment that waits
    run("UPDATE jobs SET trouble_ns = 0 WHERE kind = 'setup' AND "
        "step = 'queued'");
    // The others are for this pause too, not for the next one
    end(id, "done");
    void_resumes();
  } else if (kind == "release" || kind == "urgent") {
    run("UPDATE releases SET approved_ns = ? WHERE proposal = ?", now(), id);
    run("INSERT INTO known SELECT sha256, version, 'backend' FROM releases "
        "WHERE proposal = ?1 UNION ALL SELECT webmail_sha256, version, "
        "'webmail' FROM releases WHERE proposal = ?1",
        id);
    rollout::begin(id);
  } else if (kind == "restore") {
    // An operator's proposal alone did not keep the snapshots
    if (const std::string why = jobs::not_restorable(row.integer(4));
        !why.empty()) {
      log("", name_of(id) + " is void: " + why);
      end(id, "void");
      return;
    }
    jobs::add_restore(id, row.integer(4));
    // The same once more would lose the mail that came in since the first
    run("UPDATE proposals SET state = 'void', ended_ns = ? "
        "WHERE state = 'open' AND kind = 'restore' AND upgrade = ? AND id <> ?",
        now(), row.integer(4), id);
  } else if (kind == "hand_back") {
    // A canister by itself can have come into use since
    if (!is_deployment(row.text(1)) && in_use(row.text(1))) {
      log("", name_of(id) + " is void: the canister is in use by now");
      end(id, "void");
      return;
    }
    jobs::add_hand_back(id, row.text(1));
  } else if (kind == "settings") {
    set_state("settings", std::to_string(row.integer(2)));
    uploads::drop_strangers(row.integer(2));
    // For good, also for when they become an approver again
    run("DELETE FROM approvals WHERE principal NOT IN "
        "(SELECT principal FROM approvers WHERE settings = ?) AND proposal IN "
        "(SELECT id FROM proposals WHERE state = 'open' AND id <> ?)",
        row.integer(2), id);
  } else {
    IC_API::trap("no such kind of proposal: " + kind);
  }
  end(id, "done");
  log("", name_of(id) + " took effect: " + row.text(3));
}

// Counts the open proposals' approvals again, by the present approvers and
// numbers, and ends those that can no longer take effect. Replies the one
// that is due first, or 0 when none is.
int64_t next_due() {
  const int64_t present = present_id();
  const rules::Settings settings = load(present);
  struct Open {
    int64_t id, made_by, created_ns;
    std::string kind;
  };
  std::vector<Open> open;
  {
    Query row("SELECT id, present, created_ns, kind FROM proposals "
              "WHERE state = 'open' ORDER BY id");
    while (row.next())
      open.push_back(
          {row.integer(0), row.integer(1), row.integer(2), row.text(3)});
  }
  int64_t first = 0;
  int64_t first_ns = 0;
  for (const Open &p : open) {
    const rules::Level &level = rules::level_of(settings, p.kind);
    // They replace all of the settings, so they could bring back an approver
    // that others took away meanwhile
    if (p.kind == "settings" && p.made_by != present) {
      end(p.id, "void");
      log("", name_of(p.id) + " is void: the settings changed since");
      continue;
    }
    const int64_t due = rules::due_ns(p.id, level);
    if (due == 0) {
      // One whose approver left with the last settings gets the whole time
      if (now() - std::max(p.created_ns, settings_since()) >=
          static_cast<int64_t>(settings.expire_seconds) * k_second_ns) {
        end(p.id, "expired");
        log("", name_of(p.id) + " expired without enough approvals");
      }
      continue;
    }
    if (due <= now() && (first == 0 || due < first_ns)) {
      first = p.id;
      first_ns = due;
    }
  }
  return first;
}

} // namespace

namespace rules {

void begin(const Settings &settings, const std::string &self) {
  require_valid(settings, self);
  set_state("settings", std::to_string(store(settings)));
  log("", "installed, with the " + text_of(present()));
}

Settings present() { return load(present_id()); }

bool is_approver(const std::string &principal) {
  return number("SELECT count(*) FROM approvers WHERE principal = ? AND "
                "settings = ?",
                principal, present_id()) != 0;
}

const char *const k_members_only = "approvers and operators only";

bool is_member(const std::string &principal) {
  return is_approver(principal) ||
         number("SELECT count(*) FROM operators WHERE principal = ? AND "
                "settings = ?",
                principal, present_id()) != 0;
}

bool enroll(const Deployment &deployment) { return add_deployment(deployment); }

const Level &level_of(const Settings &settings, const std::string &kind) {
  if (kind == "deployment" || kind == "resume") return settings.routine;
  if (kind == "release") return settings.release;
  if (kind == "urgent") return settings.urgent;
  if (kind == "restore") return settings.restore;
  // Handing a deployment back is as final as other settings
  return settings.settings;
}

int64_t due_ns(int64_t proposal, const Level &level) {
  Query last("SELECT at_ns FROM approvals WHERE proposal = ? "
             "ORDER BY at_ns LIMIT 1 OFFSET ?",
             proposal, level.approvals - 1);
  if (!last.next()) return 0;
  return std::max(last.integer(0), settings_since()) +
         static_cast<int64_t>(level.wait_seconds) * k_second_ns;
}

int64_t propose_deployment(const std::string &who, const std::string &self,
                           const Deployment &deployment) {
  std::set<std::string> named;
  std::string text = "add the deployment " + deployment.backend +
                     " with the webmail " + deployment.webmail;
  if (!deployment.domain.empty())
    text += " and the domain canister " + deployment.domain;
  for (const std::string &canister :
       {deployment.backend, deployment.webmail, deployment.domain}) {
    if (canister.empty()) continue; // it has no domain canister
    require(!reserved(canister, self), canister + " is no deployment's");
    require(named.insert(canister).second, canister + " is named twice");
    require(!taken(canister, deployment.backend),
            canister +
                " is part of another deployment, or is being handed back");
  }
  require(number("SELECT count(*) FROM deployments WHERE canister = ? AND "
                 "ended_ns = 0",
                 deployment.backend) == 0,
          "the manager has this deployment already");
  require(!in_hand(deployment.backend),
          "its last job has not ended yet: wait for that");
  const int64_t id = add(who, self, "deployment", text, deployment.backend);
  run("UPDATE proposals SET webmail = ?, domain = ? WHERE id = ?",
      deployment.webmail, deployment.domain, id);
  return id;
}

int64_t propose_resume(const std::string &who, const std::string &self) {
  require(!paused().empty(), "nothing is paused");
  return add(who, self, "resume", "go on after the pause");
}

int64_t propose_release(const std::string &who, const std::string &self,
                        const std::string &version, const std::string &sha256,
                        const std::string &webmail_sha256, bool urgent) {
  require(uploads::is_version(version), "a version is X.Y.Z");
  require(sha256 != webmail_sha256,
          "the backend and the webmail are two wasms");
  for (const std::string &wasm : {sha256, webmail_sha256}) {
    require(number("SELECT count(*) FROM releases WHERE version = ?1 OR "
                   "sha256 = ?2 OR webmail_sha256 = ?2",
                   version, wasm) == 0,
            "this version or this wasm is a release already, or proposed as "
            "one");
    // Else one name could stand for two wasms, here or in what people checked
    require(number("SELECT count(*) FROM known WHERE version = ? OR sha256 = ?",
                   version, wasm) == 0,
            "this version or this wasm was approved before: it takes a new "
            "one");
  }
  const int64_t id = add(who, self, urgent ? "urgent" : "release",
                         std::string(urgent ? "urgent release " : "release ") +
                             version + ", backend sha256 " + sha256 +
                             ", webmail sha256 " + webmail_sha256);
  uploads::make_release(who, id, version, sha256, webmail_sha256);
  return id;
}

int64_t propose_restore(const std::string &who, const std::string &self,
                        int64_t upgrade) {
  const std::string canister = jobs::restorable(upgrade);
  const int64_t id =
      add(who, self, "restore",
          "restore the snapshots from before job " + std::to_string(upgrade) +
              " on " + canister +
              " and its other parts, which loses the mail that came in since",
          canister);
  run("UPDATE proposals SET upgrade = ? WHERE id = ?", upgrade, id);
  return id;
}

int64_t propose_hand_back(const std::string &who, const std::string &self,
                          const std::string &canister,
                          const std::vector<std::string> &controllers) {
  // One that is left of a setup, or in no deployment for another reason, goes
  // back by itself. A part goes only with its deployment.
  const bool listed = is_deployment(canister);
  require(listed || !reserved(canister, self), canister + " is no canister");
  require(listed || !in_use(canister),
          "it is part of a deployment: name the backend");
  // The IC's most is 10. Without one, nobody could ever repair it.
  const std::set<std::string> sorted(controllers.begin(), controllers.end());
  require(!sorted.empty() && sorted.size() <= 10, "name 1 to 10 controllers");
  std::string text = listed ? "hand the deployment " + canister +
                                  ", with all its parts, back to"
                            : "hand the canister " + canister +
                                  ", which is in no deployment, "
                                  "back to";
  for (const std::string &controller : sorted) {
    require(!reserved(controller, self),
            controller + " cannot be its controller");
    text += " " + controller;
  }
  const int64_t id = add(who, self, "hand_back", text, canister);
  for (const std::string &controller : sorted)
    run("INSERT INTO controllers VALUES(?, ?)", id, controller);
  return id;
}

int64_t propose_settings(const std::string &who, const std::string &self,
                         const Settings &settings) {
  require_valid(settings, self);
  const int64_t id = store(settings);
  // As they are read back, so that the order of the approvers is one
  return add(who, self, "settings", text_of(load(id)), "", id);
}

void approve(const std::string &who, int64_t id, const std::string &hash) {
  Query row("SELECT state, hash FROM proposals WHERE id = ?", id);
  require(row.next(), "no such proposal");
  require(row.text(0) == "open", "the proposal is " + row.text(0));
  require(row.text(1) == hash, "the proposal has another hash");
  require(run("INSERT OR IGNORE INTO approvals VALUES(?, ?, ?)", id, who,
              now()) == 1,
          "you approved it already");
  log(who, "approved " + name_of(id));
  settle();
}

void cancel(const std::string &who, int64_t id) {
  Query row("SELECT state, kind, settings FROM proposals WHERE id = ?", id);
  require(row.next(), "no such proposal");
  const std::string kind = row.text(1);
  const bool withdrawn =
      row.text(0) == "done" && (kind == "release" || kind == "urgent");
  require(row.text(0) == "open" || withdrawn ||
              (row.text(0) == "done" && jobs::call_off(id)),
          "the proposal is " + row.text(0));
  // Or one stolen key could keep its own removal off for ever
  require(kind != "settings" ||
              number("SELECT count(*) FROM approvers WHERE settings = ? AND "
                     "principal = ?",
                     row.integer(2), who) != 0,
          "it takes you off the approvers, so you cannot cancel it");
  end(id, "cancelled");
  log(who,
      (withdrawn ? "withdrew the release of " : "cancelled ") + name_of(id));
}

void pause(const std::string &who, const std::string &why) {
  require(!why.empty() && why.size() <= 500, "say why, in 1 to 500 characters");
  require(paused().empty(), "it is paused already: " + paused());
  set_state("paused", why);
  log(who, "paused: " + why);
}

void halt(const std::string &why) {
  // Going on after an earlier pause is no answer to this failure
  void_resumes();
  const std::string before = paused();
  std::string text = before.empty() ? why : why + "; before that: " + before;
  if (text.size() > 500) {
    size_t end = 500; // not in the middle of a character
    while ((static_cast<uint8_t>(text[end]) & 0xC0) == 0x80)
      --end;
    text.resize(end);
  }
  set_state("paused", text);
  log("", "paused: " + why);
}

void drop_proposals(const std::string &canister) {
  if (run("UPDATE proposals SET state = 'void', ended_ns = ? "
          "WHERE state = 'open' AND canister = ?",
          now(), canister) != 0)
    log("", "the open proposals for " + canister +
                " are void: the deployment changed");
}

std::string paused() { return state("paused"); }

void settle() {
  while (const int64_t id = next_due())
    carry_out(id);
}

} // namespace rules
