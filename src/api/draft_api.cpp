// The drafts in a mailbox (draft_store.h): its members list, write, change,
// delete and send them. An agent leaves one through draft_of_agent only, and
// has no way to change, delete or send any.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "api.h"
#include "dev_hooks.h"
#include "ic_api.h"
#include "ingest_limits.h"
#include "outbox_store.h"
#include "owner.h"

namespace {

// So that a list of all drafts fits in a reply
const size_t k_listed_recipients = 3;
const size_t k_preview_bytes = 200;

std::optional<std::string> optional_text(const std::string &text) {
  return text.empty() ? std::nullopt : std::optional<std::string>{text};
}

int64_t now_ns() { return static_cast<int64_t>(IC_API::time()); }

// What a list and a single draft both tell
CandidTypeRecord common(const store::Draft &d) {
  CandidTypeRecord r;
  r.append("id", nat64(d.id));
  r.append("revision", nat64(d.revision));
  r.append("subject", CandidTypeText{d.subject});
  r.append("agent", CandidTypeOptText{optional_text(d.agent)});
  r.append("written_by", CandidTypePrincipal{d.written_by});
  r.append("written_by_name", CandidTypeOptText{store::name_of(d.written_by)});
  r.append("changed_by_name",
           CandidTypeOptText{d.changed_by.empty()
                                 ? std::nullopt
                                 : store::name_of(d.changed_by)});
  r.append("changed_by", CandidTypeOptPrincipal{optional_text(d.changed_by)});
  r.append("created_ns", nat64(d.created_ns));
  r.append("changed_ns", nat64(d.changed_ns));
  return r;
}

CandidType listed_value(const store::Draft &d) {
  CandidTypeRecord r = common(d);
  std::vector<std::string> first;
  for (const auto *list : {&d.to, &d.cc, &d.bcc}) {
    for (const std::string &address : *list) {
      if (first.size() < k_listed_recipients) first.push_back(address);
    }
  }
  r.append("recipients", nat64(static_cast<int64_t>(d.to.size() + d.cc.size() +
                                                    d.bcc.size())));
  r.append("first_recipients", CandidTypeVecText{first});
  r.append("preview", CandidTypeText{clip(d.body, k_preview_bytes)});
  return r;
}

void trap_if(const std::string &refused) {
  if (!refused.empty()) IC_API::trap(refused);
}

} // namespace

void mail_drafts() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  const store::Mailbox box = require_file(read_mailbox(ic_api, {}));
  const auto drafts = store::drafts(box);
  if (!drafts) IC_API::trap("the drafts could not be read");
  std::vector<CandidType> items;
  for (const store::Draft &d : *drafts)
    items.push_back(listed_value(d));
  ic_api.to_wire(CandidTypeVecOf(listed_value(store::Draft{}), items));
}

void mail_draft_get() {
  IC_API ic_api(CanisterQuery{std::string(__func__)}, false);
  uint64_t id = 0;
  const store::Mailbox box =
      require_file(read_mailbox(ic_api, {CandidTypeNat64{&id}}));
  store::Draft d;
  switch (store::draft(box, static_cast<int64_t>(id), d)) {
  case store::Lookup::Found:
    break;
  case store::Lookup::Missing:
    IC_API::trap("no such draft: it was sent or deleted");
  case store::Lookup::Failed:
    IC_API::trap("the draft could not be read");
  }
  CandidTypeRecord r = common(d);
  r.append("to", CandidTypeVecText{d.to});
  r.append("cc", CandidTypeVecText{d.cc});
  r.append("bcc", CandidTypeVecText{d.bcc});
  r.append("body", CandidTypeText{d.body});
  ic_api.to_wire(r);
}

// Without an id a new draft, else a change of the one with that id, as the
// caller read it: `revision`. Replies the id and the revision now.
void mail_draft_put() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  store::Draft d;
  std::optional<uint64_t> id;
  uint64_t revision = 0;
  CandidTypeRecord in;
  in.append("id", CandidTypeOptNat64{&id});
  in.append("revision", CandidTypeNat64{&revision});
  in.append("to", CandidTypeVecText{&d.to});
  in.append("cc", CandidTypeVecText{&d.cc});
  in.append("bcc", CandidTypeVecText{&d.bcc});
  in.append("subject", CandidTypeText{&d.subject});
  in.append("body", CandidTypeText{&d.body});
  const store::Mailbox box = require_writable_file(read_mailbox(ic_api, {in}));
  const std::string caller = ic_api.get_caller().get_text();
  if (id) {
    d.id = static_cast<int64_t>(*id);
    d.revision = static_cast<int64_t>(revision);
    d.changed_by = caller;
    trap_if(store::change_draft(box, d, now_ns()));
  } else {
    d.written_by = caller;
    trap_if(store::add_draft(box, d, now_ns()));
  }
  CandidTypeRecord r;
  r.append("id", nat64(d.id));
  r.append("revision", nat64(d.revision));
  ic_api.to_wire(r);
  dev_record_cost(__func__);
}

void mail_draft_delete() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  uint64_t id = 0;
  const store::Mailbox box =
      require_writable_file(read_mailbox(ic_api, {CandidTypeNat64{&id}}));
  trap_if(store::delete_draft(box, static_cast<int64_t>(id)));
  ic_api.to_wire();
}

// Queues the message and deletes the draft it was made from, both or neither:
// a trap undoes the first. The message is the one the member sees, with what
// the page adds, and not read from the draft; `revision` is the one the page
// shows, so nobody sends a text that somebody changed meanwhile. A repeat with
// the same client_id replies the message's id again.
void mail_draft_send() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  uint64_t id = 0;
  uint64_t revision = 0;
  store::NewOutbox message;
  store::OutboxAttachment attachment;
  const store::Mailbox box = require_writable_file(
      read_mailbox(ic_api, {CandidTypeNat64{&id}, CandidTypeNat64{&revision},
                            send_request(message, attachment)}));
  message.sent_by = ic_api.get_caller().get_text();
  int64_t sent_in = 0;
  int64_t sent_id = 0;
  std::string sent_local;
  const store::Lookup sent = store::sent_from(
      message.sent_by, message.client_id, now_ns() - dedupe_window_ns(),
      sent_in, sent_local, sent_id);
  store::Draft d;
  const store::Lookup draft = store::draft(box, static_cast<int64_t>(id), d);
  if (sent == store::Lookup::Failed || draft == store::Lookup::Failed)
    IC_API::trap("the draft could not be read");
  if (draft == store::Lookup::Missing) {
    if (sent == store::Lookup::Missing)
      IC_API::trap("no such draft: it was sent or deleted");
    ic_api.to_wire(nat64(queue_message(box, message))); // the repeat
    return;
  }
  // The draft would go, and its text with it
  if (sent == store::Lookup::Found)
    IC_API::trap("another message was sent with this client_id");
  if (d.revision != static_cast<int64_t>(revision))
    IC_API::trap("the draft was changed meanwhile: read it again");
  const int64_t queued = queue_message(box, message);
  trap_if(store::delete_draft(box, d.id));
  ic_api.to_wire(nat64(queued));
  dev_record_cost(__func__);
}

std::string draft_of_agent(const store::AgentCaller &agent,
                           const std::string &local, store::Draft &draft) {
  if (hold::active())
    return "busy: the mail server is being upgraded, try again";
  store::Entry entry;
  if (!store::agent_mailbox(agent, lower(local), entry))
    return "no such mailbox for this agent";
  if (std::string why = store::unusable(entry); !why.empty()) return why;
  if (store::frozen(entry.export_until_ns))
    return "the mailbox is being downloaded, try again once that ends";
  const store::Mailbox box{entry.id, db::mailbox(entry.id)};
  if (box.file == nullptr)
    return "busy: the mailbox cannot be opened, try again";
  draft.written_by = agent.person;
  draft.agent = agent.name;
  return store::add_draft(box, draft, now_ns());
}

#ifdef EMAIL_CANISTER_TEST_HOOKS
// Leaves a draft as the agent with the access token: replies its id, or traps
// with why it was refused
void dev_agent_draft() {
  IC_API ic_api(CanisterUpdate{std::string(__func__)}, false);
  std::string access;
  std::string local;
  store::Draft draft;
  CandidArgs args;
  args.append(CandidTypeText{&access});
  args.append(CandidTypeText{&local});
  args.append(CandidTypeVecText{&draft.to});
  args.append(CandidTypeText{&draft.subject});
  args.append(CandidTypeText{&draft.body});
  ic_api.from_wire(args);
  store::AgentCaller agent;
  if (store::agent_of(access, now_ns(), agent) != store::Lookup::Found)
    IC_API::trap("no such agent");
  trap_if(draft_of_agent(agent, local, draft));
  ic_api.to_wire(nat64(draft.id));
}
#endif
