// The canister's database, a file in stable memory: the manager's or the
// creator's (creator/), each with a schema of its own. Each call saves what it
// changes, so an upgrade of the canister has nothing left to save.
//
// Whatever fails here traps, which undoes everything the call did.

#pragma once

#include <cstdint>
#include <deque>
#include <string>
#include <type_traits>
#include <vector>

#include "sql.h"

namespace database {

// Opens it, and creates it on a new canister. For canister_init and
// canister_post_upgrade. The schema has the canister's own tables, without the
// log's.
// `steps` change the first schema, each by one version
void open(const std::string &file, const char *schema,
          const std::vector<const char *> &steps = {});

sqlite3 *connection();

// Refuses the call, which undoes everything it did
void require(bool ok, const std::string &refused);

// Changes with every change of the database: names the state that the pieces
// of a backup belong to
std::string mark();

// Up to `length` bytes of the file from `offset`; returns the file's size
int64_t read(int64_t offset, int64_t length, std::vector<uint8_t> &out);

// A statement with its values, for texts and integers
class Query {
public:
  template <class... Args>
  explicit Query(const char *sql, const Args &...args)
      : m_sql(sql), m_stmt(connection(), sql) {
    if (!m_stmt) fail();
    (bind(args), ...);
  }

  bool next(); // steps to the next row, if there is one

  std::string text(int column) { return m_stmt.column_text(column); }
  int64_t integer(int column) { return m_stmt.column_integer(column); }
  std::vector<uint8_t> blob(int column);

private:
  template <class T> void bind(const T &value) {
    if constexpr (std::is_integral_v<T>)
      m_stmt.integer(++m_index, static_cast<int64_t>(value));
    else if constexpr (std::is_same_v<T, std::vector<uint8_t>>)
      m_stmt.blob(++m_index, value.data(), value.size()); // outlives a run()
    else m_stmt.text(++m_index, m_texts.emplace_back(value));
  }
  [[noreturn]] void fail();

  const char *m_sql;
  int m_index{0};
  std::deque<std::string> m_texts; // a bound text must stay where it is
  db::Stmt m_stmt;
};

// Runs a statement that returns nothing, and replies how many rows it changed
template <class... Args> int64_t run(const char *sql, const Args &...args) {
  Query query(sql, args...);
  while (query.next()) {
  }
  return db::changes(connection());
}

// The first column of the first row, or 0 without a row
template <class... Args> int64_t number(const char *sql, const Args &...args) {
  Query query(sql, args...);
  return query.next() ? query.integer(0) : 0;
}

int64_t now(); // in nanoseconds
const int64_t k_second_ns = 1'000'000'000;

// Adds a line to the log. `who` is empty for the canister itself.
void log(const std::string &who, const std::string &what);

} // namespace database
