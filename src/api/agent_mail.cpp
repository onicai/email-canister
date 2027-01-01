// The mail of a mailbox as an agent reads it: as text, in pages, without what a
// sender hides in it (readable.h).

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "api.h"
#include "dev_hooks.h"
#include "ic_api.h"
#include "invitation.h"
#include "mime_extract.h"
#include "owner.h"
#include "readable.h"

namespace {

const size_t k_line_bytes = 1000; // of a subject, or a name and address
const size_t k_name_bytes = 200;  // of a file
const size_t k_max_attachments = 50;

// What mime_read tells of the message
struct Parts {
  AgentMail &mail;
  std::vector<ingest::TextPart> texts;
};

const MimeReader k_reader_functions = {
    nullptr,
    [](void *context, int group, int html, const char *data, size_t length) {
      static_cast<Parts *>(context)->texts.push_back(
          {group, html != 0, std::string(data, length)});
    },
    [](void *context, const char *name, const char *type, const char *subtype,
       size_t size) {
      AgentMail &mail = static_cast<Parts *>(context)->mail;
      if (mail.attachments.size() == k_max_attachments) {
        ++mail.more_attachments;
        return;
      }
      const std::string kind = std::string(type == nullptr ? "" : type) + "/" +
                               (subtype == nullptr ? "" : subtype);
      mail.attachments.push_back(
          {ingest::read_line(name == nullptr ? "" : name, k_name_bytes),
           lower(ingest::read_line(kind, k_name_bytes)), size});
    },
    [](void *context, MimeField field, const char *text) {
      AgentMail &mail = static_cast<Parts *>(context)->mail;
      if (text == nullptr) {
        ++mail.more_addresses;
        return;
      }
      auto &list = field == MimeTo   ? mail.to
                   : field == MimeCc ? mail.cc
                                     : mail.reply_to;
      list.push_back(ingest::read_line(text, k_line_bytes));
    }};

// What follows `name` in the event's line of that name: its value, with what
// comes before it, as in "TZID=Europe/Paris:20270101T090000"
std::string line_of(const ingest::Invitation &invitation,
                    const std::string &name) {
  for (const std::string &line :
       invitation.cancel ? invitation.about : invitation.lines) {
    if (line.compare(0, name.size(), name) == 0 && line.size() > name.size() &&
        (line[name.size()] == ':' || line[name.size()] == ';'))
      return line.substr(name.size() + 1);
  }
  return "";
}

// The event that the mail's calendar part invites to or calls off. Whether
// its sender may do so is not asked: the agent reads what the mail says.
std::optional<AgentMail::Invitation> invitation_in(const MimeSummary &summary) {
  if (summary.calendar == nullptr) return std::nullopt;
  const std::string sender =
      summary.sender_address == nullptr ? "" : summary.sender_address;
  const std::optional<ingest::Invitation> found =
      ingest::read_calendar(summary.calendar, sender, ingest::domain_of(sender),
                            [](const ingest::Reply &) { return false; })
          .invitation;
  if (!found) return std::nullopt;
  const auto words = [&](const char *name) {
    return ingest::read_line(ingest::plain_text(line_of(*found, name)),
                             k_line_bytes);
  };
  AgentMail::Invitation out;
  out.canceled = found->cancel;
  out.title = words("SUMMARY");
  out.place = words("LOCATION");
  out.organizer = ingest::read_line(found->organizer, k_line_bytes);
  out.starts = ingest::read_line(line_of(*found, "DTSTART"), k_line_bytes);
  out.ends = ingest::read_line(line_of(*found, "DTEND"), k_line_bytes);
  out.lasts = ingest::read_line(line_of(*found, "DURATION"), k_line_bytes);
  out.repeats = found->repeats;
  out.for_all = found->for_all;
  // What follows the name of its line, as in ":20270101T090000Z"
  if (found->date.size() > 1)
    out.date = ingest::read_line(found->date.substr(1), k_line_bytes);
  return out;
}

} // namespace

std::string mail_of_agent(const store::AgentCaller &agent,
                          const std::string &local, uint64_t uid, uint64_t page,
                          AgentMail &mail) {
  store::Entry entry;
  if (!store::agent_mailbox(agent, lower(local), entry))
    return "no such mailbox for this agent";
  store::Mailbox box{};
  if (std::string why = open_file(entry, box); !why.empty()) return why;
  std::vector<uint8_t> raw;
  bool failed = false;
  if (!store::get_message(box, static_cast<int64_t>(uid), mail.summary, raw,
                          &failed))
    return failed ? "the mail cannot be read now, try again"
                  : "no such message";
  if (mail.summary.state == store::Queued)
    return "the message has just arrived and is not processed yet, try again";
  MimeSummary summary;
  Parts parts{mail, {}};
  MimeReader reader = k_reader_functions;
  reader.context = &parts;
  if (mail.summary.state != store::Indexed ||
      mime_read(reinterpret_cast<const char *>(raw.data()), raw.size(),
                &summary, &reader) != 0)
    return "the message cannot be read: it is not a well-formed mail";
  mail.invitation = invitation_in(summary);
  mime_summary_free(&summary);
  std::vector<uint8_t>().swap(raw);

  mail.from =
      ingest::read_line(mail.summary.sender.empty() ? mail.summary.envelope_from
                                                    : mail.summary.sender,
                        k_line_bytes);
  mail.subject = ingest::read_line(mail.summary.subject, k_line_bytes);
  ingest::Readable readable = ingest::read_parts(parts.texts);
  mail.hidden = readable.hidden;
  mail.cut = readable.cut;
  mail.text =
      ingest::page_of(readable.text, k_text_page_bytes, page, mail.pages);
  if (page == 0 || page > mail.pages)
    return "no such page: the message has " + std::to_string(mail.pages);
  return "";
}

#ifdef EMAIL_CANISTER_TEST_HOOKS
// Reads a message as the agent with the access token, or traps with why it was
// refused
void dev_agent_read() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  std::string access;
  std::string local;
  uint64_t uid = 0;
  uint64_t page = 0;
  CandidArgs args;
  args.append(CandidTypeText{&access});
  args.append(CandidTypeText{&local});
  args.append(CandidTypeNat64{&uid});
  args.append(CandidTypeNat64{&page});
  ic_api.from_wire(args);
  store::AgentCaller agent;
  if (store::agent_of(access, now_ns(), agent) != store::Lookup::Found)
    IC_API::trap("no such agent");
  AgentMail mail;
  trap_if(mail_of_agent(agent, local, uid, page, mail));
  std::vector<std::string> attachments;
  for (const AgentMail::Attachment &one : mail.attachments)
    attachments.push_back(one.name + ", " + one.type + ", " +
                          std::to_string(one.bytes));
  std::optional<std::string> invitation;
  if (mail.invitation) {
    const AgentMail::Invitation &one = *mail.invitation;
    invitation = one.title + " | " + one.place + " | " + one.organizer + " | " +
                 one.starts + " | " + one.ends +
                 (one.lasts.empty() ? "" : " | lasts " + one.lasts) +
                 (one.canceled ? " | canceled" : "") +
                 (one.canceled && one.for_all ? " for all" : "") +
                 (one.repeats ? " | repeats" : "") +
                 (one.date.empty() ? "" : " | only " + one.date);
  }
  CandidTypeRecord r;
  r.append("from", CandidTypeText{mail.from});
  r.append("subject", CandidTypeText{mail.subject});
  r.append("to", CandidTypeVecText{mail.to});
  r.append("cc", CandidTypeVecText{mail.cc});
  r.append("reply_to", CandidTypeVecText{mail.reply_to});
  r.append("more_addresses", CandidTypeNat64{mail.more_addresses});
  r.append("attachments", CandidTypeVecText{attachments});
  r.append("more_attachments", CandidTypeNat64{mail.more_attachments});
  r.append("invitation", CandidTypeOptText{invitation});
  r.append("text", CandidTypeText{mail.text});
  r.append("pages", CandidTypeNat64{mail.pages});
  r.append("hidden", nat64(mail.hidden));
  r.append("cut", CandidTypeBool{mail.cut});
  ic_api.to_wire(r);
  dev_record_cost(__func__);
}
#endif
