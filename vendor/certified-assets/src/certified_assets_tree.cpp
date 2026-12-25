#include "certified_assets_tree.h"

#include <algorithm>
#include <map>

#include "hash-library/sha256.h"

namespace certified_assets {

namespace {

// The hashes of the nodes, each with its own prefix, its length first
Hash hash_leaf() { return sha256({"\x10ic-hashtree-leaf"}); }

Hash hash_labeled(std::string_view label, const Hash &child) {
  return sha256({"\x13ic-hashtree-labeled", label, as_bytes(child)});
}

Hash hash_fork(const Hash &left, const Hash &right) {
  return sha256({"\x10ic-hashtree-fork", as_bytes(left), as_bytes(right)});
}

// The nodes in CBOR: an array that starts with the kind of node
enum class NodeKind : uint8_t { Fork = 1, Labeled = 2, Leaf = 3, Pruned = 4 };

void append_node_head(std::string &out, NodeKind kind) {
  const bool has_two_parts =
      kind == NodeKind::Fork || kind == NodeKind::Labeled;
  append_cbor_head(out, 4, has_two_parts ? 3 : 2);
  append_cbor_head(out, 0, static_cast<uint8_t>(kind));
}

void append_cbor_bytes(std::string &out, std::string_view bytes) {
  append_cbor_head(out, 2, bytes.size());
  out += bytes;
}

} // namespace

Hash sha256(std::initializer_list<std::string_view> parts) {
  SHA256 hasher;
  for (const std::string_view part : parts)
    hasher.add(part.data(), part.size());
  Hash hash;
  hasher.getHash(hash.data());
  return hash;
}

std::string_view as_bytes(const Hash &hash) {
  return {reinterpret_cast<const char *>(hash.data()), hash.size()};
}

void append_cbor_head(std::string &out, uint8_t major_type, uint64_t value) {
  const auto append_first = [&](uint8_t low_bits) {
    out.push_back(static_cast<char>(major_type << 5 | low_bits));
  };
  if (value < 24) {
    append_first(static_cast<uint8_t>(value));
    return;
  }
  // The value follows in 1, 2, 4 or 8 bytes
  int log2_size = 0;
  while (log2_size < 3 && value >> (8 << log2_size) != 0)
    ++log2_size;
  append_first(static_cast<uint8_t>(24 + log2_size));
  for (int shift = 8 * ((1 << log2_size) - 1); shift >= 0; shift -= 8)
    out.push_back(static_cast<char>(value >> shift));
}

size_t HashTree::lower_bound(const Node &node, std::string_view label) {
  const auto it = std::lower_bound(
      node.children.begin(), node.children.end(), label,
      [](const Node &child, std::string_view l) { return child.label < l; });
  return static_cast<size_t>(it - node.children.begin());
}

void HashTree::insert(const Path &path) {
  Node *node = &m_root;
  for (const std::string &label : path) {
    const size_t i = lower_bound(*node, label);
    if (i == node->children.size() || node->children[i].label != label)
      node->children.insert(node->children.begin() + static_cast<ptrdiff_t>(i),
                            Node{label, {}, {}});
    node = &node->children[i];
  }
}

void HashTree::compute_hashes() { compute_hashes(m_root); }

void HashTree::compute_hashes(Node &node) {
  node.hashes.clear();
  if (node.children.empty()) {
    node.hashes.push_back(hash_leaf());
    return;
  }
  for (Node &child : node.children)
    compute_hashes(child);
  hash_range(node, 0, node.children.size());
}

Hash HashTree::hash_range(Node &node, size_t begin, size_t end) {
  const size_t index = node.hashes.size();
  node.hashes.emplace_back();
  Hash hash;
  if (end - begin == 1) {
    const Node &child = node.children[begin];
    hash = hash_labeled(child.label, child.hashes[0]);
  } else {
    const size_t middle = begin + (end - begin) / 2;
    const Hash left = hash_range(node, begin, middle);
    const Hash right = hash_range(node, middle, end);
    hash = hash_fork(left, right);
  }
  node.hashes[index] = hash;
  return hash;
}

size_t HashTree::depth_of(const Path &path) const {
  const Node *node = &m_root;
  size_t depth = 0;
  for (; depth < path.size(); ++depth) {
    const size_t i = lower_bound(*node, path[depth]);
    if (i == node->children.size() || node->children[i].label != path[depth])
      break;
    node = &node->children[i];
  }
  return depth;
}

std::string HashTree::witness(const std::vector<Path> &paths) const {
  Paths pointers;
  for (const Path &path : paths)
    pointers.push_back(&path);
  std::string out = "\xd9\xd9\xf7"; // the tag that says: this is CBOR
  write_node(out, m_root, pointers, 0);
  return out;
}

void HashTree::write_node(std::string &out, const Node &node,
                          const Paths &paths, size_t depth) {
  if (node.children.empty()) {
    append_node_head(out, NodeKind::Leaf);
    append_cbor_bytes(out, "");
    return;
  }

  // The children to show, each with the paths that go on below it. The labels
  // on both sides of a missing one show that it is missing.
  std::map<size_t, Paths> shown;
  for (const Path *path : paths) {
    if (path->size() == depth) continue;
    const std::string &label = (*path)[depth];
    const size_t i = lower_bound(node, label);
    if (i < node.children.size() && node.children[i].label == label) {
      shown[i].push_back(path);
    } else {
      if (i > 0) shown[i - 1];
      if (i < node.children.size()) shown[i];
    }
  }

  // The same halves as in hash_range, where each hash is
  const auto write_range = [&](const auto &self, size_t begin, size_t end,
                               size_t index) -> void {
    const auto first = shown.lower_bound(begin);
    if (first == shown.end() || first->first >= end) {
      append_node_head(out, NodeKind::Pruned);
      append_cbor_bytes(out, as_bytes(node.hashes[index]));
    } else if (end - begin == 1) {
      const Node &child = node.children[begin];
      append_node_head(out, NodeKind::Labeled);
      append_cbor_bytes(out, child.label);
      if (first->second.empty()) {
        append_node_head(out, NodeKind::Pruned);
        append_cbor_bytes(out, as_bytes(child.hashes[0]));
      } else {
        write_node(out, child, first->second, depth + 1);
      }
    } else {
      const size_t middle = begin + (end - begin) / 2;
      append_node_head(out, NodeKind::Fork);
      self(self, begin, middle, index + 1);
      self(self, middle, end, index + 2 * (middle - begin));
    }
  };
  write_range(write_range, 0, node.children.size(), 0);
}

} // namespace certified_assets
