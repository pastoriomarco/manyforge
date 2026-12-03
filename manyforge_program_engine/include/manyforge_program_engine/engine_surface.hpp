#pragma once

// The engine's process surface toward the Manager (slice S2.5; contract §1
// P1 and P2, §6; runner map manyforge_program_runner/app.py). The sockets
// themselves are the gateway core's classes (program_link.hpp:
// ProgramCommandServer, ProgramStatusPublisher), reached through the small
// transport interfaces below so that this code is tested without sockets.
//
// Threads (none of them is the event loop, and the loop never waits on one):
// - P1 intake: takes each request from the command socket, decodes it, and
//   either posts it to the loop as an OperatorCommand (one memory append,
//   EngineInbox::PostOperatorCommand), answers a read from the surface's
//   last published state, or queues its refusal. It never waits for the
//   loop.
// - P1 replier: sends the queued replies (CommandReplies is the loop's
//   memory hand-off into that queue); it is the one P1 thread that may wait
//   for socket room.
// - P2 writer: takes the frames the loop sent (StatusSink::Send) in order
//   from a FIFO whose capacity is fixed at construction (C3; OD-467 (f): a
//   transition is never replaced by a later frame), encodes and classifies
//   each and hands it to the status publisher. The loop's read-model
//   hand-off (StatusSink::Update, at every change) is the surface's state
//   that P1 reads and P3's cycle projection read (OD-467 (f): before any
//   reply the loop sends after it).
// Each lock is a leaf held for a pointer copy, an append or a swap; no lock
// is held across encoding, a socket or another lock.
//
// Commands are accepted at once and observable (OD-214): the loop's cycle
// owner answers at acceptance; this surface adds no wait and no time limit
// (OD-240). A command is refused here at once, before the loop, when the
// engine is fenced (an internal fault, or no current Manager liveness), when
// it carries no request key (1.15.1), or when it does not decode.

#include "manyforge_program_engine/cycle_owner.hpp"
#include "manyforge_program_engine/records_writer.hpp"
#include "manyforge_program_engine/run_event.hpp"
#include "manyforge_program_engine/types.hpp"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace manyforge::program_engine {

/// P1's formats.
inline constexpr std::string_view kProgramCommandRequestApiVersion =
    "manyforge.program_command.v1";
inline constexpr std::string_view kProgramCommandReplyApiVersion =
    "manyforge.program_command_response.v2";
/// The value of an accepted command (manyforge_headless_api/program_cycle.py).
inline constexpr std::string_view kProgramCommandReplySchema =
    "manyforge.program_command_reply.v1";
/// v3: v2 without `assistant_model_transport_available`,
/// `assistant_snapshot_source_available` and `simulation_control_available`
/// (those ports are no longer the engine's: O13).
inline constexpr std::string_view kProgramRunnerHealthSchema =
    "manyforge.program_runner_health.v3";
/// v3 (OD-455): the standalone records' delivery (Reset outcomes, node
/// counts, flight recorders) in place of v2's forensic captures' (the
/// `program_diagnostic` path is gone); `node_attempts` unchanged.
inline constexpr std::string_view kProgramDiagnosticHealthSchema =
    "manyforge.program_diagnostic_health.v3";
inline constexpr std::string_view kProgramNodeAttemptHealthSchema =
    "manyforge.program_node_attempt_health.v1";
inline constexpr std::string_view kProgramRunIndexSchema =
    "manyforge.program_run_index.v3";
/// The runner's identity in its own answers (runtime.py `owner_id`).
inline constexpr std::string_view kEngineOwnerId = "program-runner";
inline constexpr std::string_view kEngineProducer = "program_runner";
/// Run statuses kept for `read_run` and `runs` (OD-415 NM-4: the runner's
/// `maximum_retained_runs`, 1 to 4096, default 4096; memory only).
inline constexpr std::size_t kMaximumRetainedRunStatuses = 4096U;

// ---------------------------------------------------------------------------
// The published state P1 reads and P3 projects.
// ---------------------------------------------------------------------------

class SurfaceState final : public ValuesSink {
 public:
  /// The newest publication: the frame and its Kernel cycle facts, one
  /// immutable value (CycleFrame), swapped as one pointer.
  using Frame = std::shared_ptr<const CycleFrame>;

  /// `retained_runs`: 1 to kMaximumRetainedRunStatuses (std::invalid_argument
  /// otherwise).
  explicit SurfaceState(std::size_t retained_runs = kMaximumRetainedRunStatuses);
  [[nodiscard]] std::size_t retained_runs() const noexcept { return retained_runs_; }

  /// The read model's newest frame (the loop, at every change:
  /// StatusPublication::Update, OD-467 (f)). A frame whose `run` is set is
  /// also retained as the status of its `program_run_id` (the frame's own),
  /// so a run keeps the last status a frame named it with: its terminal one.
  void SetFrame(Frame frame);
  [[nodiscard]] Frame frame() const;
  /// The newest run status seen for `run` (current or retained).
  [[nodiscard]] std::optional<CanonicalValue> RunStatus(RunId run) const;
  /// The retained run statuses, by run number.
  [[nodiscard]] std::vector<CanonicalValue> Runs() const;
  /// The loop's values for P1's reads (ValuesSink: a pointer swap).
  void PublishValues(CanonicalValue::Object values) override;
  [[nodiscard]] std::shared_ptr<const CanonicalValue> values() const;

 private:
  const std::size_t retained_runs_;
  mutable std::mutex mutex_;
  Frame frame_;
  std::map<RunId, Frame> runs_;
  std::shared_ptr<const CanonicalValue> values_;
};

/// What refuses every operator command at once (the liveness fence and the
/// engine's internal fault, P3). Any thread; memory only.
class CommandFence {
 public:
  virtual ~CommandFence() = default;
  [[nodiscard]] virtual std::optional<TypedError> Refusal() const = 0;
};

// ---------------------------------------------------------------------------
// P2: the status publication.
// ---------------------------------------------------------------------------

/// The status socket's publishing side (ProgramStatusPublisher in
/// production).
class StatusOutlet {
 public:
  virtual ~StatusOutlet() = default;
  /// `program_cycle` is the frame's canonical JSON text.
  virtual void Publish(std::string program_cycle, bool critical) = 0;
};

/// `critical` (contract §6, program_cycle.py `program_cycle_event_class`,
/// exactly): the first frame, a moved `cycle_generation` or
/// `execution_control_revision`, a changed group row (its operator-facing
/// fields) or operator question offer; anything else is `node_progress`.
[[nodiscard]] bool IsCriticalChange(const CanonicalValue *previous,
                                    const CanonicalValue &next);

/// The frames the loop may send ahead of the writer (C3): far above what a
/// turn sends (a few transitions); full is the engine's internal fault.
inline constexpr std::size_t kStatusFrameCapacity = 1024U;

class StatusPublication final : public StatusSink {
 public:
  /// `capacity`: at least 1 (std::invalid_argument otherwise).
  StatusPublication(StatusOutlet &outlet, SurfaceState &state,
                    std::size_t capacity = kStatusFrameCapacity);
  ~StatusPublication() override;
  StatusPublication(const StatusPublication &) = delete;
  StatusPublication &operator=(const StatusPublication &) = delete;

  /// On the loop: the surface's frame set (P1's reads see it at once,
  /// OD-467 (f)); a pointer swap under the surface's leaf lock.
  void Update(Frame frame) override;
  /// On the loop: appended to the writer's FIFO (never replaced or dropped);
  /// a full FIFO throws std::runtime_error, which ends the loop's turn as
  /// the engine's internal fault (C3: never loss, never growth).
  void Send(Frame frame) override;
  /// Starts the writer thread.
  void Start();
  /// Ends the writer; frames not yet written are dropped with the socket.
  void Close();
  /// One writer step (the thread's body; tests call it): false when nothing
  /// was pending.
  bool WritePending();

 private:
  void Write(std::stop_token stop);

  StatusOutlet &outlet_;
  SurfaceState &state_;
  std::mutex mutex_;
  std::condition_variable_any ready_;
  /// The FIFO: a ring of `capacity` slots, allocated at construction.
  std::vector<Frame> frames_;
  std::size_t head_{0U};
  std::size_t count_{0U};
  /// The writer's own (its thread only): the frame last sent.
  Frame previous_;
  std::jthread writer_;
};

// ---------------------------------------------------------------------------
// P1: the command intake and its replies.
// ---------------------------------------------------------------------------

struct CommandRequest {
  std::uint64_t token{};
  std::string bytes;
};

/// The command socket (ProgramCommandServer in production).
class CommandTransport {
 public:
  virtual ~CommandTransport() = default;
  /// The next request; nullopt once closed. Waits without a time limit.
  [[nodiscard]] virtual std::optional<CommandRequest> Next() = 0;
  /// Sends the reply and closes its connection; may wait for socket room.
  virtual void Reply(std::uint64_t token, std::string bytes) = 0;
};

/// The engine-side facts of the `health` and `diagnostic_health` reads.
struct SurfaceFacts {
  std::string application_start_id;
  /// diagnostics.py `health()` of the node-attempt and the standalone
  /// record deliveries (the RecordsWriter in production).
  std::function<DeliveryHealth()> attempt_health;
  std::function<DeliveryHealth()> record_health;
};

class ProgramCommandIntake final : public CommandReplies {
 public:
  using Poster = std::function<void(OperatorCommand)>;

  ProgramCommandIntake(CommandTransport &transport, Poster post,
                       const SurfaceState &state, const CommandFence &fence,
                       SurfaceFacts facts);
  ~ProgramCommandIntake() override;
  ProgramCommandIntake(const ProgramCommandIntake &) = delete;
  ProgramCommandIntake &operator=(const ProgramCommandIntake &) = delete;

  /// Starts the intake and replier threads. The transport must be started.
  void Start();
  /// Ends both threads (the transport is closed first by its owner, which
  /// ends a waiting Next). Replies not yet sent are dropped: their
  /// connections close with the transport.
  void Close();

  // --- CommandReplies (the loop's cycle owner): memory hand-offs. ---
  void Accepted(std::uint64_t reply_id, CanonicalValue::Object row) override;
  void Refused(std::uint64_t reply_id, TypedError refusal) override;
  void Answered(std::uint64_t reply_id, CanonicalValue value) override;

  /// One request (the intake thread's body; tests call it).
  void Dispatch(CommandRequest request);
  /// Sends every queued reply (the replier's body; tests call it).
  std::size_t SendQueued();

 private:
  struct Reply {
    std::uint64_t token{};
    CanonicalValue envelope;
  };
  void Queue(std::uint64_t token, CanonicalValue envelope);
  void QueueValue(std::uint64_t token, CanonicalValue value);
  void QueueError(std::uint64_t token, const TypedError &error);
  [[nodiscard]] CanonicalValue Health() const;
  [[nodiscard]] CanonicalValue DiagnosticHealth() const;
  void Intake(std::stop_token stop);
  void Replier(std::stop_token stop);

  CommandTransport &transport_;
  const Poster post_;
  const SurfaceState &state_;
  const CommandFence &fence_;
  const SurfaceFacts facts_;
  std::mutex mutex_;
  std::condition_variable_any ready_;
  std::deque<Reply> replies_;
  std::jthread intake_;
  std::jthread replier_;
};

}  // namespace manyforge::program_engine
