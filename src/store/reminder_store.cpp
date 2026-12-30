#include "reminder_store.h"

#include <cstdint>
#include <set>

#include "db.h"

namespace store {

namespace {

// In the settings, as the choice needs no table of its own
std::string key_of(const std::string &principal) {
  return "reminders:" + principal;
}

// Those that the principal can open
#define THEIRS                                                                 \
  "FROM members m JOIN mailboxes b ON b.id = m.mailbox_id "                    \
  "WHERE m.principal = ?1 AND b.vacant = 0 AND b.disabled = 0 AND "            \
  "b.purging = 0 "

} // namespace

std::string reminder_mailbox(const std::string &principal) {
  const std::string chosen = db::setting(key_of(principal));
  db::Stmt select(db::control(),
                  "SELECT b.local " THEIRS "ORDER BY b.local = ?2 DESC, "
                  "(SELECT count(*) FROM members WHERE mailbox_id = b.id) > 1, "
                  "b.id LIMIT 1");
  if (!select) return "";
  select.text(1, principal).text(2, chosen);
  return select.row() ? select.column_text(0) : "";
}

bool set_reminder_mailbox(const std::string &principal,
                          const std::string &local) {
  db::Stmt select(db::control(), "SELECT 1 " THEIRS "AND b.local = ?2");
  return select && select.text(1, principal).text(2, local).row() &&
         db::set_setting(key_of(principal), local);
}

std::vector<std::string> reminder_mailboxes() {
  std::set<std::string> all;
  db::Stmt admins(db::control(), "SELECT principal FROM admins");
  while (admins && admins.row()) {
    const std::string principal = admins.column_text(0);
    const std::string local = reminder_mailbox(principal);
    if (!local.empty()) all.insert(local);
  }
  return {all.begin(), all.end()};
}

} // namespace store
