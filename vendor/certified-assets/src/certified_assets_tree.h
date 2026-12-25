// The hash tree behind the certificates: a tree of labels, whose root hash the
// canister certifies, and proofs of what is and what is not in it.
// https://internetcomputer.org/docs/references/ic-interface-spec#certification
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace certified_assets {

using Hash = std::array<uint8_t, 32>;

// The SHA-256 of the parts, one after the other
Hash sha256(std::initializer_list<std::string_view> parts);

std::string_view as_bytes(const Hash &hash);

// The start of a CBOR item: its major type, and its value or length
void append_cbor_head(std::string &out, uint8_t major_type, uint64_t value);

class HashTree {
public:
  using Path = std::vector<std::string>;

  // Adds a path of labels, which ends in an empty leaf. No path may be the
  // start of another one.
  void insert(const Path &path);

  // Computes the hashes: call it after the last insert
  void compute_hashes();

  const Hash &root_hash() const { return m_root.hashes[0]; }

  // How many labels from the start of the path are in the tree
  size_t depth_of(const Path &path) const;

  // The tree in CBOR, with only what proves for each path that it is in the
  // tree, or that it is not. Everything else is replaced by its hash.
  std::string witness(const std::vector<Path> &paths) const;

private:
  struct Node {
    std::string label;
    std::vector<Node> children; // sorted by label; none in a leaf
    // The hashes of the balanced binary tree over the children, each node
    // before its left and then its right half. The first one is the root.
    std::vector<Hash> hashes;
  };
  using Paths = std::vector<const Path *>;

  static size_t lower_bound(const Node &node, std::string_view label);
  static void compute_hashes(Node &node);
  static Hash hash_range(Node &node, size_t begin, size_t end);
  static void write_node(std::string &out, const Node &node, const Paths &paths,
                         size_t depth);

  Node m_root;
};

} // namespace certified_assets
