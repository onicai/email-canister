// The drafts of a mailbox: messages that wait for a member to send them. A
// member writes one, or an AI agent of a member does (agent_store.h); every
// member sees all of them, changes, deletes and sends them. An agent only adds
// new ones. A draft is plain text without attachments.
//
// Drafts are in the mailbox's file and count in its quota, and stay until
// somebody deletes or sends them.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "allowlist.h"

namespace store {

// Those of agents and of members are counted apart, so that no agent fills up
// the room of the members
const int64_t k_max_drafts_each = 100;
const size_t k_max_draft_body = 100'000;
const size_t k_preview = 200;

inline const char *const k_no_draft = "no such draft: it was sent or deleted";
inline const char *const k_draft_changed =
    "the draft was changed meanwhile: read it again";

struct Draft {
  int64_t id{0};
  int64_t revision{0}; // goes up at each change
  std::vector<std::string> to;
  std::vector<std::string> cc;
  std::vector<std::string> bcc;
  std::string subject;
  std::string body;
  std::string written_by; // the member, or the one whose agent wrote it
  std::string agent;      // the agent's name then, or empty
  std::string changed_by; // the member who changed it last, or empty
  int64_t created_ns{0};
  int64_t changed_ns{0};
};

// Newest change first, each with no more of its body than its first k_preview
// characters, or nullopt when they cannot be read
std::optional<std::vector<Draft>> drafts(const Mailbox &box);
Lookup draft(const Mailbox &box, int64_t id, Draft &found);

// These return why they were refused, or an empty string.

// Adds the draft, and sets its id and revision. Its written_by, and its agent
// when one wrote it, say whose it is.
std::string add_draft(const Mailbox &box, Draft &draft, int64_t now_ns);
// Replaces the text and recipients of the draft with this id, as the member
// `changed_by`, and sets its new revision. Refused when its revision is another
// by now: somebody else changed it since the caller read it.
std::string change_draft(const Mailbox &box, Draft &draft, int64_t now_ns);
// Refused in the same way, so nobody deletes a text they did not see.
std::string delete_draft(const Mailbox &box, int64_t id, int64_t revision);

} // namespace store
