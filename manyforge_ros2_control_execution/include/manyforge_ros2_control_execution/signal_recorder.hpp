#pragma once

#include <array>
#include <atomic>
#include <control_msgs/action/follow_joint_trajectory.hpp>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/ports/iexecution_port.hpp>
#include <manyforge_core/types/application_identity.hpp>
#include <manyforge_core/types/signal_recording_limits.hpp>
#include <manyforge_core/types/prepared_operation_participant.hpp>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace manyforge::ros2_control_execution {

/// A fixed ring of fixed-size rows of 8-byte words, written and read without
/// locks (a per-row sequence stamp, the seqlock pattern). Allocated once by
/// `Allocate`; `Write` never allocates, locks or waits and may be called by
/// any number of producers; `Read` validates the row, so a reader never
/// blocks a writer and a torn or overwritten row is reported, never returned.
class SeqRing final {
public:
  void Allocate(std::size_t rows, std::size_t row_words);
  /// Copies `row` (`row_words()` words) into the next row; returns its index.
  std::uint64_t Write(std::span<const std::uint64_t> row) noexcept;
  /// Row `index` into `out`; false when it was overwritten or is being written.
  bool Read(std::uint64_t index, std::span<std::uint64_t> out) const noexcept;
  /// Rows written so far (the next row's index).
  std::uint64_t Written() const noexcept { return next_.load(std::memory_order_acquire); }
  std::uint64_t Oldest() const noexcept {
    const auto written = Written();
    return written > rows_ ? written - rows_ : 0U;
  }
  std::size_t rows() const noexcept { return rows_; }
  std::size_t row_words() const noexcept { return row_words_; }
  std::size_t bytes() const noexcept { return rows_ * (row_words_ + 1U) * sizeof(std::uint64_t); }

private:
  std::unique_ptr<std::atomic<std::uint64_t>[]> words_;
  std::size_t rows_{}, row_words_{};
  std::atomic<std::uint64_t> next_{0U};
};

/// What starts a recording (OD-550 (4)).
enum class SignalTrigger : std::uint8_t {
  kStop = 1,
  kEmergencyStop,
  kProtectiveStop,
  kControllerFault,
  kGoalAborted,
  kGoalRejected,
  kOperatorMark,
};
[[nodiscard]] std::string_view to_string(SignalTrigger kind) noexcept;
enum class SignalStopKind : std::uint8_t { kCancel = 1, kReplace };
enum class SignalSectionKind : std::uint8_t { kArm = 1, kGripper, kIo, kStop, kSpeedOverride };
[[nodiscard]] std::string_view to_string(SignalSectionKind kind) noexcept;

/// One saved window: the packed rows of every section between
/// [first trigger - pre, first trigger + post], with what a reader needs to
/// decode them and to know about gaps.
struct SignalRecording final {
  struct Trigger {
    SignalTrigger kind{};
    core::TimePoint stamp_ns{};
    std::uint64_t a{}, b{}, c{};
    std::string reason;
  };
  struct Field {
    std::string name;
    std::string type; // i64, u64 or f64: 8 bytes, little endian
  };
  struct Block {
    /// The section's id, as Stop and speed rows name it (absent for those two
    /// blocks themselves).
    std::optional<std::uint64_t> section_id;
    std::string name;
    SignalSectionKind kind{};
    std::vector<std::string> joint_names;
    std::vector<Field> fields;
    std::size_t stride_bytes{};
    std::uint64_t rows{};
    std::uint64_t dropped_rows{};
    bool ring_wrapped{};
    /// Place of the block's rows in `bytes`.
    std::size_t offset{}, length{};
  };
  std::uint64_t counter{};
  core::TimePoint window_begin_ns{}, window_end_ns{};
  std::vector<Trigger> triggers;
  std::uint64_t triggers_not_listed{};
  /// Triggers that started no recording since the last saved one.
  std::uint64_t incidents_not_saved{};
  std::vector<Block> blocks;
  std::vector<std::byte> bytes;
  std::uint64_t dropped_rows{};
  std::uint64_t rows_omitted_for_size{};
  bool ring_wrapped{};
  bool truncated_tail{};
};

/// A volatile motion trace page's position (the debug export's paging
/// cursor). A trace pages its three row streams in turn: goals (newest
/// first), then controller samples, then scale events (each newest first).
/// `before` is the key of the last row already delivered in `stream`; a page
/// returns the rows of that stream older than it, then the later streams
/// whole. No `before`: `stream` from its newest row. Keys:
///   goals: {sequence}, the goal's place in the recorder's goal order
///          (evicted goals counted), stable across reads;
///   controller samples: {receipt stamp, section id, ring index};
///   scale events: {receipt stamp, source (0 observed, 1 published),
///          section id, ring index}.
/// Text form: "g", "s" or "e", each optionally followed by its key's words
/// as ".<decimal>" (1, 3 and 4 words), e.g. "g.12", "s.1500.1.880".
struct MotionTraceCursor final {
  enum class Stream : std::uint8_t { kGoals, kSamples, kScaleEvents };
  using Key = std::array<std::uint64_t, 4>;
  Stream stream{Stream::kGoals};
  std::optional<Key> before;
  /// The longest text form (a scale event key of four 20-digit words).
  static constexpr std::size_t kMaximumTextBytes = 85U;
  /// Empty for text that is not a cursor.
  [[nodiscard]] static std::optional<MotionTraceCursor> Parse(std::string_view text);
  [[nodiscard]] std::string Format() const;
  friend bool operator==(const MotionTraceCursor &, const MotionTraceCursor &) = default;
};

// The host's signal recorder (OD-550 (4)). Goal tokens and payloads for
// diagnostic ownership (a token never retains a trajectory or transport) and
// the fixed signal rings: one ring per producer section, allocated once at
// configuration. A write copies one fixed row and never allocates, locks or
// waits; a trigger is one O(1) memory write; the recorder lane copies and
// saves a window off every hot path (`Collect`).
class SignalRecorder final {
public:
  using Goal = control_msgs::action::FollowJointTrajectory::Goal;
  /// One producer's ring. Its producer holds it for the producer's lifetime
  /// and writes through it; the recorder keeps only a weak reference, so a
  /// section whose producer is gone leaves the recordings.
  struct Section {
    std::uint64_t id{};
    std::string name;
    SignalSectionKind kind{};
    std::vector<std::string> joint_names;
    std::size_t signals{};
    double rate_hz{};
    SeqRing ring;
    // Gripper change detection: the producer is the gripper's feedback path.
    std::atomic<std::uint64_t> last_position{0U}, last_effort{0U}, last_state{0U};
    std::atomic<bool> has_last{false};
  };
  using SectionPtr = std::shared_ptr<Section>;
  struct Context {
    core::OperationNumber operation_id{0U};
    core::OperationParticipantId participant_id{};
    /// Absent for manual work.
    std::optional<core::ProgramRunNumber> program_run_id;
    std::string program_binding_id, component_id;
    std::uint64_t operation_revision{};
  };
  struct Token final {
    std::string action;
    core::ExecutionBindingEpoch epoch;
    core::ControllerGoalId key;
    std::optional<Context> context;
    std::shared_ptr<void> allocation_charge{};
  };
  using TokenPtr = std::shared_ptr<const Token>;
  using Garbage = std::vector<std::shared_ptr<const Goal>>;
  /// Goals kept per incident (Stop replacement goals included).
  static constexpr std::size_t kGoalLimit = 16U;
  static constexpr std::size_t kGoalBytes = 4U * 1024U * 1024U;
  /// Joints per sampled vector (xArm 7, the largest supported arm); an arm
  /// with more is refused at configuration.
  static constexpr std::size_t kTraceJoints = 7U;
  /// Longest section name.
  static constexpr std::size_t kActionBytes = 255U;
  static constexpr std::size_t kMaximumTraceBytes = 5U * 1024U * 1024U;
  /// Window (Q-8): seconds kept before the first trigger and recorded after it.
  static constexpr double kPreSeconds = 10.0;
  static constexpr double kPostSeconds = 2.0;
  /// Ring rows = ceil((pre + post) x declared rate x kRateHeadroom).
  static constexpr double kRateHeadroom = 1.25;
  /// One recording's bytes (Q-8) and the triggers listed in its header.
  static constexpr std::size_t kRecordingBytes = core::kSignalRecordingBytes;
  static constexpr std::size_t kListedTriggers = 32U;
  /// Un-collected triggers the recorder holds; more are counted as not saved.
  static constexpr std::size_t kTriggerSlots = 64U;
  static constexpr std::size_t kReasonBytes = 256U;
  static constexpr std::size_t kStopRows = 64U;
  static constexpr std::size_t kScaleRows = 256U;

  SignalRecorder();
  ~SignalRecorder();
  SignalRecorder(const SignalRecorder &) = delete;
  SignalRecorder &operator=(const SignalRecorder &) = delete;

  // Configuration: once per producer (component adoption or rebind), off
  // every hot path. Configuring a name whose live section has the same shape
  // returns that section (a rebind keeps writing the same ring); any other
  // shape gets a new section, and the old one leaves the recordings when its
  // producer releases it. The sections are bounded by the adopted components
  // (C16). An invalid shape is refused with a ProblemError (a configuration
  // refusal).
  SectionPtr ConfigureArm(std::string_view action, std::span<const std::string> joint_names,
                          double state_rate_hz);
  SectionPtr ConfigureGripper(std::string_view name, double feedback_rate_hz);
  /// One I/O bank: its signals' names, in row index order (the layout
  /// names them, as an arm's joints).
  SectionPtr ConfigureIo(std::string_view name, std::vector<std::string> signal_names,
                         double periodic_rows_per_second, std::size_t event_rows);
  /// Bytes of every ring: fixed at configuration, reported in health.
  std::size_t RingBytes() const noexcept;

  void Preregister(
      const std::string &action, core::ExecutionBindingEpoch epoch,
      const core::ControllerGoalId &key,
      const core::PreparedOperationParticipantDTO &participant) noexcept;
  TokenPtr Begin(const std::string &action, core::ExecutionBindingEpoch epoch,
                 const core::ControllerGoalId &key, const TokenPtr &predecessor,
                 core::TimePoint attempted_at, Garbage &garbage) noexcept;
  void Attach(const TokenPtr &token, Goal &&goal, core::TimePoint returned_at,
              core::ExecutionPortDispatch disposition,
              Garbage &garbage, bool replacement = false,
              const std::optional<core::ExecutionReplacementStartDTO> &start = {}) noexcept;
  /// The goal's facts for the snapshot. A failed goal end's trigger is the
  /// lane's own (its goal record, `Trigger`), never this try-locked path.
  void Observe(const TokenPtr &token,
               const core::ExecutionGoalObservationDTO &facts) noexcept;

  // Producers. Each is a fixed copy into a preallocated row.
  void Sample(Section &arm, const core::ExecutionControllerSampleDTO &sample) noexcept;
  void PublishedScale(const Section &arm, core::ExecutionBindingEpoch epoch,
                      core::TimePoint when, double value) noexcept;
  /// A gripper's feedback (position, effort and the command it serves); a
  /// row is written only when one of them changed.
  void GripperState(Section &gripper, core::TimePoint when, double position, double effort,
                    std::uint64_t command_id) noexcept;
  /// One changed I/O value (`value` is the signal's raw bits).
  void IoChange(Section &bank, core::TimePoint when, std::uint32_t signal_index,
                std::uint64_t value) noexcept;
  /// The Stop instant: its marker row, and a trigger.
  void RecordStop(const Section &arm, SignalStopKind kind, const core::ControllerGoalId &key,
                  core::TimePoint when) noexcept;
  /// A trigger: kind, its stamp on the samples' clock, three reference words
  /// (a goal key, a component) and for a mark its reason (cut at kReasonBytes).
  void Trigger(SignalTrigger kind, core::TimePoint when, std::uint64_t a = 0U,
               std::uint64_t b = 0U, std::uint64_t c = 0U,
               std::string_view reason = {}) noexcept;

  /// A recording that was taken but could not be kept (History did not take
  /// it): counted into the next saved recording's `incidents_not_saved`.
  void NoteNotSaved() noexcept;

  /// The recorder lane's one step (cold): takes the triggers since the last
  /// call, joins those inside an open window, and appends every recording
  /// whose post window has elapsed at `now`. With `close_open` every open or
  /// pending recording is also appended, cut at `now` and marked
  /// `truncated_tail` (clean shutdown). Serialized among callers.
  void Collect(core::TimePoint now, bool close_open, std::vector<SignalRecording> &out);
  /// Readable (a nonblocking eventfd) once a trigger was taken since the
  /// last `ClearWake`: the recorder lane waits on it, never polls.
  int WakeDescriptor() const noexcept { return wake_fd_; }
  void ClearWake() noexcept;
  /// When the open recording's window ends (after `Collect`); none open: empty.
  std::optional<core::TimePoint> NextDue();

  // `application_start_id` is written once, at the trace's top level, as
  // its 16-hex wire form. One page from `cursor` (see MotionTraceCursor):
  // whole rows within `allowance_bytes`, and `next_cursor` while rows
  // remain. A goal no page can hold is returned alone without its
  // trajectory, marked `trajectory_truncated` with its `row_bytes`.
  core::Result<content_identity::CanonicalValue>
  Snapshot(core::ApplicationStartId application_start_id,
           std::size_t allowance_bytes,
           const MotionTraceCursor &cursor = {}) const;

private:
  struct Pending {
    Token token;
    Context context;
  };
  struct Entry {
    TokenPtr token;
    std::optional<Context> context;
    TokenPtr predecessor;
    core::TimePoint attempted_at{};
    std::optional<core::TimePoint> returned_at;
    core::ExecutionPortDispatch disposition{
        core::ExecutionPortDispatch::kEffectUncertain};
    core::ExecutionGoalObservationDTO facts;
    std::optional<core::TimePoint> first_own_feedback;
    std::shared_ptr<const Goal> payload;
    std::size_t bytes{};
    bool replacement{};
    std::optional<core::ExecutionReplacementStartDTO> replacement_start{};
  };
  static constexpr std::size_t kVectors = 7U;
  static constexpr std::size_t kArmHeadWords = 6U;
  struct Group {
    std::vector<SignalRecording::Trigger> triggers;
    std::uint64_t not_listed{};
    core::TimePoint first_ns{};
    core::TimePoint end_ns{};
  };

  static bool Matches(const Token &a, const Token &b) noexcept;
  void Evict(Garbage &garbage);
  std::shared_ptr<void> Charge(std::size_t bytes);
  SectionPtr AddSection(std::string_view name, SignalSectionKind kind,
                        std::vector<std::string> joints, std::size_t signals, double rate_hz,
                        std::size_t rows, std::size_t row_words);
  /// The live sections, in configuration order (cold readers).
  std::vector<SectionPtr> LiveSections() const;
  SignalRecording Extract(const Group &group, core::TimePoint now, bool truncated,
                          const std::vector<SectionPtr> &live);
  // Includes callback tokens, evicted garbage and snapshot-pinned payloads.
  std::shared_ptr<std::atomic<std::size_t>> allocated_ =
      std::make_shared<std::atomic<std::size_t>>(0U);
  // Guards the goal records only; no signal producer takes it.
  mutable std::mutex mutex_;
  // Exactly one bounded snapshot/serialization scratch owner at a time.
  mutable std::mutex snapshot_mutex_;
  std::deque<Pending> pending_;
  std::deque<Entry> goals_;
  std::size_t goal_bytes_{};
  std::uint64_t evicted_{}, omitted_{};
  // Configuration and the cold readers only; no producer takes it.
  mutable std::mutex sections_mutex_;
  std::vector<std::weak_ptr<Section>> sections_;
  std::uint64_t next_section_id_{};
  SeqRing stops_, scales_, triggers_;
  // Serializes `Collect` (the lane and the shutdown flush).
  std::mutex collect_mutex_;
  std::uint64_t next_trigger_{};
  std::optional<Group> open_, pending_group_;
  std::uint64_t incidents_not_saved_{};
  std::uint64_t recording_counter_{};
  mutable std::atomic<std::uint64_t> failures_{0};
  int wake_fd_{-1};
};
} // namespace manyforge::ros2_control_execution
