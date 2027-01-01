#include "outbox_store.h"

#include <algorithm>
#include <charconv>
#include <limits>
#include <set>
#include <system_error>

#include "db.h"
#include "invitation.h"
#include "lines.h"
#include "mail_store.h"

namespace {

// Two per send keep the record within the window
const int64_t k_prune_sends = 2;

#define OUTBOX_COLUMNS                                                         \
  "id, state, attempts, created_ns, recipients_to, recipients_cc, "            \
  "recipients_bcc, subject, attachments, bytes, last_error, sent_by, "         \
  "done_ns, kept, iif(state = 0 AND later_ns > 0, next_attempt_ns, NULL)"

store::OutboxSummary read_summary(db::Stmt &row) {
  store::OutboxSummary s;
  s.id = row.column_integer(0);
  s.state = row.column_integer(1);
  s.attempts = row.column_integer(2);
  s.created_ns = row.column_integer(3);
  s.to = split_lines(row.column_text(4));
  s.cc = split_lines(row.column_text(5));
  s.bcc = split_lines(row.column_text(6));
  s.subject = row.column_text(7);
  s.attachments = row.column_integer(8);
  s.bytes = row.column_integer(9);
  s.last_error = row.column_text(10);
  s.sent_by = row.column_text(11);
  s.done_ns = row.column_integer(12);
  s.kept = row.column_integer(13) != 0;
  if (!row.column_is_null(14)) s.retry_ns = row.column_integer(14);
  return s;
}

// Of these messages, the newest first
bool read_failures(sqlite3 *file_db, std::vector<store::OutboxSummary> &items) {
  if (items.empty()) return true;
  db::Stmt select(file_db,
                  "SELECT address, kind, reason, at_ns, outbox_id FROM "
                  "outbox_failures WHERE outbox_id BETWEEN ? AND ? "
                  "ORDER BY outbox_id DESC, address, kind");
  if (!select) return false;
  select.integer(1, items.back().id).integer(2, items.front().id);
  auto item = items.begin();
  while (select.row()) {
    const int64_t id = select.column_integer(4);
    while (item != items.end() && item->id > id)
      ++item;
    if (item == items.end()) break;
    if (item->id == id)
      item->failures.push_back({select.column_text(0), select.column_text(1),
                                select.column_text(2),
                                select.column_integer(3)});
  }
  return !select.failed();
}

// The IC takes a reply of 2 MiB from an update call, and more from a query
const size_t k_max_page_bytes = 1'500'000;

// About how much the message takes in a reply
size_t reply_size(const store::OutboxSummary &s) {
  size_t bytes = 500 + s.subject.size() + s.last_error.size();
  for (const auto *list : {&s.to, &s.cc, &s.bcc}) {
    for (const std::string &address : *list)
      bytes += address.size() + 2;
  }
  for (const store::OutboxFailure &f : s.failures)
    bytes += f.address.size() + f.kind.size() + f.reason.size() + 20;
  return bytes;
}

size_t base64_size(size_t bytes) { return (bytes + 2) / 3 * 4; }

bool forget_failures(sqlite3 *file_db, int64_t id) {
  db::Stmt failures(file_db, "DELETE FROM outbox_failures WHERE outbox_id = ?");
  return failures && failures.integer(1, id).done();
}

bool delete_rows(sqlite3 *file_db, int64_t id) {
  db::Stmt outbox(file_db, "DELETE FROM outbox WHERE id = ?");
  db::Stmt body(file_db, "DELETE FROM outbox_bodies WHERE id = ?");
  db::Stmt attachments(file_db,
                       "DELETE FROM outbox_attachments WHERE outbox_id = ?");
  return outbox && body && attachments && outbox.integer(1, id).done() &&
         body.integer(1, id).done() && attachments.integer(1, id).done() &&
         forget_failures(file_db, id);
}

// Copies when the mailbox's next message is due into the registry, which is
// where the pump looks
bool refresh_due(int64_t mailbox, sqlite3 *file_db) {
  db::Stmt due(file_db, "SELECT coalesce(min(next_attempt_ns), 0) FROM outbox "
                        "WHERE state IN (0, 1)");
  db::Stmt update(db::control(),
                  "UPDATE mailboxes SET outbox_due_ns = ? WHERE id = ?");
  return due && update && due.row() &&
         update.integer(1, due.column_integer(0)).integer(2, mailbox).done();
}

// The mailbox, message and generation that a key names. False for a key that
// this deployment did not make.
bool parse_key(const std::string &key, int64_t &mailbox, int64_t &id,
               int64_t &generation) {
  const std::string prefix = db::setting("outbox_prefix") + "-";
  if (!key.starts_with(prefix)) return false;
  const char *at = key.data() + prefix.size();
  const char *const end = key.data() + key.size();
  for (int64_t *part : {&mailbox, &id, &generation}) {
    if (part != &mailbox && (at == end || *at++ != '-')) return false;
    const auto [next, error] = std::from_chars(at, end, *part);
    if (error != std::errc{} || *part < 0) return false;
    at = next;
  }
  return at == end;
}

// Keeps the failure for each recipient of the message that the report names.
// The latest report of an address counts.
bool add_failures(sqlite3 *file_db, int64_t id,
                  const store::OutboxReport &report) {
  std::vector<std::string> recipients;
  {
    db::Stmt select(file_db, "SELECT recipients_to, recipients_cc, "
                             "recipients_bcc FROM outbox WHERE id = ?");
    if (!select || !select.integer(1, id).row()) return false;
    for (int i = 0; i < 3; ++i) {
      for (std::string &address : split_lines(select.column_text(i)))
        recipients.push_back(std::move(address));
    }
  }
  std::set<std::string> named;
  for (const std::string &address : report.recipients)
    named.insert(ingest::lower_ascii(address));
  db::Stmt add(file_db, "INSERT INTO outbox_failures(outbox_id, "
                        "address, kind, reason, at_ns) VALUES(?, ?, ?, ?, ?) "
                        "ON CONFLICT DO UPDATE SET reason = excluded.reason, "
                        "at_ns = excluded.at_ns "
                        "WHERE excluded.at_ns > outbox_failures.at_ns");
  if (!add) return false;
  for (const std::string &address : recipients) {
    if (!named.contains(ingest::lower_ascii(address))) continue;
    add.reset();
    if (!add.integer(1, id)
             .text(2, address)
             .text(3, report.kind)
             .text(4, report.reason)
             .integer(5, report.at_ns)
             .done())
      return false;
  }
  return true;
}

enum class Removed { Done, Missing, Sending, Failed };

// Deletes one message in the caller's MailboxWrite, and adds the bytes it
// frees to `bytes`; the caller gives them back to the quota
Removed remove_message(const store::Mailbox &box, int64_t id, int64_t &bytes) {
  int64_t size = 0;
  bool untried = false;
  {
    db::Stmt select(
        box.file,
        "SELECT state, bytes, attempts, generation, later_ns FROM outbox "
        "WHERE id = ?");
    if (!select) return Removed::Failed;
    if (!select.integer(1, id).row()) {
      return select.failed() ? Removed::Failed : Removed::Missing;
    }
    if (select.column_integer(0) == store::OutSending) return Removed::Sending;
    size = select.column_integer(1);
    // A resend starts its attempts again, but the first try may have gone out.
    // What a bridge told to wait certainly did not.
    untried =
        select.column_integer(0) == store::OutQueued &&
        (select.column_integer(2) == 0 || select.column_integer(4) != 0) &&
        select.column_integer(3) == 0;
  }
  if (!delete_rows(box.file, id)) return Removed::Failed;
  // Mail that never left frees its client_id: a retry sends it once
  if (untried) {
    db::Stmt forget(db::control(),
                    "DELETE FROM sends WHERE mailbox_id = ? AND outbox_id = ?");
    if (!forget || !forget.integer(1, box.id).integer(2, id).done()) {
      return Removed::Failed;
    }
  }
  bytes += size;
  return Removed::Done;
}

// The bridge of a message that was sent before the files knew it: the one of
// then, whatever replaced that
std::string bridge_of_before() {
  const std::string first = db::setting("first_bridge");
  return first.empty() ? store::bridge() : first;
}

const std::string k_waited_too_long = "it had to wait too long: ";

} // namespace

namespace store {

std::string base64(const void *data, size_t size) {
  static const char *const digits =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  const auto *in = static_cast<const uint8_t *>(data);
  std::string out;
  out.reserve(base64_size(size));
  size_t i = 0;
  for (; i + 2 < size; i += 3) {
    const uint32_t v = in[i] << 16 | in[i + 1] << 8 | in[i + 2];
    out.push_back(digits[v >> 18]);
    out.push_back(digits[(v >> 12) & 63]);
    out.push_back(digits[(v >> 6) & 63]);
    out.push_back(digits[v & 63]);
  }
  if (i < size) {
    uint32_t v = in[i] << 16;
    if (i + 1 < size) v |= in[i + 1] << 8;
    out.push_back(digits[v >> 18]);
    out.push_back(digits[(v >> 12) & 63]);
    out.push_back(i + 1 < size ? digits[(v >> 6) & 63] : '=');
    out.push_back('=');
  }
  return out;
}

int64_t payload_bytes(const NewOutbox &m) {
  size_t bytes = m.subject.size() + m.html_body.size() + m.client_id.size();
  for (const auto *list : {&m.to, &m.cc, &m.bcc}) {
    for (const std::string &address : *list)
      bytes += address.size();
  }
  for (const OutboxAttachment &a : m.attachments) {
    bytes += a.filename.size() + a.content.size();
  }
  return static_cast<int64_t>(bytes);
}

std::string bridge() { return db::setting("bridge"); }

bool set_bridge(const std::string &principal) {
  const std::string before = bridge();
  if (!before.empty() && before != principal) {
    // The first one replaced has the mail in doubt from before the files knew
    // each message's bridge
    if (db::setting("first_bridge").empty() &&
        !db::set_setting("first_bridge", before))
      return false;
    if (!db::set_setting("previous_bridge", before)) return false;
  }
  return db::set_setting("bridge", principal);
}

bool known_bridge(const std::string &principal) {
  return !principal.empty() &&
         (principal == bridge() || principal == db::setting("previous_bridge"));
}

size_t outbox_encoded_size(const NewOutbox &m) {
  // As the bridge's jsonString escapes text in its JSON: a quote, a backslash,
  // \n, \r and \t take two bytes, any other control character six. Change the
  // two together.
  const auto json_size = [](const std::string &text) {
    size_t size = 0;
    for (const unsigned char c : text) {
      size += c == '"' || c == '\\' || c == '\n' || c == '\r' || c == '\t' ? 2
              : c < 0x20                                                   ? 6
                                                                           : 1;
    }
    return size;
  };
  size_t size = json_size(m.subject) + json_size(m.html_body);
  for (const auto *list : {&m.to, &m.cc, &m.bcc}) {
    for (const std::string &address : *list)
      size += json_size(address);
  }
  for (const OutboxAttachment &a : m.attachments) {
    size += json_size(a.filename) + base64_size(a.content.size());
  }
  return size;
}

Lookup sent_from(const std::string &principal, const std::string &client_id,
                 int64_t since_ns, int64_t &mailbox, std::string &local,
                 int64_t &id) {
  db::Stmt sent(db::control(),
                "SELECT s.mailbox_id, m.local, s.outbox_id FROM sends s "
                "JOIN mailboxes m ON m.id = s.mailbox_id "
                "WHERE s.principal = ? AND s.client_id = ? AND s.at_ns >= ?");
  if (!sent) return Lookup::Failed;
  if (sent.text(1, principal).text(2, client_id).integer(3, since_ns).row()) {
    mailbox = sent.column_integer(0);
    local = sent.column_text(1);
    id = sent.column_integer(2);
    return Lookup::Found;
  }
  return sent.failed() ? Lookup::Failed : Lookup::Missing;
}

bool record_send(const std::string &principal, const std::string &client_id,
                 int64_t mailbox, int64_t id, int64_t now_ns,
                 int64_t since_ns) {
  db::Stmt prune(db::control(),
                 "DELETE FROM sends WHERE id IN (SELECT id FROM sends "
                 "WHERE at_ns < ? ORDER BY at_ns LIMIT ?)");
  db::Stmt record(db::control(),
                  "INSERT OR REPLACE INTO sends(principal, client_id, "
                  "mailbox_id, outbox_id, at_ns) VALUES(?, ?, ?, ?, ?)");
  return prune && prune.integer(1, since_ns).integer(2, k_prune_sends).done() &&
         record &&
         record.text(1, principal)
             .text(2, client_id)
             .integer(3, mailbox)
             .integer(4, id)
             .integer(5, now_ns)
             .done();
}

Lookup outbox_find(const Mailbox &box, const std::string &principal,
                   const std::string &client_id, int64_t &id) {
  db::Stmt seen(box.file,
                "SELECT id FROM outbox WHERE sent_by = ? AND client_id = ?");
  if (!seen) return Lookup::Failed;
  if (!seen.text(1, principal).text(2, client_id).row())
    return seen.failed() ? Lookup::Failed : Lookup::Missing;
  id = seen.column_integer(0);
  return Lookup::Found;
}

std::string refuse_envelope(const std::vector<std::string> &to,
                            const std::vector<std::string> &cc,
                            const std::vector<std::string> &bcc,
                            const std::string &subject) {
  if (to.size() + cc.size() + bcc.size() > k_max_recipients)
    return "too many recipients";
  for (const auto *list : {&to, &cc, &bcc}) {
    for (const std::string &address : *list) {
      if (!valid_address(address)) return "invalid address: " + address;
    }
  }
  if (subject.size() > k_max_subject || has_control_character(subject))
    return "invalid subject";
  return "";
}

Enqueue outbox_enqueue(const Mailbox &box, const NewOutbox &m, int64_t now_ns,
                       int64_t &id) {
  MailboxWrite write(box);
  if (!write) return Enqueue::Failed;

  const int64_t bytes = payload_bytes(m);
  {
    db::Stmt reserve(db::control(),
                     "UPDATE mailboxes SET used_bytes = used_bytes + ?1, "
                     "next_outbox_id = next_outbox_id + 1 "
                     "WHERE id = ?2 AND used_bytes + ?1 <= quota_bytes "
                     "RETURNING next_outbox_id - 1");
    if (!reserve) return Enqueue::Failed;
    if (!reserve.integer(1, bytes).integer(2, box.id).row()) {
      return reserve.failed() ? Enqueue::Failed : Enqueue::OverQuota;
    }
    id = reserve.column_integer(0);
    if (!reserve.done()) return Enqueue::Failed;
  }
  std::string key_prefix;
  {
    // The prefix keeps keys unique at the bridge if the canister is reinstalled
    db::Stmt prefix(db::control(),
                    "SELECT value FROM settings WHERE key = 'outbox_prefix'");
    if (!prefix || !prefix.row()) return Enqueue::Failed;
    key_prefix = prefix.column_text(0) + "-" + std::to_string(box.id) + "-" +
                 std::to_string(id);
  }

  const std::string to = join_lines(m.to);
  const std::string cc = join_lines(m.cc);
  const std::string bcc = join_lines(m.bcc);
  db::Stmt insert(
      box.file,
      "INSERT INTO outbox(id, client_id, key_prefix, state, created_ns, "
      "next_attempt_ns, recipients_to, recipients_cc, recipients_bcc, "
      "subject, attachments, bytes, sent_by) "
      "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)");
  if (!insert) return Enqueue::Failed;
  insert.integer(1, id)
      .text(2, m.client_id)
      .text(3, key_prefix)
      .integer(4, OutQueued)
      .integer(5, now_ns)
      .integer(6, now_ns)
      .text(7, to)
      .text(8, cc)
      .text(9, bcc)
      .text(10, m.subject)
      .integer(11, static_cast<int64_t>(m.attachments.size()))
      .integer(12, bytes)
      .text(13, m.sent_by);
  if (!insert.done()) return Enqueue::Failed;

  db::Stmt body(box.file, "INSERT INTO outbox_bodies(id, html) VALUES(?, ?)");
  if (!body || !body.integer(1, id).text(2, m.html_body).done()) {
    return Enqueue::Failed;
  }
  db::Stmt attachment(
      box.file, "INSERT INTO outbox_attachments(outbox_id, filename, content) "
                "VALUES(?,?,?)");
  if (!attachment) return Enqueue::Failed;
  for (const OutboxAttachment &a : m.attachments) {
    attachment.reset();
    attachment.integer(1, id)
        .text(2, a.filename)
        .blob(3,
              a.content.empty() ? ""
                                : static_cast<const void *>(a.content.data()),
              a.content.size());
    if (!attachment.done()) return Enqueue::Failed;
  }
  if (!refresh_due(box.id, box.file) || !write.commit()) return Enqueue::Failed;
  return Enqueue::Stored;
}

Claim outbox_claim(int64_t now_ns, int64_t lease_ns, int64_t abandon_ns,
                   int64_t give_up_ns, OutboxRequest &r) {
  {
    // A purge sets outbox_due_ns to 0
    db::Stmt due(db::control(),
                 "SELECT id, local FROM mailboxes WHERE outbox_due_ns > 0 "
                 "AND max(outbox_due_ns, retry_after_ns) <= ? AND disabled = 0 "
                 "AND schema = ? "
                 "ORDER BY max(outbox_due_ns, retry_after_ns) LIMIT 1");
    if (!due) return Claim::Failed;
    // A file that waits for its upgrade is the ingest pump's, which then
    // arms the outbox
    if (!due.integer(1, now_ns).integer(2, db::mailbox_version()).row())
      return due.failed() ? Claim::Failed : Claim::Empty;
    r.mailbox = due.column_integer(0);
    r.from_username = due.column_text(1);
  }
  sqlite3 *file_db = nullptr;
  const Claim open = open_for_pump(r.mailbox, now_ns + lease_ns, file_db);
  if (open != Claim::Claimed) return open;
  MailboxWrite write(Mailbox{r.mailbox, file_db});
  if (!write) return Claim::Failed;

  bool found = false;
  bool abandoned = false;
  bool expired = false; // it waited too long, also while the mailbox was off
  std::string last_error;
  {
    db::Stmt due(
        file_db,
        "SELECT id, generation, key_prefix, recipients_to, recipients_cc, "
        "recipients_bcc, subject, state = 1 AND ?1 - first_attempt_ns >= ?2, "
        "bridge, state, attempts + 1, "
        "state = 0 AND later_ns != 0 AND ?1 - later_ns >= ?3, last_error "
        "FROM outbox WHERE state IN (0, 1) AND next_attempt_ns <= ?1 "
        "ORDER BY next_attempt_ns LIMIT 1");
    if (!due) return Claim::Failed;
    found = due.integer(1, now_ns)
                .integer(2, abandon_ns)
                .integer(3, give_up_ns)
                .row();
    if (!found && due.failed()) return Claim::Failed;
    if (found) {
      r.id = due.column_integer(0);
      r.generation = due.column_integer(1);
      r.key = due.column_text(2) + "-" + std::to_string(r.generation);
      r.to = split_lines(due.column_text(3));
      r.cc = split_lines(due.column_text(4));
      r.bcc = split_lines(due.column_text(5));
      r.subject = due.column_text(6);
      abandoned = due.column_integer(7) != 0;
      r.bridge = due.column_text(8);
      r.first = due.column_integer(9) == OutQueued;
      if (r.bridge.empty()) r.bridge = r.first ? bridge() : bridge_of_before();
      r.attempts = due.column_integer(10);
      expired = due.column_integer(11) != 0;
      last_error = due.column_text(12);
    }
  }
  if (!found || abandoned || expired) {
    // done_ns, as outbox_apply sets it, starts the sent window
    db::Stmt end(file_db, "UPDATE outbox SET state = ?3, done_ns = ?2, "
                          "last_error = ?4 WHERE id = ?1");
    const bool ok =
        !found ||
        (end &&
         end.integer(1, r.id)
             .integer(2, now_ns)
             .integer(3, expired ? OutRejected : OutUnknown)
             .text(4, expired ? k_waited_too_long + last_error
                              : "no outcome for a day: it may have been sent")
             .done());
    return ok && refresh_due(r.mailbox, file_db) && write.commit()
               ? Claim::Again
               : Claim::Failed;
  }
  {
    db::Stmt body(file_db, "SELECT html FROM outbox_bodies WHERE id = ?");
    if (!body || !body.integer(1, r.id).row()) return Claim::Failed;
    r.html_body = body.column_text(0);
  }
  {
    db::Stmt files(file_db, "SELECT filename, content FROM outbox_attachments "
                            "WHERE outbox_id = ? ORDER BY id");
    if (!files) return Claim::Failed;
    files.integer(1, r.id);
    while (files.row()) {
      r.attachments.emplace_back(
          files.column_text(0),
          base64(files.column_blob(1), files.column_bytes(1)));
    }
    if (files.failed()) return Claim::Failed;
  }
  db::Stmt lease(
      file_db,
      "UPDATE outbox SET state = 1, attempts = attempts + 1, "
      "next_attempt_ns = ?1, "
      "first_attempt_ns = iif(first_attempt_ns = 0, ?2, first_attempt_ns), "
      "bridge = ?4 WHERE id = ?3");
  return lease &&
                 lease.integer(1, now_ns + lease_ns)
                     .integer(2, now_ns)
                     .integer(3, r.id)
                     .text(4, r.bridge)
                     .done() &&
                 refresh_due(r.mailbox, file_db) && write.commit()
             ? Claim::Claimed
             : Claim::Failed;
}

bool outbox_defer(int64_t mailbox, int64_t due_ns) {
  db::Stmt update(db::control(), "UPDATE mailboxes SET outbox_due_ns = ? "
                                 "WHERE id = ? AND outbox_due_ns > 0");
  return update && update.integer(1, due_ns).integer(2, mailbox).done();
}

bool outbox_next_due(int64_t &at_ns, bool &failed) {
  db::Stmt due(
      db::control(),
      "SELECT min(max(outbox_due_ns, retry_after_ns)) FROM mailboxes "
      "WHERE outbox_due_ns > 0 AND disabled = 0 AND retry_after_ns < ? "
      "AND schema = ?");
  if (!due || !due.integer(1, store::k_held_ns)
                   .integer(2, db::mailbox_version())
                   .row()) {
    failed = true; // it always has a row
    return false;
  }
  if (due.column_is_null(0)) return false;
  at_ns = due.column_integer(0);
  return true;
}

void outbox_apply(const OutboxRequest &request, Outcome outcome,
                  const std::string &detail, int64_t now_ns,
                  const OutboxTiming &timing) {
  MailboxWrite write(request.mailbox);
  // Purged, or the file cannot be opened: then the lease runs out, and the next
  // claim asks the bridge again under the same key
  if (!write) return;
  sqlite3 *file_db = write.file();
  int64_t state = 0;
  int64_t attempts = 0;
  int64_t first_ns = 0; // the first call, or the first after a wait
  int64_t next_ns = 0;
  int64_t later_ns = 0;
  std::string bridge;
  {
    db::Stmt select(file_db, "SELECT state, attempts, first_attempt_ns, "
                             "later_ns, bridge, next_attempt_ns "
                             "FROM outbox WHERE id = ? AND generation = ?");
    if (!select ||
        !select.integer(1, request.id).integer(2, request.generation).row())
      return;
    state = select.column_integer(0);
    attempts = select.column_integer(1);
    first_ns = select.column_integer(2);
    later_ns = select.column_integer(3);
    bridge = select.column_text(4);
    next_ns = select.column_integer(5);
  }
  const bool settled = outcome == Outcome::Sent || outcome == Outcome::Rejected;
  // A late Sent or Rejected is the truth, and corrects an earlier Unknown. It
  // can also come from a call that a later one overtook, which was told to
  // wait. Everything else counts only while the message is being sent, and from
  // the bridge that has it.
  if (settled ? state == OutSent || state == OutRejected
              : state != OutSending || bridge != request.bridge)
    return;
  // A later call may still send it
  if (outcome == Outcome::Later && attempts != request.attempts)
    outcome = Outcome::Retry;

  // A retry is still undecided: the lease from the claim schedules it
  std::string error = detail;
  const int64_t tried_ns = now_ns - first_ns;
  if (settled) bridge = request.bridge;
  switch (outcome) {
  case Outcome::Sent:
    state = OutSent;
    break;
  case Outcome::Rejected:
    state = OutRejected;
    break;
  case Outcome::Unknown:
    state = OutUnknown;
    break;
  case Outcome::Retry:
    if (tried_ns >= timing.deadline_ns) state = OutUnknown;
    break;
  case Outcome::Sending:
    if (tried_ns >= timing.sending_ns) state = OutUnknown;
    else if (tried_ns >= timing.deadline_ns)
      next_ns = now_ns + timing.deadline_ns;
    break;
  case Outcome::Later: {
    bridge.clear();
    first_ns = 0;
    if (later_ns == 0) later_ns = now_ns;
    const int64_t waited = now_ns - later_ns;
    if (waited >= timing.later_give_up_ns) {
      state = OutRejected;
      error = k_waited_too_long + detail;
      break;
    }
    state = OutQueued;
    next_ns =
        std::min(now_ns + std::max(timing.later_first_ns,
                                   std::min(timing.later_most_ns, waited)),
                 later_ns + timing.later_give_up_ns);
    break;
  }
  }
  db::Stmt update(
      file_db, "UPDATE outbox SET state = ?1, last_error = ?2, "
               // It starts the sent window, so that mail done with late is not
               // deleted before a member can resend it
               "done_ns = iif(?1 IN (0, 1), done_ns, ?4), later_ns = ?5, "
               "next_attempt_ns = ?6, "
               "bridge = ?7, "
               "first_attempt_ns = ?8 "
               "WHERE id = ?3");
  if (!update) return;
  update.integer(1, state)
      .text(2, error)
      .integer(3, request.id)
      .integer(4, now_ns)
      .integer(5, later_ns)
      .integer(6, next_ns)
      .text(7, bridge)
      .integer(8, first_ns);
  if (update.done() && refresh_due(request.mailbox, file_db)) write.commit();
}

bool outbox_report(const std::string &bridge, const OutboxReport &report,
                   int64_t now_ns) {
  const bool sent = report.kind == "sent";
  const bool rejected = report.kind == "rejected";
  if (!sent && !rejected && report.kind != k_bounced &&
      report.kind != k_complained)
    return true;
  int64_t mailbox = 0;
  int64_t id = 0;
  int64_t generation = 0;
  if (!parse_key(report.key, mailbox, id, generation)) return true;
  {
    db::Stmt gone(db::control(), "SELECT 1 FROM mailboxes WHERE id = ? AND "
                                 "purging = 0 AND vacant = 0");
    if (!gone) return false;
    if (!gone.integer(1, mailbox).row()) return !gone.failed();
  }
  MailboxWrite write(mailbox);
  if (!write) return false;
  sqlite3 *file_db = write.file();
  int64_t state = 0;
  {
    db::Stmt select(file_db, "SELECT state, bridge, later_ns FROM outbox "
                             "WHERE id = ? AND generation = ?");
    if (!select) return false;
    if (!select.integer(1, id).integer(2, generation).row())
      return !select.failed();
    state = select.column_integer(0);
    std::string owner = select.column_text(1);
    // Mail that waits, or did so to the end, has no bridge
    if (owner.empty() && state != OutQueued && select.column_integer(2) == 0)
      owner = bridge_of_before();
    if (owner != bridge) return true;
  }
  if (sent || rejected) {
    // Rejected comes after Sent when the message was accepted, and then found
    // to be one that cannot go out
    if (state == OutRejected || (sent && state == OutSent)) return true;
    db::Stmt update(file_db, "UPDATE outbox SET state = ?, last_error = ?, "
                             "done_ns = ? WHERE id = ?");
    if (!update || !update.integer(1, sent ? OutSent : OutRejected)
                        .text(2, sent ? "" : report.reason)
                        .integer(3, now_ns)
                        .integer(4, id)
                        .done())
      return false;
    return refresh_due(mailbox, file_db) && write.commit();
  }
  return add_failures(file_db, id, report) && write.commit();
}

OutboxPage outbox_list(const Mailbox &box, std::optional<int64_t> cursor,
                       int64_t limit) {
  OutboxPage page;
  db::Stmt select(box.file, "SELECT " OUTBOX_COLUMNS " FROM outbox "
                            "WHERE id < ? ORDER BY id DESC LIMIT ?");
  if (!select) return page;
  select.integer(1, cursor.value_or(std::numeric_limits<int64_t>::max()))
      .integer(2, limit + 1);
  while (select.row()) {
    if (static_cast<int64_t>(page.items.size()) == limit) {
      page.cursor = page.items.back().id;
      break;
    }
    page.items.push_back(read_summary(select));
  }
  read_failures(box.file, page.items);
  // What does not fit in one reply is the next page's
  size_t bytes = 0;
  for (size_t i = 0; i < page.items.size(); ++i) {
    bytes += reply_size(page.items[i]);
    if (i > 0 && bytes > k_max_page_bytes) {
      page.items.resize(i);
      page.cursor = page.items.back().id;
      break;
    }
  }
  return page;
}

bool outbox_get(const Mailbox &box, int64_t id, OutboxSummary &summary,
                std::string &html_body,
                std::vector<OutboxAttachment> &attachments) {
  {
    db::Stmt select(box.file,
                    "SELECT " OUTBOX_COLUMNS " FROM outbox WHERE id = ?");
    if (!select || !select.integer(1, id).row()) return false;
    std::vector<OutboxSummary> found = {read_summary(select)};
    if (!read_failures(box.file, found)) return false;
    summary = std::move(found.front());
  }
  db::Stmt body(box.file, "SELECT html FROM outbox_bodies WHERE id = ?");
  if (!body || !body.integer(1, id).row()) return false;
  html_body = body.column_text(0);
  db::Stmt files(box.file, "SELECT filename, content FROM outbox_attachments "
                           "WHERE outbox_id = ? ORDER BY id");
  if (!files) return false;
  files.integer(1, id);
  while (files.row()) {
    OutboxAttachment a;
    a.filename = files.column_text(0);
    const auto *bytes = static_cast<const uint8_t *>(files.column_blob(1));
    if (bytes != nullptr)
      a.content.assign(bytes, bytes + files.column_bytes(1));
    attachments.push_back(std::move(a));
  }
  return !files.failed();
}

std::string outbox_resend(const Mailbox &box, int64_t id, int64_t now_ns) {
  MailboxWrite write(box);
  if (!write) return "the resend failed";
  // created_ns too, so that the sent window counts from the resend
  db::Stmt update(box.file,
                  "UPDATE outbox SET state = 0, generation = generation + 1, "
                  "attempts = 0, first_attempt_ns = 0, next_attempt_ns = ?1, "
                  "created_ns = ?1, last_error = '', bridge = '', later_ns = 0 "
                  "WHERE id = ?2 AND state IN (3, 4)");
  if (!update || !update.integer(1, now_ns).integer(2, id).done()) {
    return "the resend failed";
  }
  if (db::changes(box.file) != 1)
    return "only rejected or unknown mail can be resent";
  if (!forget_failures(box.file, id)) return "the resend failed";
  return refresh_due(box.id, box.file) && write.commit() ? ""
                                                         : "the resend failed";
}

std::string outbox_keep(const Mailbox &box, int64_t id, bool kept) {
  MailboxWrite write(box);
  if (!write) return "the change failed";
  db::Stmt find(box.file, "SELECT kept FROM outbox WHERE id = ?");
  if (!find || !find.integer(1, id).row())
    return find && !find.failed() ? "no such message" : "the change failed";
  const bool was = find.column_integer(0) != 0;
  find.reset();
  if (was == kept) return "";
  db::Stmt update(box.file, "UPDATE outbox SET kept = ? WHERE id = ?");
  // Mail no longer kept may be past its window
  return update && update.integer(1, kept ? 1 : 0).integer(2, id).done() &&
                 (kept || clean_soon(box.id)) && write.commit()
             ? ""
             : "the change failed";
}

std::string outbox_delete(const Mailbox &box, int64_t id) {
  MailboxWrite write(box);
  if (!write) return "the delete failed";
  int64_t bytes = 0;
  switch (remove_message(box, id, bytes)) {
  case Removed::Done:
    break;
  case Removed::Missing:
    return "no such message";
  case Removed::Sending:
    return "this message is being sent";
  case Removed::Failed:
    return "the delete failed";
  }
  return release_quota(box.id, bytes) && refresh_due(box.id, box.file) &&
                 write.commit()
             ? ""
             : "the delete failed";
}

int64_t outbox_expire(const Mailbox &box, int64_t before_ns, int64_t limit,
                      bool remove) {
  std::vector<int64_t> ids;
  int64_t bytes = 0;
  {
    // On outbox_age, which leaves out OutQueued, OutSending and kept mail
    db::Stmt select(box.file, "SELECT id, bytes FROM outbox WHERE state NOT "
                              "IN (0, 1) AND kept = 0 AND "
                              "max(created_ns, done_ns) < ? LIMIT ?");
    if (!select) return -1;
    select.integer(1, before_ns).integer(2, limit);
    while (select.row()) {
      ids.push_back(select.column_integer(0));
      bytes += select.column_integer(1);
    }
    if (select.failed()) return -1;
  }
  const auto found = static_cast<int64_t>(ids.size());
  if (!remove || ids.empty()) return found;
  // Mail that left frees no client_id, and leaves no attempt due
  for (const int64_t id : ids) {
    if (!delete_rows(box.file, id)) return -1;
  }
  return release_quota(box.id, bytes) ? found : -1;
}

int64_t outbox_count_expiring(const Mailbox &box, int64_t from_ns,
                              int64_t before_ns) {
  // On outbox_age, as outbox_expire
  db::Stmt count(box.file, "SELECT count(*) FROM outbox WHERE state NOT "
                           "IN (0, 1) AND kept = 0 AND "
                           "max(created_ns, done_ns) >= ? AND "
                           "max(created_ns, done_ns) < ?");
  if (!count || !count.integer(1, from_ns).integer(2, before_ns).row())
    return -1;
  return count.column_integer(0);
}

bool outbox_delete_many(const Mailbox &box, const std::vector<uint64_t> &ids,
                        std::vector<uint64_t> &deleted) {
  MailboxWrite write(box);
  if (!write) return false;
  int64_t bytes = 0;
  // Handed back only once committed, so a failure lists nothing
  std::vector<uint64_t> done;
  // A repeated id is gone by its second turn, so its bytes count once
  for (const uint64_t id : ids) {
    switch (remove_message(box, static_cast<int64_t>(id), bytes)) {
    case Removed::Done:
      done.push_back(id);
      break;
    case Removed::Missing:
    case Removed::Sending:
      break;
    case Removed::Failed:
      return false;
    }
  }
  if (done.empty()) return true; // nothing to write
  if (!release_quota(box.id, bytes) || !refresh_due(box.id, box.file) ||
      !write.commit()) {
    return false;
  }
  deleted = std::move(done);
  return true;
}

} // namespace store
