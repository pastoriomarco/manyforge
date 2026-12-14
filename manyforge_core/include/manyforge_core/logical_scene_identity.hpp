#pragma once

#include <manyforge_core/types/logical_scene_snapshot.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <stdexcept>

namespace manyforge::core::logical_scene_identity {

/// A logical-scene identity input that is not valid: its typed problem (the
/// field path and the kind); a std::invalid_argument through ProblemError.
class LogicalSceneIdentityError : public ProblemError {
 public:
  using ProblemError::ProblemError;
};

/// Mints the deterministic lineage identity from one accepted bootstrap input.
[[nodiscard]] SceneId MintSceneId(
    const LogicalSceneBootstrapIdentityInputDTO& input);

/// Computes the policy's semantic content digest, excluding its complete
/// CollisionPolicyRevision field.
[[nodiscard]] ContentDigest ComputeCollisionPolicyContentDigest(
    const CollisionPolicySnapshot& normalized_policy);

/// Computes the content revision of one carried attachment, excluding only
/// its own CarriedObjectAttachmentRevision field.
[[nodiscard]] CarriedObjectAttachmentRevision
ComputeCarriedObjectAttachmentRevision(
    const CarriedObjectAttachmentDTO& normalized_attachment);

/// Computes one object's non-pose collision identity. Provider sample
/// sequence/timestamps and a cell-fixed pose are deliberately excluded so a
/// live observation can be checked by the scene-snapshot lease's explicit
/// freshness and pose-drift rules. Geometry, attachment semantics,
/// provider lineage, and freshness policy remain covered.
[[nodiscard]] ContentDigest ComputeSceneObjectCollisionIdentity(
    const SceneObjectSnapshotDTO& normalized_object,
    const CellId& snapshot_cell);

/// Computes pure logical-scene content identity. SceneRevision and the
/// transaction/topology/policy counters are deliberately excluded.
[[nodiscard]] ContentDigest ComputeLogicalSceneContentHash(
    const LogicalSceneSnapshotDTO& normalized_snapshot);

}  // namespace manyforge::core::logical_scene_identity
