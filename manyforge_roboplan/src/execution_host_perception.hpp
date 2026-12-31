#pragma once

// The execution host's perception element (engine-receiver contract §2,
// §3.1, §5.11; spec 100 §6.8; OD-459, OD-461, OD-464, OD-465, OD-466): one
// element per perception component, keyed by `component_id`, which owns the
// component's part list (the one owner, OD-459). ROS-free: the provider is
// reached through the component adapter's `perception_requests`, the scene
// through the host port (`EngineHost`).
//
//   observe      {best_effort_budget_s?}     E4 O, a pool job (cancellable
//                                            until the commit is sent)
//   select_part  {}                          E4 C, memory only
//   mark_part    {part_key}                  E4 C, memory only
//
// Rules (AGENTS.md, "Concurrency and real-time rules"):
// - The part list's mutex is a leaf: memory-only work on storage reserved
//   at configuration (C3: `max_instances` parts), never a call, a wait or a
//   second lock under it. The provider goal and the observed-set commit run
//   on the pool job without it.
// - No timer decides an outcome here; the component's observe time limit
//   (OD-466 (2)) lives in its request path and only detects a provider that
//   stopped answering.

#include "execution_host_engine_elements.hpp"

#include <manyforge_roboplan/perception_component_adapter.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace manyforge::roboplan_backend::host_detail::engine_elements {

/// One part of an observation: its observed object (`<component_id>.part.
/// <observation>.<i>`, `<i>` its row: its place among the answer's posed
/// instances, spec 210 §3.9.3), its cell-frame pose, class and score.
struct ObservedPart final {
  std::string object_id;
  std::array<double, 3> position_m{};
  std::array<double, 4> orientation_xyzw{};
  std::string class_name;
  std::uint32_t mesh_index{};
  double score{};
  bool claimed{};
  bool failed{};
};

/// What the latest observation found (contract §5.11).
enum class ObservationKind : std::uint8_t {
  /// At least one part posed.
  kObserved = 0,
  /// No detection.
  kEmpty,
  /// Detections, none posed.
  kNothingRecognised,
};

struct ObservationEnd {
  link::ObserveOutcome outcome;
  std::optional<std::uint64_t> parts_observed{};
  std::optional<std::uint64_t> scene_revision_id{};
};
using ObservationAnswer = std::variant<ObservationEnd, core::ErrorDTO>;
using SelectionAnswer = std::variant<ObservedPart, core::ErrorDTO>;
using MarkAnswer = std::variant<std::monostate, core::ErrorDTO>;

/// `select_part`'s answer: the claimed part, or the `no_part_pickable`
/// reason.
using Selection = std::variant<ObservedPart, core::ErrorReason>;

/// The component's part list, guarded by a leaf mutex.
class PerceptionPartList final {
 public:
  explicit PerceptionPartList(std::size_t capacity);

  /// Claims the next available part, in the order the list was replaced in.
  [[nodiscard]] Selection Select();
  /// Marks a part of the latest observation failed; false when it is not
  /// listed (`part_not_listed`).
  [[nodiscard]] bool Mark(std::string_view object_id);
  /// The failed parts' positions, for the next observation's match.
  [[nodiscard]] std::vector<std::array<double, 3>> FailedPositions() const;
  /// The last accepted observation's number, valid for the component's
  /// Prepare or Recover `prepared_generation` (OD-465 (7)); nullopt when the
  /// list has not been seeded for that generation.
  [[nodiscard]] std::optional<std::uint64_t> LastObservation(std::uint64_t prepared_generation) const;
  /// Seeds the number from the scene's highest after a Prepare or Recover.
  void Seed(std::uint64_t prepared_generation, std::uint64_t highest);
  /// Replaces the list with an accepted observation's parts, already in
  /// order and with their carried failed marks (at most the capacity); its
  /// number becomes the last accepted one (a failed or cancelled observe
  /// reuses its number).
  void Replace(std::uint64_t observation, std::vector<ObservedPart> parts, ObservationKind kind);
  /// `close_run` (OD-465 (3)): the run's claims are released and the run
  /// counts as not observed; the parts and their failed marks stay.
  /// A verified Scene reload discards the list but keeps observation numbering.
  void CloseRun(bool scene_reloaded = false);

 private:
  std::size_t capacity_;
  mutable std::mutex mutex_;  // leaf: guards the members below only
  std::vector<ObservedPart> parts_;
  std::optional<ObservationKind> kind_;
  bool observed_in_run_{};
  std::uint64_t last_observation_{};
  std::optional<std::uint64_t> seeded_generation_;
};

/// One perception component's element: its request path and part list.
/// Made with the component's adapter and kept with it (an Apply that keeps
/// the component keeps its list).
struct PerceptionElement final {
  explicit PerceptionElement(std::shared_ptr<IPerceptionRequests> component_requests);
  std::shared_ptr<IPerceptionRequests> requests;
  PerceptionPartList parts;
};

/// The observed-set commit (spec 210 §3.9.3) as the element hands it to the
/// host: the scene owner's transaction is built from it.
struct ObservedSetCommit final {
  std::string component_id;
  std::uint64_t observation{};
  /// The objects in row order; empty replaces the set with nothing.
  std::vector<ObservedPart> objects;
};

/// The accepted commit: the scene revision it made.
struct ObservedSetCommitted final {
  std::uint64_t scene_revision_id{};
};

/// The scene owner's side of the element (the host port implements it).
class PerceptionScene {
 public:
  virtual ~PerceptionScene() = default;
  /// The highest observation number among the component's objects in the
  /// current scene (0: none), read once after each Prepare or Recover
  /// (OD-465 (7)).
  [[nodiscard]] virtual std::variant<std::uint64_t, core::ErrorDTO> HighestObservation(
      const std::string &component_id) noexcept = 0;
  /// Sends the commit under a fresh key of the execution host's minter
  /// (OD-468 (2)) and waits for the scene owner's reply. Never withdrawn
  /// once sent. The refusal carries the Manager's error.
  [[nodiscard]] virtual std::variant<ObservedSetCommitted, core::ErrorDTO> ReplaceObservedSet(
      const ObservedSetCommit &commit) noexcept = 0;
};

/// The parts of one accepted provider answer in the component's order
/// (`highest_first`: largest z first; `best_score`: highest score first;
/// ties by object id), with the failed marks of `failed` carried over by a
/// one-to-one, nearest-first position match within `tolerance_m`.
[[nodiscard]] std::vector<ObservedPart> OrderedParts(
    std::vector<ObservedPart> parts, PerceptionOrderPolicy policy,
    const std::vector<std::array<double, 3>> &failed, double tolerance_m);

/// `observe` on `element` (null: the Scenario has no such perception
/// component, refused `program_runtime_owner_unavailable`). `accepted` is
/// called once the request is admitted (enabled component, valid members);
/// the return is its result. A cancel before the commit is sent cancels the
/// provider goal and answers `interrupted`; once sent, the commit completes
/// and its real result is the answer.
[[nodiscard]] ObservationAnswer ServeObserve(PerceptionElement *element, PerceptionScene &scene,
                                              std::optional<double> budget_s,
                                              const std::function<void()> &accepted,
                                              const std::stop_token &cancel) noexcept;

/// `select_part` and `mark_part`: memory only, at once.
[[nodiscard]] SelectionAnswer ServeSelectPart(PerceptionElement *element) noexcept;
[[nodiscard]] MarkAnswer ServeMarkPart(PerceptionElement *element,
                                       std::string_view key) noexcept;

}  // namespace manyforge::roboplan_backend::host_detail::engine_elements
