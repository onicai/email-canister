#include "database.h"

#include "ic_api.h"

namespace {

const char *const k_file = "manager.db";
const int64_t k_cache_kib = 4096;

sqlite3 *g_db = nullptr;
int64_t g_opened_ns = 0;

const char *const k_schema = R"sql(
BEGIN;

CREATE TABLE state(name TEXT PRIMARY KEY, value TEXT NOT NULL) WITHOUT ROWID;

-- Every settings that took effect or was proposed; state.settings names the
-- present one
CREATE TABLE settings(
  id INTEGER PRIMARY KEY,
  routine_approvals INTEGER NOT NULL, routine_wait INTEGER NOT NULL, -- seconds
  release_approvals INTEGER NOT NULL, release_wait INTEGER NOT NULL,
  urgent_approvals INTEGER NOT NULL, urgent_wait INTEGER NOT NULL,
  restore_approvals INTEGER NOT NULL, restore_wait INTEGER NOT NULL,
  settings_approvals INTEGER NOT NULL, settings_wait INTEGER NOT NULL,
  expire INTEGER NOT NULL, -- seconds, as the others
  hold INTEGER NOT NULL, look_again INTEGER NOT NULL, keep INTEGER NOT NULL,
  creator TEXT NOT NULL, -- the canister that asks for new deployments, or ''
  new_per_day INTEGER NOT NULL
);
CREATE TABLE approvers(
  settings INTEGER NOT NULL,
  principal TEXT NOT NULL,
  PRIMARY KEY(settings, principal)
) WITHOUT ROWID;
CREATE TABLE operators( -- they prepare, and decide nothing
  settings INTEGER NOT NULL,
  principal TEXT NOT NULL,
  PRIMARY KEY(settings, principal)
) WITHOUT ROWID;
CREATE TABLE groups( -- the deployments of group 1 and 2: rollout.h
  settings INTEGER NOT NULL,
  canister TEXT NOT NULL,
  number INTEGER NOT NULL,
  PRIMARY KEY(settings, canister)
) WITHOUT ROWID;

CREATE TABLE proposals(
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  -- deployment, resume, release, urgent, restore, hand_back or settings
  kind TEXT NOT NULL,
  canister TEXT NOT NULL DEFAULT '', -- of a deployment
  webmail TEXT NOT NULL DEFAULT '', -- of a deployment to add, and its domain
  domain TEXT NOT NULL DEFAULT '', -- canister, if it has one
  upgrade INTEGER NOT NULL DEFAULT 0, -- the job to undo
  settings INTEGER NOT NULL DEFAULT 0, -- the ones proposed
  present INTEGER NOT NULL, -- the settings when it was made
  text TEXT NOT NULL,
  hash TEXT NOT NULL,
  proposed_by TEXT NOT NULL,
  needed INTEGER NOT NULL DEFAULT 0, -- approvals, once it took effect
  created_ns INTEGER NOT NULL,
  state TEXT NOT NULL DEFAULT 'open',
  ended_ns INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX proposals_open ON proposals(id) WHERE state = 'open';
-- Every decision looks up since when the settings hold
CREATE INDEX proposals_settings ON proposals(ended_ns)
  WHERE kind = 'settings' AND state = 'done';
CREATE TABLE approvals(
  proposal INTEGER NOT NULL,
  principal TEXT NOT NULL,
  at_ns INTEGER NOT NULL,
  PRIMARY KEY(proposal, principal)
) WITHOUT ROWID;

CREATE TABLE controllers( -- that a deployment handed back gets
  proposal INTEGER NOT NULL,
  principal TEXT NOT NULL,
  PRIMARY KEY(proposal, principal)
) WITHOUT ROWID;

CREATE TABLE uploads(
  principal TEXT NOT NULL,
  program TEXT NOT NULL, -- backend or webmail
  size INTEGER NOT NULL,
  PRIMARY KEY(principal, program)
) WITHOUT ROWID;
CREATE TABLE upload_pieces(
  principal TEXT NOT NULL,
  program TEXT NOT NULL,
  number INTEGER NOT NULL,
  data BLOB NOT NULL,
  PRIMARY KEY(principal, program, number)
);

CREATE TABLE releases(
  proposal INTEGER PRIMARY KEY,
  version TEXT NOT NULL UNIQUE,
  sha256 TEXT NOT NULL UNIQUE, -- the backend's
  size INTEGER NOT NULL,
  webmail_sha256 TEXT NOT NULL UNIQUE,
  webmail_size INTEGER NOT NULL,
  approved_ns INTEGER NOT NULL DEFAULT 0,
  -- The last group it may go to: 0 for all but the present one
  reached INTEGER NOT NULL DEFAULT 0,
  since_ns INTEGER NOT NULL DEFAULT 0, -- since when
  -- When people confirmed the last check, so that it may go to everyone
  proven_ns INTEGER NOT NULL DEFAULT 0
);
CREATE TABLE release_pieces( -- 1 MiB each, as an install takes them
  proposal INTEGER NOT NULL,
  program TEXT NOT NULL,
  number INTEGER NOT NULL,
  data BLOB NOT NULL,
  PRIMARY KEY(proposal, program, number)
);

CREATE TABLE known( -- every release ever approved, also one withdrawn since
  sha256 TEXT PRIMARY KEY,
  version TEXT NOT NULL,
  program TEXT NOT NULL
) WITHOUT ROWID;

CREATE TABLE deployments(
  canister TEXT PRIMARY KEY, -- its backend
  added_ns INTEGER NOT NULL,
  ended_ns INTEGER NOT NULL DEFAULT 0, -- gets no more releases: rollout.h
  -- The release, by its backend's wasm, that passed its check here on all
  -- parts, and that nothing was installed or restored over since; or empty.
  -- Only rollout.cpp reads and writes it.
  passed TEXT NOT NULL DEFAULT '',
  again INTEGER NOT NULL DEFAULT 0 -- people asked for another try
) WITHOUT ROWID;
CREATE TABLE parts( -- the canisters of the deployments: jobs.h
  canister TEXT PRIMARY KEY,
  deployment TEXT NOT NULL, -- its backend; empty once it is no part any more
  part INTEGER NOT NULL,
  -- Its own freezing threshold in seconds, while the manager lowered it, and
  -- when to try to put it back
  reserve INTEGER NOT NULL DEFAULT 0,
  reserve_next_ns INTEGER NOT NULL DEFAULT 0
) WITHOUT ROWID;

CREATE TABLE setups( -- the new deployments that the creator asked for: setups.h
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  creator TEXT NOT NULL,
  number INTEGER NOT NULL, -- the creator's own for it
  request TEXT NOT NULL, -- all of it, to know the same one again
  backend TEXT NOT NULL,
  webmail TEXT NOT NULL,
  domain TEXT NOT NULL, -- canister, or empty
  website TEXT NOT NULL, -- of the domain canister, or empty
  mail_domain TEXT NOT NULL,
  addresses TEXT NOT NULL, -- of the webmail, each followed by a space
  claim_hash BLOB NOT NULL,
  created_ns INTEGER NOT NULL,
  UNIQUE(creator, number)
);

CREATE TABLE jobs( -- see jobs.h
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  kind TEXT NOT NULL,
  canister TEXT NOT NULL,
  step TEXT NOT NULL,
  note TEXT NOT NULL DEFAULT '',
  version TEXT NOT NULL,
  sha256 TEXT NOT NULL,
  webmail_sha256 TEXT NOT NULL,
  part INTEGER NOT NULL DEFAULT 0, -- the one in hand
  proposal INTEGER NOT NULL,
  of INTEGER NOT NULL,
  sent INTEGER NOT NULL DEFAULT 0,
  held_until_ns INTEGER NOT NULL DEFAULT 0,
  asked_ns INTEGER NOT NULL DEFAULT 0,
  asked_at INTEGER NOT NULL DEFAULT 0,
  next_ns INTEGER NOT NULL DEFAULT 0,
  tries INTEGER NOT NULL DEFAULT 0,
  unseen INTEGER NOT NULL DEFAULT 0,
  trouble_ns INTEGER NOT NULL DEFAULT 0,
  aside INTEGER NOT NULL DEFAULT 0,
  created_ns INTEGER NOT NULL,
  ended_ns INTEGER NOT NULL DEFAULT 0
);
CREATE TABLE job_parts( -- what a job does to each canister
  job INTEGER NOT NULL,
  part INTEGER NOT NULL,
  target TEXT NOT NULL, -- the canister
  old_sha256 TEXT NOT NULL DEFAULT '',
  snapshot TEXT NOT NULL DEFAULT '',
  snapshots_before TEXT NOT NULL DEFAULT '',
  delete_ns INTEGER NOT NULL DEFAULT 0, -- when to delete the snapshot
  deleted INTEGER NOT NULL DEFAULT 0, -- 1 once that is done
  undone INTEGER NOT NULL DEFAULT 0, -- 1 when this part went back by itself
  PRIMARY KEY(job, part)
) WITHOUT ROWID;
CREATE INDEX jobs_open ON jobs(id) WHERE ended_ns = 0;
CREATE INDEX jobs_canister ON jobs(canister, id);
CREATE INDEX jobs_proposal ON jobs(proposal);
CREATE INDEX job_snapshots ON job_parts(delete_ns) WHERE delete_ns != 0;

-- What happened. Nothing is ever changed or deleted here.
CREATE TABLE events(
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  at_ns INTEGER NOT NULL,
  who TEXT NOT NULL,
  what TEXT NOT NULL
);
CREATE TRIGGER events_unchanged BEFORE UPDATE ON events
  BEGIN SELECT RAISE(ABORT, 'an event stays as it is'); END;
CREATE TRIGGER events_kept BEFORE DELETE ON events
  BEGIN SELECT RAISE(ABORT, 'an event is kept'); END;

PRAGMA user_version = 1;
COMMIT;
)sql";
const int64_t k_schema_version = 1;

} // namespace

namespace database {

void open() {
  std::string error;
  g_db = db::open_file(k_file, k_cache_kib, true, error);
  if (g_db == nullptr) IC_API::trap(error);
  if (db::file_version(g_db) == 0 && !db::exec(g_db, k_schema))
    IC_API::trap(std::string("cannot create the database: ") +
                 sqlite3_errmsg(g_db));
  if (db::file_version(g_db) != k_schema_version)
    IC_API::trap("the database is another release's");
  g_opened_ns = now();
}

sqlite3 *connection() { return g_db; }

std::string mark() {
  return std::to_string(g_opened_ns) + "." +
         std::to_string(sqlite3_total_changes(g_db));
}

int64_t read(int64_t offset, int64_t length, std::vector<uint8_t> &out) {
  const int64_t size = db::read_file(k_file, offset, length, out);
  if (size < 0) IC_API::trap("the database cannot be read");
  return size;
}

bool Query::next() {
  const bool row = m_stmt.row();
  if (m_stmt.failed()) fail();
  return row;
}

std::vector<uint8_t> Query::blob(int column) {
  const auto *data = static_cast<const uint8_t *>(m_stmt.column_blob(column));
  if (data == nullptr) return {};
  return {data, data + m_stmt.column_bytes(column)};
}

void Query::fail() {
  IC_API::trap(std::string(sqlite3_errmsg(g_db)) + ": " + m_sql);
}

int64_t now() { return static_cast<int64_t>(IC_API::time()); }

void log(const std::string &who, const std::string &what) {
  run("INSERT INTO events(at_ns, who, what) VALUES(?, ?, ?)", now(), who, what);
}

} // namespace database
