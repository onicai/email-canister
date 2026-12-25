#include "uploads.h"

#include <algorithm>
#include <sstream>

#include "database.h"
#include "ic_api.h"
#include "sha256.h"

using database::Query;
using database::run;

namespace {

const uint64_t k_piece = 1 << 20; // the IC's most for a chunk of an install
const uint64_t k_max_size = 20 << 20;

uint64_t pieces_of(uint64_t size) { return (size + k_piece - 1) / k_piece; }

void drop(const std::string &who, const std::string &program) {
  run("DELETE FROM uploads WHERE principal = ? AND program = ?", who, program);
  run("DELETE FROM upload_pieces WHERE principal = ? AND program = ?", who,
      program);
}

// Traps unless the caller's upload is whole and has this hash; replies its size
size_t checked(const std::string &who, const std::string &program,
               const std::string &sha256) {
  const int64_t size = database::number(
      "SELECT size FROM uploads WHERE principal = ? AND program = ?", who,
      program);
  std::vector<uint8_t> wasm;
  wasm.reserve(static_cast<size_t>(size));
  Query piece("SELECT data FROM upload_pieces WHERE principal = ? AND "
              "program = ? ORDER BY number",
              who, program);
  while (piece.next()) {
    const std::vector<uint8_t> data = piece.blob(0);
    wasm.insert(wasm.end(), data.begin(), data.end());
  }
  if (wasm.empty() || wasm.size() != static_cast<size_t>(size))
    IC_API::trap("upload the whole wasm of the " + program + " first");
  const std::string found = sha256_hex(wasm.data(), wasm.size());
  if (found != sha256)
    IC_API::trap("your upload of the " + program + " has the sha256 " + found);
  return wasm.size();
}

} // namespace

namespace uploads {

void start(const std::string &who, const std::string &program, uint64_t size) {
  if (program != "backend" && program != "webmail")
    IC_API::trap("a release has a backend and a webmail");
  if (size == 0 || size > k_max_size)
    IC_API::trap("a wasm is 1 byte to 20 MiB");
  drop(who, program);
  run("INSERT INTO uploads VALUES(?, ?, ?)", who, program, size);
}

int64_t add(const std::string &who, const std::string &program, uint64_t number,
            const std::vector<uint8_t> &data) {
  Query row("SELECT size, (SELECT count(*) FROM upload_pieces p WHERE "
            "p.principal = uploads.principal AND p.program = uploads.program) "
            "FROM uploads WHERE principal = ? AND program = ?",
            who, program);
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
  run("INSERT INTO upload_pieces VALUES(?, ?, ?, ?)", who, program, number,
      data);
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

int64_t order_of(const std::string &version) {
  // Each part is below 10,000
  int64_t order = 0;
  std::stringstream parts(version);
  for (std::string part; std::getline(parts, part, '.');)
    order = order * 10'000 + std::stoll(part);
  return order;
}

void make_release(const std::string &who, int64_t proposal,
                  const std::string &version, const std::string &sha256,
                  const std::string &webmail_sha256) {
  // One after the other, as each fills the memory that the next one can use
  const size_t size = checked(who, "backend", sha256);
  const size_t webmail_size = checked(who, "webmail", webmail_sha256);
  run("INSERT INTO releases(proposal, version, sha256, size, webmail_sha256, "
      "webmail_size) VALUES(?, ?, ?, ?, ?, ?)",
      proposal, version, sha256, size, webmail_sha256, webmail_size);
  run("INSERT INTO release_pieces SELECT ?, program, number, data FROM "
      "upload_pieces WHERE principal = ?",
      proposal, who);
  drop(who, "backend");
  drop(who, "webmail");
}

void drop_release(int64_t proposal) {
  run("DELETE FROM release_pieces WHERE proposal = ?", proposal);
  run("DELETE FROM releases WHERE proposal = ?", proposal);
}

void drop_strangers(int64_t settings) {
  run("DELETE FROM uploads WHERE principal NOT IN "
      "(SELECT principal FROM approvers WHERE settings = ?1 UNION "
      "SELECT principal FROM operators WHERE settings = ?1)",
      settings);
  run("DELETE FROM upload_pieces WHERE principal NOT IN "
      "(SELECT principal FROM uploads)");
}

} // namespace uploads
