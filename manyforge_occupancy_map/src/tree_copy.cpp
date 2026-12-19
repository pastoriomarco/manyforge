#include "tree_copy.hpp"

#include <octomap/OcTree.h>
#include <octomap/OcTreeStamped.h>

#include <type_traits>

namespace manyforge::occupancy_map {
namespace {

using StampedNode = octomap::OcTreeNodeStamped;
using RemovedNodes = std::unordered_set<const StampedNode *>;

template <typename Tree, typename Node> class TreeCopy final : public Tree {
public:
  explicit TreeCopy(const octomap::OcTreeStamped &source,
                    const RemovedNodes *removed = nullptr)
      : Tree(source.getResolution()) {
    this->occ_prob_thres_log = source.getOccupancyThresLog();
    this->prob_hit_log = source.getProbHitLog();
    this->prob_miss_log = source.getProbMissLog();
    this->clamping_thres_min = source.getClampingThresMinLog();
    this->clamping_thres_max = source.getClampingThresMaxLog();

    const auto *root = source.getRoot();
    if (root == nullptr || (removed != nullptr && removed->contains(root)))
      return;
    this->root = new Node;
    this->tree_size = 1U;
    this->size_changed = true;
    CopyBranch(source, *root, *this->root, removed);
  }

private:
  void CopyBranch(const octomap::OcTreeStamped &source, const StampedNode &from,
                  Node &to, const RemovedNodes *removed) {
    if constexpr (std::is_same_v<Node, StampedNode>)
      to.copyData(from);
    else
      to.setLogOdds(from.getLogOdds());

    if (!source.nodeHasChildren(&from))
      return;
    for (unsigned int index = 0; index < 8U; ++index) {
      if (!source.nodeChildExists(&from, index))
        continue;
      const auto *child = source.getNodeChild(&from, index);
      if (removed != nullptr && removed->contains(child))
        continue;
      CopyBranch(source, *child, *this->createNodeChild(&to, index), removed);
    }
  }
};

} // namespace

std::shared_ptr<const octomap::OcTree>
PlainCopy(const octomap::OcTreeStamped &source) {
  return std::make_shared<TreeCopy<octomap::OcTree, octomap::OcTreeNode>>(
      source);
}

void RemoveMarked(octomap::OcTreeStamped &source, const RemovedNodes &removed) {
  if (removed.empty())
    return;
  TreeCopy<octomap::OcTreeStamped, StampedNode> survivors(source, &removed);
  source.swapContent(survivors);
  // OctoMap's swap exchanges roots and node counts only. Reset the cached
  // metric extent without changing the configured voxel resolution.
  source.setResolution(source.getResolution());
  source.updateInnerOccupancy();
}

} // namespace manyforge::occupancy_map
