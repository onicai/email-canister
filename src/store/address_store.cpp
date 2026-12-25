#include "address_store.h"

#include <algorithm>

#include "db.h"

namespace store {

namespace {

const char *const k_seen = "addresses_seen"; // a setting: the first list came

} // namespace

bool see_addresses(const std::vector<std::string> &addresses,
                   const std::string &by, int64_t now_ns) {
  const bool first = db::setting(k_seen).empty();
  std::vector<std::string> before;
  db::Stmt present(db::control(),
                   "SELECT address FROM addresses WHERE removed_ns = 0");
  if (!present) return false;
  while (present.row())
    before.push_back(present.column_text(0));
  if (present.failed()) return false;
  const auto in = [](const std::vector<std::string> &all,
                     const std::string &one) {
    return std::find(all.begin(), all.end(), one) != all.end();
  };
  for (const std::string &address : before) {
    if (in(addresses, address)) continue;
    db::Stmt gone(db::control(), "UPDATE addresses SET removed_ns = ? WHERE "
                                 "address = ? AND removed_ns = 0");
    if (!gone || !gone.integer(1, now_ns).text(2, address).done()) return false;
  }
  for (const std::string &address : addresses) {
    if (in(before, address)) continue;
    db::Stmt add(db::control(), "INSERT INTO addresses(address, added_ns, "
                                "added_by) VALUES(?, ?, ?)");
    if (!add ||
        !add.text(1, address).integer(2, first ? 0 : now_ns).text(3, by).done())
      return false;
  }
  // Those that nobody is told about any more
  db::Stmt old(db::control(), "DELETE FROM addresses WHERE removed_ns != 0 AND "
                              "removed_ns < ? AND added_ns < ?");
  if (!old ||
      !old.integer(1, now_ns - k_news_ns).integer(2, now_ns - k_news_ns).done())
    return false;
  return !first || db::set_setting(k_seen, "1");
}

std::vector<AddressNews> address_news(int64_t now_ns) {
  std::vector<AddressNews> out;
  db::Stmt select(db::control(),
                  "SELECT address, added_ns, added_by, removed_ns FROM "
                  "addresses WHERE added_ns > ? ORDER BY "
                  "removed_ns != 0, id DESC LIMIT 20");
  if (!select) return out;
  select.integer(1, std::max<int64_t>(now_ns - k_news_ns, 0));
  while (select.row()) {
    AddressNews news{select.column_text(0), select.column_integer(1),
                     select.column_text(2), std::nullopt};
    if (const int64_t gone = select.column_integer(3); gone != 0)
      news.removed_ns = gone;
    out.push_back(news);
  }
  return out;
}

} // namespace store
