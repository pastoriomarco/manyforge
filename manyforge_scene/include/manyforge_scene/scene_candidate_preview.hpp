#pragma once

#include <functional>
#include <memory>
#include <manyforge_core/types/carried_object_limits.hpp>
#include <manyforge_core/types/scene_transaction.hpp>
#include <vector>

namespace manyforge::scene {

using CandidatePolicyProjector = std::function<core::Result<core::CollisionPolicySnapshot>(
    const core::LogicalSceneSnapshotDTO &)>;

/// Pure speculative attach/detach reduction. It has no live-Scene equality,
/// claim, replay or commit effect; actual Commit retains those checks.
/// `attached_object_limits` are the applied bundle's per-target limits (OD-541
/// (4)); a target no row names holds nothing. Preview and the Scene owner's
/// Commit apply the same table.
[[nodiscard]] core::Result<core::SceneCandidatePreviewDTO>
BuildResolvedSceneCandidatePreview(
    const core::ResolvedSceneCandidatePreviewRequestDTO &request,
    const core::ProjectionRevisionDTO &predecessor,
    std::shared_ptr<const core::LogicalSceneSnapshotDTO> snapshot,
    std::uint64_t transaction_sequence,
    const CandidatePolicyProjector &project_policy,
    const std::vector<core::CarriedObjectTargetLimitDTO>
        &attached_object_limits);

}  // namespace manyforge::scene
