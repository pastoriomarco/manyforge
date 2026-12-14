#pragma once

#include <manyforge_component_manager/manager_liveness_transport.hpp>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/cell_admission.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/host_management_generated.h>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace manyforge::component_manager::detail {

/// The host's `rejected` answer to a liveness renewal (host_liveness.fbs
/// HostLivenessRejection): its typed problem, and the reason the host named.
class ManagerLivenessRpcRejection final : public manyforge::core::ProblemError {
 public:
  explicit ManagerLivenessRpcRejection(
      manyforge::link::HostLivenessRejectionReason reason);

  [[nodiscard]] manyforge::link::HostLivenessRejectionReason reason()
      const noexcept {
    return reason_;
  }

 private:
  manyforge::link::HostLivenessRejectionReason reason_;
};

// Private child-exit projection on the existing dedicated channel. A response
// proves servicing; only changed real phase/milestone facts prove progress.
// OD-187 (3): status is served from the start of the shutdown, and the
// planned Halt is a phase. On the wire: host_management.fbs
// HostShutdownProgressQuery / HostShutdownProgress (the phase numbers are
// HostShutdownPhase's).
enum class NativeShutdownPhase : unsigned {
  kRunning,
  kGroupRetirement,
  kExecutionDrain,
  kProjectionDrain,
  kKernelDestruction,
  kPreparedCompositionDestruction,
  kRetiredCompositionDestruction,
  kActiveCompositionDestruction,
  kFailedCompositionDestruction,
  kProjectionDestruction,
  kLivenessReceiverDestruction,
  kSchedulerOwnerRelease,
  kFenceOwnerDestruction,
  kServicingLaneDrain,
  // The host's planned Halt, its first shutdown step.
  kPlannedHalt
};
struct NativeShutdownProgress final {
  std::string runtime_epoch;
  NativeShutdownPhase phase{NativeShutdownPhase::kRunning};
  std::size_t completed_workers{};
  std::size_t total_groups{};
  std::size_t pending_groups{};
  std::size_t signalled_groups{};
  std::size_t escalated_groups{};
  std::size_t reaped_groups{};
  std::size_t drained_groups{};
  std::size_t unknown_groups{};
  int pending_pid{-1};
  bool operator==(const NativeShutdownProgress &) const = default;
};
[[nodiscard]] std::string_view
NativeShutdownPhaseName(NativeShutdownPhase phase);

// Sole projection of the existing teardown caller's facts; no status poll
// increments a counter, drains a process or accesses a borrowed runtime.
class NativeShutdownProjection final {
public:
  explicit NativeShutdownProjection(std::string epoch) {
    value_.runtime_epoch = std::move(epoch);
  }
  void Enter(NativeShutdownPhase phase) {
    std::lock_guard lock(mutex_);
    value_.phase = phase;
  }
  void WorkerJoined() {
    std::lock_guard lock(mutex_);
    ++value_.completed_workers;
  }
  void Groups(std::size_t total, std::size_t pending, std::size_t signalled,
              std::size_t escalated, std::size_t reaped, std::size_t drained,
              std::size_t unknown, int pid) {
    std::lock_guard lock(mutex_);
    value_.total_groups = total;
    value_.pending_groups = pending;
    value_.signalled_groups = signalled;
    value_.escalated_groups = escalated;
    value_.reaped_groups = reaped;
    value_.drained_groups = drained;
    value_.unknown_groups = unknown;
    value_.pending_pid = pid;
  }
  [[nodiscard]] NativeShutdownProgress Read() const {
    std::lock_guard lock(mutex_);
    return value_;
  }
  void EnterDuringShutdown(NativeShutdownPhase phase) {
    std::lock_guard lock(mutex_);
    if (value_.phase != NativeShutdownPhase::kRunning)
      value_.phase = phase;
  }

private:
  mutable std::mutex mutex_;
  NativeShutdownProgress value_;
};
// Declared immediately after its actual owner: reports entry before that
// owner's destructor. A later phase comes only after actual return.
template <typename Owner> struct NativeShutdownOwnerPhase final {
  NativeShutdownProjection &projection;
  NativeShutdownPhase phase;
  Owner &owner;
  ~NativeShutdownOwnerPhase() {
    if constexpr (requires { static_cast<bool>(owner); }) {
      if (!owner)
        return; // An absent owner has no destructor work to report.
    }
    projection.EnterDuringShutdown(phase);
  }
};

enum class ManagerLivenessCommandClass {
  kEffectful,
  kStop,
  kReadOnly,
};

/// Child-local, initially closed ordinary-command admission.
class ManagerLivenessCommandAdmission final {
 public:
  void Open() {
    std::lock_guard lock(mutex_);
    open_ = true;
  }

  [[nodiscard]] bool open() const {
    std::lock_guard lock(mutex_);
    return open_;
  }

  [[nodiscard]] bool Allows(const ManagerLivenessCommandClass command) const {
    return command != ManagerLivenessCommandClass::kEffectful || open();
  }

  void CloseForRequiredSetRebind() {
    std::lock_guard lock(mutex_);
    open_ = false;
  }

 private:
  mutable std::mutex mutex_;
  bool open_{};
};

/// Owns the receiver for the full managed-child lifetime.
class ChildOwnedManagerLivenessReceiver final {
 public:
  void Install(
      manyforge::core::ManagerLivenessReceiverConfig config,
      manyforge::core::IManagerLivenessObservationPort& observation_port) {
    if (receiver_ != nullptr) {
      throw manyforge::core::ProblemError("receiver",
                                          manyforge::core::ProblemKind::not_allowed);
    }
    receiver_ = std::make_unique<manyforge::core::ManagerLivenessReceiver>(
        std::move(config), observation_port);
  }

  [[nodiscard]] manyforge::core::ManagerLivenessReceiver* get() noexcept {
    return receiver_.get();
  }

 private:
  std::unique_ptr<manyforge::core::ManagerLivenessReceiver> receiver_;
};

// =========================================================================
// The execution host's child channels (OD-470 (aa)): fd 3, the management
// channel (host_management.fbs, root HostManagementFrame "MFHM"), and fd 4,
// the liveness channel (host_liveness.fbs, root HostLivenessFrame "MFHL").
// One mapping of each message to its DTO, used by both ends (the Manager's
// adapter and the execution host). Encoders: one per producing thread and
// side (OD-470 (ax)), cold (catalog::k<Root>ReservedUpFront); the frame is
// returned as its bytes. A frame that cannot be encoded (over the root's byte
// bound, a missing required member) or a value that breaks its DTO's rules
// throws a typed problem (OD-516 (3.1)).
// =========================================================================

/// The verified frame of `bytes` (its file identifier, the root's verifier
/// bounds), or nullptr when the bytes are not one.
[[nodiscard]] const manyforge::link::HostManagementFrame *
VerifiedHostManagementFrame(std::string_view bytes) noexcept;
[[nodiscard]] const manyforge::link::HostLivenessFrame *
VerifiedHostLivenessFrame(std::string_view bytes) noexcept;

/// The first frame each way on each channel (OD-470 (j)): `role`, the
/// application start's 16-hex text, this build's schema version.
[[nodiscard]] std::string EncodeHostManagementHello(
    manyforge::link::Role role, std::string_view application_start_id);
[[nodiscard]] std::string EncodeHostLivenessHello(
    manyforge::link::Role role, std::string_view application_start_id);
/// Whether `hello` is `role`'s, at `application_start_id`, of `schema_version`.
[[nodiscard]] bool HelloMatches(const manyforge::link::Hello &hello,
                                manyforge::link::Role role,
                                std::string_view application_start_id,
                                std::uint32_t schema_version) noexcept;

// --- fd 3: the Manager's requests without members, and the shutdown progress

[[nodiscard]] std::string EncodeHostStatusQuery();
[[nodiscard]] std::string EncodeHostShutdownRequest();
/// The reply frame of `bytes` when they are a verified fd-3 reply, else
/// nullptr (a refusal, an error frame, another message or other bytes).
[[nodiscard]] const manyforge::link::HostManagementReplyFrame *
HostManagementReplyOf(std::string_view bytes) noexcept;

[[nodiscard]] std::string
EncodeShutdownProgressQuery(std::string_view runtime_epoch);
/// The host's reply; refuses a progress that breaks its consistency rules.
[[nodiscard]] std::string
EncodeShutdownProgressReply(const NativeShutdownProgress &progress);
/// The progress of a reply, under the same consistency rules.
[[nodiscard]] NativeShutdownProgress
ReadShutdownProgress(const manyforge::link::HostShutdownProgress &progress);

// --- fd 4: the Manager-liveness renewal

/// `rows` (OD-499 (46), C8): `full_set` carries every row of the required
/// set; `own_row` only the receiver's own row (the host keeps the full set it
/// installed and uses it while the digest is equal).
[[nodiscard]] std::string
EncodeManagerLivenessRenewal(const ManagerLivenessTransportRequestDTO &request,
                             manyforge::link::HostLivenessRequiredRows rows);
/// The renewal as carried: its `required_set` holds the rows the frame
/// carries (with `own_row`, the receiver's own row only).
[[nodiscard]] ManagerLivenessTransportRequestDTO
ReadManagerLivenessRenewal(const manyforge::link::HostLivenessRenewalRequest &request);
[[nodiscard]] std::string EncodeManagerLivenessRenewalReply(
    const manyforge::core::ManagerLivenessObservationDTO &observation);
[[nodiscard]] std::string
EncodeManagerLivenessRejection(manyforge::link::HostLivenessRejectionReason reason);
[[nodiscard]] manyforge::core::ManagerLivenessObservationDTO
ReadManagerLivenessObservation(const manyforge::link::HostLivenessObservation &observation);
/// A renewal's reply: its observation; ManagerLivenessRpcRejection for the
/// host's rejection; a typed problem for any other bytes.
[[nodiscard]] manyforge::core::ManagerLivenessObservationDTO
DecodeManagerLivenessRenewalReply(std::string_view bytes);

// --- fd 4: the two cell-admission commands of the liveness lane

[[nodiscard]] std::string EncodeCellAdmissionReadinessUpdate(
    const manyforge::core::CellAdmissionReadinessSnapshotDTO &snapshot);
[[nodiscard]] manyforge::core::CellAdmissionReadinessSnapshotDTO
ReadCellAdmissionReadiness(const manyforge::link::CellAdmissionReadinessSnapshot &snapshot);
[[nodiscard]] std::string EncodeCellAdmissionLivenessPublication(
    const manyforge::core::ManagerLivenessObservationDTO &observation);

/// The answer to one of the two commands: `cell_admission_publish_liveness`'s
/// success (monostate), `cell_admission_update_readiness`'s admission, or the
/// Kernel's refusal.
using LivenessAdmissionReply =
    std::variant<std::monostate, manyforge::core::AuthoringAdmissionDTO,
                 manyforge::core::ErrorDTO>;
[[nodiscard]] std::string
EncodeLivenessAdmissionReply(manyforge::link::HostLivenessAdmissionCommand command,
                             const LivenessAdmissionReply &reply);
/// The answer to `command`; a typed problem for any other bytes (a
/// rejection, the other command's answer, a malformed frame).
[[nodiscard]] LivenessAdmissionReply
DecodeLivenessAdmissionReply(std::string_view bytes,
                             manyforge::link::HostLivenessAdmissionCommand command);

[[nodiscard]] manyforge::core::ErrorDTO
ReadExecutionError(const manyforge::link::LinkError &error);

}  // namespace manyforge::component_manager::detail
