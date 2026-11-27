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
// is an existing L2 request:
// - `manager` element: `applied_selection`, `applied_status`,
//   `committed_activation`, `manager_status` (the run-start reads, O21);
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

#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/request_keys.hpp"
#include "manyforge_program_engine/run_owner.hpp"
#include "manyforge_program_engine/types.hpp"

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

/// The scene a preparation converges to: the capture and the initial
/// scene's operations, already resolved and in the runner's order
/// (`_initial_scene_operations`: `add_object` {scene_resource_id, shape,
/// pose, frame_ref}, ids canonical, pick objects last).
struct SceneTarget {
  SceneCapture capture;
  std::vector<CanonicalValue::Object> operations;
};

/// S2.7: the Applied selection with its artifacts (`program`,
/// `program_binding`, read by identity on L2), compiled to its initial scene
/// with the Program Binding's frames and shapes. A cell-frame pose's
/// `cell_id` is left empty: the preparation fills it from the scene view it
/// reads (production_ports.py `view.cell_id`).
class SceneTargetSource {
 public:
  virtual ~SceneTargetSource() = default;
  [[nodiscard]] virtual std::variant<SceneTarget, TypedError> FromApplied(
      const CanonicalValue::Object &applied_selection) = 0;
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
  void OnAnswer(RequestRef request, const ReceiverAnswer &frame) override;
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
  struct View {
    CanonicalValue::Object projection_revision;
    std::string cell_id;
    std::map<std::string, CanonicalValue::Object> objects;
    std::vector<CanonicalValue::Object> attachments;
  };

  void Read(LinkId link, std::string_view element, std::string command, CanonicalValue::Object members,
            Await then);
  void Commit(CanonicalValue::Object operation);
  void Converge();
  void NextCommit();
  void Verified(const View &view);
  void ClearNext();
  void Fail(TypedError error);
  void Finish(CanonicalValue::Object result);
  [[nodiscard]] std::variant<View, TypedError> ViewOf(const CanonicalValue::Object &reply) const;
  [[nodiscard]] bool Matches(const View &view) const;
  [[nodiscard]] bool ObjectMatches(const View &view, const CanonicalValue::Object &operation) const;
  [[nodiscard]] CanonicalValue::Object Proof(const View &view) const;
  [[nodiscard]] std::string DesiredDigest() const;
  [[nodiscard]] static CanonicalValue::Object Identity(const View &view);
  [[nodiscard]] std::optional<CanonicalValue> AdmissionGeneration() const;
  [[nodiscard]] static CanonicalValue::Object Wire(const CanonicalValue::Object &operation);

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
  CanonicalValue::Object applied_;
  /// The selection as read (identities), for the verify's re-read.
  CanonicalValue::Object selection_;
  SceneTarget target_;
  View view_;
  CanonicalValue::Object expected_;
  std::deque<CanonicalValue::Object> commits_;
  std::optional<CanonicalValue::Object> in_flight_;
  bool detached_{false};
  std::optional<CanonicalValue::Object> proof_;
  // kClear.
  std::optional<CanonicalValue::Object> committed_activation_;
  /// The clear's last `is_current` check was made.
  std::vector<std::string> clear_ids_;
  std::vector<CanonicalValue::Object> refused_;
};

}  // namespace manyforge::program_engine
