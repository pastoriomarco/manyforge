#include "roboplan_worker_protocol.hpp"
#include "worker_scene_meshes.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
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
#include <exception>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <Eigen/Core>
#include <Eigen/Geometry>
#include <coal/octree.h>
#include <manyforge_occupancy_map/occupancy_map.hpp>
#include <roboplan/core/geometry_wrappers.hpp>
#include <roboplan/core/scene.hpp>
#include <tl/expected.hpp>

#include "manyforge_roboplan/roboplan_scene_factory.hpp"
#include <manyforge_collision/scene_asset_root.hpp>
#include <manyforge_core/process_diagnostics.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/typed_error.hpp>

namespace manyforge::roboplan_backend {
namespace {

using worker_protocol::Frame;
using worker_protocol::MessageType;

constexpr std::size_t kHeaderBytes = 16U;
constexpr std::size_t kMaximumFrameBytes = 256U * 1024U * 1024U;
/// The producer named on every error this worker frames (the wire requires
/// one).
constexpr std::string_view kProducer = "candidate_worker";

/// A captured scene mesh is missing from the content root or its bytes differ
/// from its digest: `mesh` is its identity, `external_text` the outside text
/// that explained the failed open, when there was one.
class SceneMeshUnavailable final : public std::runtime_error {
 public:
  explicit SceneMeshUnavailable(std::string mesh,
                                std::string external_text = {})
      : std::runtime_error("captured scene mesh content is unavailable"),
        mesh(std::move(mesh)),
        external_text(std::move(external_text)) {}

  std::string mesh;
  std::string external_text;
};

/// The worker's own refusal: `external_text` is the outside (OS, library)
/// text that came with it, when there was one. `what()` is ManyForge prose
/// for the log only, never external text.
class WorkerFailure final : public std::runtime_error {
 public:
  explicit WorkerFailure(std::string message, std::string external_text = {})
      : std::runtime_error(external_text.empty()
                               ? std::move(message)
                               : std::move(message) + ": " + external_text),
        external_text(std::move(external_text)) {}

  std::string external_text;
};

[[noreturn]] void fail(std::string message) {
  throw WorkerFailure("RoboPlan candidate worker: " + std::move(message));
}

/// As fail(), carrying the outside text that explained the condition.
[[noreturn]] void fail_outside(std::string message, std::string external_text) {
  throw WorkerFailure("RoboPlan candidate worker: " + std::move(message),
                      std::move(external_text));
}

void read_all(int descriptor, void* output, std::size_t size) {
  auto* bytes = static_cast<char*>(output);
  std::size_t offset = 0U;
  while (offset < size) {
    const auto count = ::read(descriptor, bytes + offset, size - offset);
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count < 0) {
      fail_outside("read failed", std::strerror(errno));
    }
    if (count == 0) {
      fail("protocol peer closed");
    }
    offset += static_cast<std::size_t>(count);
  }
}

void write_all(int descriptor, const void* input, std::size_t size) {
  const auto* bytes = static_cast<const char*>(input);
  std::size_t offset = 0U;
  while (offset < size) {
    const auto count =
        ::send(descriptor, bytes + offset, size - offset, MSG_NOSIGNAL);
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count < 0) {
      fail_outside("write failed", std::strerror(errno));
    }
    if (count == 0) {
      fail("protocol write made no progress");
    }
    offset += static_cast<std::size_t>(count);
  }
}

void put_u16(std::array<unsigned char, kHeaderBytes>& header,
             std::size_t offset, std::uint16_t value) {
  header[offset] = static_cast<unsigned char>(value & 0xffU);
  header[offset + 1U] = static_cast<unsigned char>((value >> 8U) & 0xffU);
}

void put_u32(std::array<unsigned char, kHeaderBytes>& header,
             std::size_t offset, std::uint32_t value) {
  for (unsigned shift = 0U; shift < 32U; shift += 8U) {
    header[offset++] = static_cast<unsigned char>((value >> shift) & 0xffU);
  }
}

void put_u64(std::array<unsigned char, kHeaderBytes>& header,
             std::size_t offset, std::uint64_t value) {
  for (unsigned shift = 0U; shift < 64U; shift += 8U) {
    header[offset++] = static_cast<unsigned char>((value >> shift) & 0xffU);
  }
}

[[nodiscard]] std::uint16_t get_u16(
    const std::array<unsigned char, kHeaderBytes>& header,
    std::size_t offset) {
  return static_cast<std::uint16_t>(header[offset]) |
         (static_cast<std::uint16_t>(header[offset + 1U]) << 8U);
}

[[nodiscard]] std::uint32_t get_u32(
    const std::array<unsigned char, kHeaderBytes>& header,
    std::size_t offset) {
  std::uint32_t value = 0U;
  for (unsigned shift = 0U; shift < 32U; shift += 8U) {
    value |= static_cast<std::uint32_t>(header[offset++]) << shift;
  }
  return value;
}

[[nodiscard]] std::uint64_t get_u64(
    const std::array<unsigned char, kHeaderBytes>& header,
    std::size_t offset) {
  std::uint64_t value = 0U;
  for (unsigned shift = 0U; shift < 64U; shift += 8U) {
    value |= static_cast<std::uint64_t>(header[offset++]) << shift;
  }
  return value;
}

/// Reads a frame header. A Plan or IK frame may carry one descriptor on its
/// first bytes (RequestMapDTO); it is stored in `*attached` (-1: none), and
/// any descriptor where none may travel (`attached` null) or a second one is
/// a protocol violation.
void read_header(int descriptor, std::array<unsigned char, kHeaderBytes>& header,
                 int* attached) {
  std::size_t offset = 0U;
  while (offset < header.size()) {
    alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int))> control{};
    iovec data{header.data() + offset, header.size() - offset};
    msghdr message{};
    message.msg_iov = &data;
    message.msg_iovlen = 1U;
    message.msg_control = control.data();
    message.msg_controllen = control.size();
    const auto count = ::recvmsg(descriptor, &message, MSG_CMSG_CLOEXEC);
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count < 0) {
      fail_outside("read failed", std::strerror(errno));
    }
    for (cmsghdr* entry = CMSG_FIRSTHDR(&message); entry != nullptr;
         entry = CMSG_NXTHDR(&message, entry)) {
      int received = -1;
      if (entry->cmsg_level == SOL_SOCKET && entry->cmsg_type == SCM_RIGHTS &&
          entry->cmsg_len == CMSG_LEN(sizeof(int))) {
        std::memcpy(&received, CMSG_DATA(entry), sizeof(int));
      }
      if (received < 0 || attached == nullptr || *attached >= 0) {
        if (received >= 0) static_cast<void>(::close(received));
        fail("frame carried an unexpected control message");
      }
      *attached = received;
    }
    if ((message.msg_flags & MSG_CTRUNC) != 0) {
      fail("frame carried an unexpected control message");
    }
    if (count == 0) {
      fail("protocol peer closed");
    }
    offset += static_cast<std::size_t>(count);
  }
}

[[nodiscard]] Frame receive_frame(int descriptor, int* attached = nullptr) {
  std::array<unsigned char, kHeaderBytes> header{};
  read_header(descriptor, header, attached);
  if (get_u32(header, 0U) != worker_protocol::kFrameMagic ||
      get_u16(header, 4U) != worker_protocol::kProtocolVersion) {
    fail("frame header has an unsupported magic or version");
  }
  const auto raw_type = get_u16(header, 6U);
  if (raw_type < static_cast<std::uint16_t>(MessageType::kInitialize) ||
      raw_type > static_cast<std::uint16_t>(MessageType::kProtocolError)) {
    fail("frame type is invalid");
  }
  const auto payload_size = get_u64(header, 8U);
  if (payload_size > kMaximumFrameBytes ||
      payload_size > std::numeric_limits<std::size_t>::max()) {
    fail("frame payload exceeds its byte bound");
  }
  std::string payload(static_cast<std::size_t>(payload_size), '\0');
  if (!payload.empty()) {
    read_all(descriptor, payload.data(), payload.size());
  }
  return {static_cast<MessageType>(raw_type), std::move(payload)};
}

void send_frame(int descriptor, MessageType type, std::string_view payload) {
  if (payload.size() > kMaximumFrameBytes) {
    fail("outgoing frame payload exceeds its byte bound");
  }
  std::array<unsigned char, kHeaderBytes> header{};
  put_u32(header, 0U, worker_protocol::kFrameMagic);
  put_u16(header, 4U, worker_protocol::kProtocolVersion);
  put_u16(header, 6U, static_cast<std::uint16_t>(type));
  put_u64(header, 8U, payload.size());
  write_all(descriptor, header.data(), header.size());
  if (!payload.empty()) {
    write_all(descriptor, payload.data(), payload.size());
  }
}

[[nodiscard]] Eigen::Matrix4d transform(const core::Pose3DTO& pose) {
  const auto& q = pose.orientation;
  if (!std::isfinite(pose.position_m.x_m) ||
      !std::isfinite(pose.position_m.y_m) ||
      !std::isfinite(pose.position_m.z_m) || !std::isfinite(q.x) ||
      !std::isfinite(q.y) || !std::isfinite(q.z) || !std::isfinite(q.w)) {
    fail("geometry pose is non-finite");
  }
  Eigen::Quaterniond orientation(q.w, q.x, q.y, q.z);
  const double scale = orientation.coeffs().cwiseAbs().maxCoeff();
  if (!std::isfinite(scale) || scale <= 0.0) {
    fail("geometry pose has a zero-norm orientation");
  }
  orientation.coeffs() /= scale;
  orientation.normalize();
  Eigen::Matrix4d value = Eigen::Matrix4d::Identity();
  value.block<3, 3>(0, 0) = orientation.toRotationMatrix();
  value(0, 3) = pose.position_m.x_m;
  value(1, 3) = pose.position_m.y_m;
  value(2, 3) = pose.position_m.z_m;
  return value;
}

[[nodiscard]] bool finite_positive(double value) {
  return std::isfinite(value) && value > 0.0;
}

void add_geometry(roboplan::Scene& scene, WorkerSceneMeshes& meshes,
                  const RoboPlanWorkerGeometryDTO& geometry,
                  const std::string& parent_frame) {
  if (geometry.native_geometry_name.empty() ||
      geometry.compiled_parent_frame.empty() || parent_frame.empty()) {
    fail("geometry identity is empty");
  }
  const Eigen::Vector4d color(0.55, 0.55, 0.55, 1.0);
  auto pose = transform(geometry.pose_in_parent);
  const auto result = std::visit(
      [&](const auto& shape) -> tl::expected<void, std::string> {
        using Shape = std::decay_t<decltype(shape)>;
        if constexpr (std::is_same_v<Shape, core::BoxShapeDTO>) {
          if (!finite_positive(shape.dimensions_m.x_m) ||
              !finite_positive(shape.dimensions_m.y_m) ||
              !finite_positive(shape.dimensions_m.z_m)) {
            return tl::unexpected("box dimensions are invalid");
          }
          return scene.addBoxGeometry(
              geometry.native_geometry_name, parent_frame,
              roboplan::Box(shape.dimensions_m.x_m, shape.dimensions_m.y_m,
                            shape.dimensions_m.z_m),
              pose, color);
        } else if constexpr (std::is_same_v<Shape, core::SphereShapeDTO>) {
          if (!finite_positive(shape.radius_m)) {
            return tl::unexpected("sphere radius is invalid");
          }
          return scene.addSphereGeometry(
              geometry.native_geometry_name, parent_frame,
              roboplan::Sphere(shape.radius_m), pose, color);
        } else if constexpr (std::is_same_v<Shape,
                                             core::CylinderShapeDTO>) {
          if (!finite_positive(shape.radius_m) ||
              !finite_positive(shape.height_m)) {
            return tl::unexpected("cylinder dimensions are invalid");
          }
          return scene.addCylinderGeometry(
              geometry.native_geometry_name, parent_frame,
              roboplan::Cylinder(shape.radius_m, shape.height_m), pose,
              color);
        } else {
          if (shape.resource_uri.empty() ||
              !finite_positive(shape.scale.x_m) ||
              !finite_positive(shape.scale.y_m) ||
              !finite_positive(shape.scale.z_m) ||
              geometry.resolved_mesh_path.has_value() ==
                  !shape.content_digest.empty()) {
            return tl::unexpected("mesh resource is invalid or unavailable");
          }
          const Eigen::Vector3d scale(shape.scale.x_m, shape.scale.y_m,
                                      shape.scale.z_m);
          if (geometry.resolved_mesh_path.has_value()) {
            // Model-local asset:// mesh staged by the retained model stage.
            if (!geometry.resolved_mesh_path->is_absolute() ||
                !std::filesystem::is_regular_file(
                    *geometry.resolved_mesh_path)) {
              return tl::unexpected("mesh resource is invalid or unavailable");
            }
            return scene.addMeshGeometry(
                geometry.native_geometry_name, parent_frame,
                roboplan::Mesh(*geometry.resolved_mesh_path, scale), pose,
                color);
          }
          // Program scene mesh captured at activation: open it by its digest
          // below this worker's scene content root descriptor, keep the
          // validated file open, verify exactly those bytes against the
          // digest, and load only through /proc/self/fd/<fd>. The URI is
          // never opened.
          const auto& digest = shape.content_digest;
          const auto store_path = collision::scene_mesh_store_path(digest);
          if (store_path.empty()) {
            throw SceneMeshUnavailable(shape.resource_uri);
          }
          std::string error;
          const auto opened = collision::OpenedSceneMesh::open(
              worker_protocol::kSceneContentRootDescriptor, store_path, error);
          if (!opened.has_value()) {
            throw SceneMeshUnavailable(shape.resource_uri, std::move(error));
          }
          if (opened->content_digest() != digest) {
            throw SceneMeshUnavailable(shape.resource_uri);
          }
          return scene.addMeshGeometry(
              geometry.native_geometry_name, parent_frame,
              meshes.load(digest, scale, opened->loader_path()).first, pose, color);
        }
      },
      geometry.shape);
  if (!result.has_value()) {
    fail_outside("could not add resolved scene geometry", result.error());
  }
}

[[nodiscard]] std::string staging_frame_for(
    roboplan::Scene& scene, const RoboPlanWorkerModelDTO& model) {
  const auto reserved = [&](const std::string& frame_name) {
    const auto is_geometry_name = std::any_of(
        model.geometries.begin(), model.geometries.end(),
        [&](const auto& geometry) {
          return geometry.native_geometry_name == frame_name;
        });
    if (is_geometry_name) {
      return true;
    }
    return std::any_of(
        model.allowed_collision_pairs.begin(),
        model.allowed_collision_pairs.end(), [&](const auto& pair) {
          return pair.first == frame_name || pair.second == frame_name;
        });
  };
  for (const auto& frame : scene.getModel().frames) {
    if (frame.name.empty() || reserved(frame.name)) {
      continue;
    }
    const auto geometry_ids = scene.getCollisionGeometryIds(frame.name);
    if (geometry_ids.has_value() && geometry_ids->empty()) {
      return frame.name;
    }
  }
  fail("retained projection has no collision-free geometry staging frame");
}

[[nodiscard]] std::shared_ptr<roboplan::Scene> make_scene(
    const RoboPlanWorkerModelDTO& model, std::string* retained_srdf) {
  if (model.native_scene_name.empty() || !model.urdf_path.is_absolute() ||
      !model.srdf_path.is_absolute() ||
      !std::filesystem::is_regular_file(model.urdf_path) ||
      !std::filesystem::is_regular_file(model.srdf_path) ||
      model.package_paths.empty()) {
    fail("retained model paths are incomplete");
  }
  for (const auto& path : model.package_paths) {
    if (!path.is_absolute() || !std::filesystem::is_directory(path)) {
      fail("retained package path is invalid");
    }
  }
  const auto urdf_xml = roboplan::loadTextFile(model.urdf_path);
  *retained_srdf = roboplan::loadTextFile(model.srdf_path);
  auto scene = make_roboplan_scene(RoboPlanSceneInput{
      model.native_scene_name, urdf_xml, *retained_srdf, model.package_paths,
      model.joint_limits});
  std::string staging_frame;
  if (!model.geometries.empty()) {
    staging_frame = staging_frame_for(*scene, model);
    WorkerSceneMeshes meshes;
    for (const auto& geometry : model.geometries) {
      add_geometry(*scene, meshes, geometry, staging_frame);
    }
  }
  for (const auto& pair : model.allowed_collision_pairs) {
    if (pair.first.empty() || pair.second.empty() ||
        pair.second <= pair.first) {
      fail("resolved allowed-collision pair is not canonical");
    }
    const auto result = scene->setCollisions(pair.first, pair.second, false);
    if (!result.has_value()) {
      fail_outside("could not apply resolved collision policy",
                   result.error());
    }
  }
  for (const auto& geometry : model.geometries) {
    Eigen::Matrix4d pose = transform(geometry.pose_in_parent);
    const auto result = scene->updateGeometryPlacement(
        geometry.native_geometry_name, geometry.compiled_parent_frame, pose);
    if (!result.has_value()) {
      fail_outside("could not place resolved scene geometry",
                   result.error());
    }
  }
  return scene;
}

// Sets one plan's clearance margins on the worker scene; pairs not listed,
// and every pair for IK, keep margin 0. Rebuilds only when they change.
void apply_pair_margins(roboplan::Scene& scene,
                        const std::vector<RoboPlanPairMarginDTO>& margins,
                        std::vector<RoboPlanPairMarginDTO>& applied) {
  if (margins == applied) {
    return;
  }
  const auto& collision_model = scene.getCollisionModel();
  std::vector<double> values(collision_model.collisionPairs.size(), 0.0);
  for (const auto& margin : margins) {
    const auto first = scene.getCollisionGeometryIds(margin.first);
    const auto second = scene.getCollisionGeometryIds(margin.second);
    if (!first.has_value() || !second.has_value()) {
      fail("clearance margin names an absent body");
    }
    for (const auto first_id : first.value()) {
      for (const auto second_id : second.value()) {
        if (first_id == second_id) {
          continue;
        }
        const auto index = collision_model.findCollisionPair(
            pinocchio::CollisionPair(first_id, second_id));
        if (index < values.size()) {
          values[index] = margin.margin_m;
        }
      }
    }
  }
  const auto result = scene.setCollisionPairMargins(values);
  if (!result.has_value()) {
    fail_outside("could not apply clearance margins", result.error());
  }
  applied = margins;
}

// Sets one request's contact-rule pairs on the worker scene: the previous
// request's pairs become active again and these are skipped. Only active flags
// change, so the pair order and the clearance margins stay as they are.
void apply_contact_pairs(
    roboplan::Scene& scene,
    const std::vector<std::pair<std::string, std::string>>& pairs,
    std::vector<std::pair<std::string, std::string>>& applied) {
  if (pairs == applied) {
    return;
  }
  auto result = scene.setCollisionPairsActive(applied, true);
  if (result.has_value()) {
    result = scene.setCollisionPairsActive(pairs, false);
  }
  if (!result.has_value()) {
    fail_outside("could not apply contact-rule pairs", result.error());
  }
  applied = pairs;
}

// ---------------------------------------------------------------------------
// Occupancy map (OD-649). The client sends each map revision on the map
// channel (kOccupancyMapDescriptor) as a sealed memfd, one at a time. A
// receiver thread prepares it beside the planning, leaves it in one slot and
// acknowledges it; the request loop swaps the newest prepared map into the
// scene when it starts its next uncancelled Plan or IK, so a map never changes
// during a request and never restarts the worker.

/// Owns one received descriptor.
class OwnedDescriptor final {
 public:
  OwnedDescriptor() = default;
  explicit OwnedDescriptor(int descriptor) : descriptor_(descriptor) {}
  ~OwnedDescriptor() {
    if (descriptor_ >= 0) static_cast<void>(::close(descriptor_));
  }
  OwnedDescriptor(OwnedDescriptor&& other) noexcept
      : descriptor_(std::exchange(other.descriptor_, -1)) {}
  OwnedDescriptor& operator=(OwnedDescriptor&& other) noexcept {
    if (this != &other) {
      if (descriptor_ >= 0) static_cast<void>(::close(descriptor_));
      descriptor_ = std::exchange(other.descriptor_, -1);
    }
    return *this;
  }
  OwnedDescriptor(const OwnedDescriptor&) = delete;
  OwnedDescriptor& operator=(const OwnedDescriptor&) = delete;
  [[nodiscard]] int get() const noexcept { return descriptor_; }

 private:
  int descriptor_{-1};
};

struct ReceivedOccupancyMap final {
  worker_protocol::OccupancyMapMessageDTO message;
  OwnedDescriptor memory;
};

/// Receives one map channel datagram, waiting for it. False: the channel
/// reached its end.
[[nodiscard]] bool receive_occupancy_map(int descriptor, ReceivedOccupancyMap& out) {
  std::array<char, worker_protocol::kOccupancyMapMessageBytes> payload{};
  alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int))> control{};
  iovec data{payload.data(), payload.size()};
  msghdr message{};
  message.msg_iov = &data;
  message.msg_iovlen = 1U;
  message.msg_control = control.data();
  message.msg_controllen = control.size();
  ssize_t count = -1;
  do {
    count = ::recvmsg(descriptor, &message, MSG_CMSG_CLOEXEC);
  } while (count < 0 && errno == EINTR);
  if (count < 0) {
    fail_outside("occupancy map channel read failed", std::strerror(errno));
  }
  // Take ownership of a passed descriptor before any check can fail.
  OwnedDescriptor memory;
  std::size_t descriptors = 0U;
  for (cmsghdr* header = CMSG_FIRSTHDR(&message); header != nullptr;
       header = CMSG_NXTHDR(&message, header)) {
    if (header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS &&
        header->cmsg_len == CMSG_LEN(sizeof(int))) {
      int received = -1;
      std::memcpy(&received, CMSG_DATA(header), sizeof(int));
      memory = OwnedDescriptor(received);
      ++descriptors;
    } else {
      fail("occupancy map channel carried an unexpected control message");
    }
  }
  if (count == 0 && descriptors == 0U) {
    return false;
  }
  if ((message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0) {
    fail("occupancy map message exceeds its byte bound");
  }
  out.message = worker_protocol::decode_occupancy_map_message(
      std::string_view(payload.data(), static_cast<std::size_t>(count)));
  if (out.message.present != (descriptors == 1U) || descriptors > 1U) {
    fail("occupancy map message and its memfd do not match");
  }
  out.memory = std::move(memory);
  return true;
}

/// One map revision prepared for the scene. `tree` null: the scene holds no
/// map geometry (the cell has no map, or its map has no occupied cell).
struct PreparedOccupancyMap final {
  std::optional<std::uint64_t> revision;
  std::shared_ptr<coal::OcTree> tree;
  /// The map generation of its offer (OccupancyMapMessageDTO).
  std::uint64_t generation{0U};
};

[[nodiscard]] PreparedOccupancyMap prepare_occupancy_map(
    const ReceivedOccupancyMap& received) {
  if (!received.message.present) {
    return {std::nullopt, nullptr, received.message.generation};
  }
  struct stat status {};
  if (::fstat(received.memory.get(), &status) != 0 || status.st_size <= 0) {
    fail("occupancy map memfd is empty or unreadable");
  }
  const auto size = static_cast<std::size_t>(status.st_size);
  void* mapped = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE,
                        received.memory.get(), 0);
  if (mapped == MAP_FAILED) {
    fail_outside("could not map the occupancy map", std::strerror(errno));
  }
  struct Unmap final {
    void* address;
    std::size_t size;
    ~Unmap() { static_cast<void>(::munmap(address, size)); }
  } unmap{mapped, size};
  // The client bounds the bytes; the node bound follows from them (an inner
  // node takes two bytes and names at most eight children), so only a
  // malformed map is refused here.
  auto decoded = occupancy_map::Deserialize(
      std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(mapped), size),
      size * 4U + 1U);
  auto* snapshot = std::get_if<occupancy_map::Snapshot>(&decoded);
  if (snapshot == nullptr || !snapshot->tree) {
    fail("occupancy map is not a valid serialized map");
  }
  PreparedOccupancyMap prepared{snapshot->revision, nullptr, received.message.generation};
  // The decode has a Coal wrapper exactly when the map has an occupied cell.
  // The scene needs a mutable one: a copy shares the immutable OctoMap tree
  // and keeps the bounding box, so nothing is traversed again.
  if (snapshot->collision) {
    prepared.tree = std::make_shared<coal::OcTree>(*snapshot->collision);
  }
  return prepared;
}

/// What the receiver leaves for the request loop: a prepared map, or the
/// failure that ends the worker at its next Plan or IK (a defect of the map's
/// producer or of this channel; the client then starts a new generation).
struct OccupancyMapUpdate final {
  PreparedOccupancyMap map;
  std::exception_ptr failure;
};

/// The map channel's worker side: one thread for the worker's lifetime that
/// prepares one map at a time and acknowledges each, after leaving it (or
/// its failure) for the request loop. It ends at its first failure.
class OccupancyMapReceiver final {
 public:
  explicit OccupancyMapReceiver(int descriptor) : descriptor_(descriptor) {}
  ~OccupancyMapReceiver() {
    if (thread_.joinable()) {
      // Wakes a blocked read; a preparation in progress finishes first.
      static_cast<void>(::shutdown(descriptor_, SHUT_RDWR));
      thread_.join();
    }
  }
  OccupancyMapReceiver(const OccupancyMapReceiver&) = delete;
  OccupancyMapReceiver& operator=(const OccupancyMapReceiver&) = delete;

  /// The map the client queued before the initialization, read and prepared
  /// on the calling thread. The client counts it delivered at Ready, so it
  /// is not acknowledged.
  [[nodiscard]] PreparedOccupancyMap receive_initial() {
    ReceivedOccupancyMap received;
    if (!receive_occupancy_map(descriptor_, received)) {
      fail("the initialization's occupancy map did not arrive");
    }
    return prepare_occupancy_map(received);
  }

  void start() {
    thread_ = std::thread([this] { run(); });
  }

  /// The newest prepared map not yet taken, or null. Rethrows the receiver's
  /// failure as it was raised, so main() classifies it.
  [[nodiscard]] std::optional<PreparedOccupancyMap> take() {
    const auto update = pending_.exchange(nullptr, std::memory_order_acq_rel);
    if (!update) return std::nullopt;
    if (update->failure) std::rethrow_exception(update->failure);
    return update->map;
  }

 private:
  void run() noexcept {
    try {
      for (;;) {
        ReceivedOccupancyMap received;
        if (!receive_occupancy_map(descriptor_, received)) {
          // The client closes the channel only with the whole generation,
          // after its last request; a close the request loop still sees is a
          // protocol failure.
          fail("occupancy map channel closed while the worker serves requests");
        }
        // A preparation failure is left for the next request like a map, and
        // acknowledged like one; the receiver then ends.
        auto update = std::make_shared<OccupancyMapUpdate>();
        try {
          update->map = prepare_occupancy_map(received);
        } catch (...) {
          update->failure = std::current_exception();
        }
        received.memory = OwnedDescriptor();
        const bool failed = update->failure != nullptr;
        // The previous prepared map, if not taken, is released here.
        pending_.store(std::move(update), std::memory_order_release);
        acknowledge(received.message.offer);
        if (failed) return;
      }
    } catch (...) {
      // A channel failure: nothing more is acknowledged.
      pending_.store(std::make_shared<const OccupancyMapUpdate>(
                         OccupancyMapUpdate{{}, std::current_exception()}),
                     std::memory_order_release);
    }
  }

  /// Tells the client the offer is prepared, so it may send the next. The
  /// channel holds at most this one datagram per sent map, so it never waits
  /// for room; a full channel is a protocol failure.
  void acknowledge(std::uint64_t offer) {
    const auto bytes = worker_protocol::encode_occupancy_map_acknowledgement(offer);
    ssize_t sent = -1;
    do {
      sent = ::send(descriptor_, bytes.data(), bytes.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
    } while (sent < 0 && errno == EINTR);
    if (sent != static_cast<ssize_t>(bytes.size())) {
      fail_outside("occupancy map acknowledgement failed",
                   sent < 0 ? std::strerror(errno) : std::string{});
    }
  }

  int descriptor_;
  std::thread thread_;
  std::atomic<std::shared_ptr<const OccupancyMapUpdate>> pending_;
};

/// The map in the worker scene: its body's place, and the collision policy
/// pairs that name it (applied whenever its geometry is added).
struct SceneOccupancyMap final {
  std::string name;
  std::string parent_frame;
  Eigen::Matrix4d pose{Eigen::Matrix4d::Identity()};
  std::optional<std::uint64_t> revision;
  bool geometry{false};
  std::vector<std::pair<std::string, std::string>> allowed_pairs;
};

/// Replaces the scene's map geometry with `map` (removeGeometry, then
/// addOcTreeGeometry). Every collision pair the add creates is filtered as at
/// start-up: pairs without the planned group's bodies, then the policy pairs
/// naming the map. A geometry change rebuilds the scene's collision data, so
/// per-request margins and contact pairs must then be applied again
/// (`applied_*` cleared); without one the scene keeps them.
void apply_occupancy_map(
    roboplan::Scene& scene, PreparedOccupancyMap map,
    const std::vector<std::string>& group_joint_names, SceneOccupancyMap& state,
    std::vector<RoboPlanPairMarginDTO>& applied_margins,
    std::vector<std::pair<std::string, std::string>>& applied_contact_pairs) {
  state.revision = map.revision;
  if (!state.geometry && !map.tree) {
    return;
  }
  if (state.geometry) {
    if (const auto removed = scene.removeGeometry(state.name); !removed.has_value()) {
      fail_outside("could not remove the occupancy map", removed.error());
    }
    state.geometry = false;
  }
  applied_margins.clear();
  applied_contact_pairs.clear();
  if (!map.tree) {
    return;
  }
  const auto added = scene.addOcTreeGeometry(
      state.name, state.parent_frame, roboplan::OcTree(std::move(map.tree)), state.pose,
      Eigen::Vector4d(0.4, 0.5, 0.6, 1.0));
  if (!added.has_value()) {
    fail_outside("could not add the occupancy map", added.error());
  }
  state.geometry = true;
  ignore_pairs_without_group_bodies(scene, group_joint_names);
  if (!state.allowed_pairs.empty()) {
    if (const auto allowed = scene.setCollisions(state.allowed_pairs, false);
        !allowed.has_value()) {
      fail_outside("could not apply the occupancy map's collision policy",
                   allowed.error());
    }
  }
}

void constrain_process(pid_t expected_parent) {
  if (::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0) {
    fail_outside("PR_SET_PDEATHSIG failed", std::strerror(errno));
  }
  if (::getppid() != expected_parent) {
    fail("parent exited before worker containment was established");
  }
  if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
    fail_outside("PR_SET_NO_NEW_PRIVS failed", std::strerror(errno));
  }
  // The core-file limit is inherited from the execution host, which got the
  // site's `core_dumps` limit at its spawn (0, off, by default).
}

[[nodiscard]] pid_t parse_parent_pid(int argc, char** argv) {
  if (argc != 3 || std::string_view(argv[1]) != "--parent-pid") {
    fail("usage: manyforge_roboplan_candidate_worker --parent-pid PID");
  }
  std::string_view text(argv[2]);
  if (text.empty()) {
    fail("parent PID is empty");
  }
  std::uint64_t value = 0U;
  for (char character : text) {
    if (character < '0' || character > '9') {
      fail("parent PID is malformed");
    }
    const auto digit = static_cast<std::uint64_t>(character - '0');
    if (value > (static_cast<std::uint64_t>(
                     std::numeric_limits<pid_t>::max()) - digit) /
                    10U) {
      fail("parent PID is out of range");
    }
    value = value * 10U + digit;
  }
  if (value == 0U) {
    fail("parent PID is zero");
  }
  return static_cast<pid_t>(value);
}

// Maps the client's cancel word for the worker's lifetime (read only).
[[nodiscard]] const worker_protocol::CancelWord& map_cancel_word() {
  const int descriptor = worker_protocol::kCancelWordDescriptor;
  struct stat status {};
  if (::fstat(descriptor, &status) != 0 ||
      status.st_size < static_cast<off_t>(sizeof(worker_protocol::CancelWord))) {
    fail("cancel word descriptor is missing");
  }
  void* mapped = ::mmap(nullptr, sizeof(worker_protocol::CancelWord), PROT_READ,
                        MAP_SHARED, descriptor, 0);
  if (mapped == MAP_FAILED) {
    fail_outside("could not map the cancel word", std::strerror(errno));
  }
  static_cast<void>(::close(descriptor));
  return *static_cast<const worker_protocol::CancelWord*>(mapped);
}

int run_worker(int descriptor) {
  const auto initialize = receive_frame(descriptor);
  if (initialize.type != MessageType::kInitialize) {
    fail("first message is not initialization");
  }
  const auto& cancel_word = map_cancel_word();
  auto input = worker_protocol::decode_initialization(initialize.payload);
  // The occupancy map body's place, and its policy pairs: they apply only
  // while the scene holds map geometry. Without a body the scene never has
  // map geometry and no request names it.
  std::optional<SceneOccupancyMap> scene_map;
  if (const auto& body = input.model.occupancy_map) {
    scene_map.emplace();
    scene_map->name = body->native_geometry_name;
    scene_map->parent_frame = body->compiled_parent_frame;
    scene_map->pose = transform(body->pose_in_parent);
    std::erase_if(input.model.allowed_collision_pairs, [&](const auto& pair) {
      if (pair.first != scene_map->name && pair.second != scene_map->name) return false;
      scene_map->allowed_pairs.push_back(pair);
      return true;
    });
  }
  OccupancyMapReceiver map_receiver(worker_protocol::kOccupancyMapDescriptor);
  std::optional<PreparedOccupancyMap> initial_map;
  if (input.occupancy_map_follows) {
    initial_map = map_receiver.receive_initial();
  }
  std::string srdf_xml;
  auto scene = make_scene(input.model, &srdf_xml);
  ignore_pairs_without_group_bodies(*scene, input.binding.compiled_joint_names);
  // Each request starts from these: a reused worker keeps nothing of the
  // previous request's other-component positions.
  const std::vector<double> initial_positions = [&] {
    const Eigen::VectorXd q = scene->getCurrentJointPositions();
    return std::vector<double>(q.data(), q.data() + q.size());
  }();
  RoboPlanCandidateComputer computer(scene, input.binding, input.candidate_config);
  std::vector<RoboPlanPairMarginDTO> applied_margins;
  std::vector<std::pair<std::string, std::string>> applied_contact_pairs;
  // A prepared map enters the scene only where the model has a map body.
  const auto swap_in = [&](PreparedOccupancyMap map) {
    if (!scene_map) return;
    apply_occupancy_map(*scene, std::move(map), input.binding.compiled_joint_names,
                        *scene_map, applied_margins, applied_contact_pairs);
  };
  // The map generation of the scene (RequestMapDTO): a map of an earlier
  // one never enters it.
  std::uint64_t scene_generation = 0U;
  // The map that entered scene_generation with a request (or none: offer
  // 0) and is not in the scene yet: that request was cancelled. It goes in,
  // or a newer map of its generation does, before the next uncancelled Plan
  // or IK reads the scene.
  std::optional<ReceivedOccupancyMap> entered_map;
  if (initial_map) {
    scene_generation = initial_map->generation;
    swap_in(std::move(*initial_map));
    initial_map.reset();
  }
  map_receiver.start();
  // The revision of the map in the scene; none without a body.
  const auto map_revision = [&scene_map]() -> std::optional<std::uint64_t> {
    return scene_map ? scene_map->revision : std::nullopt;
  };
  // A request's margins and contact pairs that name the map are skipped while
  // the scene has no map geometry: there is nothing of it to collide with.
  const auto without_absent_map = [&scene_map](auto& rows) {
    if (!scene_map || scene_map->geometry) return;
    std::erase_if(rows, [&name = scene_map->name](const auto& row) {
      return row.first == name || row.second == name;
    });
  };
  send_frame(descriptor, MessageType::kReady, {});

  for (;;) {
    int attached_descriptor = -1;
    auto request = receive_frame(descriptor, &attached_descriptor);
    OwnedDescriptor attached(attached_descriptor);
    // The client publishes the request's number before sending it; a cancel
    // for any other number is not this request's.
    const auto number = worker_protocol::sent_request(cancel_word);
    const auto cancelled = [&cancel_word, number] {
      return worker_protocol::cancel_requested(cancel_word, number);
    };
    // A Plan or IK: its map generation first (RequestMapDTO), then its own
    // bytes in `payload`.
    std::string_view payload = request.payload;
    if (request.type == MessageType::kPlan || request.type == MessageType::kIk) {
      const auto request_map = worker_protocol::decode_request_map(request.payload, &payload);
      if ((request_map.offer != 0U) != (attached.get() >= 0)) {
        fail("request map and its memfd do not match");
      }
      if (request_map.generation < scene_generation) {
        fail("request map generation is earlier than the scene's");
      }
      // A later map generation is entered at this request, cancelled or
      // not: the carried map (or none) is kept as the generation's map,
      // replacing one an earlier cancelled request entered. A map of an
      // earlier generation still on the channel is dropped below when it is
      // taken, so it never comes back.
      if (request_map.generation > scene_generation) {
        scene_generation = request_map.generation;
        entered_map.emplace();
        entered_map->message = {request_map.offer, request_map.offer != 0U, scene_generation};
        entered_map->memory = std::move(attached);
      } else if (request_map.offer != 0U) {
        fail("request carried a map within its scene's generation");
      }
      // Between requests only, and only for an uncancelled request (a
      // cancelled one answers at once and leaves all of it pending): the
      // scene's generation enters the scene before this request reads it,
      // with its newest map, the channel's when it has a newer one than the
      // entered map (the earlier map's geometry goes either way).
      if (!cancelled()) {
        auto map = map_receiver.take();
        if (map && map->generation != scene_generation) map.reset();
        if (map) {
          entered_map.reset();
          swap_in(std::move(*map));
        } else if (entered_map) {
          const auto carried = std::move(*entered_map);
          entered_map.reset();
          swap_in(prepare_occupancy_map(carried));
        }
      }
    } else if (attached.get() >= 0) {
      fail("frame carried an unexpected control message");
    }
    switch (request.type) {
      case MessageType::kPlan: {
        std::optional<std::int64_t> planning_deadline_ns;
        auto candidate =
            worker_protocol::decode_candidate_request(payload, &planning_deadline_ns);
        // The map this plan is checked against; a diagnostic plan checks no
        // collision, so it used none.
        const auto used_map_revision =
            candidate.collision_mode == core::PlannerCollisionMode::kDiagnosticDisabled
                ? std::nullopt
                : map_revision();
        // The other components of the cell, where the host observed them for
        // this request; every other coordinate at the scene's initial value.
        // Before anything reads the scene's positions.
        set_scene_joint_positions(*scene, initial_positions,
                                  candidate.other_coordinates.joint_names,
                                  candidate.other_coordinates.positions);
        RoboPlanCandidateControl control;
        control.cancellation_requested = cancelled;
        std::unique_ptr<RoboPlanCandidateComputer> diagnostic_computer;
        std::shared_ptr<roboplan::Scene> diagnostic_scene;
        if (candidate.collision_mode == core::PlannerCollisionMode::kDiagnosticDisabled) {
          const bool cartesian = core::cartesian_planned(candidate.motion);
          if (!candidate.diagnostic_deadline_ns ||
              (!cartesian && !candidate.diagnostic_qualified_target) ||
              candidate.moving_replacement || candidate.blend) fail("invalid diagnostic plan request");
          const auto deadline = std::chrono::steady_clock::time_point(
              std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                  std::chrono::nanoseconds(*candidate.diagnostic_deadline_ns)));
          control.deadline_expired = [deadline] { return std::chrono::steady_clock::now() >= deadline; };
          if (!control.deadline_expired()) {
            diagnostic_scene = make_collision_disabled_scene(*scene, input.model.native_scene_name,
                input.model.joint_limits, srdf_xml);
            diagnostic_computer = std::make_unique<RoboPlanCandidateComputer>(
                diagnostic_scene, input.binding, input.candidate_config);
          }
          candidate.planning_timeout_s = std::chrono::duration<double>(
              deadline - std::chrono::steady_clock::now()).count();
        } else {
          if (candidate.diagnostic_deadline_ns || candidate.diagnostic_qualified_target)
            fail("diagnostic data on enforced plan");
          without_absent_map(candidate.collision_pair_margins);
          without_absent_map(candidate.contact_allowed_pairs);
          apply_pair_margins(*scene, candidate.collision_pair_margins, applied_margins);
          apply_contact_pairs(*scene, candidate.contact_allowed_pairs, applied_contact_pairs);
        }
        if (planning_deadline_ns) {
          const auto deadline = std::chrono::steady_clock::time_point(
              std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                  std::chrono::nanoseconds(*planning_deadline_ns)));
          const double remaining = std::chrono::duration<double>(
              deadline - std::chrono::steady_clock::now()).count();
          if (remaining <= 0.0) {
            send_frame(descriptor, MessageType::kPlanResult,
                       worker_protocol::encode_trajectory_result(
                           core::Result<core::TrajectoryDTO>::Err(
                               core::MakeError("planning_timeout",
                                               core::ErrorReason::planning_timeout)),
                           std::nullopt, std::nullopt, used_map_revision));
            break;
          }
          candidate.moving_replacement->remaining_planning_budget_s = remaining;
          control.planning_deadline_expired = [deadline] {
            return std::chrono::steady_clock::now() >= deadline;
          };
        }
        if (candidate.moving_replacement) {
          const double remaining =
              candidate.moving_replacement->remaining_preparation_budget_s;
          if (!std::isfinite(remaining) || remaining <= 0.0 ||
              remaining > std::chrono::duration<double>(std::chrono::hours(24))
                              .count()) {
            fail("moving replacement preparation budget is invalid");
          }
          const auto deadline =
              std::chrono::steady_clock::now() +
              std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                  std::chrono::duration<double>(remaining));
          control.deadline_expired = [deadline] {
            return std::chrono::steady_clock::now() >= deadline;
          };
        }
        std::optional<core::ControlledStateDTO> qualified_target;
        std::optional<core::BlendSplitDTO> blend_split;
        auto result =
            (candidate.collision_mode ==
                 core::PlannerCollisionMode::kDiagnosticDisabled &&
             (!diagnostic_computer || control.deadline_expired()))
            ? core::Result<core::TrajectoryDTO>::Err(
                  core::MakeError("planning_timeout",
                                  core::ErrorReason::planning_timeout))
            : (diagnostic_computer ? diagnostic_computer.get() : &computer)->compute(
                  candidate, control, &qualified_target, &blend_split);
        if (control.deadline_expired && control.deadline_expired()) {
          // The expiry is the answer; the underlying failure keeps its typed
          // error as the cause.
          auto error = core::MakeError("planning_timeout",
                                       core::ErrorReason::planning_timeout);
          if (!result.ok()) {
            core::SetCause(error, result.error());
          }
          result = core::Result<core::TrajectoryDTO>::Err(std::move(error));
        }
        send_frame(descriptor, MessageType::kPlanResult,
                   worker_protocol::encode_trajectory_result(
                       result, qualified_target, result.ok() ? blend_split : std::nullopt,
                       used_map_revision));
        break;
      }
      case MessageType::kIk: {
        auto candidate = worker_protocol::decode_ik_request(payload);
        set_scene_joint_positions(*scene, initial_positions,
                                  candidate.other_coordinates.joint_names,
                                  candidate.other_coordinates.positions);
        std::unique_ptr<RoboPlanCandidateComputer> diagnostic_computer;
        std::shared_ptr<roboplan::Scene> diagnostic_scene;
        RoboPlanCandidateControl control;
        control.cancellation_requested = cancelled;
        if (candidate.collision_mode == core::PlannerCollisionMode::kDiagnosticDisabled) {
          if (!candidate.diagnostic_deadline_ns) fail("diagnostic IK deadline missing");
          const auto deadline = std::chrono::steady_clock::time_point(
              std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                  std::chrono::nanoseconds(*candidate.diagnostic_deadline_ns)));
          control.deadline_expired = [deadline] { return std::chrono::steady_clock::now() >= deadline; };
          if (!control.deadline_expired()) {
            diagnostic_scene = make_collision_disabled_scene(*scene, input.model.native_scene_name,
                input.model.joint_limits, srdf_xml);
            diagnostic_computer = std::make_unique<RoboPlanCandidateComputer>(
                diagnostic_scene, input.binding, input.candidate_config);
          }
          candidate.timeout_s = std::chrono::duration<double>(
              deadline - std::chrono::steady_clock::now()).count();
        } else {
          if (candidate.diagnostic_deadline_ns || candidate.diagnostic_tolerances)
            fail("diagnostic data on enforced IK");
          apply_pair_margins(*scene, {}, applied_margins);
          without_absent_map(candidate.contact_allowed_pairs);
          apply_contact_pairs(*scene, candidate.contact_allowed_pairs, applied_contact_pairs);
        }
        auto result =
            (candidate.collision_mode ==
                 core::PlannerCollisionMode::kDiagnosticDisabled &&
             (!diagnostic_computer || control.deadline_expired()))
            ? core::Result<std::vector<double>>::Err(
                  core::MakeError("planning_timeout",
                                  core::ErrorReason::planning_timeout))
            : (diagnostic_computer ? diagnostic_computer.get() : &computer)->solve_ik(
                  candidate.goal, candidate.base_frame, candidate.tcp_frame,
                  candidate.seed_state, candidate.timeout_s, control,
                  candidate.diagnostic_tolerances ? &*candidate.diagnostic_tolerances : nullptr);
        send_frame(descriptor, MessageType::kIkResult,
                   worker_protocol::encode_ik_result(
                       result, candidate.collision_mode ==
                                       core::PlannerCollisionMode::kDiagnosticDisabled
                                   ? std::nullopt
                                   : map_revision()));
        break;
      }
      case MessageType::kShutdown:
        if (!request.payload.empty()) {
          fail("shutdown message has a payload");
        }
        return 0;
      default:
        fail("received a message invalid for initialized state");
    }
  }
}

/// Frames `value` as the worker's answer to a request it could not answer; a
/// failed send ends the worker either way.
void send_protocol_error(int descriptor,
                         worker_protocol::ProtocolErrorDTO value) {
  try {
    send_frame(descriptor, MessageType::kProtocolError,
               worker_protocol::encode_protocol_error(value));
  } catch (...) {
  }
}

}  // namespace
}  // namespace manyforge::roboplan_backend

int main(int argc, char** argv) {
  using namespace manyforge::roboplan_backend;
  manyforge::core::SetProcessRole("candidate_worker");
  manyforge::core::InstallCrashEvidence();
  const int descriptor = worker_protocol::kProtocolDescriptor;
  try {
    const auto parent = parse_parent_pid(argc, argv);
    constrain_process(parent);
    return run_worker(descriptor);
  } catch (const SceneMeshUnavailable& mesh_error) {
    manyforge::link::ErrorDetailsPlanningFailureT details;
    details.mesh = mesh_error.mesh;
    auto error = manyforge::core::MakeError(
        "planning_failed", manyforge::core::ErrorReason::scene_mesh_unavailable,
        std::move(details));
    if (!mesh_error.external_text.empty()) {
      manyforge::core::SetExternalText(error, mesh_error.external_text);
    }
    error.producer = std::string(kProducer);
    const auto report = manyforge::core::ErrorJson(error);
    send_protocol_error(
        descriptor,
        {worker_protocol::ProtocolErrorKind::kSceneMeshUnavailable,
         mesh_error.mesh, std::move(error)});
    manyforge::core::LogLine(manyforge::core::LogSeverity::kError, report);
    return 2;
  } catch (const WorkerFailure& failure) {
    auto error = manyforge::core::MakeError(
        "internal_error", manyforge::core::ErrorReason::native_worker_failure);
    if (!failure.external_text.empty()) {
      manyforge::core::SetExternalText(error, failure.external_text);
    }
    error.producer = std::string(kProducer);
    send_protocol_error(descriptor,
                        {worker_protocol::ProtocolErrorKind::kProtocol, {},
                         std::move(error)});
    manyforge::core::LogLine(manyforge::core::LogSeverity::kError,
                             failure.what());
    return 2;
  } catch (const worker_protocol::ProtocolViolation& violation) {
    auto error = manyforge::core::MakeError(
        "internal_error", manyforge::core::ErrorReason::native_worker_failure);
    error.producer = std::string(kProducer);
    send_protocol_error(descriptor,
                        {worker_protocol::ProtocolErrorKind::kProtocol, {},
                         std::move(error)});
    manyforge::core::LogLine(manyforge::core::LogSeverity::kError,
                             violation.what());
    return 2;
  } catch (const manyforge::core::ProblemError& problem) {
    auto error = problem.AsError<manyforge::link::ErrorDetailsExecutionTimingT>(
        "internal_error", manyforge::core::ErrorReason::native_worker_failure,
        kProducer);
    send_protocol_error(descriptor,
                        {worker_protocol::ProtocolErrorKind::kProtocol, {},
                         std::move(error)});
    manyforge::core::LogLine(manyforge::core::LogSeverity::kError,
                             problem.what());
    return 2;
  } catch (const manyforge::core::TypedError& inner) {
    // The worker's code stays; the inner typed refusal is its cause (C18).
    auto error = manyforge::core::MakeError(
        "internal_error", manyforge::core::ErrorReason::native_worker_failure);
    error.producer = std::string(kProducer);
    manyforge::core::SetCause(error, inner.error());
    send_protocol_error(descriptor,
                        {worker_protocol::ProtocolErrorKind::kProtocol, {},
                         std::move(error)});
    manyforge::core::LogLine(manyforge::core::LogSeverity::kError,
                             inner.what());
    return 2;
  } catch (const std::exception& error) {
    // Everything left came from outside ManyForge (RoboPlan, the operating
    // system, a parser): its text enters as external_text, cut at 1 KiB.
    auto typed = manyforge::core::CauseOf(
        error, "internal_error", kProducer,
        manyforge::core::ErrorReason::native_worker_failure);
    send_protocol_error(descriptor,
                        {worker_protocol::ProtocolErrorKind::kProtocol, {},
                         std::move(typed)});
    manyforge::core::LogLine(manyforge::core::LogSeverity::kError,
                             error.what());
    return 2;
  }
}
