#pragma once

#include <array>
#include <atomic>
#include <cstddef>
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
/// v21: the occupancy map channel (kOccupancyMapDescriptor), the model's
/// occupancy map body, the initialization's `occupancy_map_follows`, and the
/// occupancy map revision an enforced plan or IK used in its result (OD-649).
/// v22: map generations (OD-649): every map channel datagram names its map
/// generation, and every Plan and IK frame starts with a RequestMapDTO; the
/// first offer of a later generation travels with the request.
/// v23: a joined result's cut is followed by its corner middle (switch_s),
/// where final validation changes from A's TCP cap to B's (OD-655 (3)).
/// v24: a blend request names where the active move's own path starts
/// (`active_start_s`), and a joined result its rejoin (`rejoin_s`) (OD-660).
/// v25: a joined result carries B's share of the limits at each knot from the
/// cut to the rejoin (`b_share`) instead of the corner middle.
inline constexpr std::uint16_t kProtocolVersion = 25U;
inline constexpr int kProtocolDescriptor = 3;
/// Worker-reserved duplicate of the scene content (activation) root directory.
inline constexpr int kSceneContentRootDescriptor = 9;
/// Worker-reserved shared memory holding the CancelWord.
inline constexpr int kCancelWordDescriptor = 10;
/// Worker-reserved occupancy map channel: one AF_UNIX SOCK_SEQPACKET
/// socketpair per worker generation, separate from the request stream so a
/// map reaches the worker while it plans. Client to worker: one encoded
/// OccupancyMapMessageDTO per datagram; a present map carries exactly one
/// sealed memfd (SCM_RIGHTS) holding the map serialized by
/// manyforge_occupancy_map (Serialize). Worker to client: one encoded
/// acknowledgement (the message's `offer`) once the worker has prepared that
/// message or failed it. The client sends the next message only after the
/// acknowledgement, so at most one map descriptor is ever queued.
inline constexpr int kOccupancyMapDescriptor = 11;
/// The size of either encoded channel datagram.
inline constexpr std::size_t kOccupancyMapMessageBytes = 17U;
inline constexpr std::size_t kOccupancyMapAcknowledgementBytes = 8U;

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
  /// True when the client queued the current occupancy map on the map
  /// channel before this initialization: the worker reads it and builds its
  /// first scene with it, before it answers ready.
  bool occupancy_map_follows{false};
};

/// One occupancy map channel datagram. `offer` numbers the client's offers
/// (nonzero, increasing). `present` false removes the map from the worker
/// scene; true comes with one sealed memfd whose bytes are the serialized map,
/// placed as the model's `occupancy_map` body says.
struct OccupancyMapMessageDTO final {
  std::uint64_t offer{0U};
  bool present{false};
  /// The map generation the offer belongs to (RoboPlanOccupancyMapOrder):
  /// the worker never puts a map of an earlier generation than its scene's
  /// into the scene.
  std::uint64_t generation{0U};
};

/// What every Plan and IK frame starts with (OD-649): the map generation the
/// request plans in. A later generation than the worker scene's is entered
/// at this request, before it reads the scene: the old map's geometry is
/// removed, and the scene takes the map carried with the request, if any
/// (`offer` nonzero: the frame carries exactly one sealed memfd, SCM_RIGHTS
/// on its first bytes, holding that offer's serialized map). Only the first
/// offer of a generation travels this way; later ones come on the map
/// channel. An earlier generation than the scene's is a protocol violation.
struct RequestMapDTO final {
  std::uint64_t generation{0U};
  std::uint64_t offer{0U};
};
inline constexpr std::size_t kRequestMapBytes = 16U;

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

/// `occupancy_map_revision` is the revision of the occupancy map in the
/// worker scene an enforced plan was computed with; absent when the scene had
/// no map revision or the plan checked no collision.
[[nodiscard]] std::string encode_trajectory_result(
    const core::Result<core::TrajectoryDTO>& value,
    const std::optional<core::ControlledStateDTO>& qualified_target = std::nullopt,
    std::optional<core::BlendSplitDTO> blend_split = std::nullopt,
    std::optional<std::uint64_t> occupancy_map_revision = std::nullopt);
[[nodiscard]] core::Result<core::TrajectoryDTO> decode_trajectory_result(
    std::string_view bytes,
    std::optional<core::ControlledStateDTO>* qualified_target = nullptr,
    std::optional<core::BlendSplitDTO>* blend_split = nullptr,
    std::optional<std::uint64_t>* occupancy_map_revision = nullptr);

/// An occupancy map message's wire form, fixed size: encoded with no heap
/// allocation (the client's send path).
using OccupancyMapMessageWire = std::array<char, kOccupancyMapMessageBytes>;
[[nodiscard]] OccupancyMapMessageWire encode_occupancy_map_message_wire(
    const OccupancyMapMessageDTO& value);
[[nodiscard]] std::string encode_occupancy_map_message(
    const OccupancyMapMessageDTO& value);
[[nodiscard]] OccupancyMapMessageDTO decode_occupancy_map_message(
    std::string_view bytes);
[[nodiscard]] std::string encode_occupancy_map_acknowledgement(std::uint64_t offer);
/// A Plan or IK frame's payload: its RequestMapDTO, then the request.
[[nodiscard]] std::string encode_request_map(const RequestMapDTO& value);
/// Splits a Plan or IK frame's payload into its RequestMapDTO and the
/// request's own bytes (a view into `payload`).
[[nodiscard]] RequestMapDTO decode_request_map(std::string_view payload,
                                               std::string_view* request);
[[nodiscard]] std::uint64_t decode_occupancy_map_acknowledgement(
    std::string_view bytes);

[[nodiscard]] std::string encode_ik_request(
    const WorkerIkRequestDTO& value);
[[nodiscard]] WorkerIkRequestDTO decode_ik_request(std::string_view bytes);

/// `occupancy_map_revision` as for encode_trajectory_result.
[[nodiscard]] std::string encode_ik_result(
    const core::Result<std::vector<double>>& value,
    std::optional<std::uint64_t> occupancy_map_revision = std::nullopt);
[[nodiscard]] core::Result<std::vector<double>> decode_ik_result(
    std::string_view bytes,
    std::optional<std::uint64_t>* occupancy_map_revision = nullptr);

[[nodiscard]] std::string encode_protocol_error(
    const ProtocolErrorDTO& value);
[[nodiscard]] ProtocolErrorDTO decode_protocol_error(std::string_view bytes);

}  // namespace manyforge::roboplan_backend::worker_protocol
