#pragma once

// The engine's liveness answers to the Manager (P3, slice S2.5; contract §1
// and §7 `manyforge.program_runner_liveness.v3`; OD-411 R19; OD-418 (3);
// OD-121; DL-31; wire p3.fbs "MFP3", OD-470 (j), (v), (ay)). Runner map:
// manyforge_program_runner/liveness.py.
//
// What it is: the Manager's probes and heartbeats (one P3Frame each way per
// connection, ProgramLivenessServer) are answered here, on the liveness
// server's own thread, from memory only: the engine's fault and the event
// loop's progress. The loop is never asked, so a loop that hangs still has
// its packets answered, with a progress counter that no longer moves. The
// Program cycle's facts are not in the answers: the Manager derives them from
// its P2 state (OD-470 (ay), p3.fbs P3ProbeAck).
//
// - Reading: a packet is a verified P3Frame read with the generated
//   accessors. A root of another schema version is answered with the P3
//   error frame `link_schema_version_mismatch` (OD-470 (j), (v)); every
//   other refused packet is dropped without a reply, one log line per
//   distinct refusal in a row (I-111).
// - Manager presence (DL-31, OD-121 (1)): reports never expire. A quiet or
//   lost Manager closes, fences and stops nothing here; there is no timer.
//   Commands are fenced only until the Manager's first reconciled heartbeat
//   (the policy `manyforge.program-runner.manager-presence.v1`, unchanged),
//   and by the engine's own fault.
// - The engine's internal error (OD-411 R19): a component fault of the
//   engine. It is latched here as the liveness fault (`runner_fault`, code
//   `program_engine_internal_error`), fences every command and never clears
//   in this application start; the Manager treats it as any component fault.
//   A value-publication fault (`program_bbkey_publication_failed`) keeps its
//   latch and its clearing by reference (OD-267), for the run owner. A lost
//   engine link latches its connection-lost code (OD-470 (bd) 99).
// - A silent engine (OD-418 (3)): every answer carries
//   `engine_progress {counter, work_pending}`. `counter` counts the loop's
//   completed turns; `work_pending` is true while a turn runs or something
//   waits to be read by the loop (N7). The Manager flags the engine silent
//   when work is pending and the counter has not moved for 5 s; the engine
//   adds no timer and no restart machinery.

#include "manyforge_program_engine/engine_surface.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/run_owner.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/p3_generated.h>

#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace manyforge::program_engine {

/// The engine's internal-error fault (contract §7).
inline constexpr std::string_view kEngineInternalErrorCode =
    core::error_codes::kProgramEngineInternalError;
inline constexpr std::string_view kPublicationFaultCode =
    core::error_codes::kProgramBbkeyPublicationFailed;

// The loop's progress (OD-418 (3)) is event_loop.hpp's LoopProgress: its
// turns and whether work is pending (a turn runs, or the loop's epoll set
// has something to read: N7, a poll of the epoll descriptor, read-only).

struct LivenessIdentity {
  std::string cell_id;
  std::string runtime_unit_id{std::string(kEngineOwnerId)};
  /// The application start identity's text.
  std::string runtime_epoch;
};

/// The latched runner fault (p3.fbs P3RunnerFault): its code, its typed error
/// (reason and details; the fault's cause) and its reference (sha256 of the
/// canonical JSON `{code, reason, details}`, OD-517 E-2's identity value).
struct RunnerFault {
  link::P3RunnerFaultCode code{link::P3RunnerFaultCode::program_engine_internal_error};
  TypedError error;
  std::string reference;
};

/// The status members of a heartbeat acknowledgement (P3HeartbeatAck).
struct LivenessStatus {
  std::uint64_t receiver_status_sequence{0U};
  bool current{false};
  bool command_fenced{true};
  std::optional<RunnerFault> fault;
};

class EngineLiveness final : public CommandFence, public PublicationFaultLatch {
 public:
  /// `manager_presence`: P3 is served (the launchers always configure it);
  /// without it only the fault fences commands (the runner's rule).
  EngineLiveness(LivenessIdentity identity, const LoopProgress &progress, LogSink &log,
                 bool manager_presence);

  /// One request packet (a P3Frame); its reply (a P3Frame), or nullopt
  /// (refused: no reply, one log line per distinct refusal in a row). The
  /// server's thread only.
  [[nodiscard]] std::optional<std::string> Handle(std::string_view packet);

  // --- CommandFence (P1). ---
  [[nodiscard]] std::optional<TypedError> Refusal() const override;

  /// The engine's internal error: latched, never cleared, replaces a
  /// publication fault.
  void LatchInternalError(const TypedError &fault) override;
  /// A value-publication fault (OD-267), latched while no fault is: its
  /// reference, or nullopt when another fault is held. The fault's error is
  /// kept whole.
  [[nodiscard]] std::optional<std::string> LatchPublicationFault(const TypedError &fault) override;
  /// Clears exactly the latched publication fault with this reference.
  bool ClearPublicationFault(std::string_view reference) override;
  /// A lost engine link (OD-470 (bd)): latched as the internal error is
  /// (replaces a publication fault, never cleared), unless a fault that is
  /// never cleared is already held. Its code is the lost link's p3.fbs
  /// P3RunnerFaultCode connection-lost code; the link's error is the cause.
  void LatchLinkFault(LinkId link, const TypedError &fault) override;

  /// The status a heartbeat acknowledgement carries now.
  [[nodiscard]] LivenessStatus Status() const;

 private:
  /// The reply's bytes (the encoder's, valid until the next call); a
  /// refusal throws std::invalid_argument with its text.
  [[nodiscard]] std::span<const std::uint8_t> Respond(const link::P3Frame &request);
  [[nodiscard]] std::span<const std::uint8_t> Mismatch(std::uint32_t version);
  [[nodiscard]] LivenessStatus StatusLocked() const;
  /// Latches the fault unless `keep` says the held one stays: its
  /// reference, or nullopt.
  template <class Keep>
  std::optional<std::string> Latch(link::P3RunnerFaultCode code, const TypedError &fault, Keep keep);
  void Bump();

  const LivenessIdentity identity_;
  const LoopProgress &progress_;
  LogSink &log_;
  const bool manager_presence_;
  /// The server's thread only: one reply at a time, reserved at the P3 bound.
  link::Encoder encoder_;
  /// The last refusal logged (the serving thread's own).
  std::string last_rejection_;

  mutable std::mutex mutex_;
  std::uint64_t receiver_status_sequence_{1U};
  bool current_{false};
  std::optional<RunnerFault> fault_;
};

}  // namespace manyforge::program_engine
