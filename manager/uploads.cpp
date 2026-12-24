#include "uploads.h"

#include <algorithm>

#include "database.h"
#include "ic_api.h"
#include "sha256.h"

using database::Query;
using database::run;

namespace {

const uint64_t k_piece = 1 << 20; // the IC's most for a chunk of an install
const uint64_t k_max_size = 20 << 20;

uint64_t pieces_of(uint64_t size) { return (size + k_piece - 1) / k_piece; }

void drop(const std::string &who) {
  run("DELETE FROM uploads WHERE principal = ?", who);
  run("DELETE FROM upload_pieces WHERE principal = ?", who);
}

} // namespace

namespace uploads {

void start(const std::string &who, uint64_t size) {
  if (size == 0 || size > k_max_size)
    IC_API::trap("a wasm is 1 byte to 20 MiB");
  drop(who);
  run("INSERT INTO uploads(principal, size) VALUES(?, ?)", who, size);
}

int64_t add(const std::string &who, uint64_t number,
            const std::vector<uint8_t> &data) {
  Query row("SELECT size, pieces FROM uploads WHERE principal = ?", who);
  if (!row.next()) IC_API::trap("start the upload first");
  const auto size = static_cast<uint64_t>(row.integer(0));
  const auto next = static_cast<uint64_t>(row.integer(1));
  if (next == pieces_of(size)) IC_API::trap("the upload is whole");
  if (number != next)
    IC_API::trap("the next piece is number " + std::to_string(next));
  const uint64_t wanted = std::min(k_piece, size - next * k_piece);
  if (data.size() != wanted)
    IC_API::trap("piece " + std::to_string(next) + " has " +
                 std::to_string(wanted) + " bytes");
  run("INSERT INTO upload_pieces VALUES(?, ?, ?)", who, number, data);
  run("UPDATE uploads SET pieces = ? WHERE principal = ?", next + 1, who);
  return static_cast<int64_t>(pieces_of(size) - next - 1);
}

bool is_version(const std::string &text) {
  int dots = 0;
  size_t digits = 0;
  bool zero = false; // a number that begins with 0 has no second digit
  for (const char c : text) {
    if (c == '.') {
      if (digits == 0 || ++dots > 2) return false;
      digits = 0;
    } else if (c < '0' || c > '9' || digits == 4 || (digits > 0 && zero)) {
      return false;
    } else {
      if (digits++ == 0) zero = c == '0';
    }
  }
  return dots == 2 && digits > 0;
}

void make_release(const std::string &who, int64_t proposal,
                  const std::string &version, const std::string &sha256) {
  std::vector<uint8_t> wasm;
  {
    Query upload("SELECT size, pieces FROM uploads WHERE principal = ?", who);
    if (!upload.next() ||
        static_cast<uint64_t>(upload.integer(1)) !=
            pieces_of(static_cast<uint64_t>(upload.integer(0))))
      IC_API::trap("upload the whole wasm first");
    wasm.reserve(static_cast<size_t>(upload.integer(0)));
  }
  Query piece("SELECT data FROM upload_pieces WHERE principal = ? "
              "ORDER BY number",
              who);
  while (piece.next()) {
    const std::vector<uint8_t> data = piece.blob(0);
    wasm.insert(wasm.end(), data.begin(), data.end());
  }
  const std::string found = sha256_hex(wasm.data(), wasm.size());
  if (found != sha256) IC_API::trap("your upload has the sha256 " + found);
  run("INSERT INTO releases(proposal, version, sha256, size) "
      "VALUES(?, ?, ?, ?)",
      proposal, version, sha256, wasm.size());
  run("INSERT INTO release_pieces SELECT ?, number, data FROM upload_pieces "
      "WHERE principal = ?",
      proposal, who);
  drop(who);
}

void drop_release(int64_t proposal) {
  run("DELETE FROM release_pieces WHERE proposal = ?", proposal);
  run("DELETE FROM releases WHERE proposal = ?", proposal);
}

void drop_strangers(int64_t settings) {
  const char *const strangers =
      " WHERE principal NOT IN "
      "(SELECT principal FROM approvers WHERE settings = ?)";
  run((std::string("DELETE FROM uploads") + strangers).c_str(), settings);
  run((std::string("DELETE FROM upload_pieces") + strangers).c_str(), settings);
}

} // namespace uploads
