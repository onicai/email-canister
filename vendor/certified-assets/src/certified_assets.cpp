#include "certified_assets.h"

#include <algorithm>
#include <utility>

#include "cppcodec/base64_rfc4648.hpp"

namespace certified_assets {

namespace {

// What the certificate covers, in the language the gateways understand: the
// whole response, with its status code and every header, and nothing of the
// request but its path
constexpr std::string_view certificate_expression =
    "default_certification(ValidationArgs{certification:Certification{"
    "no_request_certification:Empty{},"
    "response_certification:ResponseCertification{"
    "response_header_exclusions:ResponseHeaderList{headers:[]}}}})";

// The labels of the tree around the parts of a path
constexpr const char *tree_prefix = "http_expr";
constexpr const char *exact_end = "<$>";
constexpr const char *wildcard_end = "<*>";

constexpr std::string_view index_file = "index.html";

[[noreturn]] void fail(const std::string &message) {
  IC_API::trap("certified_assets: " + message);
}

char lower(char c) { return c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c; }

std::string lower(std::string_view text) {
  std::string out(text);
  for (char &c : out)
    c = lower(c);
  return out;
}

std::string_view trim(std::string_view text) {
  const size_t begin = text.find_first_not_of(" \t");
  if (begin == std::string_view::npos) return {};
  return text.substr(begin, text.find_last_not_of(" \t") - begin + 1);
}

std::vector<std::string_view> split(std::string_view text, char separator) {
  std::vector<std::string_view> parts;
  for (;;) {
    const size_t end = text.find(separator);
    parts.push_back(text.substr(0, end));
    if (end == std::string_view::npos) return parts;
    text.remove_prefix(end + 1);
  }
}

bool has_header(const Headers &headers, std::string_view lower_name) {
  return std::any_of(headers.begin(), headers.end(), [&](const auto &header) {
    return lower(header.name) == lower_name;
  });
}

// The gateways refuse a response with a malformed header, so it is refused
// here first, where the message says why
void check_headers(const Headers &headers) {
  size_t size = 0;
  constexpr std::string_view name_symbols = "!#$%&'*+-.^_`|~";
  for (const IC_HeaderField &header : headers) {
    size += header.name.size() + header.value.size() + 8;
    if (size > max_headers_size) fail("headers too large");
    const bool name_ok =
        !header.name.empty() &&
        std::all_of(header.name.begin(), header.name.end(), [&](char c) {
          const char l = lower(c);
          return (l >= 'a' && l <= 'z') || (c >= '0' && c <= '9') ||
                 name_symbols.find(c) != std::string_view::npos;
        });
    const bool value_ok =
        std::all_of(header.value.begin(), header.value.end(), [](char c) {
          const auto byte = static_cast<unsigned char>(c);
          return (byte >= 0x20 && byte < 0x7f) || c == '\t';
        });
    if (!name_ok || !value_ok) fail("malformed header: " + header.name);
    const std::string name = lower(header.name);
    if (name == "ic-certificate" || name == "ic-certificateexpression")
      fail("this header is set by the library: " + header.name);
  }
}

// The parts of a path between its slashes, as the gateways take them: empty
// parts don't count, except one at the end for a path that ends in a slash
HashTree::Path path_parts(std::string_view path) {
  HashTree::Path parts;
  for (const std::string_view part : split(path, '/')) {
    if (!part.empty()) parts.emplace_back(part);
  }
  if (path.ends_with('/')) parts.emplace_back();
  return parts;
}

std::string join_path(const HashTree::Path &parts) {
  std::string path;
  for (const std::string &part : parts)
    path += '/' + part;
  return path;
}

// The folder that a path answers for: "/docs/" for "/docs/index.html", and
// empty for a path that isn't an index file
std::string folder_of(std::string_view path) {
  if (!path.ends_with(index_file)) return {};
  path.remove_suffix(index_file.size());
  return path.ends_with('/') ? std::string(path) : std::string();
}

int hex_digit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  const char l = lower(c);
  return l >= 'a' && l <= 'f' ? l - 'a' + 10 : -1;
}

// The path of a request's address: without its query string, decoded, and
// with single slashes
std::string request_path(std::string_view url) {
  url = url.substr(0, url.find_first_of("?#"));
  std::string path;
  for (size_t i = 0; i < url.size(); ++i) {
    if (url[i] == '%' && i + 2 < url.size()) {
      const int high = hex_digit(url[i + 1]);
      const int low = hex_digit(url[i + 2]);
      if (high >= 0 && low >= 0) {
        path.push_back(static_cast<char>(high << 4 | low));
        i += 2;
        continue;
      }
    }
    path.push_back(url[i]);
  }
  return join_path(path_parts(path));
}

// Whether a weight, as in "gzip;q=0.5", is zero
bool is_zero_weight(std::string_view parameter) {
  const size_t equals = parameter.find('=');
  if (equals == std::string_view::npos ||
      lower(trim(parameter.substr(0, equals))) != "q")
    return false;
  const std::string_view value = trim(parameter.substr(equals + 1));
  return !value.empty() &&
         value.find_first_not_of("0.") == std::string_view::npos;
}

bool accepts_gzip(const Headers &headers) {
  for (const IC_HeaderField &header : headers) {
    if (lower(header.name) != "accept-encoding") continue;
    for (const std::string_view encoding : split(header.value, ',')) {
      const std::vector<std::string_view> parts = split(encoding, ';');
      if (lower(trim(parts[0])) == "gzip")
        return std::none_of(parts.begin() + 1, parts.end(), is_zero_weight);
    }
  }
  return false;
}

// The hash of a response, as in the HTTP gateway protocol: the headers and
// the status code as a map whose order makes no difference, then the body
Hash hash_response(uint16_t status_code, const Headers &headers,
                   std::string_view body) {
  std::vector<std::pair<Hash, Hash>> fields;
  for (const IC_HeaderField &header : headers)
    fields.emplace_back(sha256({lower(header.name)}), sha256({header.value}));

  std::string status; // in LEB128
  unsigned rest = status_code;
  for (; rest >= 0x80; rest >>= 7)
    status.push_back(static_cast<char>(rest | 0x80));
  status.push_back(static_cast<char>(rest));
  fields.emplace_back(sha256({":ic-cert-status"}), sha256({status}));

  std::sort(fields.begin(), fields.end());
  std::string joined;
  for (const auto &[name, value] : fields) {
    joined += as_bytes(name);
    joined += as_bytes(value);
  }
  return sha256({as_bytes(sha256({joined})), as_bytes(sha256({body}))});
}

// Where a response is in the tree, below its path
void append_response(HashTree::Path &path, const Hash &response_hash) {
  static const Hash expression_hash = sha256({certificate_expression});
  path.emplace_back(as_bytes(expression_hash));
  path.emplace_back(); // the hash of the request, which is not certified
  path.emplace_back(as_bytes(response_hash));
}

template <typename Bytes> std::string base64(const Bytes &bytes) {
  return cppcodec::base64_rfc4648::encode(bytes);
}

} // namespace

CertifiedAssets::Asset::Asset(Response response)
    : status_code(response.status_code), headers(std::move(response.headers)),
      own_body(std::move(response.body)) {}

std::string_view CertifiedAssets::Asset::body() const {
  return own_body.empty() ? embedded_body : std::string_view(own_body);
}

Headers CertifiedAssets::Asset::response_headers(bool compressed) const {
  Headers out = headers;
  if (!gzip.empty()) out.push_back({"Vary", "Accept-Encoding"});
  if (compressed) out.push_back({"Content-Encoding", "gzip"});
  out.push_back(
      {"IC-CertificateExpression", std::string(certificate_expression)});
  return out;
}

void CertifiedAssets::Asset::check_and_hash(const std::string &name) {
  // A 206 would make the gateways ask for the rest of the file
  if (status_code < 200 || status_code > 599 || status_code == 206)
    fail("status code not supported: " + std::to_string(status_code) +
         ", for " + name);
  if (body().size() > max_body_size || gzip.size() > max_body_size)
    fail("body too large: " + name);
  check_headers(headers);
  plain_hash = hash_response(status_code, response_headers(false), body());
  if (!gzip.empty())
    gzip_hash = hash_response(status_code, response_headers(true), gzip);
}

CertifiedAssets::CertifiedAssets() {
  set_fallback(
      {404, {{"Content-Type", "text/plain; charset=utf-8"}}, "Not found\n"});
}

void CertifiedAssets::add(
    std::span<const EmbeddedFile> files,
    const std::function<Headers(const EmbeddedFile &)> &headers_for) {
  for (const EmbeddedFile &file : files) {
    const std::string path(file.path);
    if (find(path) != nullptr || m_assets.contains(folder_of(path)))
      fail("there is already an answer for " + path);
    Asset asset;
    asset.embedded = true;
    if (headers_for) asset.headers = headers_for(file);
    if (!has_header(asset.headers, "content-type"))
      asset.headers.push_back({"Content-Type", std::string(file.content_type)});
    asset.embedded_body = file.body;
    asset.gzip = file.gzip;
    store(path, std::move(asset));
  }
}

void CertifiedAssets::set(const std::string &path, Response response) {
  check_not_embedded(path);
  store(path, Asset(std::move(response)));
}

void CertifiedAssets::set_fallback(Response response) {
  m_fallback = Asset(std::move(response));
  m_fallback.check_and_hash("the fallback");
  m_certified = false;
}

void CertifiedAssets::store(const std::string &path, Asset asset) {
  const HashTree::Path parts = path_parts(path);
  if (path.empty() || join_path(parts) != path)
    fail("a path starts with a slash and has no double ones: " + path);
  // The gateways' own words in the tree
  for (const std::string &part : parts) {
    if (part == exact_end || part == wildcard_end)
      fail("this name is reserved: " + path);
  }
  asset.check_and_hash(path);
  m_assets[path] = std::move(asset);
  m_certified = false;
}

bool CertifiedAssets::remove(const std::string &path) {
  check_not_embedded(path);
  if (m_assets.erase(path) == 0) return false;
  m_certified = false;
  return true;
}

void CertifiedAssets::check_not_embedded(const std::string &path) const {
  const Asset *asset = find(path);
  if (asset != nullptr && asset->embedded)
    fail("an embedded file answers for " + path);
}

const CertifiedAssets::Asset *
CertifiedAssets::find(const std::string &path) const {
  auto it = m_assets.find(path);
  if (it == m_assets.end() && path.ends_with('/'))
    it = m_assets.find(path + std::string(index_file));
  return it == m_assets.end() ? nullptr : &it->second;
}

void CertifiedAssets::insert(HashTree::Path path, const Asset &asset) {
  path.insert(path.begin(), tree_prefix);
  HashTree::Path plain = path;
  append_response(plain, asset.plain_hash);
  m_tree.insert(plain);
  if (!asset.gzip.empty()) {
    append_response(path, asset.gzip_hash);
    m_tree.insert(path);
  }
}

void CertifiedAssets::certify(IC_API &ic_api) {
  m_tree = HashTree();
  const auto insert_exact = [&](const std::string &path, const Asset &asset) {
    HashTree::Path parts = path_parts(path);
    parts.emplace_back(exact_end);
    insert(std::move(parts), asset);
  };
  for (const auto &[path, asset] : m_assets) {
    insert_exact(path, asset);
    const std::string folder = folder_of(path);
    if (!folder.empty() && !m_assets.contains(folder))
      insert_exact(folder, asset);
  }
  insert({wildcard_end}, m_fallback);
  m_tree.compute_hashes();

  const Hash &root = m_tree.root_hash();
  ic_api.set_certified_data({root.begin(), root.end()});
  m_certified = true;
}

IC_HttpResponse CertifiedAssets::respond(IC_API &ic_api,
                                         const IC_HttpRequest &request) const {
  if (!m_certified) fail("call certify after a change, before respond");

  const std::string path = request_path(request.url);
  const Asset *found = find(path);
  const Asset &asset = found ? *found : m_fallback;
  const bool compressed = !asset.gzip.empty() && accepts_gzip(request.headers);
  const std::string_view body = compressed ? asset.gzip : asset.body();

  IC_HttpResponse response;
  response.status_code = asset.status_code;
  response.headers = asset.response_headers(compressed);
  response.body.assign(body.begin(), body.end());
  // There is no certificate when another canister calls: such a call goes
  // through consensus, and needs none
  if (ic_api.data_certificate_present()) {
    response.headers.push_back(
        {"IC-Certificate",
         certificate_header(ic_api.get_data_certificate(), path,
                            found != nullptr,
                            compressed ? asset.gzip_hash : asset.plain_hash)});
  }
  return response;
}

std::string
CertifiedAssets::certificate_header(const std::vector<uint8_t> &certificate,
                                    const std::string &path, bool found,
                                    const Hash &response_hash) const {
  HashTree::Path requested = path_parts(path);
  requested.insert(requested.begin(), tree_prefix);
  requested.emplace_back(exact_end);

  const HashTree::Path expression_path =
      found ? requested : HashTree::Path{tree_prefix, wildcard_end};
  std::vector<HashTree::Path> to_prove{expression_path};
  append_response(to_prove[0], response_hash);

  if (!found) {
    // The fallback may only answer when nothing more specific could: not the
    // path itself, and no wildcard for a folder above it, with or without a
    // slash. Below the first part that the tree doesn't have, there is nothing
    // to prove.
    const size_t depth = m_tree.depth_of(requested);
    for (size_t i = 1; i <= depth; ++i) {
      HashTree::Path folder(requested.begin(),
                            requested.begin() + static_cast<ptrdiff_t>(i));
      HashTree::Path next = folder;
      next.push_back(requested[i]);
      to_prove.push_back(std::move(next));
      if (i > 1) {
        HashTree::Path wildcard = folder;
        wildcard.emplace_back(wildcard_end);
        to_prove.push_back(std::move(wildcard));
      }
      folder.emplace_back();
      folder.emplace_back(wildcard_end);
      to_prove.push_back(std::move(folder));
    }
  }

  std::string cbor_path = "\xd9\xd9\xf7"; // the tag that says: this is CBOR
  append_cbor_head(cbor_path, 4, expression_path.size());
  for (const std::string &part : expression_path) {
    append_cbor_head(cbor_path, 3, part.size());
    cbor_path += part;
  }

  return "certificate=:" + base64(certificate) +
         ":, tree=:" + base64(m_tree.witness(to_prove)) +
         ":, expr_path=:" + base64(cbor_path) + ":, version=2";
}

} // namespace certified_assets
