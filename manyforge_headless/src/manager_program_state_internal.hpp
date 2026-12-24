#pragma once

// The Manager's Program status (OD-470 (bd) 96, (w), (ay)): the engine's
// P2 stream held with the FlatBuffers object API (Manager only, display
// path; the engine and every hot path read verified views):
//
// - The snapshot (P2Snapshot) is unpacked into the held `program_cycle`;
//   each delta (P2Delta) is applied to it in order, as p2.fbs says (the
//   sections it carries replace or update their full-form counterparts,
//   node entries keyed by the run's node ids, the five copies derived).
//   `sequence` is strictly increasing; a gap, a node rank outside the run's
//   ids or a delta before the snapshot is a P2 link fault (Apply false).
// - From that state it answers the four P1 status reads the engine no
//   longer serves (p1.fbs "Manager": cycle_status, read_run,
//   read_runtime_controls, runs) with 0.4.1's answers and refusals
//   (engine_surface.cpp:525-649 of the 0.4.1 tree), each reply's
//   `status_sequence` the state's sequence (M10), and the Kernel's cycle
//   facts (P3, OD-470 (ay)) and the run-readiness cycle facts.
// - Ended runs move here from the engine's SurfaceState with the same count
//   (kMaximumRetainedRunStatuses, the run shown now included): a run's last
//   shown status is kept when its run is closed or replaced, the oldest run
//   number dropped first.
//
// Threads: the program link's thread is the only writer (Opened, Apply,
// Lose); every other member is read from any thread. One leaf lock, held
// for memory work only (unpacking, applying, encoding an answer), never
// across I/O or a wait.

#include "manager_link_error_internal.hpp"
#include "manyforge_headless/run_readiness.hpp"

#include <manyforge_core/types/cell_admission.hpp>
#include <manyforge_link_schema/p1_reply_generated.h>
#include <manyforge_link_schema/p2_generated.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace manyforge::headless::detail {

/// Run statuses kept for `read_run` and `runs` (0.4.1
/// engine_surface.hpp:79-81 kMaximumRetainedRunStatuses, moved here with the
/// reads, OD-470 (w)).
inline constexpr std::size_t kMaximumRetainedRunStatuses = 4096U;

/// The producer of the engine's own refusals, kept on the answers the
/// Manager now gives in its place (wire equivalence).
inline constexpr std::string_view kRunnerProducer = "program_runner";

/// A refusal of `producer` (default: the runner's): `code` with `reason` when
/// the condition has one, its details arm the code's own (OD-520 (1)).
[[nodiscard]] LinkError ProgramError(std::string_view code,
                                     std::optional<link::ErrorReason> reason = std::nullopt,
                                     std::string_view producer = kRunnerProducer);

// --- Frames the Manager writes (cold path; one builder per call) ----------

/// `P1Request{hello}` (P1, role manager).
[[nodiscard]] std::string EncodeP1RequestHello(std::string_view application_start_id);
/// `P1Request{error}`: the Manager's error frame on P1 before it closes it.
[[nodiscard]] std::string EncodeP1RequestError(const LinkError &error);
/// `P1Reply{hello}` (M1, role manager).
[[nodiscard]] std::string EncodeP1ReplyHello(std::string_view application_start_id);
/// `P1Reply{error}`: an M1 connection's error frame.
[[nodiscard]] std::string EncodeP1ReplyError(const LinkError &error);
/// `P1Reply{reply{ok: false, error}}` without request_id (M1).
[[nodiscard]] std::string EncodeP1Refusal(const LinkError &error,
                                          std::uint64_t status_sequence);
/// `P2Frame{hello}` (P2 subscriber and M2 server, role manager).
[[nodiscard]] std::string EncodeP2Hello(std::string_view application_start_id);
/// `P2Frame{error}`: the error frame that ends a P2 or M2 connection.
[[nodiscard]] std::string EncodeP2Error(const LinkError &error);

/// The P1 request frame of a verified M1 `request` (its frame without
/// request_id) with request_id {slot, generation} (OD-470 (bd) 95). The M1
/// message's bytes are copied once, unchanged, to the new buffer's end; a new
/// P1Request / P1RequestFrame / P1RequestId is written in front of them,
/// whose `request` refers to the M1 command table where it lies: nothing of
/// the command is re-encoded.
[[nodiscard]] std::string WithRequestId(std::string_view m1,
                                        const link::P1RequestFrame &request,
                                        std::uint8_t slot, std::uint64_t generation);
/// The M1 reply of a verified P1 `reply` (with request_id): its bytes copied
/// once, unchanged, with a new P1Reply / P1ReplyFrame in front that carries
/// `status_sequence`, `ok`, and refers to the same `value` and `error`, without
/// request_id (p1_reply.fbs: absent on M1).
[[nodiscard]] std::string WithoutRequestId(std::string_view p1,
                                           const link::P1ReplyFrame &reply);

/// Verified roots (the generated verifier with the catalog's depth and table
/// options), or null.
[[nodiscard]] const link::P1Request *VerifiedP1Request(std::string_view bytes);
[[nodiscard]] const link::P1Reply *VerifiedP1Reply(std::string_view bytes);
[[nodiscard]] const link::P2Frame *VerifiedP2Frame(std::string_view bytes);

/// The p2.fbs P2CycleScalars members the P2 stream carries for the Manager
/// only (KernelCycleStatus reads them): every `program_cycle` view leaves
/// them out, the M1 `cycle_status` answer and the M2 frames given to Python
/// alike (OD-515 (A3)).
inline constexpr std::string_view kManagerOnlyCycleMembers[] = {"accepted_reset",
                                                                "claimed_program_run_id"};

/// One of the four status reads the Manager answers (p1.fbs "Manager").
[[nodiscard]] bool IsStatusRead(link::P1Command command) noexcept;

class ProgramStatus final {
 public:
  ProgramStatus();
  ~ProgramStatus();
  ProgramStatus(const ProgramStatus &) = delete;
  ProgramStatus &operator=(const ProgramStatus &) = delete;

  // --- The program link's thread ---------------------------------------------

  /// The engine's P2 Hello: its application start (the `runs` answer's).
  void Opened(std::string application_start_id);
  /// One verified P2 snapshot or delta, in order. False: not applicable (a
  /// second snapshot, a delta before the snapshot or out of sequence, a node
  /// rank outside the run's ids, a change without a run): the caller's P2
  /// link fault.
  [[nodiscard]] bool Apply(const link::P2Frame &frame);
  /// The P2 link ended: the held state is dropped and every read answers
  /// `error` from now on.
  void Lose(LinkError error);

  // --- Any thread ------------------------------------------------------------

  /// A snapshot has been applied and the link is not lost.
  [[nodiscard]] bool held() const;
  /// The last applied P2 sequence (0 before the snapshot).
  [[nodiscard]] std::uint64_t sequence() const;
  /// The P2 link's end, once lost.
  [[nodiscard]] std::optional<LinkError> lost() const;
  /// The M2 snapshot of the held state (P2Frame bytes, `sequence` the last
  /// applied one so relayed deltas continue it); empty while none is held.
  [[nodiscard]] std::string Snapshot() const;
  /// The M1 reply (P1Reply bytes, no request_id) to one status read
  /// (`request`'s command is IsStatusRead), answered from the held state.
  [[nodiscard]] std::string Answer(const link::P1RequestFrame &request) const;
  /// The Kernel's cycle facts (0.4.1 engine_liveness.cpp ProjectCycle /
  /// CycleOwner::KernelCycleStatus): nullopt while no state is held. Throws
  /// std::runtime_error for a status the Kernel would refuse (as
  /// RequiredProgramCycleStatus did).
  [[nodiscard]] std::optional<core::ProgramCycleStatusDTO> KernelCycleStatus() const;
  /// The held cycle's generation while it is `idle_after_reset`; none in any
  /// other state and while no state is held.
  [[nodiscard]] std::optional<std::uint64_t> IdleCycleGeneration() const;
  /// The claimed run's last starting, running or stopping cycle: the run a
  /// Runner loss is attributed to when no heartbeat has seen it yet. Kept
  /// after the run's end and after `Lose`; none once a Reset or another cycle
  /// follows.
  [[nodiscard]] std::optional<core::ProgramCycleStatusDTO> LastActiveCycle() const;
  /// The run-readiness cycle facts {state, resume_halt_allowed}; unknown
  /// `program_control_state_synchronizing` before the first snapshot,
  /// `program_control_source_unavailable` once the link is lost.
  [[nodiscard]] RunReadinessCycle RunCycle() const;

 private:
  struct State;
  mutable std::mutex mutex_;
  std::unique_ptr<State> state_;
};

}  // namespace manyforge::headless::detail
