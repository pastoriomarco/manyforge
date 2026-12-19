#pragma once

#include <memory>
#include <unordered_set>

namespace octomap {
class OcTree;
class OcTreeStamped;
class OcTreeNodeStamped;
} // namespace octomap

namespace manyforge::occupancy_map {

/// Copy occupancy and topology without carrying timestamps into the snapshot.
std::shared_ptr<const octomap::OcTree>
PlainCopy(const octomap::OcTreeStamped &source);

/// Remove marked branches. The set includes any ancestor with no surviving
/// children, so rebuilding cannot turn an emptied branch into a leaf.
void RemoveMarked(
    octomap::OcTreeStamped &source,
    const std::unordered_set<const octomap::OcTreeNodeStamped *> &removed);

} // namespace manyforge::occupancy_map
