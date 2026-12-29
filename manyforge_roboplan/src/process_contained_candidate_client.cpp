#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <iterator>
#include <manyforge_core/geometry/pose_math.hpp>
#include <manyforge_core/collision/collision_policy_evaluator.hpp>
#include <manyforge_core/detail/qualification_timing.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_roboplan/host_error_report.hpp>
#include <manyforge_roboplan/process_contained_candidate_client.hpp>
#include "child_spawn_thread.hpp"
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <manyforge_collision/scene_asset_root.hpp>
#include <manyforge_core/types/projection_common.hpp>

#include "process_contained_candidate_client_test_access.hpp"
#include "roboplan_worker_protocol.hpp"

extern char **environ;

namespace manyforge::roboplan_backend {
namespace {

using Clock = std::chrono::steady_clock;
using worker_protocol::Frame;
using worker_protocol::MessageType;

constexpr std::size_t kHeaderBytes = 16U;
constexpr std::chrono::milliseconds kPollSlice{20};
constexpr std::size_t kMaximumProjectedWorkerGeometries = 65'536U;
constexpr std::size_t kMaximumProjectedWorkerAllowedPairs = 262'144U;

[[nodiscard]] std::string
native_geometry_name(const std::string_view body_id,
                     const std::size_t geometry_index) {
  constexpr char kHex[] = "0123456789abcdef";
  std::string result = "manyforge_scene_";
  result.reserve(result.size() + body_id.size() * 2U + 24U);
  for (const unsigned char byte : body_id) {
    result.push_back(kHex[(byte >> 4U) & 0x0fU]);
    result.push_back(kHex[byte & 0x0fU]);
  }
  result += "_geometry_" + std::to_string(geometry_index);
  return result;
}

struct ProjectedMesh final {
  std::optional<std::filesystem::path> resolved_mesh_path;
  std::optional<std::string> scene_mesh_content_digest;
};

[[nodiscard]] ProjectedMesh
project_mesh(const RoboPlanWorkerModelDTO &model,
             const ProcessContainedCandidateClientConfig &config,
             const std::string &uri,
             const std::optional<std::string> &content_digest) {
  constexpr std::string_view kAssetPrefix = "asset://";
  if (!uri.starts_with(kAssetPrefix)) {
    // Program scene mesh, captured at activation: the worker reads it from
    // its scene content root by this digest and verifies the bytes. The URI
    // is never opened.
    if (!config.scene_content_root_fd.has_value()) {
      throw std::invalid_argument(
          "retained worker scene mesh has no scene content root: " + uri);
    }
    if (!content_digest.has_value() ||
        !core::IsExactLowercaseSha256Digest(*content_digest)) {
      throw std::invalid_argument(
          "retained worker scene mesh has no captured content digest: " + uri);
    }
    return ProjectedMesh{std::nullopt, *content_digest};
  }
  const auto relative_text = uri.substr(kAssetPrefix.size());
  if (model.package_paths.size() != 1U) {
    throw std::invalid_argument(
        "retained worker mesh has no exact staged asset path");
  }
  if (!collision::is_plain_relative_resource_path(relative_text)) {
    throw std::invalid_argument("retained worker mesh asset path is invalid");
  }
  const std::filesystem::path relative(relative_text);
  std::error_code filesystem_error;
  const auto root = std::filesystem::canonical(model.package_paths.front(),
                                               filesystem_error);
  if (filesystem_error || !std::filesystem::is_directory(root)) {
    throw std::invalid_argument(
        "retained worker package root cannot be resolved");
  }
  const auto selected = std::filesystem::canonical(root / relative,
                                                   filesystem_error);
  if (filesystem_error || !std::filesystem::is_regular_file(selected)) {
    throw std::invalid_argument("retained worker mesh asset is unavailable");
  }
  const auto [root_end, selected_end] = std::mismatch(
      root.begin(), root.end(), selected.begin(), selected.end());
  static_cast<void>(selected_end);
  if (root_end != root.end()) {
    throw std::invalid_argument(
        "retained worker mesh escapes its staged package root");
  }
  return ProjectedMesh{selected, std::nullopt};
}

[[nodiscard]] core::CollisionShapeDTO
projected_shape(const core::CollisionGeometryDescriptor &geometry) {
  switch (geometry.geometry_kind) {
  case core::CollisionGeometryKind::kBox:
    if (!geometry.box_dimensions_m.has_value()) {
      break;
    }
    return core::BoxShapeDTO{*geometry.box_dimensions_m};
  case core::CollisionGeometryKind::kSphere:
    if (!geometry.sphere_radius_m.has_value()) {
      break;
    }
    return core::SphereShapeDTO{*geometry.sphere_radius_m};
  case core::CollisionGeometryKind::kCylinder:
    if (!geometry.cylinder_radius_m.has_value() ||
        !geometry.cylinder_height_m.has_value()) {
      break;
    }
    return core::CylinderShapeDTO{*geometry.cylinder_radius_m,
                                  *geometry.cylinder_height_m};
  case core::CollisionGeometryKind::kConvexMesh:
  case core::CollisionGeometryKind::kTriangleMesh:
    if (!geometry.source_uri.has_value()) {
      break;
    }
    // A scene mesh's captured content digest is set by project_mesh.
    return core::MeshShapeDTO{
        *geometry.source_uri,
        geometry.mesh_scale.value_or(core::Vector3DTO{1.0, 1.0, 1.0}),
        std::string{}};
  case core::CollisionGeometryKind::kCapsule:
  case core::CollisionGeometryKind::kCompound:
  // Only an occupancy map body has one; project_worker_model places that
  // body itself, and its maps reach the worker on their own channel.
  case core::CollisionGeometryKind::kOcTree:
    break;
  }
  throw std::invalid_argument(
      "retained collision geometry cannot be projected into RoboPlan");
}

/// Logical collision body id to its native worker-scene names.
using NativeBodies = std::map<core::CollisionBodyId, std::vector<std::string>>;
using NativePairs = std::set<std::pair<std::string, std::string>>;

/// Translate a refused pair against the same selection that sent the request.
/// A body may own several geometries. Never guess a body for a missing or
/// ambiguous native name, or interpret a suffix as a geometry index.
void resolve_collision_pair(core::ErrorDTO &error, const NativeBodies &bodies) {
  auto *details = core::DetailsOf<link::ErrorDetailsPlanningFailureT>(error);
  if (!details) return;
  const auto resolve = [&](std::string &name) {
    if (name.empty()) return;
    const core::CollisionBodyId *match = nullptr;
    for (const auto &[id, names] : bodies) {
      if (std::find(names.begin(), names.end(), name) == names.end()) continue;
      if (match) return;
      match = &id;
    }
    if (match) name = *match;
  };
  resolve(details->collision_body_a);
  resolve(details->collision_body_b);
}

/// Adds the canonical native pairs of one logical pair.
void add_native_pairs(const NativeBodies &native_bodies,
                      const core::CollisionPairId &pair, NativePairs &out) {
  const auto left = native_bodies.find(pair.body_a);
  const auto right = native_bodies.find(pair.body_b);
  if (left == native_bodies.end() || right == native_bodies.end()) {
    throw std::invalid_argument(
        "retained collision policy names an absent body");
  }
  for (const auto &first : left->second) {
    for (const auto &second : right->second) {
      if (first == second) {
        continue;
      }
      out.emplace(std::min(first, second), std::max(first, second));
      if (out.size() > kMaximumProjectedWorkerAllowedPairs) {
        throw std::invalid_argument(
            "retained worker projection exceeds the allowed-pair bound");
      }
    }
  }
}

/// A contact rule that allows its pair to touch only from a fraction of the
/// move on. Every other contact or release rule holds for the whole move.
[[nodiscard]] bool has_end_window(const core::CollisionPairContactRule &rule) noexcept {
  const auto *contact = rule.contact();
  return contact != nullptr && !contact->whole_move();
}

[[nodiscard]] RoboPlanWorkerModelDTO
project_worker_model(const RoboPlanWorkerModelDTO &base,
                     const ProcessContainedCandidateClientConfig &config,
                     const RoboPlanCandidateProjectionDTO &projection,
                     NativeBodies &native_bodies_out) {
  if (!projection.projection_binding.valid() || !projection.world ||
      !projection.policy) {
    throw std::invalid_argument("retained RoboPlan projection is incomplete");
  }
  RoboPlanWorkerModelDTO model = base;
  model.geometries.clear();
  model.allowed_collision_pairs.clear();
  model.occupancy_map.reset();
  std::map<core::CollisionBodyId, std::vector<std::string>> native_bodies;
  for (const auto &body : projection.world->bodies) {
    if (body.owner_kind == core::CollisionOwnerKind::kOccupancyMap) {
      // The map body is stable while map revisions come and go, so the
      // worker's scene identity (and its policy pairs naming the map) does
      // not change with them: its revisions reach the worker on the map
      // channel (offer_occupancy_map). Its geometry is bound per revision,
      // so only its place is projected.
      if (body.body_id.empty() || body.frame_id.empty() || model.occupancy_map) {
        throw std::invalid_argument("retained occupancy map body is invalid");
      }
      const auto name = native_geometry_name(body.body_id, 0U);
      native_bodies[body.body_id].push_back(name);
      model.occupancy_map =
          RoboPlanWorkerOccupancyMapDTO{name, body.frame_id, body.pose};
      continue;
    }
    if (body.body_id.empty() || body.frame_id.empty() ||
        body.geometries.empty()) {
      throw std::invalid_argument("retained collision body is incomplete");
    }
    auto &names = native_bodies[body.body_id];
    if (body.owner_kind == core::CollisionOwnerKind::kComponentModelBody) {
      names.push_back(body.frame_id);
      continue;
    }
    for (std::size_t index = 0U; index < body.geometries.size(); ++index) {
      const auto &geometry = body.geometries[index];
      auto shape = projected_shape(geometry);
      ProjectedMesh mesh_source;
      if (auto *mesh = std::get_if<core::MeshShapeDTO>(&shape)) {
        mesh_source = project_mesh(model, config, mesh->resource_uri,
                                   geometry.source_hash);
        // The shape is the one carrier of the captured content digest.
        mesh->content_digest =
            mesh_source.scene_mesh_content_digest.value_or(std::string{});
      }
      const auto name = native_geometry_name(body.body_id, index);
      names.push_back(name);
      model.geometries.push_back(RoboPlanWorkerGeometryDTO{
          name, body.frame_id, std::move(shape),
          core::multiply_poses(body.pose, geometry.local_pose),
          std::move(mesh_source.resolved_mesh_path)});
      if (model.geometries.size() > kMaximumProjectedWorkerGeometries) {
        throw std::invalid_argument(
            "retained worker projection exceeds the geometry bound");
      }
    }
  }

  // Pairs of a contact rule with an end window are not part of the worker
  // scene: they travel with each plan request (native_contact_pairs). Two
  // static bodies need no entry: the worker skips every pair without a body
  // of the planned group (ignore_pairs_without_group_bodies), and a static
  // body is never one.
  NativePairs allowed;
  for (const auto &pair : projection.policy->allowed_touch_link_pairs) {
    add_native_pairs(native_bodies, pair, allowed);
  }
  for (const auto &rule : projection.policy->contact_rules) {
    if (!has_end_window(rule)) {
      add_native_pairs(native_bodies, rule.pair, allowed);
    }
  }
  model.allowed_collision_pairs.assign(allowed.begin(), allowed.end());
  native_bodies_out = std::move(native_bodies);
  return model;
}

/// The pairs of the move's contact rules with an end window as native
/// worker-scene pairs. They are relaxed for candidate generation of a plan
/// request only; the final coordinator still checks window and depth.
[[nodiscard]] std::vector<std::pair<std::string, std::string>>
native_contact_pairs(const NativeBodies &native_bodies,
                     const RoboPlanCandidateProjectionDTO &projection) {
  if (!projection.end_contact_pairs_allowed) {
    return {};
  }
  NativePairs allowed;
  for (const auto &rule : projection.policy->contact_rules) {
    if (has_end_window(rule)) {
      add_native_pairs(native_bodies, rule.pair, allowed);
    }
  }
  return {allowed.begin(), allowed.end()};
}

/// The Kernel's logical clearance margins as native worker-scene pairs. Two
/// logical pairs on the same native names keep the smaller margin.
[[nodiscard]] std::vector<RoboPlanPairMarginDTO>
native_pair_margins(const NativeBodies &native_bodies,
                    const core::CollisionClearanceMargins *margins) {
  if (margins == nullptr) {
    return {};
  }
  std::map<std::pair<std::string, std::string>, double> native;
  for (const auto &entry : margins->pairs) {
    const auto left = native_bodies.find(entry.pair.body_a);
    const auto right = native_bodies.find(entry.pair.body_b);
    if (left == native_bodies.end() || right == native_bodies.end()) {
      throw std::invalid_argument(
          "retained clearance margin names an absent body");
    }
    for (const auto &first : left->second) {
      for (const auto &second : right->second) {
        if (first == second) {
          continue;
        }
        const auto [found, inserted] = native.emplace(
            std::pair{std::min(first, second), std::max(first, second)},
            entry.margin_m);
        if (!inserted) {
          found->second = std::min(found->second, entry.margin_m);
        }
      }
    }
  }
  std::vector<RoboPlanPairMarginDTO> result;
  result.reserve(native.size());
  for (const auto &[pair, margin] : native) {
    result.push_back(RoboPlanPairMarginDTO{pair.first, pair.second, margin});
  }
  return result;
}

class UniqueFd final {
public:
  UniqueFd() = default;
  explicit UniqueFd(int descriptor) : descriptor_(descriptor) {}
  ~UniqueFd() { reset(); }

  UniqueFd(const UniqueFd &) = delete;
  UniqueFd &operator=(const UniqueFd &) = delete;
  UniqueFd(UniqueFd &&other) noexcept
      : descriptor_(std::exchange(other.descriptor_, -1)) {}
  UniqueFd &operator=(UniqueFd &&other) noexcept {
    if (this != &other) {
      reset(std::exchange(other.descriptor_, -1));
    }
    return *this;
  }

  [[nodiscard]] int get() const noexcept { return descriptor_; }
  [[nodiscard]] explicit operator bool() const noexcept {
    return descriptor_ >= 0;
  }
  [[nodiscard]] int release() noexcept {
    return std::exchange(descriptor_, -1);
  }
  void reset(int replacement = -1) noexcept {
    if (descriptor_ >= 0) {
      static_cast<void>(::close(descriptor_));
    }
    descriptor_ = replacement;
  }

private:
  int descriptor_{-1};
};

enum class RequestFailureKind {
  kCancelled,
  kTimeout,
  kTransport,
  kProtocol,
  kSceneMeshUnavailable,
};

/// A request that did not produce an answer. `error` is the worker's typed
/// error when the worker answered with one (C18): the refusal the failure
/// becomes carries it as its cause. For a scene mesh failure `what()` is the
/// mesh identity.
class RequestFailure final : public std::runtime_error {
public:
  RequestFailure(RequestFailureKind kind, std::string detail,
                 std::optional<core::ErrorDTO> error = std::nullopt)
      : std::runtime_error(std::move(detail)), kind(kind),
        error(std::move(error)) {}
  RequestFailureKind kind;
  std::optional<core::ErrorDTO> error;
};

class ProcessSignalHandle final {
public:
  explicit ProcessSignalHandle(UniqueFd pidfd) : pidfd_(std::move(pidfd)) {}

  void kill() const noexcept {
#if defined(SYS_pidfd_send_signal)
    if (pidfd_) {
      static_cast<void>(
          ::syscall(SYS_pidfd_send_signal, pidfd_.get(), SIGKILL, nullptr, 0));
    }
#endif
  }

private:
  UniqueFd pidfd_;
};

/// How a request reacts to its cancellation at its current step.
enum class CancelMode {
  /// Nothing sent: the request ends at once and the worker stays idle.
  kImmediate,
  /// Worker start-up: initialization completes under its start-up bound, so
  /// the worker is warm for the next request; the request ends after it.
  kDeferred,
  /// Request sent: the worker sees the cancel word and answers; the client
  /// reads that answer and only kills a worker that does not answer within
  /// `request_transport_grace`.
  kAwaitAnswer,
};

struct ActiveRequest final {
  explicit ActiveRequest(std::uint64_t value) : number(value) {}
  /// The request's number in the cancel word (CancelWord).
  const std::uint64_t number;
  std::atomic_bool cancelled{false};
  /// When the cancel was requested (Clock ticks), stored before `cancelled`:
  /// the answer grace runs from here, not from when the client notices it.
  std::atomic<Clock::rep> cancelled_at{0};
  /// Only for the client's destructor: a request never kills its worker
  /// from another thread.
  std::atomic<std::shared_ptr<ProcessSignalHandle>> process;
  // Owned by the requesting thread.
  CancelMode mode{CancelMode::kImmediate};
  std::chrono::milliseconds answer_grace{};
  std::optional<Clock::time_point> answer_deadline;
};

/// The client's cancel word (worker_protocol::CancelWord) in a memfd that
/// every worker generation inherits as kCancelWordDescriptor.
class SharedCancelWord final {
public:
  SharedCancelWord() {
    UniqueFd memory(::memfd_create("manyforge-planner-cancel", MFD_CLOEXEC));
    if (!memory || ::ftruncate(memory.get(), sizeof(worker_protocol::CancelWord)) != 0) {
      throw std::runtime_error("could not create the planner cancel word: " +
                               std::string(std::strerror(errno)));
    }
    void *mapped = ::mmap(nullptr, sizeof(worker_protocol::CancelWord),
                          PROT_READ | PROT_WRITE, MAP_SHARED, memory.get(), 0);
    if (mapped == MAP_FAILED) {
      throw std::runtime_error("could not map the planner cancel word: " +
                               std::string(std::strerror(errno)));
    }
    word_ = static_cast<worker_protocol::CancelWord *>(mapped);
    memory_ = std::move(memory);
  }
  ~SharedCancelWord() {
    static_cast<void>(::munmap(word_, sizeof(worker_protocol::CancelWord)));
  }
  SharedCancelWord(const SharedCancelWord &) = delete;
  SharedCancelWord &operator=(const SharedCancelWord &) = delete;

  [[nodiscard]] int descriptor() const noexcept { return memory_.get(); }
  /// Published before the request's frame is sent.
  void sent(std::uint64_t number) noexcept {
    std::atomic_ref<std::uint64_t>(word_->request)
        .store(number, std::memory_order_release);
  }
  /// Only ever raises the number: a delayed cancel of an older request
  /// cannot hide the cancel of a newer one.
  void cancel(std::uint64_t number) noexcept {
    std::atomic_ref<std::uint64_t> cancelled(word_->cancelled);
    auto current = cancelled.load(std::memory_order_relaxed);
    while (current < number &&
           !cancelled.compare_exchange_weak(current, number,
                                            std::memory_order_release,
                                            std::memory_order_relaxed)) {
    }
  }

private:
  UniqueFd memory_;
  worker_protocol::CancelWord *word_{};
};

/// One occupancy map offer, validated once when it is offered; immutable
/// once published (its number and epoch are set in the publication step).
/// `number` orders offers (increasing in publication order; 0 only for the
/// initial "no offer"). `model_epoch` counts model replacements: an offer
/// belongs to the model of its epoch. `map` null: the cell has none.
struct OccupancyMapOffer final {
  std::uint64_t number{0U};
  std::uint64_t model_epoch{0U};
  std::shared_ptr<const RoboPlanOccupancyMap> map{};
  /// The owner's order of this offer (RoboPlanOccupancyMapOrder).
  RoboPlanOccupancyMapOrder order{};
  /// A model replacement's drop: the owner's next offer of the same order
  /// (its offer again, for the new model) is taken.
  bool retired{false};
};

enum class MapSend { kSent, kFull, kFailed };

/// Sends one offer, encoded here into its fixed-size wire form (no heap
/// allocation), with the map's memfd when there is one, without blocking.
[[nodiscard]] MapSend send_occupancy_map(int socket,
                                         const OccupancyMapOffer &offer) noexcept {
  auto encoded = worker_protocol::encode_occupancy_map_message_wire(
      {offer.number, offer.map != nullptr, offer.order.generation});
  iovec data{encoded.data(), encoded.size()};
  msghdr message{};
  message.msg_iov = &data;
  message.msg_iovlen = 1U;
  alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int))> control{};
  if (offer.map) {
    message.msg_control = control.data();
    message.msg_controllen = control.size();
    cmsghdr *header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(int));
    const int descriptor = offer.map->descriptor();
    std::memcpy(CMSG_DATA(header), &descriptor, sizeof(int));
  }
  for (;;) {
    if (::sendmsg(socket, &message, MSG_NOSIGNAL | MSG_DONTWAIT) >= 0) {
      return MapSend::kSent;
    }
    if (errno == EINTR) continue;
    return errno == EAGAIN || errno == EWOULDBLOCK ? MapSend::kFull
                                                   : MapSend::kFailed;
  }
}

/// The client end of one worker generation's occupancy map channel
/// (worker_protocol::kOccupancyMapDescriptor). One offer is in flight at a
/// time: the next is sent, newest only, once the worker has acknowledged the
/// previous, so the channel never queues more than one map descriptor. It
/// carries only offers of the map generation the worker has entered: the
/// first offer of a later generation travels with the request that enters it
/// (RequestMapDTO), and the channel then goes on from there.
class OccupancyMapChannel final {
public:
  /// `initial`: the offer the generation was initialized with (number 0:
  /// none); its map generation is the worker's.
  OccupancyMapChannel(UniqueFd socket, const OccupancyMapOffer &initial) noexcept
      : socket_(std::move(socket)), delivered_(initial.number),
        generation_(initial.order.generation) {}

  /// The map generation the worker has entered.
  [[nodiscard]] std::uint64_t generation() const noexcept {
    return generation_.load(std::memory_order_acquire);
  }

  /// The request path, after it sent the request that enters map generation
  /// `generation` with offer `carried` (its number; the offer may have had no
  /// map). That offer is then the worker's, so it is never sent here.
  void entered(const std::uint64_t generation, const std::uint64_t carried) noexcept {
    carried_.store(carried, std::memory_order_relaxed);
    generation_.store(generation, std::memory_order_release);
  }

  /// Takes the worker's acknowledgements and sends the newest offer if
  /// nothing is in flight and the generation does not have it yet. Never
  /// waits: a caller that finds another caller here returns, and that caller
  /// looks again for a newer offer after it leaves. A full channel keeps the
  /// offer for the next call; any other failure ends the channel
  /// (`failed`), and the request path then starts a new generation, which is
  /// initialized with the newest offer. True when this call saw the newest
  /// offer acknowledged by the worker (prepared, or its preparation failed),
  /// or delivered with the generation's initialization.
  bool deliver(const std::atomic<std::shared_ptr<const OccupancyMapOffer>> &latest) noexcept {
    while (!claim_.test_and_set()) {
      std::shared_ptr<const OccupancyMapOffer> offer;
      bool full = false;
      take_acknowledgements();
      const auto generation = generation_.load(std::memory_order_acquire);
      // An offer carried with a request is the worker's.
      delivered_ = std::max(delivered_, carried_.load(std::memory_order_relaxed));
      if (!failed_.load(std::memory_order_relaxed) && in_flight_ == 0U) {
        offer = latest.load();
        // A later map generation's offer is never sent here: the next
        // request carries it.
        if (offer->number > delivered_ && offer->order.generation == generation) {
          switch (send_occupancy_map(socket_.get(), *offer)) {
          case MapSend::kSent:
            in_flight_ = delivered_ = offer->number;
            break;
          case MapSend::kFull:
            full = true;
            break;
          case MapSend::kFailed:
            failed_.store(true, std::memory_order_relaxed);
            break;
          }
        }
      }
      const bool can_send =
          !full && !failed_.load(std::memory_order_relaxed) && in_flight_ == 0U;
      const auto delivered = delivered_;
      claim_.clear();
      // An offer stored while this caller held the claim was left to it; one
      // of a later map generation waits for the next request.
      const auto newest = latest.load();
      if (newest->number == delivered) return can_send;
      if (!can_send || newest->order.generation != generation_.load(std::memory_order_acquire))
        return false;
    }
    return false;
  }

  [[nodiscard]] int descriptor() const noexcept { return socket_.get(); }

  /// The channel can no longer reach this generation's worker.
  [[nodiscard]] bool failed() const noexcept {
    return failed_.load(std::memory_order_relaxed);
  }

private:
  /// At most one acknowledgement is queued (one offer in flight).
  void take_acknowledgements() noexcept {
    for (;;) {
      std::array<char, worker_protocol::kOccupancyMapAcknowledgementBytes + 1U> bytes{};
      const auto count = ::recv(socket_.get(), bytes.data(), bytes.size(), MSG_DONTWAIT);
      if (count < 0 && errno == EINTR) continue;
      if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
      std::uint64_t offer = 0U;
      if (count > 0) {
        try {
          offer = worker_protocol::decode_occupancy_map_acknowledgement(
              std::string_view(bytes.data(), static_cast<std::size_t>(count)));
        } catch (const std::exception &) {
          offer = 0U;
        }
      }
      // An end of channel, a read failure or an acknowledgement of anything
      // but the offer in flight: the worker is gone or broke the protocol.
      if (offer == 0U || offer != in_flight_) {
        failed_.store(true, std::memory_order_relaxed);
        return;
      }
      in_flight_ = 0U;
    }
  }

  std::atomic_flag claim_;
  UniqueFd socket_;
  // Guarded by claim_.
  std::uint64_t delivered_;
  std::uint64_t in_flight_{0U};
  std::atomic<bool> failed_{false};
  // Written by the request path (entered), read by deliver.
  std::atomic<std::uint64_t> generation_;
  std::atomic<std::uint64_t> carried_{0U};
};

struct WorkerProcess final {
  pid_t pid{-1};
  UniqueFd socket;
  std::shared_ptr<ProcessSignalHandle> signal;
  bool reaped{false};
  /// Its wait status, once reaped by this client.
  std::optional<int> status{};
};

[[nodiscard]] UniqueFd open_pidfd(pid_t pid) {
#if defined(SYS_pidfd_open)
  const auto descriptor = static_cast<int>(::syscall(SYS_pidfd_open, pid, 0));
  if (descriptor < 0) {
    throw std::runtime_error("pidfd_open failed: " +
                             std::string(std::strerror(errno)));
  }
  const int flags = ::fcntl(descriptor, F_GETFD);
  if (flags < 0 || ::fcntl(descriptor, F_SETFD, flags | FD_CLOEXEC) != 0) {
    const int saved = errno;
    static_cast<void>(::close(descriptor));
    throw std::runtime_error("could not seal pidfd: " +
                             std::string(std::strerror(saved)));
  }
  return UniqueFd(descriptor);
#else
  static_cast<void>(pid);
  throw std::runtime_error("pidfd_open is unavailable on this platform");
#endif
}

void make_nonblocking(int descriptor) {
  const int flags = ::fcntl(descriptor, F_GETFL);
  if (flags < 0 || ::fcntl(descriptor, F_SETFL, flags | O_NONBLOCK) != 0) {
    throw std::runtime_error("could not make worker transport nonblocking: " +
                             std::string(std::strerror(errno)));
  }
}

[[nodiscard]] int bounded_poll_timeout(Clock::time_point deadline) {
  const auto now = Clock::now();
  if (now >= deadline) {
    return 0;
  }
  const auto remaining =
      std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
  return static_cast<int>(std::max<std::int64_t>(
      1, std::min<std::int64_t>(kPollSlice.count(), remaining.count())));
}

/// Ends the request when its cancellation or deadline says so; otherwise
/// returns the time the current wait may run to.
Clock::time_point check_request(const std::shared_ptr<ActiveRequest> &request,
                                Clock::time_point deadline) {
  const auto now = Clock::now();
  if (request && request->cancelled.load(std::memory_order_acquire)) {
    switch (request->mode) {
    case CancelMode::kImmediate:
      throw RequestFailure(RequestFailureKind::kCancelled,
                           "worker request was cancelled");
    case CancelMode::kDeferred:
      break;
    case CancelMode::kAwaitAnswer: {
      if (!request->answer_deadline) {
        request->answer_deadline =
            Clock::time_point(Clock::duration(
                request->cancelled_at.load(std::memory_order_relaxed))) +
            request->answer_grace;
      }
      const auto bound = std::min(deadline, *request->answer_deadline);
      if (now >= bound) {
        throw RequestFailure(RequestFailureKind::kCancelled,
                             "worker did not answer its cancellation");
      }
      return bound;
    }
    }
  }
  if (now >= deadline) {
    throw RequestFailure(RequestFailureKind::kTimeout,
                         "worker request exceeded its deadline");
  }
  return deadline;
}

void wait_ready(int descriptor, short events,
                const std::shared_ptr<ActiveRequest> &request,
                Clock::time_point deadline) {
  for (;;) {
    const auto bound = check_request(request, deadline);
    pollfd item{descriptor, events, 0};
    int status = 0;
    do {
      status = ::poll(&item, 1U, bounded_poll_timeout(bound));
    } while (status < 0 && errno == EINTR);
    if (status < 0) {
      throw RequestFailure(RequestFailureKind::kTransport,
                           "worker transport poll failed");
    }
    if (status == 0) {
      continue;
    }
    check_request(request, deadline);
    if ((item.revents & (POLLERR | POLLNVAL)) != 0) {
      throw RequestFailure(RequestFailureKind::kTransport,
                           "worker transport became invalid");
    }
    if ((item.revents & events) != 0) {
      return;
    }
    if ((item.revents & POLLHUP) != 0) {
      throw RequestFailure(RequestFailureKind::kTransport,
                           "worker process closed its transport");
    }
  }
}

/// `attached` (>= 0): one descriptor passed (SCM_RIGHTS) with the first
/// bytes written.
void write_controlled(int descriptor, const void *input, std::size_t size,
                      const std::shared_ptr<ActiveRequest> &request,
                      Clock::time_point deadline, int attached = -1) {
  const auto *bytes = static_cast<const char *>(input);
  std::size_t offset = 0U;
  while (offset < size) {
    wait_ready(descriptor, POLLOUT, request, deadline);
    ssize_t count = -1;
    if (offset == 0U && attached >= 0) {
      iovec data{const_cast<char *>(bytes), size};
      msghdr message{};
      message.msg_iov = &data;
      message.msg_iovlen = 1U;
      alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int))> control{};
      message.msg_control = control.data();
      message.msg_controllen = control.size();
      cmsghdr *header = CMSG_FIRSTHDR(&message);
      header->cmsg_level = SOL_SOCKET;
      header->cmsg_type = SCM_RIGHTS;
      header->cmsg_len = CMSG_LEN(sizeof(int));
      std::memcpy(CMSG_DATA(header), &attached, sizeof(int));
      count = ::sendmsg(descriptor, &message, MSG_NOSIGNAL | MSG_DONTWAIT);
    } else {
      count = ::send(descriptor, bytes + offset, size - offset,
                     MSG_NOSIGNAL | MSG_DONTWAIT);
    }
    if (count < 0 &&
        (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
      continue;
    }
    if (count < 0) {
      throw RequestFailure(RequestFailureKind::kTransport,
                           "worker transport write failed");
    }
    if (count == 0) {
      throw RequestFailure(RequestFailureKind::kTransport,
                           "worker transport write made no progress");
    }
    offset += static_cast<std::size_t>(count);
  }
}

void read_controlled(int descriptor, void *output, std::size_t size,
                     const std::shared_ptr<ActiveRequest> &request,
                     Clock::time_point deadline) {
  auto *bytes = static_cast<char *>(output);
  std::size_t offset = 0U;
  while (offset < size) {
    wait_ready(descriptor, POLLIN, request, deadline);
    const auto count =
        ::recv(descriptor, bytes + offset, size - offset, MSG_DONTWAIT);
    if (count < 0 &&
        (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
      continue;
    }
    if (count < 0) {
      throw RequestFailure(RequestFailureKind::kTransport,
                           "worker transport read failed");
    }
    if (count == 0) {
      throw RequestFailure(RequestFailureKind::kTransport,
                           "worker process exited without a response");
    }
    offset += static_cast<std::size_t>(count);
  }
}

void put_u16(std::array<unsigned char, kHeaderBytes> &header,
             std::size_t offset, std::uint16_t value) {
  header[offset] = static_cast<unsigned char>(value & 0xffU);
  header[offset + 1U] = static_cast<unsigned char>((value >> 8U) & 0xffU);
}

void put_u32(std::array<unsigned char, kHeaderBytes> &header,
             std::size_t offset, std::uint32_t value) {
  for (unsigned shift = 0U; shift < 32U; shift += 8U) {
    header[offset++] = static_cast<unsigned char>((value >> shift) & 0xffU);
  }
}

void put_u64(std::array<unsigned char, kHeaderBytes> &header,
             std::size_t offset, std::uint64_t value) {
  for (unsigned shift = 0U; shift < 64U; shift += 8U) {
    header[offset++] = static_cast<unsigned char>((value >> shift) & 0xffU);
  }
}

[[nodiscard]] std::uint16_t
get_u16(const std::array<unsigned char, kHeaderBytes> &header,
        std::size_t offset) {
  return static_cast<std::uint16_t>(header[offset]) |
         (static_cast<std::uint16_t>(header[offset + 1U]) << 8U);
}

[[nodiscard]] std::uint32_t
get_u32(const std::array<unsigned char, kHeaderBytes> &header,
        std::size_t offset) {
  std::uint32_t value = 0U;
  for (unsigned shift = 0U; shift < 32U; shift += 8U) {
    value |= static_cast<std::uint32_t>(header[offset++]) << shift;
  }
  return value;
}

[[nodiscard]] std::uint64_t
get_u64(const std::array<unsigned char, kHeaderBytes> &header,
        std::size_t offset) {
  std::uint64_t value = 0U;
  for (unsigned shift = 0U; shift < 64U; shift += 8U) {
    value |= static_cast<std::uint64_t>(header[offset++]) << shift;
  }
  return value;
}

/// `attached` (>= 0): one descriptor that travels with the frame's first
/// bytes (a Plan or IK frame's carried map, RequestMapDTO).
void send_frame(int descriptor, MessageType type, std::string_view payload,
                std::size_t maximum_payload,
                const std::shared_ptr<ActiveRequest> &request,
                Clock::time_point deadline, int attached = -1) {
  if (payload.size() > maximum_payload) {
    throw RequestFailure(
        RequestFailureKind::kProtocol,
        "outgoing worker payload exceeds its configured bound");
  }
  std::array<unsigned char, kHeaderBytes> header{};
  put_u32(header, 0U, worker_protocol::kFrameMagic);
  put_u16(header, 4U, worker_protocol::kProtocolVersion);
  put_u16(header, 6U, static_cast<std::uint16_t>(type));
  put_u64(header, 8U, payload.size());
  write_controlled(descriptor, header.data(), header.size(), request, deadline,
                   attached);
  if (!payload.empty()) {
    write_controlled(descriptor, payload.data(), payload.size(), request,
                     deadline);
  }
}

[[nodiscard]] Frame receive_frame(int descriptor, std::size_t maximum_payload,
                                  const std::shared_ptr<ActiveRequest> &request,
                                  Clock::time_point deadline) {
  std::array<unsigned char, kHeaderBytes> header{};
  read_controlled(descriptor, header.data(), header.size(), request, deadline);
  if (get_u32(header, 0U) != worker_protocol::kFrameMagic ||
      get_u16(header, 4U) != worker_protocol::kProtocolVersion) {
    throw RequestFailure(RequestFailureKind::kProtocol,
                         "worker response has an invalid magic or version");
  }
  const auto raw_type = get_u16(header, 6U);
  if (raw_type < static_cast<std::uint16_t>(MessageType::kInitialize) ||
      raw_type > static_cast<std::uint16_t>(MessageType::kProtocolError)) {
    throw RequestFailure(RequestFailureKind::kProtocol,
                         "worker response has an invalid type");
  }
  const auto size = get_u64(header, 8U);
  if (size > maximum_payload ||
      size > std::numeric_limits<std::size_t>::max()) {
    throw RequestFailure(RequestFailureKind::kProtocol,
                         "worker response exceeds its configured byte bound");
  }
  std::string payload(static_cast<std::size_t>(size), '\0');
  if (!payload.empty()) {
    read_controlled(descriptor, payload.data(), payload.size(), request,
                    deadline);
  }
  return {static_cast<MessageType>(raw_type), std::move(payload)};
}

[[nodiscard]] Clock::time_point
request_deadline(double timeout_s, std::chrono::milliseconds grace,
                 std::optional<Clock::time_point> started) {
  if (!std::isfinite(timeout_s) || timeout_s <= 0.0) {
    throw RequestFailure(RequestFailureKind::kProtocol,
                         "worker request timeout is invalid");
  }
  if (started &&
      timeout_s >
          std::chrono::duration<double>(std::chrono::hours(24)).count()) {
    throw RequestFailure(RequestFailureKind::kProtocol,
                         "worker request timeout is outside its hard bound");
  }
  const auto duration = std::chrono::duration<double>(timeout_s) + grace;
  const auto bounded = std::chrono::duration_cast<Clock::duration>(duration);
  if (bounded <= Clock::duration::zero() || bounded > std::chrono::hours(24)) {
    throw RequestFailure(RequestFailureKind::kProtocol,
                         "worker request timeout is outside its hard bound");
  }
  return started.value_or(Clock::now()) + bounded;
}

[[nodiscard]] core::ErrorDTO
request_failure_error(const RequestFailure &failure, bool ik) {
  const auto code = ik ? core::ErrorCode::kIkFailed
                       : core::ErrorCode::kPlanningFailed;
  switch (failure.kind) {
  case RequestFailureKind::kCancelled: {
    // The caller's cancellation classification is unchanged (OD-517 H-4): an
    // interrupted request is a planning failure, the worker's typed error its
    // cause when it carried one.
    auto error = core::MakeError(
        core::ErrorCode::kPlanningFailed,
        core::ErrorReason::planning_cancelled_by_interrupt);
    if (failure.error) {
      core::SetCause(error, *failure.error);
    }
    return error;
  }
  case RequestFailureKind::kTimeout:
    return core::MakeError(core::ErrorCode::kPlanningTimeout,
                           core::ErrorReason::planning_timeout);
  case RequestFailureKind::kProtocol: {
    auto error = core::MakeError(
        core::ErrorCode::kInvariantViolation,
        ik ? core::ErrorReason::native_ik_worker_protocol_failure
           : core::ErrorReason::native_planner_worker_protocol_failure);
    if (failure.error) {
      core::SetCause(error, *failure.error);
    }
    return error;
  }
  case RequestFailureKind::kTransport:
    return core::MakeError(
        code, ik ? core::ErrorReason::native_ik_worker_unavailable
                 : core::ErrorReason::native_planner_worker_unavailable);
  case RequestFailureKind::kSceneMeshUnavailable: {
    link::ErrorDetailsPlanningFailureT details;
    details.mesh = failure.what();
    auto error = core::MakeError(code, core::ErrorReason::scene_mesh_unavailable,
                                 std::move(details));
    if (failure.error) {
      core::SetCause(error, *failure.error);
    }
    return error;
  }
  }
  return core::MakeError(core::ErrorCode::kInternalError,
                         core::ErrorReason::native_worker_failure);
}

} // namespace

namespace {

// The joints of the planner's model by what a request may pose: scalar
// joints (one bounded position), and the others (continuous). Sorted.
struct PlannerModelJoints final {
  std::vector<std::string> scalar;
  std::vector<std::string> other;
};

[[nodiscard]] std::shared_ptr<const PlannerModelJoints>
planner_model_joints(const RoboPlanWorkerModelDTO &model) {
  auto joints = std::make_shared<PlannerModelJoints>();
  for (const auto &row : model.joint_limits) {
    const bool scalar = row.minimum_position.has_value() &&
                        row.minimum_position->size() == 1U;
    (scalar ? joints->scalar : joints->other).push_back(row.joint_name);
  }
  std::sort(joints->scalar.begin(), joints->scalar.end());
  std::sort(joints->other.begin(), joints->other.end());
  return joints;
}

}  // namespace

struct ProcessContainedRoboPlanCandidateClient::Impl final {
#ifdef MANYFORGE_QUALIFICATION_TIMING
  inline static std::atomic<std::uint64_t> next_client_id{1};
  const std::uint64_t client_id = next_client_id.fetch_add(1, std::memory_order_relaxed);
  std::uint64_t worker_generation{};
#endif
  struct ProjectionSelection final {
    core::ProjectionRevisionDTO projection_revision;
    core::CollisionWorldRevision world_revision;
    core::CollisionPolicyRevision policy_revision;
    /// Not part of the worker identity: the margins and the end-window
    /// contact pairs travel with each request.
    NativeBodies native_bodies;
    std::vector<RoboPlanPairMarginDTO> pair_margins;
    std::vector<std::pair<std::string, std::string>> contact_pairs;

    [[nodiscard]] bool
    matches(const RoboPlanCandidateProjectionDTO &candidate) const noexcept {
      return candidate.world && candidate.policy &&
             projection_revision ==
                 candidate.projection_binding.projection_revision &&
             world_revision.revision_id ==
                 candidate.world->revision.revision_id &&
             world_revision.content_hash ==
                 candidate.world->revision.content_hash &&
             policy_revision == candidate.policy->revision;
    }
  };

  Impl(RoboPlanWorkerModelDTO model_value,
       RoboPlanCandidateBindingDTO binding_value,
       RoboPlanCandidateComputerConfig candidate_config_value,
       ProcessContainedCandidateClientConfig config_value)
      : base_model(model_value), model(std::move(model_value)),
        binding(std::move(binding_value)),
        candidate_config(std::move(candidate_config_value)),
        config(std::move(config_value)) {
    model_joints.store(planner_model_joints(model), std::memory_order_release);
    validate_config();
    if (!config.require_retained_projection) {
      start_worker(nullptr, Clock::now() + config.startup_timeout);
    }
  }

  ~Impl() {
    auto active = active_request.exchange(nullptr, std::memory_order_acq_rel);
    if (active) {
      active->cancelled.store(true, std::memory_order_release);
      if (auto signal = active->process.load(std::memory_order_acquire)) {
        signal->kill();
      }
    }
    std::lock_guard lock(request_mutex);
    shutdown_worker();
  }

  void validate_config() {
    if (!config.worker_executable.is_absolute() ||
        !std::filesystem::is_regular_file(config.worker_executable) ||
        ::access(config.worker_executable.c_str(), X_OK) != 0 ||
        config.startup_timeout <= std::chrono::milliseconds::zero() ||
        config.startup_timeout > std::chrono::minutes(5) ||
        config.request_transport_grace < std::chrono::milliseconds::zero() ||
        config.request_transport_grace > std::chrono::seconds(10) ||
        config.shutdown_timeout <= std::chrono::milliseconds::zero() ||
        config.shutdown_timeout > std::chrono::seconds(10) ||
        config.maximum_request_bytes == 0U ||
        config.maximum_request_bytes > 64U * 1024U * 1024U ||
        config.maximum_response_bytes == 0U ||
        config.maximum_response_bytes > 256U * 1024U * 1024U ||
        config.maximum_occupancy_map_bytes == 0U ||
        config.maximum_occupancy_map_bytes > 1024U * 1024U * 1024U) {
      throw std::invalid_argument(
          "RoboPlan process-contained client configuration is invalid");
    }
    if (config.retained_package_root_fd.has_value()) {
      const int retained_root_fd = *config.retained_package_root_fd;
      if (retained_root_fd < 6 || retained_root_fd == 7) {
        throw std::invalid_argument(
            "RoboPlan retained package descriptor must name its exact "
            "inherited root");
      }
      struct stat status {};
      const int flags = ::fcntl(retained_root_fd, F_GETFD);
      if (::fstat(retained_root_fd, &status) != 0 ||
          !S_ISDIR(status.st_mode) ||
          flags < 0 || (flags & FD_CLOEXEC) != 0) {
        throw std::invalid_argument(
            "RoboPlan retained package descriptor is not inherited");
      }
    }
    if (config.scene_content_root_fd.has_value()) {
      // The descriptor is duplicated (close-on-exec) at each spawn and mapped
      // to the worker's reserved FD, so it must not alias a descriptor that
      // spawn itself rewrites or the separate retained package root.
      const int scene_root_fd = *config.scene_content_root_fd;
      struct stat status {};
      if (scene_root_fd <= worker_protocol::kProtocolDescriptor ||
          (config.retained_package_root_fd.has_value() &&
           (scene_root_fd == *config.retained_package_root_fd ||
            scene_root_fd == 6)) ||
          ::fstat(scene_root_fd, &status) != 0 || !S_ISDIR(status.st_mode)) {
        throw std::invalid_argument(
            "RoboPlan scene content root descriptor is invalid");
      }
    }
  }

  [[nodiscard]] core::Result<void>
  select_projection(const RoboPlanCandidateProjectionDTO &projection) {
    if (!config.require_retained_projection) {
      return core::Result<void>::Err(core::MakeError(
          core::ErrorCode::kInvalidStateTransition,
          core::ErrorReason::native_planner_projection_selection_unavailable));
    }
    // A projection that cannot be built refuses the selection; the caught
    // explanation travels with it (C18/C19): a ManyForge typed error as the
    // refused error's cause, any other one's what() as outside text.
    const auto margin_failure = [](const std::exception &exception) {
      auto refused = core::MakeError(
          core::ErrorCode::kInvalidRequest,
          core::ErrorReason::native_planner_projection_selection_failed);
      if (dynamic_cast<const core::TypedError *>(&exception) != nullptr ||
          dynamic_cast<const core::ProblemError *>(&exception) != nullptr) {
        core::SetCause(refused, core::CauseOf<link::ErrorDetailsInvalidRequestT>(
                                    exception, refused.code, {}));
      } else {
        core::SetExternalText(refused, exception.what());
      }
      return core::Result<void>::Err(std::move(refused));
    };
    if (const auto current = selection.load(std::memory_order_acquire);
        current && current->matches(projection)) {
      std::vector<RoboPlanPairMarginDTO> margins;
      std::vector<std::pair<std::string, std::string>> contact_pairs;
      try {
        margins = native_pair_margins(current->native_bodies,
                                      projection.clearance_margins.get());
        contact_pairs = native_contact_pairs(current->native_bodies, projection);
      } catch (const std::exception &exception) {
        return margin_failure(exception);
      }
      if (margins != current->pair_margins ||
          contact_pairs != current->contact_pairs) {
        auto updated = std::make_shared<ProjectionSelection>(*current);
        updated->pair_margins = std::move(margins);
        updated->contact_pairs = std::move(contact_pairs);
        selection.store(std::move(updated), std::memory_order_release);
      }
      return core::Result<void>::Ok();
    }
    RoboPlanWorkerModelDTO source;
    std::uint64_t source_generation = 0U;
    {
      std::lock_guard lock(request_mutex);
      source = base_model;
      source_generation = base_model_generation;
    }
    RoboPlanWorkerModelDTO projected;
    NativeBodies native_bodies;
    std::vector<RoboPlanPairMarginDTO> pair_margins;
    std::vector<std::pair<std::string, std::string>> contact_pairs;
    try {
      projected = project_worker_model(source, config, projection, native_bodies);
      pair_margins =
          native_pair_margins(native_bodies, projection.clearance_margins.get());
      contact_pairs = native_contact_pairs(native_bodies, projection);
    } catch (const std::exception &exception) {
      return margin_failure(exception);
    }
    std::lock_guard lock(request_mutex);
    if (active_request.load(std::memory_order_acquire)) {
      return core::Result<void>::Err(core::MakeError(
          core::ErrorCode::kInvalidStateTransition,
          core::ErrorReason::native_planner_projection_selection_busy));
    }
    if (source_generation != base_model_generation) {
      return core::Result<void>::Err(core::MakeError(
          core::ErrorCode::kInvalidStateTransition,
          core::ErrorReason::native_planner_projection_selection_busy));
    }
    if (const auto current = selection.load(std::memory_order_acquire);
        current && current->matches(projection)) {
      auto updated = std::make_shared<ProjectionSelection>(*current);
      updated->pair_margins = std::move(pair_margins);
      updated->contact_pairs = std::move(contact_pairs);
      selection.store(std::move(updated), std::memory_order_release);
      return core::Result<void>::Ok();
    }
    // A new revision whose worker scene is byte-identical keeps the worker:
    // it would rebuild exactly the scene it already holds.
    if (!loads_same_scene(projected)) {
      shutdown_worker();
    }
    model = std::move(projected);
    selection.store(
        std::make_shared<const ProjectionSelection>(ProjectionSelection{
            projection.projection_binding.projection_revision,
            projection.world->revision, projection.policy->revision,
            std::move(native_bodies), std::move(pair_margins),
            std::move(contact_pairs)}),
        std::memory_order_release);
    return core::Result<void>::Ok();
  }

  /// Compares the initialization the worker loads, so equal bytes mean an
  /// identical worker scene. A Program scene mesh is part of it by its
  /// captured content digest: an equal digest names the same immutable bytes
  /// the worker already loaded, a changed digest restarts it. Guarded by
  /// request_mutex.
  [[nodiscard]] bool
  loads_same_scene(const RoboPlanWorkerModelDTO &projected) const {
    try {
      return worker_protocol::encode_initialization(
                 worker_protocol::WorkerInitializationDTO{
                     model, binding, candidate_config}) ==
             worker_protocol::encode_initialization(
                 worker_protocol::WorkerInitializationDTO{
                     projected, binding, candidate_config});
    } catch (const std::exception &) {
      return false;
    }
  }

  [[nodiscard]] core::Result<void>
  replace_model(const RoboPlanWorkerModelDTO &replacement,
                std::shared_ptr<const void> &retired) {
    if (!config.require_retained_projection) {
      return core::Result<void>::Err(core::MakeError(
          core::ErrorCode::kInvalidStateTransition,
          core::ErrorReason::native_planner_model_replacement_unavailable));
    }
    if (replacement.native_scene_name.empty() ||
        !replacement.urdf_path.is_absolute() ||
        !replacement.srdf_path.is_absolute() ||
        replacement.package_paths.empty() ||
        !replacement.geometries.empty() ||
        !replacement.allowed_collision_pairs.empty() ||
        replacement.occupancy_map.has_value()) {
      return core::Result<void>::Err(core::MakeError(
          core::ErrorCode::kInvalidRequest,
          core::ErrorReason::native_planner_model_replacement_invalid));
    }
    std::lock_guard lock(request_mutex);
    if (active_request.load(std::memory_order_acquire)) {
      return core::Result<void>::Err(core::MakeError(
          core::ErrorCode::kInvalidStateTransition,
          core::ErrorReason::native_planner_model_replacement_busy));
    }
    // The selected projection was resolved against the previous model. Clear
    // it with the worker so the next request reprojects onto this model.
    shutdown_worker();
    // The offered map was placed for the previous model; the new model's
    // first generation starts without one until the next offer, and an offer
    // still in progress for the previous model is dropped.
    // Handed out (into the caller's empty holder): the caller, the backend,
    // releases it after its projection lock.
    retired = retire_map_offer();
    base_model = replacement;
    ++base_model_generation;
    model = replacement;
    model_joints.store(planner_model_joints(model), std::memory_order_release);
    selection.store(nullptr, std::memory_order_release);
    return core::Result<void>::Ok();
  }

  [[nodiscard]] core::Result<void>
  replace_settings(const RoboPlanCandidateComputerConfig &replacement) {
    std::lock_guard lock(request_mutex);
    // Equal initialization bytes: the running worker already has them.
    if (worker_protocol::encode_initialization(
            worker_protocol::WorkerInitializationDTO{model, binding, candidate_config}) ==
        worker_protocol::encode_initialization(
            worker_protocol::WorkerInitializationDTO{model, binding, replacement})) {
      return core::Result<void>::Ok();
    }
    if (active_request.load(std::memory_order_acquire)) {
      return core::Result<void>::Err(core::MakeError(
          core::ErrorCode::kInvalidStateTransition,
          core::ErrorReason::native_planner_settings_replacement_busy));
    }
    shutdown_worker();
    candidate_config = replacement;
    return core::Result<void>::Ok();
  }

  [[nodiscard]] core::Result<void>
  offer_map(std::shared_ptr<const RoboPlanOccupancyMap> map,
            const RoboPlanOccupancyMapOrder order) {
    // Over the bound: refused. The previous offer of its map generation
    // stays; the first offer of a newer generation still advances it, with
    // no map (an earlier generation's map is never the worker's after it).
    const bool refused = map && map->size_bytes() > config.maximum_occupancy_map_bytes;
    if (refused) map.reset();
    // Numbered and published in one step (the publication step, serialized
    // with every other): a later offer always has a larger number; an offer
    // not later in the owner's order than the newest is dropped, as is one
    // made for a replaced model (its frame belongs to that model; the map's
    // owner offers again after the Load).
    const auto model_epoch = latest_map.load()->model_epoch;
    if (before_offer_publication_for_test) std::exchange(before_offer_publication_for_test, {})();
    auto offer = std::make_shared<OccupancyMapOffer>(
        OccupancyMapOffer{0U, model_epoch, std::move(map), order});
    std::shared_ptr<const OccupancyMapOffer> displaced;  // Released after the step.
    bool published = false;
    {
      std::lock_guard lock(publication_mutex);
      auto current = latest_map.load();
      if (current->model_epoch == model_epoch &&
          (current->order < order || (current->retired && current->order == order)) &&
          !(refused && current->order.generation == order.generation)) {
        offer->number = current->number + 1U;
        latest_map.store(std::move(offer));
        published = true;
      }
      displaced = std::move(current);
    }
    const auto result = refused ? core::Result<void>::Err(core::MakeError(
                                      "occupancy_map_planner_bound_exceeded"))
                                : core::Result<void>::Ok();
    if (!published) return result;
    displaced.reset();
    // Sequentially consistent with start_worker's channel publication: an
    // offer is either sent here to the published channel or found there.
    if (const auto channel = map_channel.load()) {
      channel->deliver(latest_map);
    }
    return result;
  }

  /// Admission, under the backend's projection lock: `map` as the newest
  /// offer when the newest is earlier in the order (live, e.g. published by
  /// a caller racing the model replacement, or retired) or is the retired
  /// offer of the same order; an equal or later live offer stays. One
  /// publication step: no delivery, no logging. `displaced` gets the newest
  /// offer the step saw (replaced or left alone), the only one this restore
  /// releases, for the caller to release after its lock; the caller keeps
  /// `map`.
  [[nodiscard]] core::Result<bool>
  restore_map(const std::shared_ptr<const RoboPlanOccupancyMap> &map,
              const RoboPlanOccupancyMapOrder order,
              std::shared_ptr<const void> &displaced) {
    if (map && map->size_bytes() > config.maximum_occupancy_map_bytes)
      return core::Result<bool>::Err(core::MakeError("occupancy_map_planner_bound_exceeded"));
    auto restored = std::make_shared<OccupancyMapOffer>(OccupancyMapOffer{0U, 0U, map, order});
    if (before_restore_publication_for_test)
      std::exchange(before_restore_publication_for_test, {})();
    bool live = false;
    {
      std::lock_guard lock(publication_mutex);
      auto current = latest_map.load();
      if (current->order < order || (current->retired && current->order == order)) {
        restored->number = current->number + 1U;
        restored->model_epoch = current->model_epoch;
        latest_map.store(std::move(restored));
        live = true;
      } else {
        live = !current->retired;  // An equal or later live offer stays.
      }
      displaced = std::move(current);
    }
    return core::Result<bool>::Ok(live);
  }

  /// Drops the newest offer for a model replacement: the next offer number
  /// carries a Clear in a new epoch. Returns the dropped offer, for its
  /// owner to release outside request_mutex.
  [[nodiscard]] std::shared_ptr<const OccupancyMapOffer> retire_map_offer() {
    auto clear = std::make_shared<OccupancyMapOffer>();
    clear->retired = true;
    std::shared_ptr<const OccupancyMapOffer> current;
    {
      std::lock_guard lock(publication_mutex);
      current = latest_map.load();
      clear->number = current->number + 1U;
      clear->model_epoch = current->model_epoch + 1U;
      clear->order = current->order;
      latest_map.store(std::move(clear));
    }
    return current;
  }

  /// Test access: takes acknowledgements and sends a due offer, never
  /// waiting. True when the running generation has acknowledged the newest
  /// offer. -1 descriptor: no running generation.
  [[nodiscard]] bool map_offer_acknowledged() {
    const auto channel = map_channel.load();
    return channel && !channel->failed() && channel->deliver(latest_map);
  }
  [[nodiscard]] int map_channel_descriptor() {
    const auto channel = map_channel.load();
    return channel ? channel->descriptor() : -1;
  }

  [[nodiscard]] bool worker_alive() {
    if (!worker.has_value()) {
      return false;
    }
    int status = 0;
    const auto result = ::waitpid(worker->pid, &status, WNOHANG);
    if (result == 0) {
      return true;
    }
    if (result == worker->pid || (result < 0 && errno == ECHILD)) {
      worker->reaped = true;
      if (result == worker->pid) worker->status = status;
      report_worker_exit("idle");
      worker.reset();
      return false;
    }
    if (result < 0 && errno != EINTR) {
      worker.reset();
      return false;
    }
    return true;
  }

  /// History's record of a worker that ended without being asked to: how it
  /// ended (signal 9 is this client's kill of one that failed its request, or
  /// the kernel's), at which `stage` of its life, and the refusal it gave.
  void report_worker_exit(const std::string_view stage,
                          std::optional<core::ErrorDTO> refusal = std::nullopt) noexcept {
    link::ErrorDetailsHostEventT details;
    details.component_id = binding.controllable_component_id.value();
    details.stage = std::string(stage);
    details.pid = worker->pid;
    if (worker->status && WIFEXITED(*worker->status))
      details.exit_status = WEXITSTATUS(*worker->status);
    if (worker->status && WIFSIGNALED(*worker->status)) {
      details.signal = WTERMSIG(*worker->status);
      details.core_dumped = WCOREDUMP(*worker->status) != 0;
    }
    RecordHostCondition("planner_worker:" + binding.controllable_component_id.value(),
                    core::MakeError("planner_worker_exited", std::move(details)),
                    core::LogSeverity::kError, std::move(refusal));
  }

  void start_worker(const std::shared_ptr<ActiveRequest> &request,
                    Clock::time_point deadline) {
    if (worker_alive()) {
      if (request) {
        request->process.store(worker->signal, std::memory_order_release);
        check_request(request, deadline);
      }
      return;
    }

    int sockets[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) != 0) {
      throw std::runtime_error("could not create planner worker socket: " +
                               std::string(std::strerror(errno)));
    }
    UniqueFd parent_socket(sockets[0]);
    UniqueFd child_socket(sockets[1]);
    int map_sockets[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, map_sockets) != 0) {
      throw std::runtime_error("could not create planner occupancy map channel: " +
                               std::string(std::strerror(errno)));
    }
    UniqueFd parent_map_socket(map_sockets[0]);
    UniqueFd child_map_socket(map_sockets[1]);

    posix_spawn_file_actions_t actions;
    if (::posix_spawn_file_actions_init(&actions) != 0) {
      throw std::runtime_error("could not initialize planner spawn actions");
    }
    struct ActionGuard final {
      posix_spawn_file_actions_t *actions;
      ~ActionGuard() { ::posix_spawn_file_actions_destroy(actions); }
    } guard{&actions};
    UniqueFd duplicated_child;
    int child_descriptor = child_socket.get();
    const int parent_descriptor = parent_socket.get();
    const int protocol_descriptor = worker_protocol::kProtocolDescriptor;
    if (child_descriptor == protocol_descriptor) {
      const int duplicate =
          ::fcntl(child_descriptor, F_DUPFD_CLOEXEC, protocol_descriptor + 1);
      if (duplicate < 0) {
        throw std::runtime_error(
            "could not duplicate planner transport for worker executable");
      }
      duplicated_child.reset(duplicate);
      child_descriptor = duplicate;
    }
    // In the managed child, FD 3 is the Manager channel. Close it before
    // the protocol dup2 below; FD 3 then becomes only the worker transport.
    if (config.retained_package_root_fd.has_value() &&
        ::posix_spawn_file_actions_addclose(&actions, 3) != 0) {
      throw std::runtime_error(
          "could not close the inherited Manager channel for worker");
    }
    if ((child_descriptor != protocol_descriptor &&
         ::posix_spawn_file_actions_adddup2(&actions, child_descriptor,
                                            protocol_descriptor) != 0) ||
        (parent_descriptor != protocol_descriptor &&
         ::posix_spawn_file_actions_addclose(&actions, parent_descriptor) !=
             0) ||
        (child_descriptor != protocol_descriptor &&
         ::posix_spawn_file_actions_addclose(&actions, child_descriptor) !=
             0)) {
      throw std::runtime_error("could not configure planner spawn actions");
    }
    if (config.retained_package_root_fd.has_value()) {
      const int source_root_fd = *config.retained_package_root_fd;
      if (::posix_spawn_file_actions_adddup2(&actions, source_root_fd, 6) !=
              0 ||
          (source_root_fd != 6 &&
           ::posix_spawn_file_actions_addclose(&actions, source_root_fd) !=
               0) ||
          ::posix_spawn_file_actions_addclose(&actions, 4) != 0 ||
          ::posix_spawn_file_actions_addclose(&actions, 5) != 0) {
        throw std::runtime_error(
            "could not preserve the retained package descriptor for worker");
      }
    }
    // The scene content root and then the cancel word are mapped last, each
    // from a close-on-exec copy above its target, so no earlier action can
    // clobber them.
    UniqueFd scene_root_copy;
    if (config.scene_content_root_fd.has_value()) {
      const int source_scene_fd = *config.scene_content_root_fd;
      const int scene_target = worker_protocol::kSceneContentRootDescriptor;
      scene_root_copy.reset(
          ::fcntl(source_scene_fd, F_DUPFD_CLOEXEC, scene_target + 1));
      if (!scene_root_copy ||
          (source_scene_fd != scene_target &&
           ::posix_spawn_file_actions_addclose(&actions, source_scene_fd) !=
               0) ||
          ::posix_spawn_file_actions_adddup2(&actions, scene_root_copy.get(),
                                             scene_target) != 0) {
        throw std::runtime_error(
            "could not preserve the scene content root descriptor for worker");
      }
    }
    UniqueFd cancel_word_copy(
        ::fcntl(cancel_word.descriptor(), F_DUPFD_CLOEXEC,
                worker_protocol::kCancelWordDescriptor + 1));
    if (!cancel_word_copy ||
        ::posix_spawn_file_actions_adddup2(
            &actions, cancel_word_copy.get(),
            worker_protocol::kCancelWordDescriptor) != 0) {
      throw std::runtime_error("could not pass the cancel word to worker");
    }
    // Mapped after the cancel word, from a copy above every earlier target.
    UniqueFd map_channel_copy(
        ::fcntl(child_map_socket.get(), F_DUPFD_CLOEXEC,
                worker_protocol::kOccupancyMapDescriptor + 1));
    if (!map_channel_copy ||
        ::posix_spawn_file_actions_adddup2(
            &actions, map_channel_copy.get(),
            worker_protocol::kOccupancyMapDescriptor) != 0) {
      throw std::runtime_error(
          "could not pass the occupancy map channel to worker");
    }

    const std::string executable = config.worker_executable.string();
    const std::string parent_pid = std::to_string(::getpid());
    std::array<char *, 4U> arguments{const_cast<char *>(executable.c_str()),
                                     const_cast<char *>("--parent-pid"),
                                     const_cast<char *>(parent_pid.c_str()),
                                     nullptr};
    pid_t child = -1;
    const int spawned = ChildSpawnThread::run([&] {
      return ::posix_spawn(&child, executable.c_str(), &actions, nullptr,
                           arguments.data(), environ);
    });
    if (spawned != 0) {
      throw std::runtime_error("could not spawn planner worker: " +
                               std::string(std::strerror(spawned)));
    }
    child_socket.reset();
    scene_root_copy.reset();
    cancel_word_copy.reset();
    child_map_socket.reset();
    map_channel_copy.reset();

    try {
      auto signal = std::make_shared<ProcessSignalHandle>(open_pidfd(child));
      make_nonblocking(parent_socket.get());
      worker.emplace(
          WorkerProcess{child, std::move(parent_socket), signal, false});
#ifdef MANYFORGE_QUALIFICATION_TIMING
      ++worker_generation;
#endif
      if (request) {
        request->process.store(signal, std::memory_order_release);
        check_request(request, deadline);
      }
      // The newest offered map is queued before the initialization, so the
      // worker builds its first scene with it.
      make_nonblocking(parent_map_socket.get());
      const auto initial_map = latest_map.load();
      const bool map_follows = initial_map->map != nullptr;
      if (map_follows && send_occupancy_map(parent_map_socket.get(), *initial_map) !=
                             MapSend::kSent) {
        throw RequestFailure(RequestFailureKind::kTransport,
                             "could not queue the occupancy map for the worker");
      }
      auto channel = std::make_shared<OccupancyMapChannel>(
          std::move(parent_map_socket), *initial_map);
      const auto initialization = worker_protocol::encode_initialization(
          worker_protocol::WorkerInitializationDTO{model, binding,
                                                   candidate_config, map_follows});
      send_frame(worker->socket.get(), MessageType::kInitialize, initialization,
                 config.maximum_request_bytes, request, deadline);
      auto ready =
          receive_frame(worker->socket.get(), config.maximum_response_bytes,
                        request, deadline);
      if (ready.type == MessageType::kProtocolError) {
        auto protocol =
            worker_protocol::decode_protocol_error(ready.payload);
        if (protocol.kind ==
            worker_protocol::ProtocolErrorKind::kSceneMeshUnavailable) {
          throw RequestFailure(RequestFailureKind::kSceneMeshUnavailable,
                               std::move(protocol.mesh),
                               std::move(protocol.error));
        }
        throw RequestFailure(RequestFailureKind::kProtocol,
                             "worker rejected initialization",
                             std::move(protocol.error));
      }
      if (ready.type != MessageType::kReady || !ready.payload.empty()) {
        throw RequestFailure(RequestFailureKind::kProtocol,
                             "worker readiness response is malformed");
      }
      // Offers from now on go to this generation; one made during its
      // start-up is sent now.
      map_channel.store(channel);
      channel->deliver(latest_map);
    } catch (...) {
      if (worker.has_value()) {
        terminate_worker("start");
      } else {
        static_cast<void>(::kill(child, SIGKILL));
        while (::waitpid(child, nullptr, 0) < 0 && errno == EINTR) {
        }
      }
      throw;
    }
  }

  void reap_until(Clock::time_point deadline) noexcept {
    if (!worker.has_value() || worker->reaped) {
      return;
    }
    for (;;) {
      int status = 0;
      const auto result = ::waitpid(worker->pid, &status, WNOHANG);
      if (result == worker->pid || (result < 0 && errno == ECHILD)) {
        worker->reaped = true;
        if (result == worker->pid) worker->status = status;
        return;
      }
      if (result < 0 && errno != EINTR) {
        return;
      }
      if (Clock::now() >= deadline) {
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }

  void terminate_worker(const std::string_view stage,
                        std::optional<core::ErrorDTO> refusal = std::nullopt) noexcept {
    map_channel.store(nullptr);
    if (!worker.has_value()) {
      return;
    }
    worker->signal->kill();
    reap_until(Clock::now() + config.shutdown_timeout);
    report_worker_exit(stage, std::move(refusal));
    worker.reset();
  }

  void shutdown_worker() noexcept {
    map_channel.store(nullptr);
    if (!worker_alive()) {
      return;
    }
    try {
      const auto deadline = Clock::now() + config.shutdown_timeout;
      send_frame(worker->socket.get(), MessageType::kShutdown, {},
                 config.maximum_request_bytes, nullptr, deadline);
      reap_until(deadline);
    } catch (...) {
    }
    if (worker.has_value() && !worker->reaped) {
      terminate_worker("shutdown");
    } else {
      if (worker.has_value() && worker->status && *worker->status != 0)
        report_worker_exit("shutdown");
      worker.reset();
    }
  }

  template <typename Value, typename Encode, typename Decode>
  [[nodiscard]] core::Result<Value>
  transact(MessageType request_type, MessageType response_type,
           double timeout_s, bool ik, std::stop_token stop, Encode encode,
           Decode decode, bool whole_preparation_budget = false) {
    const auto request_started = Clock::now();
    auto active = std::make_shared<ActiveRequest>(
        next_request_number.fetch_add(1U, std::memory_order_relaxed) + 1U);
    active->answer_grace = config.request_transport_grace;
    std::shared_ptr<ActiveRequest> expected;
    if (!active_request.compare_exchange_strong(expected, active,
                                                std::memory_order_acq_rel,
                                                std::memory_order_acquire)) {
      return core::Result<Value>::Err(core::MakeError(
          core::ErrorCode::kInvalidStateTransition,
          core::ErrorReason::native_planner_concurrent_request_rejected));
    }
    struct ActiveGuard final {
      std::atomic<std::shared_ptr<ActiveRequest>> &slot;
      std::shared_ptr<ActiveRequest> value;
      ~ActiveGuard() {
        value->process.store(nullptr, std::memory_order_release);
        auto expected = value;
        static_cast<void>(slot.compare_exchange_strong(
            expected, nullptr, std::memory_order_acq_rel,
            std::memory_order_acquire));
      }
    } active_guard{active_request, active};
#ifdef MANYFORGE_QUALIFICATION_TIMING
    MF_TIMING(StopClientStart, core::detail::planning_trace_id, client_id, active->number,
              std::chrono::duration_cast<std::chrono::nanoseconds>(
                  request_started.time_since_epoch()).count());
    // Recorded after the callback retires. 1/2 normal answer/refusal,
    // 3/4 cancelled refusal/answer, 5 cancelled idle, 6 termination path,
    // 7 other failure. A cancellation alone never proves a worker answer.
    struct ClientEnd {
      std::uint64_t client;
      const ActiveRequest& request;
      unsigned outcome{7};
      ~ClientEnd() {
        MF_TIMING(StopClientEnd, client, request.number,
                  request.cancelled.load(std::memory_order_acquire), outcome);
      }
    } timing{client_id, *active};
#endif
    // Installed after the request has its number, so a stop requested before
    // this point runs the callback here and cancels exactly this request; a
    // later request has another number and is never reached.
    std::stop_callback on_stop(std::move(stop), [this, active]() noexcept {
      MF_TIMING(StopClientCancel, client_id, active->number, 0, 0);
      active->cancelled_at.store(Clock::now().time_since_epoch().count(),
                                 std::memory_order_relaxed);
      active->cancelled.store(true, std::memory_order_release);
      cancel_word.cancel(active->number);
    });
    std::string_view diagnostic_phase = "waiting_for_client_lock";
    std::optional<Clock::time_point> client_lock_acquired;
    std::optional<Clock::time_point> worker_ready;
    std::optional<Clock::time_point> send_completed;
    std::lock_guard lock(request_mutex);
    if (whole_preparation_budget)
      client_lock_acquired = Clock::now();

    if (config.require_retained_projection &&
        !selection.load(std::memory_order_acquire)) {
      return core::Result<Value>::Err(core::MakeError(
          core::ErrorCode::kInvalidStateTransition,
          core::ErrorReason::native_planner_projection_not_selected));
    }

    // True while the worker is known to be idle between requests: started
    // and not yet sent this request, or after its complete, well-formed
    // answer. A failure then leaves it warm; any other failure leaves its
    // state unknown (a request in flight, a broken stream, an exiting
    // worker), so it is killed and the next request starts a new one.
    bool worker_idle = false;
    try {
      const auto deadline = request_deadline(
          timeout_s,
          whole_preparation_budget ? std::chrono::milliseconds::zero()
                                   : config.request_transport_grace,
          whole_preparation_budget ? std::optional{request_started}
                                   : std::nullopt);
      diagnostic_phase = "waiting_for_worker";
      active->mode = CancelMode::kDeferred;
      start_worker(active,
                   std::min(deadline, Clock::now() + config.startup_timeout));
      MF_TIMING(StopClientWorker, client_id, active->number, worker_generation, worker->pid);
      active->mode = CancelMode::kImmediate;
      worker_idle = true;
      // An offer left by a full channel or behind an unacknowledged one is
      // sent before this request (the worker uses it from a later request).
      // A generation whose map channel has failed (here, at an offer or at
      // its start-up) would plan with a map that no longer follows the
      // offers: this request fails with the transport failure, its
      // generation is retired, and the next request starts a new one.
      if (const auto channel = map_channel.load()) {
        channel->deliver(latest_map);
        if (channel->failed()) {
          worker_idle = false;
          throw RequestFailure(RequestFailureKind::kTransport,
                               "occupancy map channel failed");
        }
      }
      if (whole_preparation_budget) {
        worker_ready = Clock::now();
      }
      check_request(active, deadline);
      diagnostic_phase = "encoding_request";
      // OD-649: the request's map generation is the newest offer's. A later
      // one than the worker's is entered at this request, which carries that
      // offer's map (no acknowledgement is awaited, and no map of the earlier
      // generation is used again).
      const auto channel = map_channel.load();
      const auto newest_map = latest_map.load();
      worker_protocol::RequestMapDTO request_map{channel->generation(), 0U};
      int carried_map = -1;
      const bool enters = newest_map->order.generation > request_map.generation;
      if (enters) {
        request_map.generation = newest_map->order.generation;
        if (newest_map->map) {
          request_map.offer = newest_map->number;
          carried_map = newest_map->map->descriptor();
        }
      }
      const std::string payload =
          worker_protocol::encode_request_map(request_map) + encode(deadline);
      diagnostic_phase = "sending_request";
      check_request(active, deadline);
      cancel_word.sent(active->number);
      active->mode = CancelMode::kAwaitAnswer;
      worker_idle = false;
      if (before_send_for_test) std::exchange(before_send_for_test, {})();
      send_frame(worker->socket.get(), request_type, payload,
                 config.maximum_request_bytes, active, deadline, carried_map);
      if (enters) {
        channel->entered(request_map.generation, newest_map->number);
        channel->deliver(latest_map);
      }
      if (whole_preparation_budget)
        send_completed = Clock::now();
      diagnostic_phase = "awaiting_result";
      auto response =
          receive_frame(worker->socket.get(), config.maximum_response_bytes,
                        active, deadline);
      MF_TIMING(StopClientReply, client_id, active->number,
                active->cancelled.load(std::memory_order_acquire), response.type == response_type);
      if (response.type == MessageType::kProtocolError) {
        auto protocol =
            worker_protocol::decode_protocol_error(response.payload);
        if (protocol.kind ==
            worker_protocol::ProtocolErrorKind::kSceneMeshUnavailable) {
          throw RequestFailure(RequestFailureKind::kSceneMeshUnavailable,
                               std::move(protocol.mesh),
                               std::move(protocol.error));
        }
        throw RequestFailure(RequestFailureKind::kProtocol,
                             "worker rejected request",
                             std::move(protocol.error));
      }
      if (response.type != response_type) {
        throw RequestFailure(RequestFailureKind::kProtocol,
                             "worker returned an unexpected response type");
      }
      diagnostic_phase = "decoding_result";
      auto result = [&] {
        try {
          return decode(response.payload);
        } catch (const std::invalid_argument &) {
          throw RequestFailure(RequestFailureKind::kProtocol,
                               "worker response payload is malformed");
        }
      }();
      worker_idle = true;
#ifdef MANYFORGE_QUALIFICATION_TIMING
      timing.outcome = result.ok() ? 1U : 2U;
#endif
      if (active->cancelled.load(std::memory_order_acquire)) {
        // The worker answered the cancel, or finished just before it saw
        // it; the answer is discarded either way. Its own refusal (the
        // planning stage it stopped in) is the cause.
        std::optional<core::ErrorDTO> answer;
        if (!result.ok()) {
          answer = result.error();
        }
        throw RequestFailure(RequestFailureKind::kCancelled,
                             "worker request was cancelled",
                             std::move(answer));
      }
      check_request(active, deadline);
      if (!result.ok()) {
        if (const auto current = selection.load(std::memory_order_acquire)) {
          resolve_collision_pair(result.error(), current->native_bodies);
        }
      }
      return result;
    } catch (const RequestFailure &failure) {
      // A cancelled request is reported as cancelled even when its worker
      // also failed.
      auto diagnosed = request_failure_error(
          failure.kind == RequestFailureKind::kTransport &&
                  active->cancelled.load(std::memory_order_acquire)
              ? RequestFailure(RequestFailureKind::kCancelled, failure.what())
              : failure,
          ik);
      // The moving replacement's own diagnostics travel with every identified
      // worker failure: its failed stage on the arm the refusal carries, and
      // the transport timings the planning job's arm carries.
      if (whole_preparation_budget) {
        const auto elapsed_ns = [&](Clock::time_point stamp) {
          return static_cast<std::uint64_t>(
              std::chrono::duration_cast<std::chrono::nanoseconds>(
                  stamp - request_started)
                  .count());
        };
        if (auto *job =
                core::DetailsOf<link::ErrorDetailsPlanningJobT>(diagnosed)) {
          job->failure_stage = std::string(diagnostic_phase);
          job->worker_request_elapsed_ns =
              flatbuffers::Optional<std::uint64_t>(elapsed_ns(Clock::now()));
          if (client_lock_acquired) {
            job->worker_lock_wait_ns = flatbuffers::Optional<std::uint64_t>(
                elapsed_ns(*client_lock_acquired));
          }
          if (worker_ready) {
            job->worker_ready_after_ns = flatbuffers::Optional<std::uint64_t>(
                elapsed_ns(*worker_ready));
          }
          if (send_completed) {
            job->worker_send_completed_after_ns =
                flatbuffers::Optional<std::uint64_t>(
                    elapsed_ns(*send_completed));
          }
          if (worker) {
            job->worker_pid = flatbuffers::Optional<std::uint64_t>(
                static_cast<std::uint64_t>(worker->pid));
          }
        } else if (auto *planning =
                       core::DetailsOf<link::ErrorDetailsPlanningFailureT>(
                           diagnosed)) {
          planning->failure_stage = std::string(diagnostic_phase);
        }
      }
#ifdef MANYFORGE_QUALIFICATION_TIMING
      if (!worker_idle) timing.outcome = 6;
      else if (active->cancelled.load(std::memory_order_acquire))
        timing.outcome = timing.outcome == 2 ? 3 : timing.outcome == 1 ? 4 : 5;
#endif
      if (!worker_idle) {
        terminate_worker("request", diagnosed);
      }
      return core::Result<Value>::Err(std::move(diagnosed));
    } catch (...) {
#ifdef MANYFORGE_QUALIFICATION_TIMING
      timing.outcome = worker_idle ? 7 : 6;
#endif
      if (!worker_idle) {
        terminate_worker("request");
      }
      return core::Result<Value>::Err(core::MakeError(
          ik ? core::ErrorCode::kIkFailed : core::ErrorCode::kPlanningFailed,
          ik ? core::ErrorReason::native_ik_worker_unavailable
             : core::ErrorReason::native_planner_worker_unavailable));
    }
  }

  // base_model and its generation are guarded by request_mutex.
  RoboPlanWorkerModelDTO base_model;
  std::uint64_t base_model_generation{0U};
  RoboPlanWorkerModelDTO model;
  RoboPlanCandidateBindingDTO binding;
  RoboPlanCandidateComputerConfig candidate_config;
  ProcessContainedCandidateClientConfig config;
  std::mutex request_mutex;
  std::optional<WorkerProcess> worker;
  std::atomic<std::shared_ptr<const ProjectionSelection>> selection;
  std::atomic<std::shared_ptr<ActiveRequest>> active_request;
  std::atomic<std::uint64_t> next_request_number{0U};
  SharedCancelWord cancel_word;
  // The newest occupancy map offer, and the running generation's map channel
  // (null while none runs). Both are read and replaced without request_mutex,
  // so an offer never waits for a request. The newest offer is read without
  // a lock and replaced only in the publication step: under
  // `publication_mutex`, a leaf lock that holds the choice and the pointer
  // swap only (no I/O, no logging, no allocation, no final release: the
  // displaced offer is handed out and released after it).
  std::mutex publication_mutex;
  std::atomic<std::shared_ptr<const OccupancyMapOffer>> latest_map{
      std::make_shared<const OccupancyMapOffer>()};
  std::atomic<std::shared_ptr<OccupancyMapChannel>> map_channel;
  // Test access: called once, right before the next request is sent.
  std::function<void()> before_send_for_test;
  // Test access: called once, in the next offer, between its load of the
  // newest offer (and its model epoch) and its publication.
  std::function<void()> before_offer_publication_for_test;
  // Test access: called once, in the next restore, before its publication
  // step.
  std::function<void()> before_restore_publication_for_test;
  // What the current model can pose; read by requests without request_mutex.
  std::atomic<std::shared_ptr<const PlannerModelJoints>> model_joints;
};

ProcessContainedRoboPlanCandidateClient::
    ProcessContainedRoboPlanCandidateClient(
        RoboPlanWorkerModelDTO model, RoboPlanCandidateBindingDTO binding,
        RoboPlanCandidateComputerConfig candidate_config,
        ProcessContainedCandidateClientConfig config)
    : impl_(std::make_unique<Impl>(std::move(model), std::move(binding),
                                   std::move(candidate_config),
                                   std::move(config))) {}

ProcessContainedRoboPlanCandidateClient::
    ~ProcessContainedRoboPlanCandidateClient() = default;

const RoboPlanCandidateBindingDTO &
ProcessContainedRoboPlanCandidateClient::binding() const noexcept {
  return impl_->binding;
}

core::Result<core::TrajectoryDTO>
ProcessContainedRoboPlanCandidateClient::compute(
    const RoboPlanCandidateRequestDTO &selected_request, std::stop_token stop) {
  return compute_with_target(selected_request, std::move(stop), nullptr);
}

namespace {

// Where the other components of the cell are observed at this moment: the
// cell model's coordinates outside the planned group. `code` is the refusing
// request's own code (planning or IK).
[[nodiscard]] core::Result<RoboPlanOtherCoordinatesDTO> observe_other_coordinates(
    const ProcessContainedCandidateClientConfig &config,
    const RoboPlanCandidateBindingDTO &binding, const PlannerModelJoints &model_joints,
    const char *code, std::shared_ptr<const core::CellModelStateSources> *checked_sources = nullptr,
    const std::optional<core::PreviewToolPosition> &tool = std::nullopt) {
  using Result = core::Result<RoboPlanOtherCoordinatesDTO>;
  RoboPlanOtherCoordinatesDTO other;
  auto sources = config.cell_model_state && config.clock ? config.cell_model_state->Get() : nullptr;
  if (!sources && tool) return Result::Err(core::MakeError("kinematic_coordinate_missing"));
  if (!sources) return Result::Ok(std::move(other));
  for (const auto &source : *sources) {
    if (!source.publication) continue;
    const auto names = source.publication->canonical_joint_names();
    other.joint_names.insert(other.joint_names.end(), names.begin(), names.end());
  }
  // Bound by name to the list just built; this planner's own source drops out.
  const auto bound = core::bind_cell_model_state(*sources, other.joint_names,
                                                 binding.compiled_joint_names);
  other.positions.assign(other.joint_names.size(), 0.0);
  if (const auto unavailable = core::overlay_cell_model_state(
          bound, config.clock->now(), std::span<double>(other.positions))) {
    return Result::Err(
        core::peer_state_unavailable_error<link::ErrorDetailsPlanningFailureT>(
            unavailable, code));
  }
  if (tool) {
    const auto index = core::preview_tool_index(bound, *tool);
    if (!index || *index >= other.positions.size())
      return Result::Err(core::MakeError("kinematic_coordinate_missing"));
    other.positions[*index] = tool->position_si;
  }
  // Only what the planner's model can pose is sent: its scalar joints. A
  // source coordinate that is not one of them is refused here, not dropped
  // and not left for the worker to fail on.
  RoboPlanOtherCoordinatesDTO written;
  for (const auto &source : bound) {
    for (const auto index : source.target_indices) {
      if (index == core::BoundCellModelStateSource::kNotBound) continue;
      auto &name = other.joint_names[index];
      if (!std::binary_search(model_joints.scalar.begin(), model_joints.scalar.end(), name)) {
        const bool known = std::binary_search(model_joints.other.begin(),
                                              model_joints.other.end(), name);
        // Both are codes of their own (error_details.yaml), not reasons of
        // the request's wrapper code.
        if (known) {
          link::ErrorDetailsRobotJointT details;
          details.joint_name = name;
          return Result::Err(core::MakeError(
              "robot_state_joint_not_scalar", std::move(details)));
        }
        return Result::Err(core::MakeError("kinematic_coordinate_missing"));
      }
      written.joint_names.push_back(name);
      written.positions.push_back(other.positions[index]);
    }
  }
  if (checked_sources) *checked_sources = std::move(sources);
  return Result::Ok(std::move(written));
}

// Keep the sample sent to this worker, even when the publication has
// advanced while it was solving. Only a rejected target carries a pose.
void keep_rejected_gripper(core::ErrorDTO &error, const core::CellModelStateSources &sources,
                           const RoboPlanCandidateBindingDTO &binding,
                           const RoboPlanOtherCoordinatesDTO &other) {
  auto *details = core::DetailsOf<link::ErrorDetailsPlanningFailureT>(error);
  if (!details || details->rejected_joint_names.empty()) return;
  for (const auto i : core::rejected_gripper_indices(sources, binding.controllable_component_id,
                                                    other.joint_names)) {
    details->rejected_gripper_joint_names.push_back(other.joint_names[i]);
    details->rejected_gripper_positions_si.push_back(other.positions[i]);
  }
}

}  // namespace

core::Result<core::TrajectoryDTO>
ProcessContainedRoboPlanCandidateClient::compute_with_target(
    const RoboPlanCandidateRequestDTO &selected_request, std::stop_token stop,
    std::optional<core::ControlledStateDTO> *target,
    std::optional<core::BlendSplitDTO>* blend_split,
    std::optional<std::uint64_t> *occupancy_map_revision) {
  const auto request_started = Clock::now();
  if (target) target->reset();
  if (blend_split) blend_split->reset();
  if (occupancy_map_revision) occupancy_map_revision->reset();
  // The selected projection's clearance margins and end-window contact
  // pairs travel with this plan.
  auto request = selected_request;
  if (const auto selected = impl_->selection.load(std::memory_order_acquire)) {
    request.collision_pair_margins = selected->pair_margins;
    request.contact_allowed_pairs = selected->contact_pairs;
  }
  std::shared_ptr<const core::CellModelStateSources> checked_sources;
  auto other_coordinates = observe_other_coordinates(
      impl_->config, impl_->binding,
      *impl_->model_joints.load(std::memory_order_acquire), core::kErrorPlanningFailed,
      &checked_sources, request.preview_tool_position);
  request.preview_tool_position.reset();
  if (!other_coordinates.ok())
    return core::Result<core::TrajectoryDTO>::Err(other_coordinates.error());
  request.other_coordinates = std::move(other_coordinates.value());
  if (request.blend || request.collision_mode == core::PlannerCollisionMode::kDiagnosticDisabled) {
    request.planning_timeout_s -= std::chrono::duration<double>(Clock::now() - request_started).count();
    if (request.planning_timeout_s <= 0.0)
      return core::Result<core::TrajectoryDTO>::Err(core::MakeError(
          core::ErrorCode::kPlanningTimeout,
          core::ErrorReason::planning_timeout));
  }
  auto result = impl_->transact<core::TrajectoryDTO>(
      MessageType::kPlan, MessageType::kPlanResult,
      request.moving_replacement
          ? request.moving_replacement->remaining_preparation_budget_s
          : request.planning_timeout_s,
      false, std::move(stop),
      [&request](Clock::time_point deadline) {
        if (request.blend) {
          request.planning_timeout_s = std::chrono::duration<double>(deadline - Clock::now()).count();
          if (request.planning_timeout_s <= 0.0)
            throw RequestFailure(RequestFailureKind::kTimeout, "blend planning budget expired before dispatch");
          return worker_protocol::encode_candidate_request(request);
        }
        if (!request.moving_replacement) {
          auto remaining = request;
          if (request.collision_mode == core::PlannerCollisionMode::kDiagnosticDisabled) {
            remaining.diagnostic_deadline_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                deadline.time_since_epoch()).count();
            remaining.planning_timeout_s = std::chrono::duration<double>(deadline - Clock::now()).count();
          }
          return worker_protocol::encode_candidate_request(remaining);
        }
        auto remaining = request;
        const auto now = Clock::now();
        remaining.moving_replacement->remaining_preparation_budget_s =
            std::chrono::duration<double>(deadline - now).count();
        std::optional<std::int64_t> planning_deadline_ns;
        if (const auto planning = request.moving_replacement->remaining_planning_budget_s) {
          if (!std::isfinite(*planning) || *planning <= 0.0 ||
              *planning > std::chrono::duration<double>(std::chrono::hours(24)).count())
            throw RequestFailure(RequestFailureKind::kProtocol,
                                 "moving planning budget is invalid");
          // The worker shares this host's steady clock. Carry the absolute cap
          // so socket transfer and decoding cannot restart its planning budget.
          const auto planning_deadline = deadline -
              std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(
                  std::max(0.0, request.moving_replacement->remaining_preparation_budget_s -
                                    *planning)));
          const double available =
              std::chrono::duration<double>(planning_deadline - now).count();
          if (available <= 0.0)
            throw RequestFailure(RequestFailureKind::kTimeout,
                                 "moving planning budget expired before dispatch");
          remaining.moving_replacement->remaining_planning_budget_s = available;
          planning_deadline_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     planning_deadline.time_since_epoch()).count();
        }
        return worker_protocol::encode_candidate_request(remaining, planning_deadline_ns);
      },
      [target, blend_split, occupancy_map_revision](std::string_view bytes) {
        return worker_protocol::decode_trajectory_result(bytes, target, blend_split,
                                                         occupancy_map_revision);
      },
      request.moving_replacement.has_value() || request.blend.has_value() ||
          request.collision_mode == core::PlannerCollisionMode::kDiagnosticDisabled);
  if (!result.ok() && checked_sources)
    keep_rejected_gripper(result.error(), *checked_sources, impl_->binding, request.other_coordinates);
  return result;
}

core::Result<std::vector<double>>
ProcessContainedRoboPlanCandidateClient::solve_ik(
    const core::Pose3DTO &goal, const core::ResolvedFrameDTO &base_frame,
    const core::ResolvedFrameDTO &tcp_frame,
    const core::ControlledStateDTO &seed_state, double timeout_s,
    std::stop_token stop, std::optional<std::uint64_t> *occupancy_map_revision) {
  if (occupancy_map_revision) occupancy_map_revision->reset();
  // The selected projection's contact pairs travel with this solve; a
  // projection selected for IK has none.
  std::vector<std::pair<std::string, std::string>> contact_pairs;
  if (const auto selected = impl_->selection.load(std::memory_order_acquire)) {
    contact_pairs = selected->contact_pairs;
  }
  std::shared_ptr<const core::CellModelStateSources> checked_sources;
  const auto other_coordinates = observe_other_coordinates(
      impl_->config, impl_->binding,
      *impl_->model_joints.load(std::memory_order_acquire), core::kErrorIkFailed, &checked_sources);
  if (!other_coordinates.ok())
    return core::Result<std::vector<double>>::Err(other_coordinates.error());
  auto result = impl_->transact<std::vector<double>>(
      MessageType::kIk, MessageType::kIkResult, timeout_s, true, std::move(stop),
      [&goal, &base_frame, &tcp_frame, &seed_state, timeout_s, &contact_pairs,
       &other_coordinates](Clock::time_point) {
        worker_protocol::WorkerIkRequestDTO request{goal, base_frame, tcp_frame,
                                                    seed_state, timeout_s,
                                                    contact_pairs};
        request.other_coordinates = other_coordinates.value();
        return worker_protocol::encode_ik_request(request);
      },
      [occupancy_map_revision](std::string_view bytes) {
        return worker_protocol::decode_ik_result(bytes, occupancy_map_revision);
      });
  if (!result.ok() && checked_sources)
    keep_rejected_gripper(result.error(), *checked_sources, impl_->binding, other_coordinates.value());
  return result;
}

core::Result<std::vector<double>>
ProcessContainedRoboPlanCandidateClient::solve_ik_diagnostic(
    const core::Pose3DTO &goal, const core::ResolvedFrameDTO &base_frame,
    const core::ResolvedFrameDTO &tcp_frame,
    const core::ControlledStateDTO &seed_state, double timeout_s,
    const std::optional<core::TolerancesDTO> &tolerances, std::stop_token stop) {
  const auto other_coordinates = observe_other_coordinates(
      impl_->config, impl_->binding,
      *impl_->model_joints.load(std::memory_order_acquire), core::kErrorIkFailed);
  if (!other_coordinates.ok())
    return core::Result<std::vector<double>>::Err(other_coordinates.error());
  return impl_->transact<std::vector<double>>(
      MessageType::kIk, MessageType::kIkResult, timeout_s, true, std::move(stop),
      [&goal, &base_frame, &tcp_frame, &seed_state, &tolerances,
       &other_coordinates](Clock::time_point deadline) {
        worker_protocol::WorkerIkRequestDTO request{goal, base_frame, tcp_frame,
                                                    seed_state, std::chrono::duration<double>(deadline - Clock::now()).count()};
        request.collision_mode = core::PlannerCollisionMode::kDiagnosticDisabled;
        request.diagnostic_deadline_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            deadline.time_since_epoch()).count();
        request.diagnostic_tolerances = tolerances;
        request.other_coordinates = other_coordinates.value();
        return worker_protocol::encode_ik_request(request);
      },
      [](std::string_view bytes) { return worker_protocol::decode_ik_result(bytes); },
      true);
}

bool ProcessContainedRoboPlanCandidateClient::requires_retained_projection()
    const noexcept {
  return impl_->config.require_retained_projection;
}

core::Result<void>
ProcessContainedRoboPlanCandidateClient::select_retained_projection(
    const RoboPlanCandidateProjectionDTO &projection) {
  return impl_->select_projection(projection);
}

core::Result<void>
ProcessContainedRoboPlanCandidateClient::replace_retained_model(
    const RoboPlanWorkerModelDTO &model, std::shared_ptr<const void> &retired) {
  return impl_->replace_model(model, retired);
}

core::Result<void>
ProcessContainedRoboPlanCandidateClient::replace_retained_settings(
    const RoboPlanCandidateComputerConfig &settings) {
  return impl_->replace_settings(settings);
}

bool ProcessContainedCandidateClientTestAccess::occupancy_map_acknowledged(
    ProcessContainedRoboPlanCandidateClient &client) {
  return client.impl_->map_offer_acknowledged();
}

int ProcessContainedCandidateClientTestAccess::occupancy_map_channel(
    ProcessContainedRoboPlanCandidateClient &client) {
  return client.impl_->map_channel_descriptor();
}

void ProcessContainedCandidateClientTestAccess::before_next_restore_publication(
    ProcessContainedRoboPlanCandidateClient &client, std::function<void()> hook) {
  client.impl_->before_restore_publication_for_test = std::move(hook);
}

void ProcessContainedCandidateClientTestAccess::before_next_offer_publication(
    ProcessContainedRoboPlanCandidateClient &client, std::function<void()> hook) {
  client.impl_->before_offer_publication_for_test = std::move(hook);
}

void ProcessContainedCandidateClientTestAccess::before_next_send(
    ProcessContainedRoboPlanCandidateClient &client, std::function<void()> hook) {
  client.impl_->before_send_for_test = std::move(hook);
}

core::Result<void> ProcessContainedRoboPlanCandidateClient::offer_occupancy_map(
    std::shared_ptr<const RoboPlanOccupancyMap> map, const RoboPlanOccupancyMapOrder order) {
  return impl_->offer_map(std::move(map), order);
}

core::Result<bool> ProcessContainedRoboPlanCandidateClient::restore_retired_occupancy_map(
    const std::shared_ptr<const RoboPlanOccupancyMap> &map,
    const RoboPlanOccupancyMapOrder order, std::shared_ptr<const void> &displaced) {
  return impl_->restore_map(map, order, displaced);
}

} // namespace manyforge::roboplan_backend
