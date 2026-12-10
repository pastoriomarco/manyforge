// The run image; see run_image.hpp.

#include "manyforge_program_engine/run_image.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <algorithm>
#include <cmath>
#include <set>
#include <string>

namespace manyforge::program_engine {

std::string_view CompositeParameter(const NodeKind kind) noexcept {
  switch (kind) {
    case NodeKind::kParallel:
      return "success_policy";
    case NodeKind::kRepeat:
      return "num_cycles";
    case NodeKind::kRetry:
      return "num_attempts";
    default:
      return {};
  }
}

namespace {

namespace codes = core::error_codes;

[[nodiscard]] TypedError CaptureRefused(const NodeSpec *node, const std::string_view problem,
                                        const std::string &message) {
  link::HistNullableStringIdentityIn node_instance_id;
  if (node != nullptr && !node->node_instance_id.empty())
    node_instance_id.value = node->node_instance_id;
  link::HistErrorDetailsProgramCaptureResolutionFailedIn details;
  details.node_instance_id = &node_instance_id;
  details.problem = problem;
  return TypedError::Encode(codes::kProgramCaptureResolutionFailed, message, details);
}

/// One node's own checks, in the run's order: id, children, parameter.
[[nodiscard]] std::optional<TypedError> CheckNode(const NodeSpec &spec,
                                                  std::set<std::string_view> &ids,
                                                  const bool resolves_parameters) {
  if (spec.node_instance_id.empty())
    return CaptureRefused(&spec, "node_instance_id_missing",
                          "a captured node has no node_instance_id");
  if (!ids.insert(spec.node_instance_id).second)
    return CaptureRefused(&spec, "node_instance_id_duplicate",
                          "two captured nodes share one node_instance_id");
  const std::size_t children = spec.children.size();
  switch (spec.kind) {
    case NodeKind::kLeaf:
      if (children != 0U)
        return CaptureRefused(&spec, "children_count", "a leaf node has children");
      break;
    case NodeKind::kInverter:
    case NodeKind::kRepeat:
    case NodeKind::kRetry:
      if (children != 1U)
        return CaptureRefused(&spec, "children_count", "a decorator needs exactly one child");
      break;
    case NodeKind::kSequence:
    case NodeKind::kFallback:
    case NodeKind::kParallel:
      if (children == 0U)
        return CaptureRefused(&spec, "children_count", "a composite needs at least one child");
      break;
  }
  const std::string_view parameter = CompositeParameter(spec.kind);
  if (parameter.empty()) {
    if (spec.fixed_parameter.has_value())
      return CaptureRefused(&spec, "parameter_not_accepted",
                            "this node kind takes no composite parameter");
  } else if (spec.fixed_parameter.has_value()) {
    // A fixed value is checked once, here (control_flow.py constructors).
    if (spec.kind == NodeKind::kParallel) {
      if (!SuccessPolicyOne(*spec.fixed_parameter).has_value())
        return CaptureRefused(&spec, "parameter_invalid", std::string(kSuccessPolicyCause));
    } else {
      const auto count = LoopCount(*spec.fixed_parameter, parameter);
      if (const auto *cause = std::get_if<std::string>(&count))
        return CaptureRefused(&spec, "parameter_invalid", *cause);
    }
  } else if (!resolves_parameters) {
    // Fixed or resolved per attempt, never defaulted.
    return CaptureRefused(&spec, "parameter_resolver_missing",
                          std::string(parameter) + " is either fixed or resolved per attempt");
  }
  return std::nullopt;
}

}  // namespace

std::variant<std::int64_t, std::string> LoopCount(const CanonicalValue &value,
                                                  const std::string_view parameter) {
  const std::string name(parameter);
  if (!value.is_number())
    return name + " must be an integer";
  const double number = value.as_number();
  if (std::floor(number) != number || std::fabs(number) > 1e15)
    return name + " must be an integer";
  const auto count = static_cast<std::int64_t>(number);
  if (count != kIndefinitely && (count < 1 || count > kMaximumLoopCount))
    return name + " must be -1 or in [1, " + std::to_string(kMaximumLoopCount) + "]";
  return count;
}

std::optional<bool> SuccessPolicyOne(const CanonicalValue &value) {
  if (!value.is_string())
    return std::nullopt;
  if (value.as_string() == "one")
    return true;
  if (value.as_string() == "all")
    return false;
  return std::nullopt;
}

std::variant<RunImage, TypedError> RunImage::Build(const NodeSpec &root,
                                                   const bool resolves_parameters) {
  RunImage image;
  // Pre-order, checked node by node (the first problem in tree order).
  std::set<std::string_view> ids;
  std::vector<std::pair<const NodeSpec *, NodeIndex>> stack{{&root, kNoNode}};
  while (!stack.empty()) {
    const auto [spec, parent] = stack.back();
    stack.pop_back();
    if (auto refused = CheckNode(*spec, ids, resolves_parameters))
      return std::move(*refused);
    image.nodes_.push_back(Node{spec, spec->kind, parent, 0U,
                                static_cast<std::uint32_t>(spec->children.size()), 0U, 0U});
    const auto index = static_cast<NodeIndex>(image.nodes_.size() - 1U);
    for (auto child = spec->children.rbegin(); child != spec->children.rend(); ++child)
      stack.emplace_back(&*child, index);
  }
  // Each node's children are contiguous, in child order.
  std::uint32_t offset = 0U;
  for (auto &node : image.nodes_) {
    node.first_child = offset;
    offset += node.child_count;
  }
  image.children_.assign(offset, kNoNode);
  std::vector<std::uint32_t> filled(image.nodes_.size(), 0U);
  for (NodeIndex index = 0U; index < image.nodes_.size(); ++index) {
    const Node &node = image.nodes_[index];
    if (node.kind == NodeKind::kLeaf)
      ++image.leaves_;
    if (node.kind == NodeKind::kParallel)
      image.branches_ += node.child_count;
    if (node.parent != kNoNode) {
      Node &parent = image.nodes_[node.parent];
      image.children_[parent.first_child + filled[node.parent]++] = index;
    }
  }
  // Pre-order: a subtree ends where its last descendant's does.
  for (NodeIndex index = 0U; index < image.nodes_.size(); ++index)
    image.nodes_[index].subtree_end = index + 1U;
  for (auto index = static_cast<NodeIndex>(image.nodes_.size()); index-- > 0U;)
    if (const NodeIndex parent = image.nodes_[index].parent; parent != kNoNode)
      image.nodes_[parent].subtree_end =
          std::max(image.nodes_[parent].subtree_end, image.nodes_[index].subtree_end);
  image.by_id_.reserve(image.nodes_.size());
  for (NodeIndex index = 0U; index < image.nodes_.size(); ++index)
    image.by_id_.emplace_back(image.nodes_[index].spec->node_instance_id, index);
  std::sort(image.by_id_.begin(), image.by_id_.end());
  for (std::uint32_t rank = 0U; rank < image.by_id_.size(); ++rank)
    image.nodes_[image.by_id_[rank].second].rank = rank;
  return image;
}

NodeIndex RunImage::Find(const std::string_view node_instance_id) const noexcept {
  const auto found = std::lower_bound(
      by_id_.begin(), by_id_.end(), node_instance_id,
      [](const auto &entry, const std::string_view id) { return entry.first < id; });
  return found != by_id_.end() && found->first == node_instance_id ? found->second : kNoNode;
}

}  // namespace manyforge::program_engine
