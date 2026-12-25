// Serves files from a canister, with certificates that the HTTP gateways of
// the Internet Computer accept (response verification version 2).
// https://github.com/icppWorld/icpp-certified-assets
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "certified_assets_tree.h"
#include "ic_api.h"

namespace certified_assets {

using Headers = std::vector<IC_HeaderField>;

// The largest body of a response, and the largest headers: their names and
// values, and 8 bytes for each. In bytes. Together they fit in the 2 MiB that
// the IC allows for a reply to another canister.
inline constexpr size_t max_body_size = 2'000'000;
inline constexpr size_t max_headers_size = 65'536;

// A file that was compiled into the wasm. Its data is not copied.
struct EmbeddedFile {
  std::string_view path; // starts with a slash
  std::string_view content_type;
  std::string_view body;
  std::string_view gzip; // the same body, compressed; empty when there is none
};

// An answer that the canister makes at run time
struct Response {
  uint16_t status_code = 200;
  Headers headers;
  std::string body;
};

// The files of one canister. Fill it in canister_init and again in
// canister_post_upgrade, call certify, and answer http_request with respond.
//
// A path is what the browser asks for after decoding, such as "/a file.txt".
// A path that ends in "/index.html" also answers for its folder, "/".
// A mistake in the arguments traps, with a message that names it.
class CertifiedAssets {
public:
  CertifiedAssets();

  // Adds files that were compiled into the wasm, with their content type and
  // the headers that headers_for returns for each. A Content-Type among these
  // replaces the file's own. An embedded file can't replace another answer, nor
  // be replaced or removed later.
  void
  add(std::span<const EmbeddedFile> files,
      const std::function<Headers(const EmbeddedFile &)> &headers_for = {});

  // Sets the answer for a path, in place of an earlier one
  void set(const std::string &path, Response response);

  // Removes the answer for a path; false when there is none
  bool remove(const std::string &path);

  // Sets the answer for every path that has none. Without it, a plain 404.
  void set_fallback(Response response);

  // Certifies the current answers. Call it after every change, before the
  // message ends: in canister_init, canister_post_upgrade or an update call.
  void certify(IC_API &ic_api);

  // The answer to a request, with its proof. The method, the body and the
  // query string of the request make no difference. Call it in a query.
  IC_HttpResponse respond(IC_API &ic_api, const IC_HttpRequest &request) const;

private:
  struct Asset {
    Asset() = default;
    explicit Asset(Response response);

    uint16_t status_code = 200;
    Headers headers;
    std::string own_body;           // of a Response
    std::string_view embedded_body; // of an EmbeddedFile
    std::string_view gzip;
    bool embedded = false;
    // The hashes of the complete responses
    Hash plain_hash{};
    Hash gzip_hash{};

    std::string_view body() const;
    Headers response_headers(bool compressed) const;
    // Refuses what the gateways can't serve, then computes the hashes
    void check_and_hash(const std::string &name);
  };

  void store(const std::string &path, Asset asset);
  void check_not_embedded(const std::string &path) const;
  const Asset *find(const std::string &path) const;
  void insert(HashTree::Path path, const Asset &asset);
  std::string certificate_header(const std::vector<uint8_t> &certificate,
                                 const std::string &path, bool found,
                                 const Hash &response_hash) const;

  std::map<std::string, Asset> m_assets;
  Asset m_fallback;
  HashTree m_tree;
  bool m_certified = false;
};

} // namespace certified_assets
