#include "mail_store.h"

#include <algorithm>
#include <array>
#include <limits>
#include <string_view>
#include <utility>

#include "allowlist.h"
#include "background_store.h"
#include "calendar_store.h"
#include "db.h"
#include "dkim.h"
#include "dkim_keys.h"
#include "ic_api.h"
#include "invitation.h"
#include "meeting_store.h"
#include "mime_extract.h"
#include "outbox_store.h"
#include "queue_store.h"
#include "swipe_store.h"
#include "theme_store.h"

namespace {

const size_t k_preview_chars = 200;
// Expired mail is moved or deleted a few messages per turn of the ingest pump
const int64_t k_expired_per_write = 20;
uint64_t g_search_budget = 3'000'000'000; // a query may use 5B
int64_t g_purge_step_bytes = 1LL << 30;

// The mailbox parsed last: the next parse takes the one after it, so that a
// mailbox whose claim keeps failing holds up no other
int64_t g_parsed_last = 0;
// The same for the cleanups: a mailbox with much expired mail holds up none
int64_t g_cleaned_last = 0;
const size_t k_max_query_bytes = 512;
const size_t k_max_query_words = 16;

#define SUMMARY_COLUMNS                                                        \
  "uid, state, flags, modseq, received_ns, sent_at, envelope_from, subject, "  \
  "sender, attachments, preview, raw_bytes, folder, sender_address, "          \
  "folder_ns, kept"
// How many: a query that selects more after them reads those from here on
const int k_summary_columns = 16;

// The From address in a sender text, "Name <address>" or the address alone:
// mail parsed before messages had a sender_address column has only that
std::string address_in(const std::string &sender) {
  const size_t open = sender.rfind(" <");
  if (sender.empty() || sender.back() != '>' || open == std::string::npos)
    return sender;
  return sender.substr(open + 2, sender.size() - open - 3);
}

store::Summary read_summary(db::Stmt &row) {
  store::Summary s;
  s.uid = row.column_integer(0);
  s.state = row.column_integer(1);
  s.flags = row.column_integer(2);
  s.modseq = row.column_integer(3);
  s.received_ns = row.column_integer(4);
  s.sent_at = row.column_integer(5);
  s.envelope_from = row.column_text(6);
  s.subject = row.column_text(7);
  s.sender = row.column_text(8);
  s.attachments = row.column_integer(9);
  s.preview = row.column_text(10);
  s.raw_bytes = row.column_integer(11);
  s.folder = row.column_integer(12);
  const std::string stored = row.column_text(13);
  const std::string address = stored.empty() ? address_in(s.sender) : stored;
  // Only an address mail_block takes, so the list can block what it shows
  s.sender_address = store::valid_address(address) ? address : "";
  s.folder_ns = row.column_integer(14);
  s.kept = row.column_integer(15) != 0;
  return s;
}

// The text as the search index takes it, and a query too: without soft hyphens,
// word joiners and zero-width no-break spaces, as a reader sees a word whole,
// and the index would split it at each. A zero-width space stays, and splits:
// Thai and Khmer have it between words, where they write no space
std::string searchable(std::string text) {
  for (const std::string_view hidden : {"\u00AD", "\u2060", "\uFEFF"}) {
    std::string out;
    size_t from = 0;
    for (size_t at; (at = text.find(hidden, from)) != std::string::npos;
         from = at + hidden.size())
      out.append(text, from, at - from);
    text = out.append(text, from);
  }
  return text;
}

// Every word as a quoted FTS5 string, so that none of it is query syntax. `cut`
// says whether some of the text is left out.
std::string fts_query(const std::string &text, bool &cut) {
  const std::string query = searchable(text);
  std::string out;
  std::string word;
  size_t words = 0;
  cut = query.size() > k_max_query_bytes;
  const auto end_word = [&]() {
    if (!word.empty() && words == k_max_query_words) {
      cut = true;
    } else if (!word.empty()) {
      out += out.empty() ? "\"" : " \"";
      out += word;
      out += '"';
      ++words;
    }
    word.clear();
  };
  for (size_t i = 0; i < std::min(query.size(), k_max_query_bytes); ++i) {
    const auto c = static_cast<unsigned char>(query[i]);
    if (c <= ' ') {
      end_word();
    } else if (c == '"') {
      word += "\"\"";
    } else {
      word.push_back(query[i]);
    }
  }
  end_word();
  return out;
}

// Unicode's White_Space, no-break and fixed-width spaces included
bool is_space(char32_t c) {
  return (c >= 0x09 && c <= 0x0D) || c == ' ' || c == 0x85 || c == 0xA0 ||
         c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 ||
         c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

// Shows nothing, and says only where a line may or may not break: a soft
// hyphen, a zero-width space, a word joiner and a zero-width no-break space
bool is_break_hint(char32_t c) {
  return c == 0xAD || c == 0x200B || c == 0x2060 || c == 0xFEFF;
}

// Shows nothing itself, but changes how the characters beside it are shown: the
// grapheme joiner, the zero-width non-joiner and joiner, as in an emoji of
// several, and the left-to-right and right-to-left marks
bool is_shaper(char32_t c) {
  return c == 0x34F || (c >= 0x200C && c <= 0x200F);
}

// Of the shapers, the marks: they also change the character after them, as the
// one before the minus of a negative number in Hebrew does
bool is_direction_mark(char32_t c) { return c == 0x200E || c == 0x200F; }

// The first characters of the text, which is valid UTF-8, on one line: white
// space collapsed, and without the invisible characters that senders pad the
// line with. A shaper stays right after a character it can change, and a
// direction mark before one too, the last since a space; any other is padding
std::string make_preview(const char *text) {
  std::string out;
  size_t chars = 0;
  bool space = false;
  bool shapes = false; // whether a shaper here would change the one before
  std::string mark;    // a direction mark, until what follows it is known
  while (*text != '\0') {
    const char *start = text;
    const auto lead = static_cast<unsigned char>(*text++);
    char32_t c = lead;
    for (; (*text & 0xC0) == 0x80; ++text)
      c = c << 6 | (*text & 0x3F);
    // Of two bytes or more, less the bits that give the length: 11, 16 or 21
    // are the character's
    const auto size = static_cast<size_t>(text - start);
    if (size > 1) c &= (1U << (size * 5 + 1)) - 1;
    if (is_space(c)) {
      space = !out.empty();
      shapes = false;
      mark.clear();
      continue;
    }
    const bool shaper = is_shaper(c);
    if (is_break_hint(c) || (shaper && !shapes)) {
      if (is_direction_mark(c)) mark.assign(start, text);
      continue;
    }
    if (chars == k_preview_chars) break;
    if (space) out.push_back(' ');
    space = false;
    out += mark;
    mark.clear();
    out.append(start, text);
    ++chars;
    shapes = !shaper;
  }
  return out;
}

// Keeps a message that cannot be parsed, viewable, out of the parse queue
bool quarantine(const store::Mailbox &box, int64_t id, int64_t attempts,
                const std::string &error) {
  store::MailboxWrite write(box);
  if (!write) return false;
  db::Stmt update(box.file,
                  "UPDATE messages SET state = ?, attempts = ?, last_error = ? "
                  "WHERE id = ? AND state = ?");
  db::Stmt count(db::control(),
                 "UPDATE mailboxes SET unparsed = unparsed - 1, "
                 "quarantined = quarantined + 1, parse_attempts = 0, "
                 "parse_error = '' WHERE id = ?");
  if (!update || !count ||
      !update.integer(1, store::Quarantined)
           .integer(2, attempts)
           .text(3, error)
           .integer(4, id)
           .integer(5, store::Queued)
           .done()) {
    return false;
  }
  return (db::changes(box.file) == 0 || count.integer(1, box.id).done()) &&
         write.commit();
}

std::string or_empty(const char *s) { return s == nullptr ? "" : s; }

// The rest of claim_parse, once the file is open
store::Claim claim_in_file(const store::Mailbox &box, int64_t max_attempts,
                           int64_t parse_id, int64_t attempts,
                           std::string error, int64_t &id) {
  const int64_t mailbox = box.id;
  {
    db::Stmt first(
        box.file,
        "SELECT id FROM messages WHERE state = 0 ORDER BY id LIMIT 1");
    if (!first) return store::Claim::Failed;
    if (!first.row()) {
      if (first.failed()) return store::Claim::Failed;
      db::Stmt reset(db::control(),
                     "UPDATE mailboxes SET unparsed = 0 WHERE id = ?");
      return reset && reset.integer(1, mailbox).done() ? store::Claim::Again
                                                       : store::Claim::Failed;
    }
    id = first.column_integer(0);
  }
  if (id != parse_id) {
    attempts = 0;
    error.clear();
  }
  if (attempts >= max_attempts) {
    return quarantine(box, id, attempts,
                      "processing failed repeatedly: " + error)
               ? store::Claim::Again
               : store::Claim::Failed;
  }
  db::Stmt update(db::control(),
                  "UPDATE mailboxes SET parse_id = ?, parse_attempts = ?, "
                  "parse_error = ? WHERE id = ?");
  return update && update.integer(1, id)
                       .integer(2, attempts + 1)
                       .text(3, error)
                       .integer(4, mailbox)
                       .done()
             ? store::Claim::Claimed
             : store::Claim::Failed;
}

// The mailbox's next modseq, or 0 on failure
int64_t next_modseq(int64_t mailbox) {
  db::Stmt bump(db::control(), "UPDATE mailboxes SET modseq = modseq + 1 "
                               "WHERE id = ? RETURNING modseq");
  if (!bump || !bump.integer(1, mailbox).row()) return 0;
  const int64_t modseq = bump.column_integer(0);
  return bump.done() ? modseq : 0;
}

bool add_unseen(int64_t mailbox, int64_t unseen) {
  if (unseen == 0) return true;
  db::Stmt add(db::control(),
               "UPDATE mailboxes SET unseen = unseen + ? WHERE id = ?");
  return add && add.integer(1, unseen).integer(2, mailbox).done();
}

} // namespace

namespace store {

static bool file_messages(const Mailbox &box, const std::vector<uint64_t> &uids,
                          int64_t folder, int64_t now_ns,
                          std::optional<int64_t> spam_before, bool spam_afresh,
                          Moved &done);
static std::optional<int64_t> cutoff(int64_t days, int64_t now_ns,
                                     int64_t since_ns = 0);

std::string domain() { return db::setting("domain"); }

bool set_domain(const std::string &domain) {
  return db::set_setting("domain", domain);
}

Claim claim_parse(int64_t max_attempts, int64_t now_ns, int64_t defer_ns,
                  int64_t &mailbox, int64_t &id) {
  int64_t parse_id = 0;
  int64_t attempts = 0;
  std::string error;
  {
    // A purge sets unparsed to 0. A file of another version waits for its
    // upgrade or its release.
    db::Stmt select(
        db::control(),
        "SELECT id, parse_id, parse_attempts, parse_error "
        "FROM mailboxes WHERE unparsed > 0 AND retry_after_ns <= ?1 "
        "AND schema = ?3 "
        "ORDER BY id <= ?2, id LIMIT 1");
    if (!select) return Claim::Failed;
    if (!select.integer(1, now_ns)
             .integer(2, g_parsed_last)
             .integer(3, db::mailbox_version())
             .row()) {
      return select.failed() ? Claim::Failed : Claim::Empty;
    }
    mailbox = select.column_integer(0);
    g_parsed_last = mailbox;
    parse_id = select.column_integer(1);
    attempts = select.column_integer(2);
    error = select.column_text(3);
  }
  sqlite3 *file = nullptr;
  const Claim open = open_for_pump(mailbox, now_ns + defer_ns, file);
  if (open != Claim::Claimed) return open;
  const Claim claim = claim_in_file(Mailbox{mailbox, file}, max_attempts,
                                    parse_id, attempts, error, id);
  // A file that opens but then fails is as broken as one that does not open
  return claim == Claim::Failed ? defer_pump(mailbox, now_ns + defer_ns)
                                : claim;
}

// Whether `raw` has a valid DKIM signature aligned with `from_domain`, by a
// known key. `wanted`, when given, is set to the key it needs when that is not
// known yet. For the pump's parse, `pumped`, a key it does not know is none
// while the pump may fetch no more keys this hour (dkim_keys.h).
static bool signed_by(std::string_view raw, const std::string &from_domain,
                      std::optional<dkim::KeyName> *wanted,
                      bool pumped = false) {
  const auto now_ns = static_cast<int64_t>(IC_API::time());
  dkim::KeyName missing;
  const dkim::Result result = dkim::verify(
      raw, from_domain, now_ns / 1'000'000'000,
      [&](const dkim::KeyName &name) {
        std::optional<std::string> key = dkim::cached(name, now_ns);
        if (!key && pumped && !dkim::may_fetch(now_ns)) key = "";
        return key;
      },
      missing);
  if (result == dkim::Result::NeedKey && wanted != nullptr) *wanted = missing;
  return result == dkim::Result::Pass;
}

// The invitation or the answer in a message from an address a reply can go
// to, delivered by a named domain, whose SPF the gateway checks: an empty
// envelope sender is anyone's. It stands in for the originator check of RFC
// 6047 3, which has no S/MIME here.
// A REPLY that its envelope domain does not vouch for counts when the message,
// `raw`, has a DKIM signature aligned with its From domain, and a REQUEST or a
// CANCEL then goes by the From domain (docs/protocols.md, D34). `wanted` is
// the key the signature needs, when it is not known yet: nothing is read then.
// A signature is read only when `worth_checking` says the answer would count,
// or `check_invitation` the invitation, a CANCEL only when it is meant for the
// mailbox (D39): its key may cost a fetch.
static ingest::CalendarPart calendar_in(
    const MimeSummary &summary, const std::string &envelope_from,
    std::string_view raw = {}, std::optional<dkim::KeyName> *wanted = nullptr,
    const std::function<bool(const ingest::Reply &)> &worth_checking = {},
    const std::function<bool(const ingest::Invitation &)> &check_invitation =
        {}) {
  if (summary.calendar == nullptr || summary.sender_address == nullptr ||
      !valid_address(summary.sender_address) || !valid_address(envelope_from))
    return {};
  const std::string sender = summary.sender_address;
  const std::string sender_domain = ingest::domain_of(sender);
  const std::string envelope_domain = ingest::domain_of(envelope_from);
  const auto signed_by_own = [&](const ingest::Reply &reply) {
    return wanted != nullptr && worth_checking && worth_checking(reply) &&
           signed_by(raw, sender_domain, wanted, true);
  };
  ingest::CalendarPart out = ingest::read_calendar(
      summary.calendar, sender, envelope_domain, signed_by_own);
  if (out.invitation && wanted != nullptr && check_invitation &&
      !ingest::delivered_by_own(sender, envelope_domain) &&
      check_invitation(*out.invitation) &&
      signed_by(raw, sender_domain, wanted, true))
    ingest::vouched_by(*out.invitation, sender_domain);
  return wanted != nullptr && wanted->has_value() ? ingest::CalendarPart{}
                                                  : out;
}

// The attempt claimed for message `id`, if it is still the one claimed
static bool give_back_parse_attempt(int64_t mailbox, int64_t id) {
  db::Stmt back(db::control(),
                "UPDATE mailboxes SET parse_attempts = "
                "max(0, parse_attempts - 1) WHERE id = ? AND parse_id = ?");
  return back && back.integer(1, mailbox).integer(2, id).done();
}

void record_parse_failure(int64_t mailbox, int64_t id, const std::string &error,
                          bool attempted) {
  // A call that never ran keeps the last real error
  if (!attempted) {
    give_back_parse_attempt(mailbox, id);
    return;
  }
  // Only for the message still claimed: a purge, or a newer pump, may have
  // moved on
  db::Stmt update(db::control(), "UPDATE mailboxes SET parse_error = ? "
                                 "WHERE id = ? AND parse_id = ?");
  update.text(1, error).integer(2, mailbox).integer(3, id).done();
}

// The mailbox's own address, in lower case, empty when the registry has no
// such mailbox, or nullopt when the registry failed
static std::optional<std::string> own_address(int64_t mailbox,
                                              const std::string &mail_domain) {
  db::Stmt select(db::control(), "SELECT local FROM mailboxes WHERE id = ?");
  if (!select) return std::nullopt;
  if (!select.integer(1, mailbox).row())
    return select.failed() ? std::nullopt : std::optional<std::string>("");
  return ingest::lower_ascii(select.column_text(0) + "@" + mail_domain);
}

bool process(int64_t mailbox, int64_t id, const std::string &mail_domain) {
  if (exporting(mailbox)) {
    // A download began after the claim: the parse waits for it, without
    // counting this attempt
    return give_back_parse_attempt(mailbox, id);
  }
  const Mailbox box{mailbox, mailbox_file(mailbox)};
  if (box.file == nullptr) return false;
  int64_t folder = Inbox;
  int64_t uid = 0;
  bool put_back = false; // in the Inbox by a member's move
  std::string envelope_from;
  {
    db::Stmt state(box.file, "SELECT state, folder, uid, folder_ns, "
                             "envelope_from FROM messages WHERE id = ?");
    if (!state) return false;
    if (!state.integer(1, id).row())
      return !state.failed(); // deleted since it was claimed
    if (state.column_integer(0) != Queued) return true;
    folder = state.column_integer(1);
    uid = state.column_integer(2);
    put_back = state.column_integer(3) != 0;
    envelope_from = state.column_text(4);
  }
  int64_t attempts = 1;
  {
    db::Stmt claim(db::control(), "SELECT parse_attempts FROM mailboxes "
                                  "WHERE id = ? AND parse_id = ?");
    if (!claim) return false;
    if (claim.integer(1, mailbox).integer(2, id).row()) {
      attempts = claim.column_integer(0);
    } else if (claim.failed()) {
      return false;
    }
  }
  MimeSummary summary;
  bool parsed = false;
  ingest::CalendarPart calendar;
  std::optional<dkim::KeyName> wanted;
  bool unread = false; // whether the blocked senders could not be read
  {                    // the read ends here, with the pointers into its row
    db::Stmt body(box.file, "SELECT raw FROM bodies WHERE id = ?");
    if (!body || !body.integer(1, id).row()) return false;
    const char *raw = static_cast<const char *>(body.column_blob(0));
    const size_t raw_size = body.column_bytes(0);

#ifdef EMAIL_CANISTER_TEST_HOOKS
    const std::string marker = "X-Email-Canister-Test-Trap:";
    if (raw != nullptr && std::search(raw, raw + raw_size, marker.begin(),
                                      marker.end()) != raw + raw_size) {
      IC_API::trap("test hook: this message traps during processing");
    }
#endif

    parsed = mime_extract(raw == nullptr ? "" : raw, raw_size, &summary) == 0;
    // Only mail in the Inbox adds to the calendar. Mail from a blocked sender
    // goes to Spam, where it counts for nothing.
    const auto in_spam = [&](const std::string &address) {
      if (put_back) return false;
      const std::optional<bool> blocked = is_blocked(box.file, address);
      unread = unread || !blocked;
      return blocked != false;
    };
    if (parsed && folder == Inbox)
      calendar = calendar_in(
          summary, envelope_from,
          std::string_view(raw == nullptr ? "" : raw,
                           raw == nullptr ? 0 : raw_size),
          &wanted,
          [&](const ingest::Reply &reply) {
            if (in_spam(reply.guest)) return false;
            const std::optional<std::string> own =
                own_address(mailbox, mail_domain);
            return own && !own->empty() &&
                   may_apply_reply(box.file, reply, *own);
          },
          [&](const ingest::Invitation &invitation) {
            if (in_spam(summary.sender_address)) return false;
            if (!invitation.cancel) return true;
            const std::optional<std::string> own =
                own_address(mailbox, mail_domain);
            unread = unread || !own;
            return own && !own->empty() && ingest::meant_for(invitation, *own);
          });
  }
  if (!parsed) {
    return quarantine(box, id, attempts, "the message cannot be parsed");
  }
  if (unread) {
    // The parse comes again, rather than read the mail as from a blocked
    // sender, or a CANCEL as meant for another mailbox, which would key an
    // invitation by its envelope domain
    mime_summary_free(&summary);
    return false;
  }
  if (wanted) {
    // The parse waits, without counting this attempt, for the pump to fetch
    // the key
    mime_summary_free(&summary);
    dkim::want(*wanted);
    return give_back_parse_attempt(mailbox, id);
  }
  const std::string subject = or_empty(summary.subject);
  const std::string sender = or_empty(summary.sender);
  const std::string sender_address = or_empty(summary.sender_address);
  const std::string text = or_empty(summary.text);
  const std::string preview = make_preview(text.c_str());
  const int64_t sent_at = summary.sent_at_seconds;
  const int64_t attachments = summary.attachments;
  mime_summary_free(&summary);
  // Mail from a blocked From address goes to Spam, as the move sends mail
  // from a blocked envelope sender there, unless a member put it in the
  // Inbox: a parse after Not spam must not undo it
  std::optional<bool> spam = false;
  if (folder == Inbox && !put_back) spam = is_blocked(box.file, sender_address);
  if (!spam) return false;

  MailboxWrite write(box);
  if (!write) return false;
  db::Stmt update(box.file,
                  "UPDATE messages SET state = ?, subject = ?, sender = ?, "
                  "sent_at = ?, attachments = ?, preview = ?, attempts = ?, "
                  "last_error = '', sender_address = ? WHERE id = ?");
  const std::string indexed_subject = searchable(subject);
  const std::string indexed_sender = searchable(sender);
  const std::string indexed_text = searchable(text);
  db::Stmt index(
      box.file,
      "INSERT INTO fts(rowid, subject, sender, body) VALUES(?,?,?,?)");
  db::Stmt count(db::control(),
                 "UPDATE mailboxes SET unparsed = unparsed - 1, "
                 "since_merge = since_merge + 1, parse_attempts = 0, "
                 "parse_error = '' WHERE id = ?");
  bool ok = update && index && count &&
            update.integer(1, Indexed)
                .text(2, subject)
                .text(3, sender)
                .integer(4, sent_at)
                .integer(5, attachments)
                .text(6, preview)
                .integer(7, attempts)
                .text(8, sender_address)
                .integer(9, id)
                .done() &&
            index.integer(1, id)
                .text(2, indexed_subject)
                .text(3, indexed_sender)
                .text(4, indexed_text)
                .done() &&
            count.integer(1, mailbox).done();
  // Mail that arrived longer ago than Spam keeps mail is deleted instead
  if (ok && *spam) {
    const auto now_ns = static_cast<int64_t>(IC_API::time());
    // Unread windows delete nothing: the mail still goes to Spam
    const std::optional<Retention> r = retention(mailbox);
    Moved filed;
    ok = file_messages(box, {static_cast<uint64_t>(uid)}, Spam, now_ns,
                       r ? cutoff(r->spam_days, now_ns) : std::nullopt, false,
                       filed);
  }
  // An invitation in the Inbox goes into the calendar. One that cannot is
  // mail like any other.
  // An unsigned one, or one whose signature failed, through a relay leaves
  // its sender's signed one alone, as when a key could not be fetched
  if (ok && calendar.invitation && !*spam) {
    const std::optional<bool> twin =
        signed_before(box.file, *calendar.invitation);
    ok =
        twin && (*twin || apply_invitation(box.file, uid, *calendar.invitation,
                                           static_cast<int64_t>(IC_API::time()),
                                           false) != Applied::Failed);
  }
  // So does a guest's answer to an event the mailbox organizes
  if (ok && calendar.reply && !*spam) {
    const std::optional<std::string> own = own_address(mailbox, mail_domain);
    ok = own &&
         (own->empty() ||
          apply_reply(box.file, *calendar.reply, *own,
                      static_cast<int64_t>(IC_API::time())) != Applied::Failed);
  }
  return ok && write.commit();
}

// The uid of the invitation that message `uid` brought, empty when none, or
// nullopt when it cannot be read
static std::optional<std::string> brought_invitation(const Mailbox &box,
                                                     int64_t uid) {
  db::Stmt select(box.file, "SELECT invite FROM messages WHERE uid = ?");
  if (!select || !select.integer(1, uid).row()) return std::nullopt;
  return select.column_text(0);
}

std::optional<bool> add_invitation(const Mailbox &box, int64_t uid,
                                   int64_t now_ns, std::string &refused,
                                   std::optional<dkim::KeyName> *wanted) {
  Summary message;
  std::vector<uint8_t> raw;
  if (!get_message(box, uid, message, raw)) {
    refused = "no such message";
    return false;
  }
  if (message.state != Indexed) {
    refused = "the message is not processed";
    return false;
  }
  if (message.folder == Spam) {
    refused = "the message is in Spam";
    return false;
  }
  std::optional<ingest::Invitation> invitation;
  MimeSummary summary;
  if (mime_extract(reinterpret_cast<const char *>(raw.data()), raw.size(),
                   &summary) == 0) {
    invitation = calendar_in(summary, message.envelope_from).invitation;
    mime_summary_free(&summary);
  }
  if (!invitation || invitation->cancel) {
    refused = "the message has no invitation the calendar can read";
    return false;
  }
  // By its From domain when its signature vouched for it (docs/protocols.md,
  // D34): as the parse stored it, so that later updates find it, or by a
  // known key when the parse stored none
  if (!ingest::delivered_by_own(invitation->sender, invitation->domain)) {
    const std::optional<std::string> brought = brought_invitation(box, uid);
    if (!brought) return std::nullopt;
    ingest::Invitation vouched = *invitation;
    ingest::vouched_by(vouched, ingest::domain_of(invitation->sender));
    if (brought->empty()
            ? signed_by(
                  std::string_view(reinterpret_cast<const char *>(raw.data()),
                                   raw.size()),
                  vouched.domain, wanted)
            : stored_as(vouched, *brought))
      invitation = std::move(vouched);
    else if (wanted != nullptr && wanted->has_value()) return false;
  }
  const std::optional<bool> twin = signed_before(box.file, *invitation);
  if (!twin) return std::nullopt;
  if (*twin) {
    refused = "the message's signature cannot be checked now, and its sender "
              "signed this invitation";
    return false;
  }
  MailboxWrite write(box);
  if (!write) return std::nullopt;
  const Applied applied =
      apply_invitation(box.file, uid, *invitation, now_ns, true);
  if (applied == Applied::Failed) return std::nullopt;
  if (applied == Applied::Refused) {
    refused = "the calendar is full, or cannot hold this invitation";
    return false;
  }
  if (applied == Applied::Outdated) {
    refused = "its sender has changed or canceled this invitation since";
    return false;
  }
  // Also when the calendar has it: the message remembers its invitation
  if (!write.commit()) return std::nullopt;
  return applied == Applied::Changed;
}

bool merge_due(int64_t mailbox, int64_t every) {
  db::Stmt select(db::control(),
                  "SELECT since_merge >= ? FROM mailboxes WHERE id = ?");
  return select && select.integer(1, every).integer(2, mailbox).row() &&
         select.column_integer(0) != 0;
}

bool merge_index(int64_t mailbox, int64_t pages) {
  // A download holds the file: the merge would be rolled back at its commit,
  // so it waits, still due, until the download ends
  if (exporting(mailbox)) return true;
  MailboxWrite write(mailbox);
  if (!write) return false;
  db::Stmt merge(write.file(), "INSERT INTO fts(fts, rank) VALUES('merge', ?)");
  db::Stmt reset(db::control(),
                 "UPDATE mailboxes SET since_merge = 0 WHERE id = ?");
  return merge && reset && merge.integer(1, pages).done() &&
         reset.integer(1, mailbox).done() && write.commit();
}

IngestStats ingest_stats() {
  IngestStats stats;
  stats.queued = std::max<int64_t>(0, backlog(INT64_MAX));
  db::Stmt select(
      db::control(),
      "SELECT coalesce(sum(max(0, message_count - unparsed - quarantined)), 0), "
      "coalesce(sum(quarantined), 0), "
      "(SELECT count(*) FROM queue WHERE quarantined = 1) FROM mailboxes");
  if (select && select.row()) {
    stats.indexed = select.column_integer(0);
    stats.quarantined = select.column_integer(1);
    stats.quarantined_moves = select.column_integer(2);
  }
  return stats;
}

// The Inbox and the mail out of it each have an index, which a query uses
// only when it repeats the index's condition
const char *const k_list_inbox =
    "SELECT " SUMMARY_COLUMNS " FROM messages WHERE folder = 0 AND "
    "folder = ?1 AND uid < ?2 ORDER BY uid DESC LIMIT ?3";
const char *const k_list_filed =
    "SELECT " SUMMARY_COLUMNS " FROM messages WHERE folder != 0 AND "
    "folder = ?1 AND uid < ?2 ORDER BY uid DESC LIMIT ?3";

Page list_messages(const Mailbox &box, int64_t folder,
                   std::optional<int64_t> cursor, int64_t limit) {
  Page page;
  db::Stmt select(box.file, folder == Inbox ? k_list_inbox : k_list_filed);
  page.failed = !select;
  if (!select) return page;
  select.integer(1, folder)
      .integer(2, cursor.value_or(std::numeric_limits<int64_t>::max()))
      .integer(3, limit + 1);
  while (select.row()) {
    if (static_cast<int64_t>(page.items.size()) == limit) {
      page.cursor = page.items.back().uid;
      break;
    }
    page.items.push_back(read_summary(select));
  }
  page.failed = select.failed();
  return page;
}

bool get_message(const Mailbox &box, int64_t uid, Summary &summary,
                 std::vector<uint8_t> &raw, bool *failed) {
  const auto missing = [failed](const db::Stmt &read) {
    if (failed != nullptr) *failed = !read || read.failed();
    return false;
  };
  db::Stmt select(box.file,
                  "SELECT " SUMMARY_COLUMNS ", id FROM messages WHERE uid = ?");
  if (!select || !select.integer(1, uid).row()) return missing(select);
  summary = read_summary(select);
  db::Stmt body(box.file, "SELECT raw FROM bodies WHERE id = ?");
  if (!body || !body.integer(1, select.column_integer(k_summary_columns)).row())
    return missing(body);
  const auto *bytes = static_cast<const uint8_t *>(body.column_blob(0));
  raw.assign(bytes, bytes + body.column_bytes(0));
  return true;
}

bool set_flags(const Mailbox &box, const std::vector<uint64_t> &uids,
               int64_t set, int64_t clear, const std::string &principal,
               int64_t now_ns) {
  MailboxWrite write(box);
  if (!write) return false;
  db::Stmt find(box.file, "SELECT flags, folder FROM messages WHERE uid = ?");
  db::Stmt update(box.file,
                  "UPDATE messages SET flags = ?, modseq = ? WHERE uid = ?");
  db::Stmt seen(box.file, "INSERT OR IGNORE INTO seen_by(uid, principal, "
                          "at_ns) VALUES(?, ?, ?)");
  int64_t modseq = 0; // taken at the first change
  int64_t unseen = 0;
  bool ok = find && update && seen;
  for (size_t i = 0; ok && i < uids.size(); ++i) {
    const auto uid = static_cast<int64_t>(uids[i]);
    find.reset();
    if (!find.integer(1, uid).row()) {
      ok = !find.failed(); // a failed read must not pass for a missing uid
      continue;
    }
    const int64_t before = find.column_integer(0);
    const int64_t folder = find.column_integer(1);
    const int64_t after = (before | set) & ~clear;
    find.reset();
    if (after != before) {
      if (modseq == 0) modseq = next_modseq(box.id);
      unseen += counts_unseen(after, folder) - counts_unseen(before, folder);
      update.reset();
      ok = modseq > 0 &&
           update.integer(1, after).integer(2, modseq).integer(3, uid).done();
    }
    if (ok && (set & Seen)) { // the first time only
      seen.reset();
      ok = seen.integer(1, uid).text(2, principal).integer(3, now_ns).done();
    }
  }
  return ok && add_unseen(box.id, unseen) && write.commit();
}

std::vector<SeenBy> seen_by(const Mailbox &box, int64_t uid) {
  std::vector<SeenBy> found;
  db::Stmt select(box.file, "SELECT principal, at_ns FROM seen_by "
                            "WHERE uid = ? ORDER BY at_ns, principal");
  if (!select) return found;
  select.integer(1, uid);
  while (select.row())
    found.push_back({select.column_text(0), select.column_integer(1)});
  return found;
}

// Deletes the messages in the caller's write. Returns how many, or -1.
static int64_t remove_messages(const Mailbox &box,
                               const std::vector<uint64_t> &uids) {
  int64_t deleted = 0;
  int64_t bytes = 0;
  int64_t unparsed = 0;
  int64_t quarantined = 0;
  int64_t unseen = 0;
  bool ok = true;
  {
    db::Stmt find(box.file, "SELECT id, state, raw_bytes, flags, folder "
                            "FROM messages WHERE uid = ?");
    db::Stmt message(box.file, "DELETE FROM messages WHERE id = ?");
    db::Stmt body(box.file, "DELETE FROM bodies WHERE id = ?");
    db::Stmt index(box.file, "DELETE FROM fts WHERE rowid = ?");
    db::Stmt seen(box.file, "DELETE FROM seen_by WHERE uid = ?");
    ok = find && message && body && index && seen;
    for (size_t i = 0; ok && i < uids.size(); ++i) {
      find.reset();
      find.integer(1, static_cast<int64_t>(uids[i]));
      if (!find.row()) {
        ok = !find.failed(); // a failed read must not pass for a missing uid
        continue;
      }
      const int64_t id = find.column_integer(0);
      const int64_t state = find.column_integer(1);
      bytes += find.column_integer(2);
      unparsed += state == Queued ? 1 : 0;
      quarantined += state == Quarantined ? 1 : 0;
      unseen += counts_unseen(find.column_integer(3), find.column_integer(4));
      find.reset();
      message.reset();
      body.reset();
      index.reset();
      seen.reset();
      ok = message.integer(1, id).done() && body.integer(1, id).done() &&
           seen.integer(1, static_cast<int64_t>(uids[i])).done() &&
           (state != Indexed ||
            index.integer(1, id).done()); // only these are indexed
      ++deleted;
    }
  }
  db::Stmt subtract(db::control(),
                    "UPDATE mailboxes SET used_bytes = used_bytes - ?, "
                    "message_count = message_count - ?, "
                    "unparsed = unparsed - ?, quarantined = quarantined - ?, "
                    "unseen = unseen - ?, modseq = modseq + 1 WHERE id = ?");
  ok = ok && subtract &&
       subtract.integer(1, bytes)
           .integer(2, deleted)
           .integer(3, unparsed)
           .integer(4, quarantined)
           .integer(5, unseen)
           .integer(6, box.id)
           .done();
  return ok ? deleted : -1;
}

int64_t delete_messages(const Mailbox &box, const std::vector<uint64_t> &uids,
                        int64_t folder) {
  MailboxWrite write(box);
  if (!write) return -1;
  // In the same write as the delete, so the folder cannot change between
  std::vector<uint64_t> in_folder;
  {
    db::Stmt find(box.file, "SELECT 1 FROM messages WHERE uid = ? AND "
                            "folder = ?");
    if (!find) return -1;
    for (const uint64_t uid : uids) {
      find.reset();
      if (find.integer(1, static_cast<int64_t>(uid)).integer(2, folder).row())
        in_folder.push_back(uid);
      else if (find.failed()) return -1;
    }
  }
  const int64_t deleted = remove_messages(box, in_folder);
  return deleted >= 0 && write.commit() ? deleted : -1;
}

// The one rule of the windows: a box's mail expires `days` after its window
// started, for the Inbox when it arrived or a member put it back, for sent
// mail when it was written, resent or done with, both no sooner than
// since_ns, for Trash when it left the Inbox and for Spam when it arrived. 0
// days keeps it for ever.

// When the window that started at `start_ns` ends, or nullopt
static std::optional<int64_t> window_end(int64_t days, int64_t start_ns) {
  if (days <= 0) return std::nullopt;
  return start_ns + days * k_day_ns;
}

// The start before which a window has ended, or nullopt when none has: the
// box keeps mail for ever, or its windows started at since_ns too recently
static std::optional<int64_t> cutoff(int64_t days, int64_t now_ns,
                                     int64_t since_ns) {
  if (days <= 0) return std::nullopt;
  const int64_t before = now_ns - days * k_day_ns;
  if (since_ns >= before) return std::nullopt;
  return before;
}

// On messages_folder_age: `folder != 0` lets SQLite use the partial index
const char *const k_expired_filed =
    "SELECT uid FROM messages WHERE folder != 0 AND folder = ?1 "
    "AND folder_ns < ?2 LIMIT ?3";
// On messages_inbox_age, by the start of each message's window. It has no ?1:
// select_expired binds one all the same, which SQLite allows.
const char *const k_expired_inbox =
    "SELECT uid FROM messages WHERE folder = 0 AND kept = 0 "
    "AND max(received_ns, folder_ns) < ?2 LIMIT ?3";

// Adds up to `limit` uids of one of the queries above to `uids`. False on
// failure.
static bool select_expired(const Mailbox &box, const char *sql, int64_t folder,
                           int64_t before_ns, int64_t limit,
                           std::vector<uint64_t> &uids) {
  db::Stmt select(box.file, sql);
  if (!select) return false;
  select.integer(1, folder).integer(2, before_ns).integer(3, limit);
  while (select.row())
    uids.push_back(static_cast<uint64_t>(select.column_integer(0)));
  return !select.failed();
}

// Finds up to `limit` expired messages, in Trash, Spam, the Inbox and then
// sent mail, in the caller's write. With `act` it deletes them, and moves the
// Inbox's to Trash, where Trash's window starts. Returns how many it found,
// or -1.
static int64_t expire(const Mailbox &box, const Retention &r, int64_t now_ns,
                      int64_t limit, bool act) {
  int64_t found = 0;
  const std::array<std::pair<int64_t, int64_t>, 2> filed = {
      {{Trash, r.trash_days}, {Spam, r.spam_days}}};
  for (const auto &[folder, days] : filed) {
    const std::optional<int64_t> before = cutoff(days, now_ns);
    if (!before || found >= limit) continue;
    std::vector<uint64_t> uids;
    if (!select_expired(box, k_expired_filed, folder, *before, limit - found,
                        uids) ||
        (act && !uids.empty() && remove_messages(box, uids) < 0))
      return -1;
    found += static_cast<int64_t>(uids.size());
  }
  const std::optional<int64_t> inbox = cutoff(r.inbox_days, now_ns, r.since_ns);
  if (inbox && found < limit) {
    std::vector<uint64_t> uids;
    Moved moved;
    if (!select_expired(box, k_expired_inbox, Inbox, *inbox, limit - found,
                        uids) ||
        (act && !uids.empty() &&
         !file_messages(box, uids, Trash, now_ns, std::nullopt, false, moved)))
      return -1;
    found += static_cast<int64_t>(uids.size());
  }
  const std::optional<int64_t> sent = cutoff(r.sent_days, now_ns, r.since_ns);
  if (sent && found < limit) {
    const int64_t expired = outbox_expire(box, *sent, limit - found, act);
    if (expired < 0) return -1;
    found += expired;
  }
  return found;
}

std::optional<Retention> retention(int64_t mailbox) {
  db::Stmt select(db::control(),
                  "SELECT inbox_days, sent_days, spam_days, trash_days, "
                  "coalesce((SELECT CAST(value AS INTEGER) FROM settings "
                  "WHERE key = 'retention_since_ns'), 0) "
                  "FROM mailboxes WHERE id = ?");
  if (!select || !select.integer(1, mailbox).row()) return std::nullopt;
  Retention r;
  r.inbox_days = select.column_integer(0);
  r.sent_days = select.column_integer(1);
  r.spam_days = select.column_integer(2);
  r.trash_days = select.column_integer(3);
  r.since_ns = select.column_integer(4);
  return r;
}

bool set_retention(int64_t mailbox, const Retention &r) {
  const std::optional<Retention> before = retention(mailbox);
  if (!before) return false;
  // Only a shorter window can have mail past it now
  const auto shorter = [](int64_t was, int64_t is) {
    return is > 0 && (was == 0 || is < was);
  };
  const bool due = shorter(before->inbox_days, r.inbox_days) ||
                   shorter(before->sent_days, r.sent_days) ||
                   shorter(before->spam_days, r.spam_days) ||
                   shorter(before->trash_days, r.trash_days);
  db::Stmt update(db::control(),
                  "UPDATE mailboxes SET inbox_days = ?, sent_days = ?, "
                  "spam_days = ?, trash_days = ? WHERE id = ?");
  return update &&
         update.integer(1, r.inbox_days)
             .integer(2, r.sent_days)
             .integer(3, r.spam_days)
             .integer(4, r.trash_days)
             .integer(5, mailbox)
             .done() &&
         (!due || clean_soon(mailbox));
}

// Those of k_expired_filed and k_expired_inbox, from ?3 on
const char *const k_leaving_filed =
    "SELECT count(*) FROM messages WHERE folder != 0 AND folder = ?1 "
    "AND folder_ns < ?2 AND folder_ns >= ?3";
const char *const k_leaving_inbox =
    "SELECT count(*) FROM messages WHERE folder = 0 AND kept = 0 "
    "AND max(received_ns, folder_ns) < ?2 AND max(received_ns, folder_ns) >= ?3";

std::optional<Leaving> leaving(const Mailbox &box, const Retention &asked,
                               int64_t now_ns) {
  const std::optional<Retention> r = retention(box.id);
  if (!r) return std::nullopt;
  // The starts of the windows that end under `asked` alone, from the first to
  // before the second: none when that is no later
  const auto span = [now_ns](int64_t days, int64_t asked_days,
                             int64_t since_ns) {
    const int64_t none = std::numeric_limits<int64_t>::min();
    return std::pair{cutoff(days, now_ns, since_ns).value_or(none),
                     cutoff(asked_days, now_ns, since_ns).value_or(none)};
  };
  const auto count = [&box](const char *sql, int64_t folder,
                            std::pair<int64_t, int64_t> starts) -> int64_t {
    db::Stmt select(box.file, sql);
    if (!select) return -1;
    select.integer(1, folder)
        .integer(2, starts.second)
        .integer(3, starts.first);
    return select.row() ? select.column_integer(0) : -1;
  };
  const auto sent = span(r->sent_days, asked.sent_days, r->since_ns);
  Leaving l;
  l.inbox = count(k_leaving_inbox, Inbox,
                  span(r->inbox_days, asked.inbox_days, r->since_ns));
  l.sent = outbox_count_expiring(box, sent.first, sent.second);
  l.spam = count(k_leaving_filed, Spam, span(r->spam_days, asked.spam_days, 0));
  l.trash =
      count(k_leaving_filed, Trash, span(r->trash_days, asked.trash_days, 0));
  if (std::min({l.inbox, l.sent, l.spam, l.trash}) < 0) return std::nullopt;
  return l;
}

std::optional<int64_t> expires_ns(const Retention &r, const Summary &s) {
  if (s.kept) return std::nullopt;
  switch (s.folder) {
  case Inbox:
    return window_end(r.inbox_days,
                      std::max({s.received_ns, s.folder_ns, r.since_ns}));
  case Spam:
    return window_end(r.spam_days, s.folder_ns);
  case Trash:
    return window_end(r.trash_days, s.folder_ns);
  default:
    return std::nullopt;
  }
}

std::optional<int64_t> sent_expires_ns(const Retention &r,
                                       const OutboxSummary &s) {
  if (s.kept || s.state == OutQueued || s.state == OutSending)
    return std::nullopt;
  return window_end(r.sent_days,
                    std::max({s.created_ns, s.done_ns, r.since_ns}));
}

bool mark_retention_due() {
  db::Stmt mark(db::control(),
                "UPDATE mailboxes SET clean_due = clean_due + 1 "
                "WHERE vacant = 0 AND purging = 0 AND disabled = 0 AND "
                "(inbox_days > 0 OR "
                "sent_days > 0 OR spam_days > 0 OR trash_days > 0)");
  return mark && mark.done();
}

bool clean_soon(int64_t mailbox) {
  // Each mark counts, so that a failed cleanup clears only the marks it saw
  // A disabled mailbox keeps its mail as it was
  db::Stmt mark(db::control(),
                "UPDATE mailboxes SET clean_due = clean_due + 1 "
                "WHERE id = ? AND vacant = 0 AND purging = 0 AND disabled = 0");
  return mark && mark.integer(1, mailbox).done();
}

// Marks the mailbox when its file holds expired mail. A probe that fails
// marks too: the cleanup, in a write of its own, finds out.
static bool mark_if_expired(const Mailbox &box, const Retention &r,
                            int64_t now_ns) {
  return expire(box, r, now_ns, 1, false) == 0 || clean_soon(box.id);
}

bool clean_if_expired(const Mailbox &box, int64_t now_ns) {
  const std::optional<Retention> r = retention(box.id);
  return r ? mark_if_expired(box, *r, now_ns) : clean_soon(box.id);
}

bool stop_cleaning(int64_t mailbox, int64_t due) {
  db::Stmt stop(db::control(), "UPDATE mailboxes SET clean_due = 0 "
                               "WHERE id = ? AND clean_due = ?");
  return stop && stop.integer(1, mailbox).integer(2, due).done();
}

bool clean_pending() {
  // A query that fails may hide a due mailbox: it counts as one
  db::Stmt select(db::control(), "SELECT 1 FROM mailboxes WHERE clean_due > 0 "
                                 "AND retry_after_ns < ? AND disabled = 0");
  return !select || select.integer(1, k_held_ns).row() || select.failed();
}

Claim claim_clean(int64_t now_ns, int64_t defer_ns, int64_t &mailbox,
                  int64_t &due) {
  {
    // A download and a hold keep the pumps away through retry_after_ns. A
    // file of another version waits for its upgrade or its release.
    db::Stmt select(db::control(),
                    "SELECT id, clean_due FROM mailboxes WHERE clean_due > 0 "
                    "AND retry_after_ns <= ?1 AND schema = ?2 AND vacant = 0 "
                    "AND purging = 0 AND needs_repair = '' AND disabled = 0 "
                    "ORDER BY id <= ?3, id LIMIT 1");
    if (!select) return Claim::Failed;
    if (!select.integer(1, now_ns)
             .integer(2, db::mailbox_version())
             .integer(3, g_cleaned_last)
             .row()) {
      return select.failed() ? Claim::Failed : Claim::Empty;
    }
    mailbox = select.column_integer(0);
    due = select.column_integer(1);
    g_cleaned_last = mailbox;
  }
  sqlite3 *file = nullptr;
  return open_for_pump(mailbox, now_ns + defer_ns, file);
}

// A disabled mailbox keeps its mail as it was, even from a cleanup claimed
// before it was disabled. Unknown counts as disabled: the cleanup fails.
static std::optional<bool> is_disabled(int64_t mailbox) {
  db::Stmt select(db::control(), "SELECT disabled FROM mailboxes WHERE id = ?");
  if (!select || !select.integer(1, mailbox).row()) return std::nullopt;
  return select.column_integer(0) != 0;
}

bool clean_expired(int64_t mailbox, int64_t now_ns) {
  // A download holds the file: the cleanup waits, still due, until it ends
  if (exporting(mailbox)) return true;
  const std::optional<bool> disabled = is_disabled(mailbox);
  if (!disabled) return false;
  if (*disabled) return true;
  const std::optional<Retention> r = retention(mailbox);
  if (!r) return false;
  MailboxWrite write(mailbox);
  if (!write) return false;
  const int64_t found = expire(Mailbox{mailbox, write.file()}, *r, now_ns,
                               k_expired_per_write, true);
  if (found < 0) return false;
  // Fewer than a write takes: none is left, whatever marks came since
  if (found < k_expired_per_write) {
    db::Stmt done(db::control(),
                  "UPDATE mailboxes SET clean_due = 0 WHERE id = ?");
    if (!done || !done.integer(1, mailbox).done()) return false;
  }
  return write.commit();
}

// Puts the messages in `folder`, in the caller's write. Mail moved into Spam
// that arrived before `spam_before` is deleted instead, unless a member kept
// it or `spam_afresh`: Spam's window then starts at the move. A move to Trash
// or Spam ends the keeping. Adds the uids to `done`. False on failure.
static bool file_messages(const Mailbox &box, const std::vector<uint64_t> &uids,
                          int64_t folder, int64_t now_ns,
                          std::optional<int64_t> spam_before, bool spam_afresh,
                          Moved &done) {
  db::Stmt find(box.file,
                "SELECT folder, flags, received_ns, kept, invite FROM messages "
                "WHERE uid = ?");
  // Spam's window counts from the message's arrival, Trash's from when it
  // left the Inbox, so a move from Spam to Trash keeps its time. In the Inbox
  // it marks mail a member put there, which the parse leaves there. Kept mail
  // starts Spam's window at the move, so that the move deletes none of it at
  // once, and is kept no longer. So does all mail with `spam_afresh`.
  db::Stmt update(box.file, "UPDATE messages SET folder = ?1, folder_ns = CASE "
                            "WHEN ?1 = 0 THEN ?2 "
                            "WHEN ?1 = 2 THEN iif(kept OR ?5, ?2, received_ns) "
                            "WHEN folder = 0 THEN ?2 ELSE folder_ns END, "
                            "kept = iif(?1 = 0, kept, 0), modseq = ?3 "
                            "WHERE uid = ?4");
  std::vector<uint64_t> expired;
  int64_t modseq = 0; // taken at the first move
  int64_t unseen = 0;
  bool ok = find && update;
  for (size_t i = 0; ok && i < uids.size(); ++i) {
    const auto uid = static_cast<int64_t>(uids[i]);
    find.reset();
    if (!find.integer(1, uid).row()) {
      ok = !find.failed();
      continue;
    }
    const int64_t from = find.column_integer(0);
    const int64_t flags = find.column_integer(1);
    const int64_t received_ns = find.column_integer(2);
    const bool kept = find.column_integer(3) != 0;
    const std::string invite = find.column_text(4);
    find.reset();
    if (from == folder) continue;
    if (folder == Spam && !invite.empty() &&
        !drop_unanswered(box.file, invite)) {
      ok = false;
      continue;
    }
    if (folder == Spam && spam_before && received_ns < *spam_before && !kept &&
        !spam_afresh) {
      // A uid named twice is deleted, and reported, once
      if (std::find(expired.begin(), expired.end(), uids[i]) == expired.end())
        expired.push_back(uids[i]);
      continue;
    }
    if (modseq == 0) modseq = next_modseq(box.id);
    unseen += counts_unseen(flags, folder) - counts_unseen(flags, from);
    update.reset();
    ok = modseq > 0 && update.integer(1, folder)
                           .integer(2, now_ns)
                           .integer(3, modseq)
                           .integer(4, uid)
                           .integer(5, spam_afresh ? 1 : 0)
                           .done();
    done.moved.push_back(uids[i]);
    if (kept && folder != Inbox) done.unkept.push_back(uids[i]);
  }
  ok = ok && add_unseen(box.id, unseen) &&
       (expired.empty() || remove_messages(box, expired) >= 0);
  done.deleted.insert(done.deleted.end(), expired.begin(), expired.end());
  return ok;
}

bool keep_messages(const Mailbox &box, const std::vector<uint64_t> &uids,
                   bool kept, std::vector<uint64_t> &changed) {
  MailboxWrite write(box);
  // Mail not parsed yet is not kept: its parse may still file it in Spam
  db::Stmt find(box.file, "SELECT 1 FROM messages WHERE uid = ?1 AND "
                          "folder = 0 AND state != 0 AND kept != ?2");
  db::Stmt update(box.file,
                  "UPDATE messages SET kept = ?1, modseq = ?2 WHERE uid = ?3");
  int64_t modseq = 0; // taken at the first change
  bool ok = write && find && update;
  for (size_t i = 0; ok && i < uids.size(); ++i) {
    const auto uid = static_cast<int64_t>(uids[i]);
    find.reset();
    if (!find.integer(1, uid).integer(2, kept ? 1 : 0).row()) {
      ok = !find.failed(); // a failed read must not pass for no change
      continue;
    }
    find.reset();
    if (modseq == 0) modseq = next_modseq(box.id);
    update.reset();
    ok = modseq > 0 && update.integer(1, kept ? 1 : 0)
                           .integer(2, modseq)
                           .integer(3, uid)
                           .done();
    // A uid named twice changes once
    if (ok) changed.push_back(uids[i]);
  }
  // Mail no longer kept may be past its window
  return ok && (kept || changed.empty() || clean_soon(box.id)) &&
         write.commit();
}

bool move_messages(const Mailbox &box, const std::vector<uint64_t> &uids,
                   int64_t folder, int64_t now_ns, Moved &done) {
  // Unread windows stop no move: none of it is deleted, and the cleanup
  // finds out what expired
  const std::optional<Retention> r = retention(box.id);
  // Where the Inbox keeps mail longer than Spam, mail past Spam's window is
  // ordinary Inbox mail: a click on Spam must not delete it for good, nor may
  // the cleanup after a move for which the windows could not be read
  const bool afresh =
      !r || (r->spam_days > 0 &&
             (r->inbox_days == 0 || r->inbox_days > r->spam_days));
  MailboxWrite write(box);
  // Expired mail the cleanup has not reached is still listed, and moves like
  // any other: the pump deletes the rest in a write of its own
  return write &&
         file_messages(box, uids, folder, now_ns,
                       r ? cutoff(r->spam_days, now_ns) : std::nullopt, afresh,
                       done) &&
         (r ? mark_if_expired(box, *r, now_ns) : clean_soon(box.id)) &&
         write.commit();
}

bool reads_whole_query(const std::string &query) {
  bool cut = false;
  fts_query(query, cut);
  return !cut;
}

Page search(const Mailbox &box, int64_t folder, const std::string &query,
            std::optional<int64_t> cursor, int64_t limit) {
  Page page;
  bool cut = false;
  const std::string match = fts_query(query, cut);
  if (match.empty()) return page;

  // One hit at a time, so that a large mailbox cannot overrun the budget unseen
  db::Stmt hits(box.file,
                "SELECT rowid FROM fts WHERE fts MATCH ? AND rowid < ? "
                "ORDER BY rowid DESC");
  db::Stmt lookup(box.file, "SELECT " SUMMARY_COLUMNS
                            " FROM messages WHERE id = ? AND folder = ?");
  page.failed = !hits || !lookup;
  if (page.failed) return page;
  hits.text(1, match).integer(
      2, cursor.value_or(std::numeric_limits<int64_t>::max()));
  bool examined = false; // every call advances, however little budget it has
  while (hits.row()) {
    const int64_t id = hits.column_integer(0);
    if (examined && IC_API::performance_counter() > g_search_budget) {
      page.cursor = id + 1;
      break;
    }
    examined = true;
    lookup.reset();
    if (lookup.integer(1, id).integer(2, folder).row()) {
      page.items.push_back(read_summary(lookup));
      if (static_cast<int64_t>(page.items.size()) == limit) {
        page.cursor = id;
        break;
      }
    }
    page.failed = page.failed || lookup.failed();
  }
  page.failed = page.failed || hits.failed();
  return page;
}

std::optional<bool> block(const Mailbox &box, const std::string &address,
                          const std::string &principal, int64_t now_ns) {
  MailboxWrite write(box);
  if (!write) return std::nullopt;
  int64_t over = 0; // the oldest blocks that make room
  {
    db::Stmt count(box.file, "SELECT count(*), EXISTS(SELECT 1 FROM blocked "
                             "WHERE address = ?) FROM blocked");
    if (!count || !count.text(1, address).row()) return std::nullopt;
    if (count.column_integer(1) != 0) return false;
    over = count.column_integer(0) - k_max_blocked + 1;
  }
  db::Stmt oldest(box.file, "DELETE FROM blocked WHERE address IN (SELECT "
                            "address FROM blocked ORDER BY at_ns, address "
                            "LIMIT ?)");
  db::Stmt insert(box.file, "INSERT INTO blocked(address, blocked_by, at_ns) "
                            "VALUES(?, ?, ?)");
  if (!oldest || !insert || (over > 0 && !oldest.integer(1, over).done()) ||
      !insert.text(1, address).text(2, principal).integer(3, now_ns).done() ||
      !write.commit()) {
    return std::nullopt;
  }
  return true;
}

std::optional<bool> unblock(const Mailbox &box, const std::string &address) {
  MailboxWrite write(box);
  db::Stmt remove(box.file, "DELETE FROM blocked WHERE address = ?");
  if (!write || !remove || !remove.text(1, address).done()) return std::nullopt;
  if (db::changes(box.file) == 0) return false; // rolled back: nothing changed
  if (!write.commit()) return std::nullopt;
  return true;
}

std::optional<std::vector<Blocked>> blocked(const Mailbox &box) {
  db::Stmt select(box.file, "SELECT address, blocked_by, at_ns FROM blocked "
                            "ORDER BY at_ns DESC, address");
  if (!select) return std::nullopt;
  std::vector<Blocked> found;
  while (select.row())
    found.push_back({select.column_text(0), select.column_text(1),
                     select.column_integer(2)});
  if (select.failed()) return std::nullopt;
  return found;
}

std::optional<bool> is_blocked(sqlite3 *file, const std::string &address) {
  db::Stmt select(file, "SELECT EXISTS(SELECT 1 FROM blocked "
                        "WHERE address = lower(?))");
  if (!select || !select.text(1, address).row()) return std::nullopt;
  return select.column_integer(0) != 0;
}

int64_t purge_step(int64_t mailbox) {
  bool purging = false;
  {
    db::Stmt state(db::control(), "SELECT purging FROM mailboxes WHERE id = ?");
    if (!state || !state.integer(1, mailbox).row()) return -1;
    purging = state.column_integer(0) != 0;
  }
  if (!purging) {
    db::Transaction control(db::control());
    db::Stmt reset(db::control(),
                   "UPDATE mailboxes SET purging = 1, used_bytes = 0, "
                   "message_count = 0, unseen = 0, unparsed = 0, "
                   "quarantined = 0, "
                   "since_merge = 0, parse_id = 0, parse_attempts = 0, "
                   "parse_error = '', retry_after_ns = 0, outbox_due_ns = 0, "
                   "export_until_ns = 0, export_principal = '', "
                   "needs_repair = '', clean_due = 0 WHERE id = ?");
    // Its members go with it: a new mailbox at the address starts without
    db::Stmt members(db::control(), "DELETE FROM members WHERE mailbox_id = ?");
    // Its calendar's address stops working at once
    db::Stmt feeds(db::control(), "DELETE FROM feeds WHERE mailbox_id = ?");
    if (!control || !clear_queue(mailbox) || !reset ||
        !reset.integer(1, mailbox).done() || !members ||
        !members.integer(1, mailbox).done() || !feeds ||
        !feeds.integer(1, mailbox).done() ||
        // So do its meeting rooms
        !store::drop_mailbox_rooms(mailbox) ||
        // The backgrounds, themes, swipe actions and OpenChat user ids of
        // those it was the last mailbox of go with it
        !store::drop_orphan_backgrounds() || !store::drop_orphan_themes() ||
        !store::drop_orphan_swipes() || !store::drop_orphan_openchat_ids() ||
        !control.commit()) {
      return -1;
    }
  }
  const int64_t remaining = db::shrink_mailbox(mailbox, g_purge_step_bytes);
  if (remaining < 0) return -1;
  // The file holds its stable memory until the last step
  db::Stmt record(db::control(),
                  "UPDATE mailboxes SET file_bytes = ? WHERE id = ?");
  if (!record || !record.integer(1, remaining).integer(2, mailbox).done())
    return -1;
  if (remaining != 0) return remaining;
  db::Stmt vacate(db::control(),
                  "UPDATE mailboxes SET vacant = 1, disabled = 0, "
                  "purging = 0 WHERE id = ?");
  return vacate && vacate.integer(1, mailbox).done() ? 0 : -1;
}

#ifdef EMAIL_CANISTER_TEST_HOOKS
void set_budgets(uint64_t search, uint64_t purge_step_bytes) {
  g_search_budget = search;
  g_purge_step_bytes = static_cast<int64_t>(purge_step_bytes);
}
#endif

} // namespace store
