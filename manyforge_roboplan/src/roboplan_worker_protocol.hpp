#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <manyforge_roboplan/process_contained_candidate_client.hpp>

namespace manyforge::roboplan_backend::worker_protocol {

inline constexpr std::uint32_t kFrameMagic = 0x4d465750U;  // MFWP
/// v16: scene meshes are read by their captured content digest from the
/// scene content root (OD-335). v17: the mesh shape carries that digest
/// (its one carrier); the geometry row no longer does. v18: every error in a
/// frame is the one generated typed `link::LinkError` (OD-517 H-4(a)), and a
/// protocol-error frame carries a typed kind and the mesh identity instead of
/// prefixed text. v19 adds the speculative join request and cut result.
/// v20: the worker reads the cancel word (kCancelWordDescriptor) and answers
/// a cancelled request instead of being killed (OD-603).
inline constexpr std::uint16_t kProtocolVersion = 20U;
inline constexpr int kProtocolDescriptor = 3;
/// Worker-reserved duplicate of the scene content (activation) root directory.
inline constexpr int kSceneContentRootDescriptor = 9;
/// Worker-reserved shared memory holding the CancelWord.
inline constexpr int kCancelWordDescriptor = 10;

/// The cancel word the client shares with its worker (one memfd page for the
/// client's lifetime, inherited by every worker generation as
/// kCancelWordDescriptor). Requests are numbered by the client, from 1.
/// `request` is the number of the request the client is about to send; the
/// worker reads it when the request arrives. `cancelled` is the highest
/// number the client cancelled (it only grows). Both are accessed only
/// through std::atomic_ref. A cancel for an older request never matches a
/// newer one.
struct CancelWord final {
  std::uint64_t request;
  std::uint64_t cancelled;
};
static_assert(std::atomic_ref<std::uint64_t>::is_always_lock_free);

/// The number of the request the client sent last.
[[nodiscard]] inline std::uint64_t sent_request(const CancelWord& word) noexcept {
  return std::atomic_ref<std::uint64_t>(
             const_cast<std::uint64_t&>(word.request))
      .load(std::memory_order_acquire);
}

/// True when the client cancelled request `number`.
[[nodiscard]] inline bool cancel_requested(const CancelWord& word,
                                           std::uint64_t number) noexcept {
  // atomic_ref<const T> is C++26; the load does not write.
  return std::atomic_ref<std::uint64_t>(
             const_cast<std::uint64_t&>(word.cancelled))
             .load(std::memory_order_acquire) == number;
}

/// The protocol's own refusal: a ManyForge codec failure (a frame the
/// protocol's rules do not allow). It is a `std::invalid_argument`, as the
/// codec threw before; its text is ManyForge prose, never external text.
class ProtocolViolation : public std::invalid_argument {
 public:
  explicit ProtocolViolation(const std::string& message)
      : std::invalid_argument(message) {}
};

/// What a protocol-error frame reports: a protocol rule the worker's peer
/// broke, or a captured scene mesh the worker could not read.
enum class ProtocolErrorKind : std::uint8_t {
  kProtocol = 0U,
  kSceneMeshUnavailable = 1U,
};

/// One protocol-error frame: its kind, the identity of the scene mesh a
/// `kSceneMeshUnavailable` frame names (empty otherwise), and the worker's
/// typed error.
struct ProtocolErrorDTO final {
  ProtocolErrorKind kind{ProtocolErrorKind::kProtocol};
  std::string mesh;
  core::ErrorDTO error;
};

enum class MessageType : std::uint16_t {
  kInitialize = 1U,
  kReady = 2U,
  kPlan = 3U,
  kPlanResult = 4U,
  kIk = 5U,
  kIkResult = 6U,
  kShutdown = 7U,
  kProtocolError = 8U,
};

struct Frame final {
  MessageType type;
  std::string payload;
};

struct WorkerInitializationDTO final {
  RoboPlanWorkerModelDTO model;
  RoboPlanCandidateBindingDTO binding;
  RoboPlanCandidateComputerConfig candidate_config;
};

struct WorkerIkRequestDTO final {
  core::Pose3DTO goal;
  core::ResolvedFrameDTO base_frame;
  core::ResolvedFrameDTO tcp_frame;
  core::ControlledStateDTO seed_state;
  double timeout_s{};
  /// Native body-name pairs (`first < second`) the move's contact rules
  /// allow; the worker deactivates them for this solve.
  std::vector<std::pair<std::string, std::string>> contact_allowed_pairs{};
  core::PlannerCollisionMode collision_mode{core::PlannerCollisionMode::kEnforced};
  std::optional<std::int64_t> diagnostic_deadline_ns{};
  std::optional<core::TolerancesDTO> diagnostic_tolerances{};
  /// As RoboPlanCandidateRequestDTO::other_coordinates.
  RoboPlanOtherCoordinatesDTO other_coordinates{};
};

[[nodiscard]] std::string encode_initialization(
    const WorkerInitializationDTO& value);
[[nodiscard]] WorkerInitializationDTO decode_initialization(
    std::string_view bytes);

// Optional absolute cap is private same-host steady-clock transport metadata;
// it is omitted with the planning budget and never becomes planning authority.
[[nodiscard]] std::string encode_candidate_request(
    const RoboPlanCandidateRequestDTO& value,
    std::optional<std::int64_t> planning_deadline_ns = std::nullopt);
[[nodiscard]] RoboPlanCandidateRequestDTO decode_candidate_request(
    std::string_view bytes,
    std::optional<std::int64_t>* planning_deadline_ns = nullptr);

[[nodiscard]] std::string encode_trajectory_result(
    const core::Result<core::TrajectoryDTO>& value,
    const std::optional<core::ControlledStateDTO>& qualified_target = std::nullopt,
    std::optional<double> blend_cut_s = std::nullopt);
[[nodiscard]] core::Result<core::TrajectoryDTO> decode_trajectory_result(
    std::string_view bytes,
    std::optional<core::ControlledStateDTO>* qualified_target = nullptr,
    std::optional<double>* blend_cut_s = nullptr);

[[nodiscard]] std::string encode_ik_request(
    const WorkerIkRequestDTO& value);
[[nodiscard]] WorkerIkRequestDTO decode_ik_request(std::string_view bytes);

[[nodiscard]] std::string encode_ik_result(
    const core::Result<std::vector<double>>& value);
[[nodiscard]] core::Result<std::vector<double>> decode_ik_result(
    std::string_view bytes);

[[nodiscard]] std::string encode_protocol_error(
    const ProtocolErrorDTO& value);
[[nodiscard]] ProtocolErrorDTO decode_protocol_error(std::string_view bytes);

}  // namespace manyforge::roboplan_backend::worker_protocol
