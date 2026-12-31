#include "draft_store.h"

#include "lines.h"
#include "outbox_store.h"

namespace store {

namespace {

const char *const k_not_stored = "the draft could not be stored";
const char *const k_no_draft = "no such draft: it was sent or deleted";

#define DRAFT_COLUMNS                                                          \
  "id, revision, recipients_to, recipients_cc, recipients_bcc, subject, "      \
  "body, written_by, agent, changed_by, created_ns, changed_ns"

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
  if (d.to.size() + d.cc.size() + d.bcc.size() > k_max_recipients)
    return "too many recipients";
  for (const auto *list : {&d.to, &d.cc, &d.bcc}) {
    for (const std::string &address : *list) {
      if (!valid_address(address)) return "invalid address: " + address;
    }
  }
  if (d.subject.size() > k_max_subject || has_control_character(d.subject))
    return "invalid subject";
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

} // namespace

std::optional<std::vector<Draft>> drafts(const Mailbox &box) {
  db::Stmt select(box.file, "SELECT " DRAFT_COLUMNS " FROM drafts ORDER BY "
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
                  "SELECT " DRAFT_COLUMNS " FROM drafts WHERE id = ?");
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
    db::Stmt insert(box.file,
                    "INSERT INTO drafts(recipients_to, recipients_cc, "
                    "recipients_bcc, subject, body, bytes, written_by, agent, "
                    "created_ns, changed_ns) VALUES(?, ?, ?, ?, ?, ?, ?, ?, "
                    "?9, ?9)");
    if (!insert || !insert.text(1, texts.to)
                        .text(2, texts.cc)
                        .text(3, texts.bcc)
                        .text(4, d.subject)
                        .text(5, d.body)
                        .integer(6, texts.bytes)
                        .text(7, d.written_by)
                        .text(8, d.agent)
                        .integer(9, now_ns)
                        .done())
      return k_not_stored;
  }
  d.id = db::last_insert_id(box.file);
  d.revision = 1;
  return write.commit() ? "" : k_not_stored;
}

std::string change_draft(const Mailbox &box, Draft &d, int64_t now_ns) {
  if (std::string refused = refuse_draft(d); !refused.empty()) return refused;
  MailboxWrite write(box);
  if (!write) return k_not_stored;
  int64_t before = 0;
  {
    db::Stmt select(box.file,
                    "SELECT revision, bytes FROM drafts WHERE id = ?");
    if (!select) return k_not_stored;
    if (!select.integer(1, d.id).row())
      return select.failed() ? k_not_stored : k_no_draft;
    if (select.column_integer(0) != d.revision)
      return "the draft was changed meanwhile: read it again";
    before = select.column_integer(1);
  }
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

std::string delete_draft(const Mailbox &box, int64_t id) {
  const char *const failed = "the delete failed";
  MailboxWrite write(box);
  if (!write) return failed;
  int64_t bytes = 0;
  {
    db::Stmt remove(box.file,
                    "DELETE FROM drafts WHERE id = ? RETURNING bytes");
    if (!remove) return failed;
    if (!remove.integer(1, id).row())
      return remove.failed() ? failed : k_no_draft;
    bytes = remove.column_integer(0);
    if (!remove.done()) return failed;
  }
  return release_quota(box.id, bytes) && write.commit() ? "" : failed;
}

} // namespace store
