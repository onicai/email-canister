#include "database.h"

#include "ic_api.h"

namespace {

const int64_t k_cache_kib = 4096;

std::string g_file;
sqlite3 *g_db = nullptr;
int64_t g_opened_ns = 0;

const char *const k_events = R"sql(
-- What happened. Nothing is ever changed or deleted here.
CREATE TABLE events(
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  at_ns INTEGER NOT NULL,
  who TEXT NOT NULL,
  what TEXT NOT NULL
);
CREATE TRIGGER events_unchanged BEFORE UPDATE ON events
  BEGIN SELECT RAISE(ABORT, 'an event stays as it is'); END;
CREATE TRIGGER events_kept BEFORE DELETE ON events
  BEGIN SELECT RAISE(ABORT, 'an event is kept'); END;
)sql";
const int64_t k_schema_version = 1;

} // namespace

namespace database {

void require(bool ok, const std::string &refused) {
  if (!ok) IC_API::trap(refused);
}

void open(const std::string &file, const char *schema) {
  g_file = file;
  std::string error;
  g_db = db::open_file(file, k_cache_kib, true, error);
  if (g_db == nullptr) IC_API::trap(error);
  const std::string whole =
      std::string("BEGIN;") + schema + k_events +
      "PRAGMA user_version = " + std::to_string(k_schema_version) + "; COMMIT;";
  if (db::file_version(g_db) == 0 && !db::exec(g_db, whole.c_str()))
    IC_API::trap(std::string("cannot create the database: ") +
                 sqlite3_errmsg(g_db));
  if (db::file_version(g_db) != k_schema_version)
    IC_API::trap("the database is another release's");
  g_opened_ns = now();
}

sqlite3 *connection() { return g_db; }

std::string mark() {
  return std::to_string(g_opened_ns) + "." +
         std::to_string(sqlite3_total_changes(g_db));
}

int64_t read(int64_t offset, int64_t length, std::vector<uint8_t> &out) {
  const int64_t size = db::read_file(g_file, offset, length, out);
  if (size < 0) IC_API::trap("the database cannot be read");
  return size;
}

bool Query::next() {
  const bool row = m_stmt.row();
  if (m_stmt.failed()) fail();
  return row;
}

std::vector<uint8_t> Query::blob(int column) {
  const auto *data = static_cast<const uint8_t *>(m_stmt.column_blob(column));
  if (data == nullptr) return {};
  return {data, data + m_stmt.column_bytes(column)};
}

void Query::fail() {
  IC_API::trap(std::string(sqlite3_errmsg(g_db)) + ": " + m_sql);
}

int64_t now() { return static_cast<int64_t>(IC_API::time()); }

void log(const std::string &who, const std::string &what) {
  run("INSERT INTO events(at_ns, who, what) VALUES(?, ?, ?)", now(), who, what);
}

} // namespace database
