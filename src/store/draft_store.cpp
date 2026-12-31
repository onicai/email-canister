#include "draft_store.h"

#include "lines.h"
#include "outbox_store.h"

namespace store {

namespace {

const char *const k_not_stored = "the draft could not be stored";

#define DRAFT_COLUMNS(body)                                                    \
  "id, revision, recipients_to, recipients_cc, recipients_bcc, subject, " body \
  ", written_by, agent, changed_by, created_ns, changed_ns"

Draft draft_of(db::Stmt &row) {
  Draft d;
  d.id = row.column_integer(0);
  d.revision = row.column_integer(1);
  d.to = split_lines(row.column_text(2));
  d.cc = split_lines(row.column_text(3));
  d.bcc = split_lines(row.column_text(4));
  d.subject = row.column_text(5);
  d.body = row.column_text(6);
  d.written_by = row.column_text(7);
  d.agent = row.column_text(8);
  d.changed_by = row.column_text(9);
  d.created_ns = row.column_integer(10);
  d.changed_ns = row.column_integer(11);
  return d;
}

// The same rules as for sending, but a draft needs no recipient yet
std::string refuse_draft(const Draft &d) {
  if (std::string refused = refuse_envelope(d.to, d.cc, d.bcc, d.subject);
      !refused.empty())
    return refused;
  if (d.body.size() > k_max_draft_body)
    return "a draft has at most 100,000 bytes of text";
  return "";
}

// As stored: the text that counts in the quota
struct Texts {
  explicit Texts(const Draft &d)
      : to(join_lines(d.to)), cc(join_lines(d.cc)), bcc(join_lines(d.bcc)),
        bytes(static_cast<int64_t>(to.size() + cc.size() + bcc.size() +
                                   d.subject.size() + d.body.size())) {}
  std::string to;
  std::string cc;
  std::string bcc;
  int64_t bytes;
};

// Takes `more` bytes of the quota, or gives some back when it is negative,
// which always fits
std::string reserve(int64_t mailbox, int64_t more) {
  db::Stmt update(db::control(),
                  "UPDATE mailboxes SET used_bytes = used_bytes + ?1 WHERE "
                  "id = ?2 AND (?1 <= 0 OR used_bytes + ?1 <= quota_bytes)");
  if (!update || !update.integer(1, more).integer(2, mailbox).done())
    return k_not_stored;
  return db::changes(db::control()) == 1 ? "" : "this mailbox is full";
}

// The size of the draft, when it has this revision still. Else why not, or
// `failed` when it cannot be read.
std::string find_revision(const Mailbox &box, int64_t id, int64_t revision,
                          const char *failed, int64_t &bytes) {
  db::Stmt select(box.file, "SELECT revision, bytes FROM drafts WHERE id = ?");
  if (!select) return failed;
  if (!select.integer(1, id).row())
    return select.failed() ? failed : k_no_draft;
  bytes = select.column_integer(1);
  return select.column_integer(0) == revision ? "" : k_draft_changed;
}

} // namespace

static_assert(k_preview == 200, "as in the select below");
std::optional<std::vector<Draft>> drafts(const Mailbox &box) {
  db::Stmt select(box.file,
                  "SELECT " DRAFT_COLUMNS(
                      "substr(body, 1, 200)") " FROM drafts ORDER BY "
                                              "changed_ns DESC, id DESC");
  if (!select) return std::nullopt;
  std::vector<Draft> found;
  while (select.row())
    found.push_back(draft_of(select));
  if (select.failed()) return std::nullopt;
  return found;
}

Lookup draft(const Mailbox &box, int64_t id, Draft &found) {
  db::Stmt select(box.file,
                  "SELECT " DRAFT_COLUMNS("body") " FROM drafts WHERE id = ?");
  if (!select) return Lookup::Failed;
  if (!select.integer(1, id).row())
    return select.failed() ? Lookup::Failed : Lookup::Missing;
  found = draft_of(select);
  return Lookup::Found;
}

std::string add_draft(const Mailbox &box, Draft &d, int64_t now_ns) {
  if (std::string refused = refuse_draft(d); !refused.empty()) return refused;
  const bool by_agent = !d.agent.empty();
  MailboxWrite write(box);
  if (!write) return k_not_stored;
  {
    db::Stmt count(box.file,
                   "SELECT count(*) FROM drafts WHERE (agent != '') = ?");
    if (!count || !count.integer(1, by_agent ? 1 : 0).row())
      return k_not_stored;
    if (count.column_integer(0) >= k_max_drafts_each)
      return by_agent ? "the mailbox has the most drafts that AI agents can "
                        "leave in it, 100: send or delete some first"
                      : "the mailbox has the most drafts it can have, 100: "
                        "send or delete some first";
  }
  const Texts texts(d);
  if (std::string refused = reserve(box.id, texts.bytes); !refused.empty())
    return refused;
  {
    db::Stmt next(db::control(),
                  "UPDATE mailboxes SET next_draft_id = next_draft_id + 1 "
                  "WHERE id = ? RETURNING next_draft_id - 1");
    if (!next || !next.integer(1, box.id).row()) return k_not_stored;
    d.id = next.column_integer(0);
    if (!next.done()) return k_not_stored;
  }
  {
    db::Stmt insert(box.file,
                    "INSERT INTO drafts(recipients_to, recipients_cc, "
                    "recipients_bcc, subject, body, bytes, written_by, agent, "
                    "created_ns, changed_ns, id) VALUES(?, ?, ?, ?, ?, ?, ?, "
                    "?, ?9, ?9, ?10)");
    if (!insert || !insert.text(1, texts.to)
                        .text(2, texts.cc)
                        .text(3, texts.bcc)
                        .text(4, d.subject)
                        .text(5, d.body)
                        .integer(6, texts.bytes)
                        .text(7, d.written_by)
                        .text(8, d.agent)
                        .integer(9, now_ns)
                        .integer(10, d.id)
                        .done())
      return k_not_stored;
  }
  d.revision = 1;
  return write.commit() ? "" : k_not_stored;
}

std::string change_draft(const Mailbox &box, Draft &d, int64_t now_ns) {
  if (std::string refused = refuse_draft(d); !refused.empty()) return refused;
  MailboxWrite write(box);
  if (!write) return k_not_stored;
  int64_t before = 0;
  if (std::string refused =
          find_revision(box, d.id, d.revision, k_not_stored, before);
      !refused.empty())
    return refused;
  const Texts texts(d);
  if (std::string refused = reserve(box.id, texts.bytes - before);
      !refused.empty())
    return refused;
  {
    db::Stmt update(box.file,
                    "UPDATE drafts SET revision = revision + 1, "
                    "recipients_to = ?, recipients_cc = ?, recipients_bcc = ?, "
                    "subject = ?, body = ?, bytes = ?, changed_by = ?, "
                    "changed_ns = ? WHERE id = ?");
    if (!update || !update.text(1, texts.to)
                        .text(2, texts.cc)
                        .text(3, texts.bcc)
                        .text(4, d.subject)
                        .text(5, d.body)
                        .integer(6, texts.bytes)
                        .text(7, d.changed_by)
                        .integer(8, now_ns)
                        .integer(9, d.id)
                        .done())
      return k_not_stored;
  }
  ++d.revision;
  return write.commit() ? "" : k_not_stored;
}

std::string delete_draft(const Mailbox &box, int64_t id, int64_t revision) {
  const char *const failed = "the delete failed";
  MailboxWrite write(box);
  if (!write) return failed;
  int64_t bytes = 0;
  if (std::string refused = find_revision(box, id, revision, failed, bytes);
      !refused.empty())
    return refused;
  db::Stmt remove(box.file, "DELETE FROM drafts WHERE id = ?");
  return remove && remove.integer(1, id).done() &&
                 release_quota(box.id, bytes) && write.commit()
             ? ""
             : failed;
}

} // namespace store
