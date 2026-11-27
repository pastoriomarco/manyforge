#pragma once

// F17, the scene revision fact (engine-receiver contract §4, §5.6; ordering
// R8), as the Manager's command lane pushes it on the engine's link L2: the
// scene revision, its full projection revision (OD-421 (2)) and the scene's
// carried-object attachments at that revision (what a detach names) whenever the
// revision differs from the one last pushed, naming the engine request whose
// commit made it, or null for a change of any other sender. The command lane
// is its one producer, so the facts follow the revisions in order; for an
// engine commit the lane pushes before that request's result, so the fact
// precedes the result (R8).
//
// Memory only, no lock, no I/O: `EngineLinkReceiver::SendFact` is a memory
// hand-off to the link's writer.

#include <manyforge_core/types/logical_scene_snapshot.hpp>
#include <manyforge_core/types/projection_common.hpp>
#include <manyforge_private_stream/engine_link.hpp>
#include <manyforge_private_stream/engine_link_connection.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace manyforge::headless::detail {

class SceneRevisionFact final {
 public:
  /// Pushes F17 for `current` unless it is the revision last pushed on the
  /// held link. True when a fact was handed to the link. A link that is not
  /// held (before the hello, after it closed) takes nothing, and the
  /// revision is pushed again once one is held.
  /// `attachments` are the snapshot's of `current` (one owner read); an
  /// attachment changes only with the revision, so an unchanged revision
  /// pushes nothing.
  bool Push(engine_link::EngineLinkReceiver &link,
            const core::ProjectionRevisionDTO &current,
            const std::vector<core::CarriedObjectAttachmentDTO> &attachments) {
    if (last_.has_value() && *last_ == current) return false;
    std::vector<engine_link::SceneAttachmentFields> rows;
    rows.reserve(attachments.size());
    for (const auto &attachment : attachments)
      rows.push_back(engine_link::SceneAttachmentFields{
          .carried_object_attachment_id = attachment.carried_object_attachment_id.value(),
          .carried_object_attachment_revision =
              attachment.carried_object_attachment_revision.value(),
          .scene_resource_id = attachment.scene_resource_id.value(),
          .controllable_component_id = attachment.controllable_component_id.value(),
          .command_target_id = attachment.command_target_id.value(),
      });
    const engine_link::ProjectionRevisionFields projection{
        .retained_bundle_id = current.retained_bundle_id.value(),
        .graph_revision = current.graph_revision.value(),
        .scene_id = current.scene_revision.scene_id.value(),
        .content_hash = current.scene_revision.content_hash.value(),
        .revision_id = current.scene_revision.revision_id,
    };
    if (!link.SendFact(std::string(engine_link::kFactSceneRevision), {},
                       engine_link::SceneRevisionValue(
                           current.scene_revision.revision_id, projection,
                           rows)))
      return false;
    last_ = current;
    return true;
  }

 private:
  std::optional<core::ProjectionRevisionDTO> last_;
};

}  // namespace manyforge::headless::detail
