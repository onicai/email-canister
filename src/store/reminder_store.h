// Which mailbox each admin reads the reminders of the deployment's operator
// in, such as that its cycles run low. The operator sends them; this only says
// where to.

#pragma once

#include <string>
#include <vector>

namespace store {

// The local part of the admin's: the one they chose, else the oldest that only
// they are in, else the oldest that they share. Empty when they are in none.
std::string reminder_mailbox(const std::string &principal);

// False when they are not in it, or it could not be stored
bool set_reminder_mailbox(const std::string &principal,
                          const std::string &local);

// Those of all admins, each once
std::vector<std::string> reminder_mailboxes();

} // namespace store
