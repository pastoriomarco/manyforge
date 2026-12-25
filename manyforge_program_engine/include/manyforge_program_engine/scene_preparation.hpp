#pragma once

// Scene preparation of the Applied Program (runner-function account RP-09,
// carried by S2.4). A port of the runner's
// manyforge_program_runner/runtime.py `prepare_applied_scene` (2821-2970),
// `_prepare_current_applied_scene` (2669-2737), `_prepare_run_scene`
// (2640-2658), `_verify_run_scene` and `_prepare_scene_after_reset` (2744),
// and of the scene port manyforge_behavior/production_ports.py
// `HeadlessSceneProgramPort` (`prepare_initial_scene`,
// `verify_initial_scene`, `clear_applied_scene`, `_read_view`, `_commit`,
// `_proof`, ...).
//
// It converges the logical scene at its owner, the Manager, to the Applied
// Program's initial scene, then verifies it by reading it back. Every step
// is an existing L2 request, typed (C5, OD-470 (b)): its `*In` views are
// built from the job's own data at the send and encoded inside Send
// (S2-HANDBACK-W2 item 10); each answer is read from its verified frame:
// - `manager` element: `applied_selection`, `applied_program`,
//   `applied_binding`, `applied_status`, `committed_activation`,
//   `manager_status` (the run-start reads, O21);
// - `scene` element: `scene_owner_read`, `scene_commit`.
// The authoring admission generation every authored commit carries is F8's
// `admission_generation` (pushed). The Program's initial scene, resolved
// against its binding (poses, frames, shapes), is S2.7's: SceneTargetSource.
//
// One job, on the event loop. Each request is a memory hand-off and its
// answer an event, so nothing waits. Where the runner polled for 2 s after
// `authoring_not_ready`, the job waits, as a visible step, for the next
// pushed F8 or F17 change, then reads the scene again (NM-5: the other time
// limits are dropped; reported).

#include "manyforge_program_engine/applied_reads.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/node_actions.hpp"
#include "manyforge_program_engine/operation_intent.hpp"
#include "manyforge_program_engine/request_keys.hpp"
#include "manyforge_program_engine/run_owner.hpp"
#include "manyforge_program_engine/types.hpp"

#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

/// The captured identities a prepared scene is bound to (production_ports.py
/// `_SceneApplyCapture`).
struct SceneCapture {
  std::string applied_record_digest;
  CanonicalValue program_revision;
  std::string program_binding_id;
  std::string retained_bundle_id;
  std::string graph_revision;
};

/// The scene operations the preparation sends (l2.fbs SceneOperation, the
/// arms it uses), typed (C5): encoded into their `*In` views at the send.
/// `add_object` / `upsert_object`: a placed object.
struct SceneAddObject {
  std::string scene_resource_id;
  SceneCommitShape shape;
  intent::Pose pose;
  SceneCommitFrame frame_ref;
  /// Sent and digested when set (no producer sets it today).
  std::optional<double> mass_kg;
};
struct SceneUpsertObject : SceneAddObject {};
struct SceneRemoveObject {
  std::string scene_resource_id;
};
/// The clear's detach in the cell frame; `scene_resource_id` names the
/// object for the clear's result only (the owner's operation has no such
/// member).
struct SceneDetachCarriedObject {
  std::string carried_object_attachment_id;
  std::string expected_carried_object_attachment_revision;
  SceneCommitFrame frame_ref;
  intent::Pose pose;
  std::string scene_resource_id;
};
struct SceneDetachCarriedObjectAtCurrentPose {
  std::string carried_object_attachment_id;
  std::string expected_carried_object_attachment_revision;
  std::string expected_scene_resource_id;
  std::string expected_controllable_component_id;
  std::string expected_command_target_id;
};
using SceneCommitOperation = std::variant<SceneAddObject, SceneUpsertObject, SceneRemoveObject,
                                          SceneDetachCarriedObject, SceneDetachCarriedObjectAtCurrentPose>;

/// The scene a preparation converges to: the capture and the initial
/// scene's operations (each an `add_object`), already resolved and in the
/// runner's order (`_initial_scene_operations`: ids canonical, pick objects
/// last).
struct SceneTarget {
  SceneCapture capture;
  std::vector<SceneAddObject> operations;
};

/// S2.7: the Applied selection with its artifacts (`program`,
/// `program_binding`, read by identity on L2 and kept typed), compiled to its initial scene
/// with the Program Binding's frames and shapes. A cell-frame pose's
/// `cell_id` is left empty: the preparation fills it from the scene view it
/// reads (production_ports.py `view.cell_id`).
class SceneTargetSource {
 public:
  virtual ~SceneTargetSource() = default;
  [[nodiscard]] virtual std::variant<SceneTarget, TypedError> FromApplied(const AppliedProgram &applied) = 0;
};

class ScenePreparationSink {
 public:
  virtual ~ScenePreparationSink() = default;
  /// A visible step (`preparing_scene`, `waiting_for_scene_authoring`).
  virtual void OnSceneStep(std::string_view step) = 0;
  /// The end: the reply's object, or the typed failure.
  virtual void OnScenePrepared(std::variant<CanonicalValue::Object, TypedError> outcome) = 0;
};

class ScenePreparation final : public OwnerAnswerSink {
 public:
  enum class Mode : std::uint8_t {
    /// Converge to the Applied Program's initial scene and verify it.
    kPrepare,
    /// Clear an empty Applied Scene (`clear_empty_scene`).
    kClear,
  };
  struct Options {
    Mode mode{Mode::kPrepare};
    /// `expected_applied_record_digest`; null only for a Reset's reload and
    /// for the clear of the canonical empty Scene.
    std::optional<std::string> expected_record_digest;
    /// The clear of the canonical empty Scene: its publication generation.
    std::optional<CanonicalValue> expected_publication_generation;
    /// A Reset's `program_reset_scene_authorization` (OD-139), when the
    /// engine holds the run's claim; absent: authored commits carry the
    /// authoring admission generation, as the runner's ordinary path.
    std::optional<CanonicalValue::Object> reset_authorization;
    /// A Program Reset's restore: it removes every perception component's
    /// observed set like any object, with or without `reset_authorization`
    /// (OD-468 (12)); otherwise the sets are kept (OD-465 (6)).
    bool program_reset{false};
  };

  ScenePreparation(OwnerRequests &requests, const EventLoop &loop, RunnerKeyMinter &keys,
                   SceneTargetSource &targets, ScenePreparationSink &sink, Options options,
                   RunId context_run = 0U);
  ~ScenePreparation() override;
  ScenePreparation(const ScenePreparation &) = delete;
  ScenePreparation &operator=(const ScenePreparation &) = delete;

  void Start();
  /// A pushed F8 or F17 change (LoopClient::OnGlobalFact).
  void OnSceneFact();
  [[nodiscard]] bool finished() const noexcept { return finished_; }

  // OwnerAnswerSink.
  void OnAnswer(RequestRef request, const LinkFrame &frame) override;
  void OnLinkLost(RequestRef request, const LinkLost &lost) override;

 private:
  enum class Await : std::uint8_t {
    kNone,
    kApplied,
    /// The artifacts the selection names, read by identity (S1.10b).
    kAppliedProgram,
    kAppliedBinding,
    kView,
    kViewAfterDetach,
    kViewAfterWait,
    kCommit,
    kVerifyBuild,
    kVerifyRead,
    kAppliedAgain,
    kClearStatus,
    kClearActivation,
    kClearCurrent,
    kClearViewAfterCommit,
    kAuthoring,
  };
  /// A projection revision (ProjectionRevision), copied from its answer.
  struct Revision {
    std::string graph_revision;
    std::string retained_bundle_id;
    std::string content_hash;
    std::uint64_t revision_id{};
    std::string scene_id;
  };
  /// A carried-object attachment, the members the preparation uses.
  struct Attachment {
    std::string carried_object_attachment_id;
    std::string carried_object_attachment_revision;
    std::string scene_resource_id;
    std::string controllable_component_id;
    std::string command_target_id;
  };
  /// A logical-scene object (l2.fbs SceneObject), the members the
  /// comparison with a SceneTarget operation reads, copied from the
  /// verified table.
  struct CellFixed {
    std::string cell_id;
    intent::Pose pose_in_cell;
  };
  struct ViewObject {
    bool provider_evidence{false};
    /// A mesh's content digest is resolved content, not intent: not kept.
    std::vector<SceneCommitShape> collision_shapes;
    /// The `cell_fixed` placement; nullopt when carried.
    std::optional<CellFixed> cell_fixed;
  };
  struct View {
    Revision revision;
    /// The revision as today's JSON, for the proof's identity and the
    /// reply (JSON edge until the reply is typed).
    CanonicalValue::Object projection_revision;
    std::string cell_id;
    std::map<std::string, ViewObject> objects;
    std::vector<Attachment> attachments;
  };
  /// The committed activation's identity (`is_current`).
  struct Activation {
    std::uint64_t apply_id{};
    std::uint64_t apply_generation{};
    std::string record_digest;
  };

  /// Sends `request` (its views are read within the call) and waits for
  /// its answer as `then`.
  void Send(const OutgoingRequest &request, Await then);
  void ReadScene(Await then);
  void Commit(SceneCommitOperation operation);
  void Converge();
  void NextCommit();
  void Verified(const View &view);
  void ClearNext();
  void Fail(TypedError error);
  void Finish(CanonicalValue::Object result);
  [[nodiscard]] std::variant<View, TypedError> ViewOf(const link::SceneSceneOwnerReadResult *reply) const;
  /// kAuthored: each object as authored, none moved by a live source. kRestored
  /// (after this preparation's commits): a live source may have moved its object
  /// again since, so only the pose of such an object is not compared.
  enum class Compare : std::uint8_t { kAuthored, kRestored };
  [[nodiscard]] bool Matches(const View &view, Compare compare) const;
  [[nodiscard]] bool ObjectMatches(const View &view, const SceneAddObject &operation, Compare compare) const;
  [[nodiscard]] CanonicalValue::Object Proof(const View &view) const;
  [[nodiscard]] std::string DesiredDigest() const;
  [[nodiscard]] static CanonicalValue::Object Identity(const View &view);
  /// F8's `admission_generation`; nullopt before the first F8.
  [[nodiscard]] std::optional<std::uint64_t> AdmissionGeneration() const;
  /// The result arm the answer awaited as `was` carries.
  [[nodiscard]] link::L2Result Expected(Await was) const;

  OwnerRequests &requests_;
  const EventLoop &loop_;
  RunnerKeyMinter &keys_;
  SceneTargetSource &targets_;
  ScenePreparationSink &sink_;
  Options options_;
  RunId run_;
  Await await_{Await::kNone};
  std::optional<RequestRef> pending_;
  bool finished_{false};
  /// The Applied selection and its artifacts as read (the selection also
  /// for the verify's re-read).
  AppliedProgram applied_;
  SceneTarget target_;
  View view_;
  Revision expected_;
  /// The queued and the sent commit: each owns its operation; its typed
  /// views are built from it at the send.
  std::deque<SceneCommitOperation> commits_;
  std::optional<SceneCommitOperation> in_flight_;
  bool detached_{false};
  std::optional<CanonicalValue::Object> proof_;
  // kClear.
  std::optional<Activation> committed_activation_;
  /// The clear's last `is_current` check was made.
  std::vector<std::string> clear_ids_;
  /// The clear's refused detaches, each a row of the P1 reply (JSON by
  /// design until the reply is typed).
  std::vector<CanonicalValue::Object> refused_;
};

}  // namespace manyforge::program_engine
