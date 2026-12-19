#pragma once

#include <octomap/OcTreeStamped.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <unordered_set>

namespace manyforge::occupancy_map {

using Node = octomap::OcTreeNodeStamped;
using NodeSet = std::unordered_set<const Node *>;

struct Removal {
  NodeSet removed;
  std::size_t expired = 0;
  std::size_t evicted = 0;
  std::size_t freed = 0;
};

// Stamps are indexed by occupied nodes' OcTreeStamped timestamps. The result
// includes every emptied ancestor. Freed excludes protected ancestors that
// the update will recreate; expired and evicted count only occupied leaves.
Removal SelectRemoval(const octomap::OcTreeStamped &tree,
                      std::span<const std::int64_t> stamps,
                      const NodeSet &protected_nodes, std::int64_t now_ns,
                      std::int64_t expire_after_ns, std::size_t needed);

} // namespace manyforge::occupancy_map
