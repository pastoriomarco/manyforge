#pragma once

// F17, the scene revision fact (engine-receiver contract §4, §5.6; ordering
// R8), as the Manager's command lane pushes it on the engine's link L2: the
// scene revision, its full projection revision (OD-421 (2)) and the scene's
// carried-object attachments at that revision (what a detach names) whenever the
// revision differs from the one last pushed. The command lane is its one
// producer, so the facts follow the revisions in order; for an engine commit
// the lane pushes before that request's result, so the fact precedes the
// result (R8).
//
// Wire: l2.fbs `SceneRevisionFact` in an `L2FactFrame` (l2_link.fbs), encoded
// here with this producer's own encoder (OD-470 (ax): one encoder per
// producing thread); no sequence number (model §8.1, OD-487).
// Memory only, no lock, no I/O: `EngineLinkReceiver::Send` is a memory
// hand-off to the link's writer.

#include <manyforge_core/types/logical_scene_snapshot.hpp>
#include <manyforge_core/types/projection_common.hpp>
#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/l2_link_encode.generated.hpp>
#include <manyforge_private_stream/engine_link.hpp>
#include <manyforge_private_stream/engine_link_connection.hpp>

#include <algorithm>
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
    auto frame = Encode(current, attachments);
    if (!frame.has_value() || !link.Send(std::move(*frame))) return false;
    last_ = current;
    return true;
  }

 private:
  /// The fact frame; nullopt only past the link's answer bound (16 MiB of
  /// attachments; Push then returns false as for a link that is not held).
  std::optional<std::string> Encode(
      const core::ProjectionRevisionDTO &current,
      const std::vector<core::CarriedObjectAttachmentDTO> &attachments) {
    // Ordered by scene_resource_id (the engine finds a detach's row by it).
    std::vector<const core::CarriedObjectAttachmentDTO *> ordered;
    ordered.reserve(attachments.size());
    for (const auto &attachment : attachments) ordered.push_back(&attachment);
    std::sort(ordered.begin(), ordered.end(), [](const auto *a, const auto *b) {
      return a->scene_resource_id.value() < b->scene_resource_id.value();
    });
    std::vector<link::SceneRevisionAttachmentIn> rows(ordered.size());
    for (std::size_t i = 0U; i < ordered.size(); ++i) {
      rows[i].carried_object_attachment_id = ordered[i]->carried_object_attachment_id.value();
      rows[i].carried_object_attachment_revision =
          ordered[i]->carried_object_attachment_revision.value();
      rows[i].command_target_id = ordered[i]->command_target_id.value();
      rows[i].controllable_component_id = ordered[i]->controllable_component_id.value();
      rows[i].scene_resource_id = ordered[i]->scene_resource_id.value();
    }
    link::SceneRevisionIn scene;
    scene.content_hash = current.scene_revision.content_hash.value();
    scene.revision_id = current.scene_revision.revision_id;
    scene.scene_id = current.scene_revision.scene_id.value();
    link::ProjectionRevisionIn projection;
    projection.graph_revision = current.graph_revision.value();
    projection.retained_bundle_id = current.retained_bundle_id.value();
    projection.scene_revision = &scene;
    link::SceneRevisionValueIn value;
    value.attachments = {rows.data(), rows.size()};
    value.projection_revision = &projection;
    value.scene_revision_id = current.scene_revision.revision_id;
    const link::SceneRevisionSubjectIn subject{};
    link::SceneRevisionFactIn fact;
    fact.subject = &subject;
    fact.value = &value;
    link::L2FactFrameIn frame;
    frame.fact = {link::L2Fact::scene_revision, &fact};
    link::L2FrameIn root;
    root.message = {link::L2Message::fact, &frame};
    encoder_.Begin();
    const auto bytes =
        encoder_.Finish(link::Encode(encoder_, root), link::L2FrameIdentifier());
    if (encoder_.failed() || bytes.empty()) return std::nullopt;
    return std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size());
  }

  std::optional<core::ProjectionRevisionDTO> last_;
  // Cold (L2 is "cold", OD-470 (u)): grows as a fact is built, within the
  // link's answer bound.
  link::Encoder encoder_{link::catalog::kL2FrameAnswerBytes,
                         link::catalog::kL2FrameAnswerOffsets, false};
};

}  // namespace manyforge::headless::detail
