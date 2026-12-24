// SQLite on stable memory through src/store/sqlite_vfs.c: a connection, its
// statements and transactions, whatever the database holds. Only sql.cpp opens
// a database file (test/test_build_config.py).

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "sqlite3.h"

namespace db {

// Opens a database file with the settings every connection uses, and a page
// cache of `cache_kib`. Returns nullptr on failure, with its cause in `error`.
sqlite3 *open_file(const std::string &path, int64_t cache_kib, bool create,
                   std::string &error);

// Reads up to `length` bytes of the file from `offset`, as they are on disk,
// while nothing writes to it. Returns the file's size, or -1.
int64_t read_file(const std::string &path, int64_t offset, int64_t length,
                  std::vector<uint8_t> &out);

// Returns false on failure, so that the SMTP handlers never trap
bool exec(sqlite3 *db, const char *sql);

// The rows changed by the last statement on `db`
int64_t changes(sqlite3 *db);

// The rowid of the last row inserted on `db`
int64_t last_insert_id(sqlite3 *db);

// A transaction on one connection. It rolls back when it goes out of scope
// uncommitted, after the statements declared after it are finalized. A
// statement that is still stepping when it begins must end before commit().
class Transaction {
public:
  explicit Transaction(sqlite3 *db);
  ~Transaction();
  Transaction(const Transaction &) = delete;
  Transaction &operator=(const Transaction &) = delete;

  // True while it is open: false when BEGIN failed, and after a successful
  // commit()
  explicit operator bool() const { return m_db != nullptr; }

  bool commit();   // false when it failed: the transaction then rolls back
  void rollback(); // now, as going out of scope would

private:
  sqlite3 *m_db{nullptr};
};

// A prepared statement. Bound strings and blobs must outlive it.
class Stmt {
public:
  Stmt(sqlite3 *db, const char *sql);
  ~Stmt();
  Stmt(const Stmt &) = delete;
  Stmt &operator=(const Stmt &) = delete;

  explicit operator bool() const { return m_stmt != nullptr; }

  Stmt &text(int index, const std::string &value);
  Stmt &integer(int index, int64_t value);
  Stmt &blob(int index, const void *data, size_t size);

  void reset(); // to run the statement again, with new bindings

  bool row();  // steps, true when a row is available
  bool done(); // steps, true when the statement finished

  // Whether the last step failed. row() is false both when there is no more
  // row and when the step failed: after an error SQLite may have rolled the
  // transaction back itself, so a caller that goes on writing checks this.
  bool failed() const { return m_failed; }

  std::string column_text(int index);
  int64_t column_integer(int index);
  bool column_is_null(int index);
  const void *column_blob(int index);
  size_t column_bytes(int index);
  int column_count();
  std::string column_name(int index);

private:
  sqlite3_stmt *m_stmt{nullptr};
  bool m_failed{false};
};

// The schema version of a database, or -1
int64_t file_version(sqlite3 *db);

// The size of an open database, or -1 on failure
int64_t file_bytes(sqlite3 *db);

// SQLite's quick_check of one table, or of the whole database: up to 10
// problems. Traps when there is no such table.
std::vector<std::string> quick_check(sqlite3 *db,
                                     const std::optional<std::string> &table);

#ifdef EMAIL_CANISTER_TEST_HOOKS
// Makes every statement whose SQL contains `sql` fail to prepare; an empty
// text ends it. Returns how many the fault in force had failed; the count
// starts again when the text changes.
int64_t fail_statements(const std::string &sql);
#endif

// All the stable memory the canister holds: the files and the file system's
// own overhead
int64_t stable_memory_bytes();

} // namespace db
