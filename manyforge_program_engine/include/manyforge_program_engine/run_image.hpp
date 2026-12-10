#pragma once

// The run image (model §8.7 C6; ENGINE-REBUILD-REVIEW §3.2; OD-470 (l)): the
// captured tree flattened once at run open into dense index-addressed
// arrays, in pre-order (a parent before its children): each node's kind,
// parent, children and pre-order subtree, its rank by instance id, and the
// sizes the run's state is allocated from at open. Nodes are identified by
// their index on the hot path; instance ids are read only at the edges (a
// command naming a node, status, History).
//
// Immutable after Build; it points into the NodeSpec tree it was built from,
// which must outlive it (the Run keeps both).

#include "manyforge_program_engine/tree.hpp"
#include "manyforge_program_engine/types.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

using NodeIndex = std::uint32_t;
inline constexpr NodeIndex kNoNode = std::numeric_limits<NodeIndex>::max();

/// A loop count: -1 or 1 to 1,000,000 (control_flow.py `_validated_count`);
/// else the cause, as the runner words it.
[[nodiscard]] std::variant<std::int64_t, std::string> LoopCount(const CanonicalValue &value,
                                                                std::string_view parameter);
/// A Parallel's success policy: true for `one`, false for `all`; nullopt for
/// anything else (its cause: kSuccessPolicyCause).
[[nodiscard]] std::optional<bool> SuccessPolicyOne(const CanonicalValue &value);
inline constexpr std::string_view kSuccessPolicyCause =
    "parallel success_policy must be 'all' or 'one'";

class RunImage {
 public:
  /// Flattens and checks the tree. A tree the engine cannot run is refused
  /// with `program_capture_resolution_failed`, details {node_instance_id,
  /// problem}, for the first problem in pre-order: a node without an
  /// instance id or with a repeated one, a wrong number of children, a
  /// composite parameter the kind does not take or that is invalid, or one
  /// resolved per attempt without `resolves_parameters`.
  [[nodiscard]] static std::variant<RunImage, TypedError> Build(const NodeSpec &root,
                                                                bool resolves_parameters);

  [[nodiscard]] std::size_t size() const noexcept { return nodes_.size(); }
  [[nodiscard]] const NodeSpec &spec(const NodeIndex node) const noexcept {
    return *nodes_[node].spec;
  }
  [[nodiscard]] NodeKind kind(const NodeIndex node) const noexcept { return nodes_[node].kind; }
  [[nodiscard]] NodeIndex parent(const NodeIndex node) const noexcept {
    return nodes_[node].parent;
  }
  [[nodiscard]] std::span<const NodeIndex> children(const NodeIndex node) const noexcept {
    return {children_.data() + nodes_[node].first_child, nodes_[node].child_count};
  }
  /// The position of the node's first child in the run's per-child arrays
  /// (a Parallel's branches); `child_slots` is their length.
  [[nodiscard]] std::size_t child_offset(const NodeIndex node) const noexcept {
    return nodes_[node].first_child;
  }
  [[nodiscard]] std::size_t child_slots() const noexcept { return children_.size(); }
  /// One past the node's last descendant: its pre-order subtree is
  /// [node, subtree_end(node)).
  [[nodiscard]] NodeIndex subtree_end(const NodeIndex node) const noexcept {
    return nodes_[node].subtree_end;
  }
  /// The node's position in instance-id order (the order of the run
  /// status's maps); `by_rank` is its inverse.
  [[nodiscard]] std::uint32_t rank(const NodeIndex node) const noexcept { return nodes_[node].rank; }
  [[nodiscard]] NodeIndex by_rank(const std::uint32_t rank) const noexcept { return by_id_[rank].second; }
  /// Edges only: the node with this instance id, kNoNode when none.
  [[nodiscard]] NodeIndex Find(std::string_view node_instance_id) const noexcept;

  [[nodiscard]] std::size_t leaf_count() const noexcept { return leaves_; }
  /// The branches that can be open at once: the root's and one per child of
  /// each Parallel (a Parallel has at most one attempt open at a time).
  [[nodiscard]] std::size_t branch_capacity() const noexcept { return branches_; }

 private:
  struct Node {
    const NodeSpec *spec{nullptr};
    NodeKind kind{NodeKind::kLeaf};
    NodeIndex parent{kNoNode};
    std::uint32_t first_child{0U};
    std::uint32_t child_count{0U};
    NodeIndex subtree_end{0U};
    std::uint32_t rank{0U};
  };

  std::vector<Node> nodes_;
  std::vector<NodeIndex> children_;
  /// Sorted by instance id.
  std::vector<std::pair<std::string_view, NodeIndex>> by_id_;
  std::size_t leaves_{0U};
  std::size_t branches_{1U};
};

}  // namespace manyforge::program_engine
