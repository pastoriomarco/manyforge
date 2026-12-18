#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace manyforge::headless {

inline constexpr std::string_view kHeadlessRuntimeSnapshotSchemaVersion =
    "manyforge.headless_runtime_snapshot.v3";
inline constexpr std::string_view kHeadlessRuntimeSnapshotIdentityDomain =
    "manyforge-headless-runtime-snapshot";

/// One runtime-snapshot failure: its typed problem (a source document's, a
/// stream frame's or the mirror's own configuration). The class and its
/// std::runtime_error family are the boundary's contract: the Headless API
/// re-throws the problem with its scope (`Within("runtime_snapshot")`).
class RuntimeSnapshotError : public std::runtime_error {
public:
  explicit RuntimeSnapshotError(manyforge::core::ValidationProblem problem)
      : std::runtime_error(manyforge::core::ProblemError(problem).what()),
        problem_(std::move(problem)) {}

  [[nodiscard]] const manyforge::core::ValidationProblem &problem() const noexcept {
    return problem_;
  }

private:
  manyforge::core::ValidationProblem problem_;
};

/// A status stream frame that ends the subscription: the Manager's `error`
/// frame (its typed error whole) or an invalid frame
/// (`manager_status_stream_invalid`). The reader reconnects.
class ManagerStatusStreamError final : public manyforge::core::TypedError {
public:
  explicit ManagerStatusStreamError(manyforge::core::ErrorDTO error)
      : manyforge::core::TypedError(std::move(error)) {}
};

struct RuntimeSnapshotFreshnessPolicy final {
  /// The Manager is not answering when no frame showing a new tick of its
  /// main loop arrived for longer than this (or its connection ended).
  std::int64_t manager_silence_ns;
};

struct HeadlessRuntimeSnapshot final {
  std::uint64_t projection_generation;
  std::int64_t projected_at_ns;
  std::string semantic_content_digest;
  manyforge::content_identity::CanonicalValue root;
};

/// The Headless API's one mirror of the Manager's status stream (OD-216):
/// the newest value of each section and whether the Manager answers. Only
/// the stream's follower thread applies frames; every reader takes one
/// atomic snapshot of the view, with no lock.
class ManagerStatusMirror final {
public:
  using Clock = std::function<std::int64_t()>;

  /// Section indexes, in the stream's order.
  static constexpr std::size_t kManager = 0U;
  static constexpr std::size_t kLogicalScene = 1U;
  static constexpr std::size_t kSceneRuntime = 2U;
  static constexpr std::size_t kViewerPoseSessions = 3U;
  static constexpr std::size_t kHistory = 4U;
  static constexpr std::size_t kSectionCount = 5U;

  enum class Connection { kNeverConnected, kConnected, kDisconnected };
  enum class Problem { kNone, kInvalid, kOversized };

  /// One valid section value as received.
  struct Value final {
    std::uint64_t generation{};
    std::int64_t observed_at_ns{};
    manyforge::content_identity::CanonicalValue payload;
    /// The digest today's `source_content_digest` carries.
    std::string semantic_content_digest;
    /// The digest of what the control state shows of this value: without
    /// pose samples, the scene runtime's update time and the Manager's
    /// observation counters (manager, logical scene, scene runtime only).
    std::string control_digest;
    /// Canonical payload JSON for viewer sections and the History watermark.
    std::string payload_json;
  };
  struct Section final {
    /// The last valid value, kept across a problem or a lost connection.
    std::shared_ptr<const Value> last_valid;
    /// A value or a problem arrived on the current connection.
    bool current{};
    Problem problem{Problem::kNone};
  };
  struct View final {
    Connection connection{Connection::kNeverConnected};
    /// The Manager start the tick belongs to (empty before the first frame).
    std::string application_start_id;
    std::uint64_t tick{};
    /// Monotonic receive time of the last frame that advanced the tick.
    std::int64_t last_tick_advance_ns{};
    std::array<Section, kSectionCount> sections{};
  };
  struct ApplyResult final {
    /// What the control state shows changed: a new subscription, or the
    /// meaning (control digest), problem or currency of the manager,
    /// logical-scene or scene-runtime section.
    bool control_changed{};
    /// A new subscription, or the scene-runtime or pose-session section
    /// changed (the viewer pose stream's sources).
    bool viewer_changed{};
    /// The frame showed a new tick of the Manager's main loop.
    bool tick_advanced{};
    /// A `scene_change` frame's record (OD-400 amendment), not mirrored:
    /// `{application_start_id, record}` for History's recorder
    /// (`record` null when oversized or unusable).
    std::optional<manyforge::content_identity::CanonicalValue> scene_change;
    /// The current History watermark or its availability changed.
    bool history_changed{};
  };

  ManagerStatusMirror(std::string cell_id, std::int64_t manager_silence_ns,
                      Clock monotonic_clock_ns);

  ManagerStatusMirror(const ManagerStatusMirror &) = delete;
  ManagerStatusMirror &operator=(const ManagerStatusMirror &) = delete;

  /// Applies one received frame (follower thread only). Throws
  /// `ManagerStatusStreamError` for an `error` frame or an invalid frame.
  ApplyResult Apply(std::string_view frame);
  /// The subscription ended (follower thread only): the Manager is not
  /// answering at once. Returns true when it was connected.
  bool MarkDisconnected();

  [[nodiscard]] std::shared_ptr<const View> Load() const noexcept {
    return view_.load();
  }
  [[nodiscard]] std::int64_t Now() const { return monotonic_clock_ns_(); }
  /// Connected and a new tick arrived within the silence bound.
  [[nodiscard]] bool Answering(const View &view, std::int64_t now_ns) const noexcept;

  /// The viewer's scene-runtime payload and pose sessions (canonical JSON),
  /// while the Manager answers and both are current and valid.
  [[nodiscard]] std::optional<std::pair<std::string, std::string>>
  ViewerPoseSources() const;

  /// Current committed History watermark, as canonical JSON.
  [[nodiscard]] std::optional<std::string> HistoryWatermark() const;

  /// The logical scene's active projection revision (canonical JSON) from
  /// the section's last valid value, whatever its freshness; none before a
  /// value or while it shows none (OD-378).
  [[nodiscard]] std::optional<std::string> LogicalSceneActiveProjection() const;

private:
  std::string cell_id_;
  std::int64_t manager_silence_ns_;
  Clock monotonic_clock_ns_;
  std::atomic<std::shared_ptr<const View>> view_;
};

/// Read-only projection over the Manager's three status sections (manager,
/// logical scene, scene runtime) as mirrored from its status stream. It
/// retains a stale section's last value without relabelling it as current
/// truth, and never invokes either source owner.
class RuntimeSnapshotAggregator final {
public:
  using Clock = std::function<std::int64_t()>;

  RuntimeSnapshotAggregator(const ManagerStatusMirror &mirror,
                            std::string projection_owner_id,
                            std::string application_start_id,
                            Clock projection_clock_ns);

  [[nodiscard]] HeadlessRuntimeSnapshot Evaluate();

private:
  const ManagerStatusMirror &mirror_;
  std::string projection_owner_id_;
  std::string application_start_id_;
  Clock projection_clock_ns_;
  std::mutex mutex_;
  std::uint64_t projection_generation_{};
  std::string previous_semantic_digest_;
};

/// One section value as its owner holds it (the Manager's status board).
struct OwnedSectionValue final {
  std::uint64_t generation{};
  std::int64_t observed_at_ns{};
  manyforge::content_identity::CanonicalValue payload;
};

/// The runtime snapshot root the section owner itself reads (S1.10): the
/// Manager's own `manager`, `logical_scene` and `scene_runtime` values in
/// the shape HeadlessRuntimeSnapshot::root carries them, each present one
/// fresh (it is the owner's current value), an absent one unavailable. Only
/// `sections` is filled: the applied-Program projections read nothing else.
[[nodiscard]] manyforge::content_identity::CanonicalValue OwnerRuntimeRoot(
    std::uint64_t projection_generation,
    const std::array<std::optional<OwnedSectionValue>, 3> &sections);

/// OwnerRuntimeRoot's `manager` section for the owner's value `payload`
/// (generation >= 1), with a null `payload` member: the source members a
/// reader of that value reports (OD-497 (20) M1), without copying the value.
[[nodiscard]] manyforge::content_identity::CanonicalValue OwnerManagerSectionSource(
    std::uint64_t generation, std::int64_t observed_at_ns,
    const manyforge::content_identity::CanonicalValue &payload);

} // namespace manyforge::headless
