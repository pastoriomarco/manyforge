#include "removal.hpp"

#include <algorithm>
#include <utility>
#include <vector>

namespace manyforge::occupancy_map {
namespace {

// OcTreeStamped has depth 16. Each level uses three bits, with the
// root's child in the high bits so numeric order matches traversal order.
using Path = std::uint64_t;
constexpr unsigned int ChildShift(unsigned int remaining_depth) {
  return 3U * (remaining_depth - 1U);
}

struct Candidate {
  std::int64_t observed_ns;
  Path path;
};

class RemovalSelector {
public:
  RemovalSelector(const octomap::OcTreeStamped &tree,
                  std::span<const std::int64_t> stamps,
                  const NodeSet &protected_nodes, std::int64_t now_ns,
                  std::int64_t expire_after_ns, std::size_t needed)
      : tree_(tree), stamps_(stamps), protected_nodes_(protected_nodes),
        now_ns_(now_ns), expire_after_ns_(expire_after_ns), needed_(needed) {}

  Removal Select() {
    const auto *root = tree_.getRoot();
    if (!root || (expire_after_ns_ == 0 && needed_ == 0)) {
      return {};
    }
    const auto depth = tree_.getTreeDepth();
    Visit(*root, 0, depth);
    if (result_.freed < needed_) {
      std::sort(candidates_.begin(), candidates_.end(),
                [](const Candidate &left, const Candidate &right) {
                  if (left.observed_ns != right.observed_ns) {
                    return left.observed_ns < right.observed_ns;
                  }
                  return left.path < right.path;
                });
      for (const auto &candidate : candidates_) {
        Evict(*root, candidate.path, depth);
        if (result_.freed >= needed_) {
          break;
        }
      }
    }
    return std::move(result_);
  }

private:
  bool IsExpired(std::int64_t observed_ns) const {
    // Comparing first makes the unsigned difference an exact nonnegative
    // duration even across the full signed timestamp range.
    return expire_after_ns_ > 0 && now_ns_ >= observed_ns &&
           static_cast<std::uint64_t>(now_ns_) -
                   static_cast<std::uint64_t>(observed_ns) >=
               static_cast<std::uint64_t>(expire_after_ns_);
  }

  void Remove(const Node &node) {
    result_.removed.insert(&node);
    if (!protected_nodes_.contains(&node)) {
      ++result_.freed;
    }
  }

  bool Visit(const Node &node, Path path, unsigned int remaining_depth) {
    if (!tree_.nodeHasChildren(&node)) {
      if (!tree_.isNodeOccupied(node) || protected_nodes_.contains(&node)) {
        return false;
      }
      const auto observed_ns = stamps_[node.getTimestamp()];
      if (IsExpired(observed_ns)) {
        Remove(node);
        ++result_.expired;
        return true;
      }
      if (result_.freed < needed_) {
        candidates_.push_back({observed_ns, path});
      }
      return false;
    }

    bool emptied = true;
    const auto shift = ChildShift(remaining_depth);
    for (unsigned int index = 0; index < 8; ++index) {
      if (tree_.nodeChildExists(&node, index)) {
        const auto *child = tree_.getNodeChild(&node, index);
        if (!Visit(*child, path | (static_cast<Path>(index) << shift),
                   remaining_depth - 1U)) {
          emptied = false;
        }
      }
    }
    if (emptied) {
      Remove(node);
      return true;
    }
    return false;
  }

  // Revisit only the chosen leaf's path. An ancestor is reclaimed as soon as
  // its last child is removed, including children removed during expiry.
  bool Evict(const Node &node, Path path, unsigned int remaining_depth) {
    if (!tree_.nodeHasChildren(&node)) {
      Remove(node);
      ++result_.evicted;
      return true;
    }
    const auto index =
        static_cast<unsigned int>((path >> ChildShift(remaining_depth)) & 7U);
    if (!Evict(*tree_.getNodeChild(&node, index), path, remaining_depth - 1U)) {
      return false;
    }
    for (unsigned int i = 0; i < 8; ++i) {
      if (tree_.nodeChildExists(&node, i) &&
          !result_.removed.contains(tree_.getNodeChild(&node, i))) {
        return false;
      }
    }
    Remove(node);
    return true;
  }

  const octomap::OcTreeStamped &tree_;
  std::span<const std::int64_t> stamps_;
  const NodeSet &protected_nodes_;
  std::int64_t now_ns_;
  std::int64_t expire_after_ns_;
  std::size_t needed_;
  Removal result_;
  std::vector<Candidate> candidates_;
};

} // namespace

Removal SelectRemoval(const octomap::OcTreeStamped &tree,
                      std::span<const std::int64_t> stamps,
                      const NodeSet &protected_nodes, std::int64_t now_ns,
                      std::int64_t expire_after_ns, std::size_t needed) {
  return RemovalSelector(tree, stamps, protected_nodes, now_ns, expire_after_ns,
                         needed)
      .Select();
}

} // namespace manyforge::occupancy_map
