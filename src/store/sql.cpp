#include "sql.h"

#include <algorithm>
#include <fcntl.h>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

#include "ic_api.h"

namespace db {

sqlite3 *open_file(const std::string &path, int64_t cache_kib, bool create,
                   std::string &error) {
  sqlite3 *db = nullptr;
  const int flags = SQLITE_OPEN_READWRITE | (create ? SQLITE_OPEN_CREATE : 0);
  const std::string cache = "PRAGMA cache_size=-" + std::to_string(cache_kib);
  bool ok = sqlite3_open_v2(path.c_str(), &db, flags, nullptr) == SQLITE_OK;
  for (const char *sql :
       {"PRAGMA page_size=4096", "PRAGMA locking_mode=EXCLUSIVE",
        "PRAGMA journal_mode=MEMORY", "PRAGMA synchronous=OFF",
        "PRAGMA temp_store=MEMORY", cache.c_str()}) {
    ok = ok && exec(db, sql);
  }
  if (ok) return db;
  error = "cannot open " + path + ": " + sqlite3_errmsg(db);
  sqlite3_close_v2(db);
  return nullptr;
}

int64_t read_file(const std::string &path, int64_t offset, int64_t length,
                  std::vector<uint8_t> &out) {
  out.clear();
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) return -1;
  struct stat st;
  int64_t size = fstat(fd, &st) == 0 ? static_cast<int64_t>(st.st_size) : -1;
  if (size >= 0 && offset < size) {
    out.resize(static_cast<size_t>(std::min(length, size - offset)));
    size_t got = 0;
    while (got < out.size()) {
      const ssize_t n =
          pread(fd, out.data() + got, out.size() - got,
                static_cast<off_t>(offset) + static_cast<off_t>(got));
      if (n <= 0) break;
      got += static_cast<size_t>(n);
    }
    if (got != out.size()) size = -1;
  }
  close(fd);
  return size;
}

bool exec(sqlite3 *db, const char *sql) {
  return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
}

int64_t changes(sqlite3 *db) { return sqlite3_changes(db); }

int64_t last_insert_id(sqlite3 *db) { return sqlite3_last_insert_rowid(db); }

Transaction::Transaction(sqlite3 *db) {
  if (db != nullptr && exec(db, "BEGIN")) m_db = db;
}

Transaction::~Transaction() {
  if (m_db != nullptr) exec(m_db, "ROLLBACK");
}

bool Transaction::commit() {
  if (m_db == nullptr || !exec(m_db, "COMMIT")) return false;
  m_db = nullptr;
  return true;
}

void Transaction::rollback() {
  if (m_db != nullptr) exec(m_db, "ROLLBACK");
  m_db = nullptr;
}

#ifdef EMAIL_CANISTER_TEST_HOOKS
namespace {
std::string g_failing_sql;
int64_t g_failed_statements = 0;
} // namespace
int64_t fail_statements(const std::string &sql) {
  const int64_t failed = g_failed_statements;
  if (sql != g_failing_sql) g_failed_statements = 0;
  g_failing_sql = sql;
  return failed;
}
#endif

Stmt::Stmt(sqlite3 *db, const char *sql) {
#ifdef EMAIL_CANISTER_TEST_HOOKS
  if (!g_failing_sql.empty() &&
      std::string_view(sql).find(g_failing_sql) != std::string_view::npos) {
    ++g_failed_statements;
    return;
  }
#endif
  if (db == nullptr ||
      sqlite3_prepare_v2(db, sql, -1, &m_stmt, nullptr) != SQLITE_OK) {
    m_stmt = nullptr;
  }
}

Stmt::~Stmt() { sqlite3_finalize(m_stmt); }

Stmt &Stmt::text(int index, const std::string &value) {
  sqlite3_bind_text(m_stmt, index, value.data(), static_cast<int>(value.size()),
                    SQLITE_STATIC);
  return *this;
}

Stmt &Stmt::integer(int index, int64_t value) {
  sqlite3_bind_int64(m_stmt, index, value);
  return *this;
}

Stmt &Stmt::blob(int index, const void *data, size_t size) {
  sqlite3_bind_blob(m_stmt, index, data, static_cast<int>(size), SQLITE_STATIC);
  return *this;
}

void Stmt::reset() {
  sqlite3_reset(m_stmt);
  sqlite3_clear_bindings(m_stmt);
  m_failed = false;
}

bool Stmt::row() {
  const int result = sqlite3_step(m_stmt);
  m_failed = result != SQLITE_ROW && result != SQLITE_DONE;
  return result == SQLITE_ROW;
}

bool Stmt::done() {
  const int result = sqlite3_step(m_stmt);
  m_failed = result != SQLITE_ROW && result != SQLITE_DONE;
  return result == SQLITE_DONE;
}

std::string Stmt::column_text(int index) {
  const unsigned char *s = sqlite3_column_text(m_stmt, index);
  return s == nullptr ? std::string()
                      : std::string(reinterpret_cast<const char *>(s),
                                    sqlite3_column_bytes(m_stmt, index));
}

int64_t Stmt::column_integer(int index) {
  return sqlite3_column_int64(m_stmt, index);
}

int Stmt::column_count() { return sqlite3_column_count(m_stmt); }

std::string Stmt::column_name(int index) {
  const char *name = sqlite3_column_name(m_stmt, index);
  return name != nullptr ? name : "";
}

bool Stmt::column_is_null(int index) {
  return sqlite3_column_type(m_stmt, index) == SQLITE_NULL;
}

const void *Stmt::column_blob(int index) {
  return sqlite3_column_blob(m_stmt, index);
}

size_t Stmt::column_bytes(int index) {
  return static_cast<size_t>(sqlite3_column_bytes(m_stmt, index));
}

int64_t file_version(sqlite3 *db) {
  Stmt version(db, "PRAGMA user_version");
  return version && version.row() ? version.column_integer(0) : -1;
}

std::vector<std::string> quick_check(sqlite3 *db,
                                     const std::optional<std::string> &table) {
  if (table) {
    Stmt known(db, "SELECT 1 FROM sqlite_schema WHERE type = 'table' AND "
                   "name = ?");
    if (!known || !known.text(1, *table).row())
      IC_API::trap("the file has no table " + *table);
  }
  Stmt check(db, table ? "SELECT * FROM pragma_quick_check(?)"
                       : "SELECT * FROM pragma_quick_check");
  if (check && table) check.text(1, *table);
  std::vector<std::string> problems;
  for (int rows = 0; check && rows < 10 && check.row(); ++rows) {
    if (check.column_text(0) != "ok") problems.push_back(check.column_text(0));
  }
  if (!check || check.failed()) problems.push_back(sqlite3_errmsg(db));
  return problems;
}

int64_t stable_memory_bytes() {
  return static_cast<int64_t>(IC_API::get_stable_size() * 65536);
}

int64_t file_bytes(sqlite3 *db) {
  Stmt size(
      db,
      "SELECT page_count * page_size FROM pragma_page_count, pragma_page_size");
  return size && size.row() ? size.column_integer(0) : -1;
}

} // namespace db
