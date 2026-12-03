#pragma once

// The engine's liveness answers to the Manager (P3, slice S2.5; contract §1
// and §7 `manyforge.program_runner_liveness.v3`; OD-411 R19; OD-418 (3);
// OD-121; DL-31). Runner map: manyforge_program_runner/liveness.py.
//
// What it is: the Manager's probes and heartbeats (one packet each way per
// connection, ProgramLivenessServer) are answered here, on the liveness
// server's own thread, from memory only: the last published cycle (P2's
// state), the engine's fault and the event loop's progress. The loop is
// never asked, so a loop that hangs still has its packets answered, with a
// progress counter that no longer moves.
//
// - Manager presence (DL-31, OD-121 (1)): reports never expire. A quiet or
//   lost Manager closes, fences and stops nothing here; there is no timer.
//   Commands are fenced only until the Manager's first reconciled heartbeat
//   (the runner's policy `manyforge.program-runner.manager-presence.v1`,
//   unchanged), and by the engine's own fault.
// - The engine's internal error (OD-411 R19): a component fault of the
//   engine. It is latched here as the liveness fault (`runner_fault`, code
//   `program_engine_internal_error`), fences every command and never clears
//   in this application start; the Manager treats it as any component fault.
//   The tick-worker fault code is gone with the tick pool (D19, OD-411 R25).
//   A value-publication fault (`program_bbkey_publication_failed`) keeps its
//   latch and its clearing by reference (OD-267), for the run owner.
// - A silent engine (OD-418 (3)): every answer carries
//   `engine_progress {counter, work_pending}`. `counter` counts the loop's
//   completed turns; `work_pending` is true while a turn runs or a post
//   waits for one. The Manager flags the engine silent when work is pending
//   and the counter has not moved for 5 s, and does the rest (refusals with
//   `program_engine_silent`, the latch until the operator clears it). The
//   engine adds no timer and no restart machinery.
//
// v3 against v2: the cycle state `recovery_required` is gone (OD-411 R2);
// the fault code `program_tick_worker_failed` is gone; the internal-error
// fault and `engine_progress` are new. The cycle projection keeps its six
// members: the cycle owner's KernelCycleStatus, published with each frame in
// the same immutable value (CycleFrame; `accepted_reset` is not a frame
// member), checked as the runner's projection was.

#include "manyforge_program_engine/engine_inbox.hpp"
#include "manyforge_program_engine/engine_surface.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/run_owner.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace manyforge::program_engine {

inline constexpr std::string_view kLivenessApiVersion =
    "manyforge.program_runner_liveness.v3";
inline constexpr std::string_view kLivenessStatusSchema =
    "manyforge.program_runner_liveness_status.v3";
inline constexpr std::string_view kLivenessPolicyId =
    "manyforge.program-runner.manager-presence.v1";
inline constexpr std::string_view kLivenessPolicyRevision = "1";
/// The engine's internal-error fault (contract §7).
inline constexpr std::string_view kEngineInternalErrorCode =
    core::error_codes::kProgramEngineInternalError;
inline constexpr std::string_view kPublicationFaultCode =
    core::error_codes::kProgramBbkeyPublicationFailed;

// ---------------------------------------------------------------------------
// The loop's progress (OD-418 (3)).
// ---------------------------------------------------------------------------

struct LoopProgress {
  /// Completed turns, saturated at 2^53 - 1.
  std::atomic<std::uint64_t> turns{0U};
  std::atomic<bool> in_turn{false};
  /// A post signalled the loop since its last turn began.
  std::atomic<bool> signalled{false};

  [[nodiscard]] bool work_pending() const noexcept {
    return in_turn.load(std::memory_order_acquire) ||
           signalled.load(std::memory_order_acquire);
  }
};

/// The inbox's waiter, marking each post as pending work.
class ProgressWaiter final : public LoopWaiter {
 public:
  ProgressWaiter(LoopWaiter &inner, LoopProgress &progress)
      : inner_(inner), progress_(progress) {}
  void Signal() noexcept override {
    progress_.signalled.store(true, std::memory_order_release);
    inner_.Signal();
  }
  void Wait(std::optional<Nanoseconds> deadline) override { inner_.Wait(deadline); }

 private:
  LoopWaiter &inner_;
  LoopProgress &progress_;
};

/// Runs the loop until `stop`, counting its turns. An exception out of a
/// turn is the engine's internal error (OD-411 R19): `on_internal_error` is
/// called once with its text, and the loop turns no more (its state is not
/// trusted after it); the process stays up, answering P1 reads and P3, until
/// `stop`. Nothing terminates by design.
void DriveLoop(EventLoop &loop, LoopWaiter &waiter, LoopProgress &progress,
               const std::atomic<bool> &stop,
               const std::function<void(std::string)> &on_internal_error);

// ---------------------------------------------------------------------------
// P3.
// ---------------------------------------------------------------------------

struct LivenessIdentity {
  std::string cell_id;
  std::string runtime_unit_id{std::string(kEngineOwnerId)};
  /// The application start identity's text.
  std::string runtime_epoch;
};

class EngineLiveness final : public CommandFence, public PublicationFaultLatch {
 public:
  /// `manager_presence`: P3 is served (the launchers always configure it);
  /// without it only the fault fences commands (the runner's rule).
  EngineLiveness(LivenessIdentity identity, const SurfaceState &state,
                 const LoopProgress &progress, LogSink &log, bool manager_presence);

  /// One request packet; its reply, or nullopt (refused: no reply, one log
  /// line per distinct refusal in a row).
  [[nodiscard]] std::optional<std::string> Handle(std::string_view packet);

  // --- CommandFence (P1 intake). ---
  [[nodiscard]] std::optional<TypedError> Refusal() const override;

  /// The engine's internal error: latched, never cleared, replaces a
  /// publication fault. The message is cut to 1024 bytes of NFC text.
  void LatchInternalError(std::string message);
  /// A value-publication fault (OD-267), latched while no fault is: its
  /// reference, or nullopt when another fault is held.
  [[nodiscard]] std::optional<std::string> LatchPublicationFault(std::string message) override;
  /// Clears exactly the latched publication fault with this reference.
  bool ClearPublicationFault(std::string_view reference) override;

  /// The status members of a heartbeat acknowledgement.
  [[nodiscard]] CanonicalValue::Object Status() const;
  /// The cycle projection (throws std::invalid_argument when the published
  /// cycle cannot be projected; the packet is then refused).
  [[nodiscard]] CanonicalValue ProjectCycle() const;

 private:
  [[nodiscard]] CanonicalValue Respond(const CanonicalValue &request);
  [[nodiscard]] CanonicalValue Progress() const;
  [[nodiscard]] CanonicalValue::Object StatusLocked() const;
  void Bump();

  const LivenessIdentity identity_;
  const SurfaceState &state_;
  const LoopProgress &progress_;
  LogSink &log_;
  const bool manager_presence_;

  mutable std::mutex mutex_;
  std::uint64_t receiver_status_sequence_{1U};
  bool current_{false};
  std::optional<CanonicalValue> fault_;
  std::string fault_reference_;
  /// The last refusal logged (the serving thread's own).
  std::string last_rejection_;
};

}  // namespace manyforge::program_engine
