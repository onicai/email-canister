#include "db.h"

#include <cerrno>
#include <fcntl.h>
#include <map>
#include <sys/stat.h>
#include <unistd.h>

#include "ic_api.h"

namespace {

sqlite3 *g_control = nullptr;

const int64_t k_control_cache_kib = 16384;
const int64_t k_mailbox_cache_kib = 1024;
const size_t k_open_mailboxes = 32;

// The registry and the work index: what the timers, the SMTP handlers and
// post_upgrade read without opening a mailbox file. Version 1 is the layout
// of the first release that has a control.db; k_control_steps change it.
const char *const k_control_schema = R"sql(
CREATE TABLE settings(key TEXT PRIMARY KEY, value TEXT NOT NULL);

CREATE TABLE mailboxes(
  id INTEGER PRIMARY KEY,
  local TEXT NOT NULL UNIQUE,
  vacant INTEGER NOT NULL DEFAULT 0, -- purged: the address is free, and there is no file
  disabled INTEGER NOT NULL DEFAULT 0,
  quota_bytes INTEGER NOT NULL,
  used_bytes INTEGER NOT NULL DEFAULT 0, -- the file's mail and outbox, and the queue's
  message_count INTEGER NOT NULL DEFAULT 0,
  unseen INTEGER NOT NULL DEFAULT 0, -- unread messages in the Inbox
  uidvalidity INTEGER NOT NULL,
  next_uid INTEGER NOT NULL DEFAULT 1,
  modseq INTEGER NOT NULL DEFAULT 0,
  next_outbox_id INTEGER NOT NULL DEFAULT 1,
  file_bytes INTEGER NOT NULL DEFAULT 0,
  purging INTEGER NOT NULL DEFAULT 0, -- nothing opens the file meanwhile
  unparsed INTEGER NOT NULL DEFAULT 0, -- messages in the file waiting to be parsed
  quarantined INTEGER NOT NULL DEFAULT 0, -- messages in the file that cannot be parsed
  since_merge INTEGER NOT NULL DEFAULT 0,
  parse_id INTEGER NOT NULL DEFAULT 0, -- the message the parse attempts are for
  parse_attempts INTEGER NOT NULL DEFAULT 0,
  parse_error TEXT NOT NULL DEFAULT '', -- why the last attempt failed
  retry_after_ns INTEGER NOT NULL DEFAULT 0, -- no pump touches the file before; 0 once it opens
  outbox_due_ns INTEGER NOT NULL DEFAULT 0, -- 0 when nothing is waiting to be sent
  -- While the owner downloads the file, nothing writes to it until export_until_ns
  export_until_ns INTEGER NOT NULL DEFAULT 0,
  export_started_ns INTEGER NOT NULL DEFAULT 0, -- names the download, which a lapse ends
  export_principal TEXT NOT NULL DEFAULT '', -- who downloads: only they read and end it
  schema INTEGER NOT NULL DEFAULT 1, -- the file's schema version
  needs_repair TEXT NOT NULL DEFAULT '' -- why nothing may use the file; '' when fine
);
CREATE INDEX mailboxes_unparsed ON mailboxes(id) WHERE unparsed > 0;
CREATE INDEX mailboxes_outbox_due ON mailboxes(outbox_due_ns) WHERE outbox_due_ns > 0;
CREATE INDEX mailboxes_deferred ON mailboxes(retry_after_ns) WHERE retry_after_ns > 0;

-- Who may use a mailbox: every member reads, sends from and downloads it
CREATE TABLE members(
  mailbox_id INTEGER NOT NULL,
  principal TEXT NOT NULL,
  added_ns INTEGER NOT NULL,
  PRIMARY KEY (mailbox_id, principal)
) WITHOUT ROWID;
CREATE INDEX members_by_principal ON members(principal);

-- The names admins give principals, shown to the members of a mailbox
CREATE TABLE people(principal TEXT PRIMARY KEY, name TEXT NOT NULL);

-- A message is stored once for all its recipients on this domain
CREATE TABLE queue_bodies(
  id INTEGER PRIMARY KEY,
  raw BLOB NOT NULL,
  recipients INTEGER NOT NULL
);

CREATE TABLE queue(
  id INTEGER PRIMARY KEY,
  mailbox_id INTEGER NOT NULL,
  body_id INTEGER NOT NULL,
  envelope_from TEXT NOT NULL,
  rfc_message_id TEXT NOT NULL,
  dedupe_key TEXT NOT NULL,
  received_ns INTEGER NOT NULL,
  raw_bytes INTEGER NOT NULL,
  attempts INTEGER NOT NULL DEFAULT 0,
  quarantined INTEGER NOT NULL DEFAULT 0,
  last_error TEXT NOT NULL DEFAULT '',
  UNIQUE(mailbox_id, envelope_from, dedupe_key)
);
CREATE INDEX queue_waiting ON queue(id) WHERE quarantined = 0;

-- What arrived recently, so that a redelivery is recognized after its move
CREATE TABLE dedupe(
  id INTEGER PRIMARY KEY,
  mailbox_id INTEGER NOT NULL,
  envelope_from TEXT NOT NULL,
  dedupe_key TEXT NOT NULL,
  at_ns INTEGER NOT NULL,
  UNIQUE(mailbox_id, envelope_from, dedupe_key)
);
CREATE INDEX dedupe_by_time ON dedupe(at_ns);

-- What each principal sent recently, by client_id, whatever became of the
-- message or their membership since: a retry is answered with that message,
-- and refused from another of their mailboxes
CREATE TABLE sends(
  id INTEGER PRIMARY KEY,
  principal TEXT NOT NULL,
  client_id TEXT NOT NULL,
  mailbox_id INTEGER NOT NULL,
  outbox_id INTEGER NOT NULL,
  at_ns INTEGER NOT NULL,
  UNIQUE(principal, client_id)
);
CREATE INDEX sends_by_time ON sends(at_ns);
CREATE INDEX sends_by_message ON sends(mailbox_id, outbox_id);

PRAGMA user_version = 1;
)sql";

// A mailbox: its mail and outbox, and counters that copy the registry's, so
// that the file stands on its own
const char *const k_mailbox_schema = R"sql(
CREATE TABLE counters(
  id INTEGER PRIMARY KEY CHECK (id = 1),
  message_count INTEGER NOT NULL,
  uidvalidity INTEGER NOT NULL,
  next_uid INTEGER NOT NULL,
  modseq INTEGER NOT NULL,
  next_outbox_id INTEGER NOT NULL,
  unseen INTEGER NOT NULL
);
INSERT INTO counters VALUES(1, 0, 0, 1, 0, 1, 0);

CREATE TABLE messages(
  id INTEGER PRIMARY KEY AUTOINCREMENT, -- never reused in this file: parse_id names one
  uid INTEGER NOT NULL UNIQUE,
  state INTEGER NOT NULL,
  flags INTEGER NOT NULL DEFAULT 0,
  modseq INTEGER NOT NULL,
  received_ns INTEGER NOT NULL,
  envelope_from TEXT NOT NULL,
  rfc_message_id TEXT NOT NULL,
  dedupe_key TEXT NOT NULL,
  raw_bytes INTEGER NOT NULL,
  format INTEGER NOT NULL DEFAULT 0,
  attempts INTEGER NOT NULL DEFAULT 0,
  last_error TEXT NOT NULL DEFAULT '',
  subject TEXT NOT NULL DEFAULT '',
  sender TEXT NOT NULL DEFAULT '',
  sent_at INTEGER NOT NULL DEFAULT 0,
  attachments INTEGER NOT NULL DEFAULT 0,
  preview TEXT NOT NULL DEFAULT '',
  UNIQUE(envelope_from, dedupe_key)
);
CREATE INDEX messages_unparsed ON messages(id) WHERE state = 0;

-- Which members opened a message, and when
CREATE TABLE seen_by(
  uid INTEGER NOT NULL,
  principal TEXT NOT NULL,
  at_ns INTEGER NOT NULL,
  PRIMARY KEY (uid, principal)
) WITHOUT ROWID;

CREATE TABLE bodies(id INTEGER PRIMARY KEY, raw BLOB NOT NULL);

CREATE VIRTUAL TABLE fts USING
  fts5(subject, sender, body, content='', contentless_delete=1);
INSERT INTO fts(fts, rank) VALUES('automerge', 0);
INSERT INTO fts(fts, rank) VALUES('crisismerge', 64);

CREATE TABLE outbox(
  id INTEGER PRIMARY KEY,
  client_id TEXT NOT NULL, -- the sender's: theirs alone
  sent_by TEXT NOT NULL, -- the member who sent it
  key_prefix TEXT NOT NULL, -- the bridge key without the generation
  state INTEGER NOT NULL,
  generation INTEGER NOT NULL DEFAULT 0,
  attempts INTEGER NOT NULL DEFAULT 0,
  created_ns INTEGER NOT NULL,
  first_attempt_ns INTEGER NOT NULL DEFAULT 0,
  next_attempt_ns INTEGER NOT NULL,
  last_error TEXT NOT NULL DEFAULT '',
  recipients_to TEXT NOT NULL,
  recipients_cc TEXT NOT NULL,
  recipients_bcc TEXT NOT NULL,
  subject TEXT NOT NULL,
  attachments INTEGER NOT NULL,
  bytes INTEGER NOT NULL,
  UNIQUE(sent_by, client_id)
);
CREATE INDEX outbox_due ON outbox(next_attempt_ns) WHERE state IN (0, 1);

CREATE TABLE outbox_bodies(id INTEGER PRIMARY KEY, html TEXT NOT NULL);

CREATE TABLE outbox_attachments(
  id INTEGER PRIMARY KEY,
  outbox_id INTEGER NOT NULL,
  filename TEXT NOT NULL,
  content BLOB NOT NULL
);
CREATE INDEX outbox_attachments_by_message ON outbox_attachments(outbox_id);

PRAGMA user_version = 1;
)sql";

// The changes to a mailbox file after version 1: step i takes a file from
// version i + 1 to i + 2. The test build adds some. A new step also updates
// the schema versions in docs/design.md and the upgrade test,
// test/canister/test_release_upgrade.py.
std::vector<std::string> g_steps = {
    // Version 2: the Trash and Spam folders, and the senders blocked. Every
    // message is in the Inbox, so the counters stay as they are; the index
    // holds only the mail out of it, and the messages table is small.
    R"sql(
ALTER TABLE messages ADD COLUMN folder INTEGER NOT NULL DEFAULT 0; -- 0 Inbox, 1 Trash, 2 Spam
ALTER TABLE messages ADD COLUMN folder_ns INTEGER NOT NULL DEFAULT 0; -- when it left the Inbox, or a member put it back
CREATE INDEX messages_filed ON messages(folder, uid) WHERE folder != 0;
CREATE INDEX messages_expiring ON messages(folder_ns) WHERE folder != 0;

-- Mail from these addresses goes to Spam
CREATE TABLE blocked(
  address TEXT PRIMARY KEY, -- in lower case
  blocked_by TEXT NOT NULL,
  at_ns INTEGER NOT NULL
) WITHOUT ROWID;
)sql",
    // Version 3: each message's From address, so the list can block its
    // sender. A new column only, so no row is rewritten: mail parsed before
    // has the address in its sender text, where the list reads it.
    R"sql(
ALTER TABLE messages ADD COLUMN sender_address TEXT NOT NULL DEFAULT ''; -- set by the parse
)sql",
    // Version 4: an index of the Inbox, so that its list reads no mail in
    // Trash or Spam. From this version on, a move into the Inbox sets
    // folder_ns, which tells the parse a member put the message there.
    R"sql(
CREATE INDEX messages_inbox ON messages(uid) WHERE folder = 0;
)sql",
    // Version 5: the calendar. Each event is the VEVENT block the webmail
    // wrote, with the span it covers in UTC seconds for a window's list;
    // zones holds the VTIMEZONE blocks the events name, and event_zones
    // which event names which, so that a zone no event names is dropped.
    R"sql(
CREATE TABLE events(
  id INTEGER PRIMARY KEY, -- the cursor of a page
  uid TEXT NOT NULL UNIQUE,
  vevent TEXT NOT NULL,
  starts INTEGER NOT NULL,
  ends INTEGER NOT NULL, -- far ahead for a repeat that never ends
  modified_ns INTEGER NOT NULL
);
CREATE INDEX events_by_end ON events(ends);
CREATE TABLE zones(tzid TEXT PRIMARY KEY, block TEXT NOT NULL) WITHOUT ROWID;
CREATE TABLE event_zones(
  event_id INTEGER NOT NULL,
  tzid TEXT NOT NULL,
  PRIMARY KEY(event_id, tzid)
) WITHOUT ROWID;
CREATE INDEX event_zones_by_zone ON event_zones(tzid);
)sql",
    // Version 6: each box keeps mail for a window of its own. The cleanup
    // reads the expired mail of one folder at a time, the Inbox mail by its
    // arrival or by when a member put it back, and the sent mail by when it
    // was written or, later, done with; messages_folder_age
    // replaces messages_expiring, which read Trash and Spam together. Inbox
    // and sent mail a member keeps for ever is in neither of theirs.
    R"sql(
DROP INDEX messages_expiring;
ALTER TABLE messages ADD COLUMN kept INTEGER NOT NULL DEFAULT 0; -- 1: a member keeps it in the Inbox for ever
CREATE INDEX messages_folder_age ON messages(folder, folder_ns) WHERE folder != 0;
CREATE INDEX messages_inbox_age ON messages(max(received_ns, folder_ns)) WHERE folder = 0 AND kept = 0;
ALTER TABLE outbox ADD COLUMN done_ns INTEGER NOT NULL DEFAULT 0; -- when it was sent, rejected or became unknown
ALTER TABLE outbox ADD COLUMN kept INTEGER NOT NULL DEFAULT 0; -- 1: a member keeps it for ever
CREATE INDEX outbox_age ON outbox(max(created_ns, done_ns)) WHERE state NOT IN (0, 1) AND kept = 0;
)sql",
    // Version 7: invitations that came by mail. Each one's event is in
    // events, under a uid of the canister's own, until a member deletes it:
    // the row then stays, so that a later update does not bring it back. Its
    // time zones are apart from those members' events name: a sender's zone
    // moves no other event. A message remembers the invitation it brought.
    R"sql(
CREATE TABLE invitations(
  uid TEXT PRIMARY KEY, -- the event's: the sender, the organizer and the sender's own uid, hashed
  sender TEXT NOT NULL, -- the From address, in lower case
  series TEXT NOT NULL, -- of one date of a repeating event, that event's uid
  date TEXT NOT NULL, -- and the date, as its EXDATE line names it
  sequence INTEGER NOT NULL,
  stamp INTEGER NOT NULL, -- DTSTAMP, in UTC seconds
  state INTEGER NOT NULL -- 0 not answered, 1 accepted, 2 deleted by a member, 3 a date its sender took out
) WITHOUT ROWID;
CREATE INDEX invitations_series ON invitations(series) WHERE series != '';
CREATE INDEX invitations_unanswered ON invitations(uid) WHERE state = 0;
CREATE TABLE invitation_zones(
  uid TEXT NOT NULL,
  tzid TEXT NOT NULL,
  block TEXT NOT NULL,
  PRIMARY KEY(uid, tzid)
) WITHOUT ROWID;
ALTER TABLE messages ADD COLUMN invite TEXT NOT NULL DEFAULT ''; -- the uid of the invitation it brought
)sql",
    // Version 8: what an answer to an invitation needs, whom it goes to and
    // the sender's own uid of the event. Rows from before stay empty until
    // their sender updates them.
    R"sql(
ALTER TABLE invitations ADD COLUMN organizer TEXT NOT NULL DEFAULT ''; -- the address an answer goes to, in lower case, or empty
ALTER TABLE invitations ADD COLUMN source TEXT NOT NULL DEFAULT ''; -- the sender's uid of the event
)sql",
    // Version 9: a cancelled invitation's event leaves the calendar, where it
    // stayed marked STATUS:CANCELLED before. Its row stays, called off, so
    // that an older copy does not bring it back; a cancelled repeat keeps no
    // rows of its dates, which a later copy of it would leave out.
    R"sql(
UPDATE invitations SET state = 3 WHERE state < 2 AND uid IN (SELECT uid FROM events WHERE instr(vevent, char(13, 10) || 'STATUS:CANCELLED' || char(13, 10)) > 0);
DELETE FROM invitation_zones WHERE uid IN (SELECT uid FROM invitations WHERE series IN (SELECT uid FROM invitations WHERE state = 3 AND series = ''));
DELETE FROM events WHERE uid IN (SELECT uid FROM invitations WHERE series IN (SELECT uid FROM invitations WHERE state = 3 AND series = ''));
DELETE FROM invitations WHERE series IN (SELECT uid FROM invitations WHERE state = 3 AND series = '');
DELETE FROM invitation_zones WHERE uid IN (SELECT uid FROM invitations WHERE state = 3);
DELETE FROM events WHERE uid IN (SELECT uid FROM invitations WHERE state = 3);
)sql",
    // Version 10: the answers of the guests of members' events, kept apart
    // from the events so that a member's save keeps them, with when each was
    // sent, so that an older answer that comes later changes nothing
    R"sql(
CREATE TABLE guest_answers(
  uid TEXT NOT NULL, -- the event's
  guest TEXT NOT NULL, -- the address, in lower case
  stamp INTEGER NOT NULL, -- the answer's DTSTAMP, in UTC seconds
  answer TEXT NOT NULL, -- ACCEPTED, DECLINED or TENTATIVE
  PRIMARY KEY(uid, guest)
) WITHOUT ROWID;
)sql",
    // Version 11: the SEQUENCE each guest answered, which orders their
    // answers before the DTSTAMP does (RFC 5546 2.1.5). An answer recorded
    // before has 0: any answer to a later version of the event follows it.
    R"sql(
ALTER TABLE guest_answers ADD COLUMN sequence INTEGER NOT NULL DEFAULT 0; -- of the event the answer is to
)sql",
    // Version 12: the bridge an attempt went to, which is asked for its
    // outcome also after the deployment was given another one; since when a
    // bridge has answered that the message must wait; and the addresses a
    // sent message did not reach, as the bridge reported them.
    R"sql(
ALTER TABLE outbox ADD COLUMN bridge TEXT NOT NULL DEFAULT ''; -- empty while no bridge can have sent this attempt, and in an attempt from before
ALTER TABLE outbox ADD COLUMN later_ns INTEGER NOT NULL DEFAULT 0; -- the first time this attempt was told to wait
CREATE TABLE outbox_failures(
  outbox_id INTEGER NOT NULL,
  address TEXT NOT NULL, -- as the message has it
  kind TEXT NOT NULL, -- bounced or complained
  reason TEXT NOT NULL,
  at_ns INTEGER NOT NULL,
  PRIMARY KEY(outbox_id, address, kind)
) WITHOUT ROWID;
)sql",
    // Version 13: drafts, of members and of their AI agents (draft_store.h)
    R"sql(
CREATE TABLE drafts(
  id INTEGER PRIMARY KEY, -- control.db's next_draft_id: never reused, as a page may still show one that is gone
  revision INTEGER NOT NULL DEFAULT 1,
  recipients_to TEXT NOT NULL,
  recipients_cc TEXT NOT NULL,
  recipients_bcc TEXT NOT NULL,
  subject TEXT NOT NULL,
  bytes INTEGER NOT NULL, -- of the texts, as counted in the quota
  written_by TEXT NOT NULL, -- the member, or the one whose agent wrote it
  agent TEXT NOT NULL, -- the agent's name then, or empty
  changed_by TEXT NOT NULL DEFAULT '', -- the member who changed it last
  created_ns INTEGER NOT NULL,
  changed_ns INTEGER NOT NULL,
  body TEXT NOT NULL -- plain text; last, so that the rest is read without it
);
)sql",
};

// The changes to control.db after version 1: step i takes it from version
// i + 1 to i + 2, at init and post_upgrade
const std::vector<const char *> k_control_steps = {
    // Version 2: the mailboxes whose expired Trash and Spam mail the ingest
    // pump deletes
    R"sql(
ALTER TABLE mailboxes ADD COLUMN clean_due INTEGER NOT NULL DEFAULT 0; -- marks since the last cleanup: expired Trash and Spam mail may wait for the pump
CREATE INDEX mailboxes_clean_due ON mailboxes(id) WHERE clean_due > 0;
)sql",
    // Version 3: the calendars shared by a secret address, by its token, so
    // that a feed request opens only its own mailbox's file. The token is
    // kept here only, so a downloaded mailbox file carries no live address.
    R"sql(
CREATE TABLE feeds(mailbox_id INTEGER PRIMARY KEY, token TEXT NOT NULL UNIQUE);
)sql",
    // Version 4: how many days each box keeps mail, 0 for ever. Inbox and
    // sent mail were kept for ever before: their windows count from the
    // setting retention_since_ns, which open() sets to the upgrade's time, so
    // that no old mail goes at the first cleanup.
    R"sql(
ALTER TABLE mailboxes ADD COLUMN inbox_days INTEGER NOT NULL DEFAULT 30; -- then it moves to Trash
ALTER TABLE mailboxes ADD COLUMN sent_days INTEGER NOT NULL DEFAULT 30;
ALTER TABLE mailboxes ADD COLUMN spam_days INTEGER NOT NULL DEFAULT 30; -- from its arrival
ALTER TABLE mailboxes ADD COLUMN trash_days INTEGER NOT NULL DEFAULT 30; -- from when it left the Inbox
)sql",
    // Version 5: the picture behind each member's webmail (background_store.h)
    R"sql(
CREATE TABLE backgrounds(
  principal TEXT PRIMARY KEY,
  kind INTEGER NOT NULL, -- 1 none, 2 a picture; no row is the default
  mime TEXT NOT NULL,
  data BLOB -- the picture; null unless kind is 2
);
)sql",
    // Version 6: whether each member's webmail is light or dark (theme_store.h)
    R"sql(
CREATE TABLE themes(
  principal TEXT PRIMARY KEY,
  theme INTEGER NOT NULL -- 1 light, 2 dark; no row follows the system
);
)sql",
    // Version 7: what a swipe across a message row does in each member's
    // webmail (swipe_store.h)
    R"sql(
CREATE TABLE swipes(
  principal TEXT PRIMARY KEY,
  to_left INTEGER NOT NULL, -- 0 Trash, 1 Spam, 2 Keep for ever, 3 Mark
  to_right INTEGER NOT NULL -- read, 4 none; no row: Trash left, Spam right
);
)sql",
    // Version 8: video meeting rooms for calendar events, the room each
    // mailbox's new events start with, and each member's OpenChat user id
    // (meeting_store.h)
    R"sql(
CREATE TABLE meeting_rooms(
  id INTEGER PRIMARY KEY AUTOINCREMENT, -- never reused: an edit names its room
  mailbox INTEGER NOT NULL, -- 0: the deployment's, which an admin sets up
  name TEXT NOT NULL,
  link TEXT NOT NULL -- with ?code= only when guests get the invite code
);
CREATE INDEX meeting_rooms_mailbox ON meeting_rooms(mailbox);
CREATE TABLE meeting_presets(
  mailbox INTEGER PRIMARY KEY,
  kind INTEGER NOT NULL, -- 1 none, 2 a direct chat, 3 room; no row: not chosen
  room INTEGER NOT NULL -- the room of kind 3, else 0
);
CREATE TABLE openchat_ids(
  principal TEXT PRIMARY KEY,
  user_id TEXT NOT NULL
);
)sql",
    // Version 9: who was given the admin role. The controllers have it
    // without a row.
    R"sql(
CREATE TABLE admins(principal TEXT PRIMARY KEY) WITHOUT ROWID;
)sql",
    // Version 10: the members' AI agents, and the mailboxes each may use
    // (agent_store.h). Hashes are SHA-256, in hex.
    R"sql(
CREATE TABLE agents(
  id INTEGER PRIMARY KEY AUTOINCREMENT, -- never reused: a list names its agents by it
  person TEXT NOT NULL,
  name TEXT NOT NULL,
  client_id TEXT NOT NULL, -- the app's
  redirect_uri TEXT NOT NULL,
  challenge TEXT NOT NULL,
  code_hash TEXT NOT NULL UNIQUE,
  code_until_ns INTEGER NOT NULL,
  connected_ns INTEGER NOT NULL DEFAULT 0, -- 0: its app has not swapped the code yet
  ends_ns INTEGER NOT NULL,
  access_hash TEXT UNIQUE, -- null, like own_hash, until its app has tokens
  access_until_ns INTEGER NOT NULL DEFAULT 0,
  own_hash TEXT UNIQUE, -- of the part that all its refresh tokens share
  refresh_hash TEXT NOT NULL DEFAULT '',
  last_hash TEXT NOT NULL DEFAULT '', -- of the refresh token used last
  refreshed_ns INTEGER NOT NULL DEFAULT 0 -- when it was used, or 0 once it was used again for a lost answer
);
CREATE TABLE agent_mailboxes(
  agent_id INTEGER NOT NULL,
  mailbox_id INTEGER NOT NULL,
  PRIMARY KEY(agent_id, mailbox_id)
) WITHOUT ROWID;
)sql",
    // Version 11: the id of each mailbox's next draft, which outlives its file
    R"sql(
ALTER TABLE mailboxes ADD COLUMN next_draft_id INTEGER NOT NULL DEFAULT 1;
)sql",
};

// The control.db version that added each box's window
const int64_t k_retention_control_version = 4;

int64_t control_version() {
  return 1 + static_cast<int64_t>(k_control_steps.size());
}

struct OpenMailbox {
  sqlite3 *db;
  uint64_t used;   // when it was last asked for
  int64_t version; // its schema version, when it was last read
};

// The heap survives between calls but not an upgrade
std::map<int64_t, OpenMailbox> g_mailboxes;
uint64_t g_uses = 0;

void exec_or_trap(sqlite3 *db, const char *sql) {
  if (!db::exec(db, sql)) {
    IC_API::trap(std::string(sql) + ": " + sqlite3_errmsg(db));
  }
}

sqlite3 *open_or_trap(const std::string &path, int64_t cache_kib) {
  std::string error;
  sqlite3 *db = db::open_file(path, cache_kib, true, error);
  if (db == nullptr) IC_API::trap(error);
  return db;
}

int64_t user_version(sqlite3 *db) {
  const int64_t version = db::file_version(db);
  if (version < 0) IC_API::trap("cannot read the schema version");
  return version;
}

bool exists(const std::string &path) {
  struct stat st;
  return stat(path.c_str(), &st) == 0;
}

void make_dir(const std::string &dir) {
  if (mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) {
    IC_API::trap("cannot create the directory " + dir);
  }
}

// stable-fs looks a missing name up by scanning its whole directory, and
// SQLite looks for a journal on every open, so no directory may grow large
std::string bucket_of(int64_t id) { return "m/" + std::to_string(id / 100); }
std::string dir_of(int64_t id) {
  return bucket_of(id) + "/" + std::to_string(id);
}
std::string file_of(int64_t id) { return dir_of(id) + "/mail.db"; }

// Makes room for one more open file
void make_room() {
  if (g_mailboxes.size() < k_open_mailboxes) return;
  auto oldest = g_mailboxes.begin();
  for (auto it = g_mailboxes.begin(); it != g_mailboxes.end(); ++it) {
    if (it->second.used < oldest->second.used) oldest = it;
  }
  sqlite3_close_v2(oldest->second.db);
  g_mailboxes.erase(oldest);
}

sqlite3 *remember(int64_t id, sqlite3 *db, int64_t version) {
  g_mailboxes[id] = OpenMailbox{db, ++g_uses, version};
  return db;
}

void close_mailbox(int64_t id) {
  auto found = g_mailboxes.find(id);
  if (found == g_mailboxes.end()) return;
  sqlite3_close_v2(found->second.db);
  g_mailboxes.erase(found);
}

} // namespace

namespace db {

void open() {
  if (exists("mail.db")) {
    IC_API::trap("this canister holds a v0.1.x mail.db, which v0.2.0 cannot "
                 "upgrade: reinstall it, which erases its mail");
  }
  g_control = open_or_trap("control.db", k_control_cache_kib);
  int64_t schema = user_version(g_control);
  const bool upgraded = schema != 0; // not a new canister
  if (schema > control_version())
    IC_API::trap("control.db is from a newer release");
  if (schema == 0) {
    exec_or_trap(g_control, k_control_schema);
    // Outbox keys stay unique at the bridge even if this canister is reinstalled
    Stmt prefix(g_control, "INSERT INTO settings VALUES('outbox_prefix', ?)");
    const std::string now = std::to_string(IC_API::time());
    if (!prefix || !prefix.text(1, now).done()) {
      IC_API::trap("cannot store the outbox prefix");
    }
    schema = 1;
  }
  if (schema < control_version()) {
    Transaction upgrade(g_control);
    if (!upgrade) IC_API::trap("cannot begin the upgrade of control.db");
    for (int64_t version = schema; version < control_version(); ++version)
      exec_or_trap(g_control,
                   k_control_steps[static_cast<size_t>(version - 1)]);
    if (upgraded && schema < k_retention_control_version) {
      Stmt since(g_control,
                 "INSERT INTO settings VALUES('retention_since_ns', ?)");
      if (!since || !since.text(1, std::to_string(IC_API::time())).done())
        IC_API::trap("cannot start the windows of the Inbox and sent mail");
    }
    const std::string set =
        "PRAGMA user_version = " + std::to_string(control_version());
    exec_or_trap(g_control, set.c_str());
    if (!upgrade.commit())
      IC_API::trap("cannot commit the upgrade of control.db");
  }
  make_dir("m");
}

sqlite3 *control() { return g_control; }

std::string setting(const std::string &key) {
  Stmt select(g_control, "SELECT value FROM settings WHERE key = ?");
  return select && select.text(1, key).row() ? select.column_text(0) : "";
}

bool set_setting(const std::string &key, const std::string &value) {
  Stmt upsert(g_control, "INSERT OR REPLACE INTO settings VALUES(?, ?)");
  return upsert && upsert.text(1, key).text(2, value).done();
}

sqlite3 *create_mailbox(int64_t id) {
  if (exists(file_of(id))) IC_API::trap("the mailbox already has a file");
  make_dir(bucket_of(id));
  make_dir(dir_of(id));
  make_room();
  sqlite3 *db = open_or_trap(file_of(id), k_mailbox_cache_kib);
  exec_or_trap(db, k_mailbox_schema);
  std::string error;
  if (!upgrade_mailbox(db, 1, error)) IC_API::trap(error);
  return remember(id, db, mailbox_version());
}

sqlite3 *mailbox(int64_t id, bool any_version) {
  auto found = g_mailboxes.find(id);
  if (found != g_mailboxes.end()) {
    OpenMailbox &open = found->second;
    open.used = ++g_uses;
    // An upgrade changes the version of an open file: read it again
    if (!any_version && open.version != mailbox_version())
      open.version = file_version(open.db);
    return any_version || open.version == mailbox_version() ? open.db : nullptr;
  }
  if (!exists(file_of(id))) return nullptr;
  std::string error;
  sqlite3 *db = open_file(file_of(id), k_mailbox_cache_kib, false, error);
  if (db == nullptr) return nullptr;
  const int64_t version = file_version(db);
  if (version < 1) { // no mailbox
    sqlite3_close_v2(db);
    return nullptr;
  }
  make_room(); // only for a file that opened
  remember(id, db, version);
  return any_version || version == mailbox_version() ? db : nullptr;
}

int64_t shrink_mailbox(int64_t id, int64_t step) {
  close_mailbox(id);
  const std::string file = file_of(id);
  struct stat st;
  if (stat(file.c_str(), &st) != 0) {
    if (errno != ENOENT) return -1;
  } else {
    const int64_t size = static_cast<int64_t>(st.st_size);
    if (size > step) {
      return truncate(file.c_str(), size - step) == 0 ? size - step : -1;
    }
    if (unlink(file.c_str()) != 0) return -1;
  }
  // The bucket stays: other mailboxes share it
  if (rmdir(dir_of(id).c_str()) != 0 && errno != ENOENT) return -1;
  return 0;
}

size_t open_mailboxes() { return g_mailboxes.size(); }

int64_t mailbox_version() { return 1 + static_cast<int64_t>(g_steps.size()); }

bool upgrade_mailbox(sqlite3 *db, int64_t from, std::string &error) {
  if (from == mailbox_version()) return true;
  for (int64_t version = from; version < mailbox_version(); ++version) {
    if (!exec(db, g_steps[static_cast<size_t>(version - 1)].c_str())) {
      error = "the step to schema version " + std::to_string(version + 1) +
              " failed: " + sqlite3_errmsg(db);
      return false;
    }
  }
  const std::string set =
      "PRAGMA user_version = " + std::to_string(mailbox_version());
  if (exec(db, set.c_str())) return true;
  error = std::string("cannot set the schema version: ") + sqlite3_errmsg(db);
  return false;
}

CheckConnection::CheckConnection(int64_t id) {
  close_mailbox(id);
  std::string error;
  if (exists(file_of(id)))
    m_db = db::open_file(file_of(id), k_mailbox_cache_kib, false, error);
  if (m_db != nullptr) sqlite3_drop_modules(m_db, nullptr);
}

CheckConnection::~CheckConnection() { sqlite3_close_v2(m_db); }

#ifdef EMAIL_CANISTER_TEST_HOOKS
void add_schema_step(const std::string &sql) { g_steps.push_back(sql); }

std::string exec_in_mailbox(int64_t id, const std::string &sql) {
  sqlite3 *db = mailbox(id, true);
  if (db == nullptr) return "the file cannot be opened";
  const std::string error =
      exec(db, sql.c_str())
          ? ""
          : std::string("the SQL failed: ") + sqlite3_errmsg(db);
  close_mailbox(id); // its next use reads its version afresh
  return error;
}

bool damage_mailbox(int64_t id, const std::string &table) {
  int64_t root = 0;
  {
    sqlite3 *db = mailbox(id, true);
    Stmt select(db, "SELECT rootpage FROM sqlite_schema WHERE name = ?");
    if (!select || !select.text(1, table).row()) return false;
    root = select.column_integer(0);
  }
  close_mailbox(id);
  // 0 is no valid b-tree page type. Page 1 starts after the file header.
  const off_t at =
      static_cast<off_t>((root - 1) * 4096 + (root == 1 ? 100 : 0));
  const int fd = ::open(file_of(id).c_str(), O_WRONLY);
  if (fd < 0) return false;
  const uint8_t zero = 0;
  const bool written = pwrite(fd, &zero, 1, at) == 1;
  close(fd);
  return written;
}

bool hide_mailbox(int64_t id, bool hidden) {
  close_mailbox(id);
  const std::string file = file_of(id);
  const std::string aside = file + ".hidden";
  return hidden ? rename(file.c_str(), aside.c_str()) == 0
                : rename(aside.c_str(), file.c_str()) == 0;
}
#endif

int64_t mailbox_bytes(int64_t id) {
  struct stat st;
  return stat(file_of(id).c_str(), &st) == 0 ? static_cast<int64_t>(st.st_size)
                                             : -1;
}

int64_t read_mailbox(int64_t id, int64_t offset, int64_t length,
                     std::vector<uint8_t> &out) {
  return read_file(file_of(id), offset, length, out);
}

} // namespace db
