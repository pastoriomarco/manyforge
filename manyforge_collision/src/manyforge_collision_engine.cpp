#include <fcntl.h>
#include <openssl/evp.h>
#include <sys/stat.h>
#include <unistd.h>

#include <coal/BVH/BVH_model.h>
#include <coal/collision.h>
#include <coal/distance.h>
#include <coal/mesh_loader/loader.h>
#include <coal/octree.h>
#include <coal/shape/convex.h>
#include <coal/shape/geometric_shapes.h>
// The pinned urdfdom parser needs `urdf::ModelInterfaceSharedPtr` declared
// before its header when co-installed with the distribution's model headers.
// urdfdom_headers 1.x (Jazzy, the ROS-free image) declares it only in
// <urdf_world/types.h>; urdfdom_headers 2.x (Lyrical) moved it into
// <urdf_model/types.h> and deprecates <urdf_world/types.h> with a #warning
// (an error under -Werror). Declare the identical pointer type here: a
// repeated typedef of the same type is valid C++, so this compiles against
// both header generations without including the deprecated header.
#include <memory>
namespace urdf {
class ModelInterface;
typedef std::shared_ptr<ModelInterface> ModelInterfaceSharedPtr;
} // namespace urdf
// clang-format off
#include <urdf_parser/urdf_parser.h>
// clang-format on

#include <Eigen/Dense>
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <manyforge_collision/manyforge_collision_engine.hpp>
#include <manyforge_collision/mesh_depth.hpp>
#include <manyforge_collision/scene_asset_root.hpp>
#include <manyforge_core/types/logical_scene_snapshot.hpp>
#include <manyforge_core/types/projection_common.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <map>
#include <optional>
#include <pinocchio/algorithm/frames.hpp>
#include <pinocchio/algorithm/geometry.hpp>
#include <pinocchio/algorithm/joint-configuration.hpp>
#include <pinocchio/algorithm/kinematics.hpp>
#include <pinocchio/collision/collision.hpp>
#include <pinocchio/collision/distance.hpp>
#include <pinocchio/parsers/srdf.hpp>
#include <pinocchio/parsers/urdf.hpp>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <variant>

#ifndef MANYFORGE_COLLISION_ENGINE_VERSION
#define MANYFORGE_COLLISION_ENGINE_VERSION "0.2.0+unknown"
#endif

namespace manyforge::collision {

namespace {

std::string read_text_file(const std::filesystem::path& path) {
  std::ifstream in(path);
  if (!in) {
    throw std::runtime_error("failed to open file: " + path.string());
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  return buffer.str();
}

std::string regex_escape(const std::string& value) {
  std::string out;
  out.reserve(value.size() * 2);
  for (char c : value) {
    switch (c) {
      case '\\':
      case '.':
      case '^':
      case '$':
      case '|':
      case '(':
      case ')':
      case '[':
      case ']':
      case '*':
      case '+':
      case '?':
      case '{':
      case '}':
        out.push_back('\\');
        [[fallthrough]];
      default:
        out.push_back(c);
        break;
    }
  }
  return out;
}

std::optional<std::string> xml_attr(const std::string& text,
                                    const std::string& name) {
  const std::regex attr(name + R"(\s*=\s*["']([^"']+)["'])");
  std::smatch match;
  if (!std::regex_search(text, match, attr)) {
    return std::nullopt;
  }
  return match[1].str();
}

struct UrdfJoint {
  std::string name;
  std::string type;
  std::string parent_link;
  std::string child_link;
};

std::map<std::string, UrdfJoint> urdf_joints_by_child_link(
    const std::string& xml) {
  const std::regex joint_re(R"(<joint\b([^>]*)>([\s\S]*?)</joint>)");
  std::map<std::string, UrdfJoint> out;
  for (auto it = std::sregex_iterator(xml.begin(), xml.end(), joint_re);
       it != std::sregex_iterator(); ++it) {
    const std::string attrs = (*it)[1].str();
    const std::string body = (*it)[2].str();
    auto name = xml_attr(attrs, "name");
    auto type = xml_attr(attrs, "type");
    auto parent = xml_attr(body, "parent\\s+link");
    auto child = xml_attr(body, "child\\s+link");
    if (!name || !type || !parent || !child) {
      continue;
    }
    out[*child] = UrdfJoint{*name, *type, *parent, *child};
  }
  return out;
}

std::vector<std::string> joints_for_chain_group(
    const std::string& urdf_xml,
    const std::string& base_link,
    const std::string& tip_link) {
  const auto by_child = urdf_joints_by_child_link(urdf_xml);
  std::vector<std::string> reversed;
  std::string cursor = tip_link;
  std::set<std::string> seen;
  while (cursor != base_link) {
    if (!seen.insert(cursor).second) {
      throw std::runtime_error("cycle while resolving SRDF chain ending at " +
                               tip_link);
    }
    auto it = by_child.find(cursor);
    if (it == by_child.end()) {
      throw std::runtime_error("cannot resolve SRDF chain from " + base_link +
                               " to " + tip_link + ": missing parent joint for " +
                               cursor);
    }
    if (it->second.type != "fixed") {
      reversed.push_back(it->second.name);
    }
    cursor = it->second.parent_link;
  }
  std::reverse(reversed.begin(), reversed.end());
  return reversed;
}

/// `urdf_xml()` supplies the URDF text only when the group is an SRDF chain.
template <typename UrdfXml>
std::vector<std::string> group_joint_names_from_srdf_xml(
    const std::string& xml, UrdfXml&& urdf_xml,
    const std::string& group_name) {
  if (group_name.empty()) {
    return {};
  }
  const std::regex group_re("<group\\b[^>]*name\\s*=\\s*[\"']" +
                            regex_escape(group_name) +
                            R"(["'][^>]*>([\s\S]*?)</group>)");
  std::smatch group_match;
  if (!std::regex_search(xml, group_match, group_re)) {
    return {};
  }
  const std::string body = group_match[1].str();

  std::vector<std::string> joints;
  const std::regex joint_re(R"(<joint\b([^>]*)/?>)");
  for (auto it = std::sregex_iterator(body.begin(), body.end(), joint_re);
       it != std::sregex_iterator(); ++it) {
    auto name = xml_attr((*it)[1].str(), "name");
    if (name) {
      joints.push_back(*name);
    }
  }
  if (!joints.empty()) {
    return joints;
  }

  const std::regex chain_re(R"(<chain\b([^>]*)/?>)");
  std::smatch chain_match;
  if (std::regex_search(body, chain_match, chain_re)) {
    auto base = xml_attr(chain_match[1].str(), "base_link");
    auto tip = xml_attr(chain_match[1].str(), "tip_link");
    if (base && tip) {
      return joints_for_chain_group(urdf_xml(), *base, *tip);
    }
  }
  return {};
}

std::vector<std::string> group_joint_names_from_srdf(
    const std::filesystem::path& srdf_path,
    const std::filesystem::path& urdf_path,
    const std::string& group_name) {
  if (group_name.empty() || srdf_path.empty() ||
      !std::filesystem::exists(srdf_path)) {
    return {};
  }
  return group_joint_names_from_srdf_xml(
      read_text_file(srdf_path), [&] { return read_text_file(urdf_path); },
      group_name);
}

bool supported_required_capability(const std::string& capability,
                                   bool snapshot_mode) {
  if (capability == "binary_collision") {
    return true;
  }
  if (!snapshot_mode) {
    return false;
  }
  return capability == "body_pair_only" ||
         capability == "distance" ||
         capability == "penetration_depth";
}

bool timeout_budget_covers_snapshot_sync(core::CollisionSurface surface) {
  switch (surface) {
    case core::CollisionSurface::kObservedRuntimeMonitor:
    case core::CollisionSurface::kObservedRuntimeLookahead:
      return false;
    default:
      return true;
  }
}

void record_timeout_budget(core::CollisionResult& result,
                           const core::CollisionQuery& query) {
  if (query.timeout_budget_ns) {
    result.raw_diagnostics["timeout_budget_ns"] =
        std::to_string(*query.timeout_budget_ns);
  }
}

void record_timeout_exceeded(core::CollisionResult& result,
                             const core::CollisionQuery& query,
                             bool includes_snapshot_sync) {
  record_timeout_budget(result, query);
  result.raw_diagnostics["timeout_includes_snapshot_sync"] =
      includes_snapshot_sync ? "true" : "false";
  if (result.query_duration_ns) {
    result.raw_diagnostics["timeout_observed_duration_ns"] =
        std::to_string(*result.query_duration_ns);
  }
}

Eigen::Matrix4d pose_to_matrix(const core::Pose3DTO& pose) {
  Eigen::Matrix4d tform = Eigen::Matrix4d::Identity();
  tform(0, 3) = pose.position_m.x_m;
  tform(1, 3) = pose.position_m.y_m;
  tform(2, 3) = pose.position_m.z_m;

  const double x = pose.orientation.x;
  const double y = pose.orientation.y;
  const double z = pose.orientation.z;
  const double w = pose.orientation.w;
  tform(0, 0) = 1 - 2 * y * y - 2 * z * z;
  tform(0, 1) = 2 * x * y - 2 * z * w;
  tform(0, 2) = 2 * x * z + 2 * y * w;
  tform(1, 0) = 2 * x * y + 2 * z * w;
  tform(1, 1) = 1 - 2 * x * x - 2 * z * z;
  tform(1, 2) = 2 * y * z - 2 * x * w;
  tform(2, 0) = 2 * x * z - 2 * y * w;
  tform(2, 1) = 2 * y * z + 2 * x * w;
  tform(2, 2) = 1 - 2 * x * x - 2 * y * y;
  return tform;
}

pinocchio::SE3 pose_to_se3(const core::Pose3DTO& pose) {
  const Eigen::Matrix4d tform = pose_to_matrix(pose);
  return pinocchio::SE3(tform.block<3, 3>(0, 0), tform.block<3, 1>(0, 3));
}

pinocchio::SE3 compose_pose_to_se3(const core::Pose3DTO& a,
                                   const core::Pose3DTO& b) {
  const Eigen::Matrix4d tform = pose_to_matrix(a) * pose_to_matrix(b);
  return pinocchio::SE3(tform.block<3, 3>(0, 0), tform.block<3, 1>(0, 3));
}

std::string sanitized_geometry_name(std::string value, std::size_t index) {
  for (char& c : value) {
    const auto uc = static_cast<unsigned char>(c);
    if (!std::isalnum(uc) && c != '_') {
      c = '_';
    }
  }
  if (value.empty() || !std::isalpha(static_cast<unsigned char>(value.front()))) {
    value = "mf_snapshot_" + std::to_string(index) + "_" + value;
  } else {
    value = "mf_snapshot_" + std::to_string(index) + "_" + value;
  }
  return value;
}

std::optional<std::size_t> component_body_collision_index(
    const std::string& body_id) {
  constexpr std::string_view kPrefix = "component/";
  constexpr std::string_view kModel = "/model/";
  constexpr std::string_view kBody = "/body/";
  constexpr std::string_view kCollision = "/collision/";
  if (body_id.rfind(std::string(kPrefix), 0) != 0) {
    return std::nullopt;
  }
  const auto model_pos = body_id.find(std::string(kModel), kPrefix.size());
  const auto body_pos = model_pos == std::string::npos
                            ? std::string::npos
                            : body_id.find(std::string(kBody),
                                           model_pos + kModel.size());
  const auto collision_pos = body_pos == std::string::npos
                                 ? std::string::npos
                                 : body_id.find(std::string(kCollision),
                                                body_pos + kBody.size());
  if (model_pos == std::string::npos || body_pos == std::string::npos ||
      collision_pos == std::string::npos ||
      body_id.find('/', collision_pos + kCollision.size()) !=
          std::string::npos) {
    return std::nullopt;
  }
  const auto nonempty_segment = [&](std::size_t begin, std::size_t end) {
    return begin < end;
  };
  if (!nonempty_segment(kPrefix.size(), model_pos) ||
      !nonempty_segment(model_pos + kModel.size(), body_pos) ||
      !nonempty_segment(body_pos + kBody.size(), collision_pos)) {
    return std::nullopt;
  }
  const std::string_view index_text(body_id.data() + collision_pos +
                                        kCollision.size(),
                                    body_id.size() - collision_pos -
                                        kCollision.size());
  if (index_text.empty() ||
      (index_text.size() > 1U && index_text.front() == '0')) {
    return std::nullopt;
  }
  std::size_t index = 0;
  const auto parsed = std::from_chars(index_text.data(),
                                      index_text.data() + index_text.size(),
                                      index);
  if (parsed.ec != std::errc{} ||
      parsed.ptr != index_text.data() + index_text.size()) {
    return std::nullopt;
  }
  return index;
}

}  // namespace

bool link_is_static_wrt_group(const pinocchio::Model& model,
                              const std::string& link_name,
                              const std::vector<std::string>& group_joint_names) {
  if (group_joint_names.empty() || !model.existFrame(link_name)) {
    // Fail operationally conservative for engines constructed without a
    // resolved group: treat robot links as motion-relevant instead of silently
    // pruning them from the collision graph.
    return false;
  }
  auto joint_id = model.frames[model.getFrameId(link_name)].parentJoint;
  while (joint_id > 0 &&
         static_cast<std::size_t>(joint_id) < model.parents.size()) {
    // Mimics have zero independent q coordinates but still move. Follow the
    // existing model dependency as well as physical ancestry, including a
    // group that names only the independent source on another branch.
    auto dependency = joint_id;
    for (std::size_t hop = 0; dependency > 0; ++hop) {
      if (hop >= model.names.size() || dependency >= model.names.size())
        return false;  // An invalid dependency must not prune collision work.
      if (std::find(group_joint_names.begin(), group_joint_names.end(), model.names[dependency]) !=
          group_joint_names.end())
        return false;
      const auto mimic =
          std::find(model.mimicking_joints.begin(), model.mimicking_joints.end(), dependency);
      if (mimic == model.mimicking_joints.end()) break;
      dependency = model.mimicked_joints.at(
          static_cast<std::size_t>(mimic - model.mimicking_joints.begin()));
    }
    joint_id = model.parents[joint_id];
  }
  return true;
}

namespace {

Eigen::Vector3d effective_mesh_scale(
    const std::optional<core::Vector3DTO>& scale) {
  if (!scale) {
    return Eigen::Vector3d::Ones();
  }
  return Eigen::Vector3d(scale->x_m, scale->y_m, scale->z_m);
}

constexpr std::size_t kRuntimeQueryMaximumWorldBodies = 160;

using SceneMeshKey = std::pair<std::string, std::array<double, 3>>;

std::pair<std::string, std::string> canonical_pair(std::string a,
                                                   std::string b) {
  if (b < a) {
    std::swap(a, b);
  }
  return {std::move(a), std::move(b)};
}

enum class SelectedDistancePairsValidation {
  kValid,
  kMissing,
  kNotCanonical,
  kModeInconsistent,
};

SelectedDistancePairsValidation validate_selected_distance_pairs(
    core::CollisionDistanceRequestMode mode,
    std::span<const core::CollisionPairId> selected_pairs) noexcept {
  if (mode != core::CollisionDistanceRequestMode::kSelectedCollidingPairs) {
    return selected_pairs.empty()
               ? SelectedDistancePairsValidation::kValid
               : SelectedDistancePairsValidation::kModeInconsistent;
  }
  if (selected_pairs.empty()) {
    return SelectedDistancePairsValidation::kMissing;
  }
  for (std::size_t i = 0; i < selected_pairs.size(); ++i) {
    const auto& pair = selected_pairs[i];
    if (pair.body_a.empty() || pair.body_b.empty() ||
        !(pair.body_a < pair.body_b)) {
      return SelectedDistancePairsValidation::kNotCanonical;
    }
    if (i > 0 && !(selected_pairs[i - 1] < pair)) {
      return SelectedDistancePairsValidation::kNotCanonical;
    }
  }
  return SelectedDistancePairsValidation::kValid;
}

const char* selected_distance_pairs_validation_reason(
    SelectedDistancePairsValidation validation) noexcept {
  switch (validation) {
    case SelectedDistancePairsValidation::kValid:
      return "none";
    case SelectedDistancePairsValidation::kMissing:
      return "selected_distance_pairs_missing";
    case SelectedDistancePairsValidation::kNotCanonical:
      return "selected_distance_pairs_not_canonical";
    case SelectedDistancePairsValidation::kModeInconsistent:
      return "distance_request_mode_inconsistent";
  }
  return "distance_request_mode_inconsistent";
}

bool pair_is_selected(
    const core::CollisionPairId& pair,
    std::span<const core::CollisionPairId> selected_pairs) noexcept {
  return std::binary_search(selected_pairs.begin(), selected_pairs.end(), pair);
}

core::CollisionDistanceRequestMode effective_distance_request_mode(
    const core::CollisionQuery& query) noexcept {
  return query.distance_request_mode;
}

void reset_distance_warm_start(coal::DistanceRequest& request) {
  // Pinocchio enables Coal's mutable per-pair GJK warm start in GeometryData.
  // Reusing that history makes an identical signed penetration depend on how
  // many earlier samples one worker processed. Reset both hints before every
  // policy-visible distance evaluation so independent workers start from the
  // same deterministic support state.
  request.cached_gjk_guess = coal::Vec3s(1.0, 0.0, 0.0);
  request.cached_support_func_guess = coal::support_func_guess_t::Zero();
}

/// Penetration of a colliding pair of two prepared meshes (OD-363): coal's
/// signed distance of two triangle meshes is the overlap of the deepest
/// triangle pair, not how far one body is inside the other. The inside-vertex
/// depth replaces `distance` and `normal` (first object toward second) when it
/// is deeper. Any other pair is left as coal gave it. A status other than kOk
/// means the pair has no depth.
/// The shape `geometry` checks the occupancy map with (OD-649): itself, or
/// under kConvexHull (experimental) the convex hull of a triangle mesh; its
/// local AABB computed for the depth query's bound. Built where the model is
/// loaded or the scene is prepared, never on a query.
std::shared_ptr<const coal::CollisionGeometry> occupancy_map_pair_shape(
    const std::shared_ptr<coal::CollisionGeometry>& geometry,
    const ManyForgeCollisionEngine::OccupancyMapPairGeometry mode) {
  const auto* mesh = dynamic_cast<const coal::BVHModelBase*>(geometry.get());
  if (mode == ManyForgeCollisionEngine::OccupancyMapPairGeometry::kExact ||
      mesh == nullptr || !mesh->vertices) {
    geometry->computeLocalAABB();
    return geometry;
  }
  auto points = mesh->vertices;
  std::shared_ptr<coal::ConvexBase> hull(coal::ConvexBase::convexHull(
      points, mesh->num_vertices, /*keepTriangles=*/false, nullptr));
  hull->computeLocalAABB();
  return hull;
}

coal::Transform3s coal_transform(const pinocchio::SE3& placement) {
  return coal::Transform3s(placement.rotation(), placement.translation());
}

detail::MeshDepthStatus deepen_mesh_pair(
    const detail::MeshDepthShape* first, const detail::MeshDepthShape* second,
    const pinocchio::GeometryData& data, const std::size_t pair_index,
    const pinocchio::CollisionPair& pair, double& distance,
    coal::Vec3s& normal) noexcept {
  if (first == nullptr || second == nullptr) {
    return detail::MeshDepthStatus::kOk;
  }
  const auto& collision = data.collisionResults[pair_index];
  const auto seed = [](const int triangle) {
    return triangle >= 0 ? static_cast<std::uint32_t>(triangle)
                         : detail::kNoSeedTriangle;
  };
  const bool contact = collision.numContacts() > 0U;
  const auto pose = [&](const std::size_t geometry) {
    return detail::MeshPose{data.oMg[geometry].rotation(),
                            data.oMg[geometry].translation()};
  };
  const auto depth = detail::mesh_depth(
      *first, pose(pair.first),
      contact ? seed(collision.getContact(0).b1) : detail::kNoSeedTriangle,
      *second, pose(pair.second),
      contact ? seed(collision.getContact(0).b2) : detail::kNoSeedTriangle);
  if (depth.status == detail::MeshDepthStatus::kOk && depth.found &&
      !(distance <= -depth.depth_m)) {
    distance = -depth.depth_m;
    normal = depth.normal_first_to_second;
  }
  return depth.status;
}

core::RuntimeCollisionQueryFailureReason mesh_depth_failure_reason(
    const detail::MeshDepthStatus status) noexcept {
  return status == detail::MeshDepthStatus::kMeshNotClosed
             ? core::RuntimeCollisionQueryFailureReason::kMeshNotClosed
             : core::RuntimeCollisionQueryFailureReason::kMeshDepthVertexCapReached;
}

/// A map pair's depth that could not be measured (OD-649): more occupied
/// leaves than the query holds is a capacity overflow; anything else is
/// incomplete pair evidence.
core::RuntimeCollisionQueryFailureReason occupancy_map_depth_failure_reason(
    const detail::OccupancyMapDepthStatus status) noexcept {
  return status == detail::OccupancyMapDepthStatus::kLeafCapReached
             ? core::RuntimeCollisionQueryFailureReason::kObservationCapacityExceeded
             : core::RuntimeCollisionQueryFailureReason::kPairDiagnosticsIncomplete;
}

const char* occupancy_map_depth_failure_code(
    const detail::OccupancyMapDepthStatus status) noexcept {
  switch (status) {
    case detail::OccupancyMapDepthStatus::kLeafCapReached:
      return "occupancy_map_leaf_cap_reached";
    case detail::OccupancyMapDepthStatus::kNotFinite:
      return "occupancy_map_depth_not_finite";
    case detail::OccupancyMapDepthStatus::kNoLeafWithinReach:
    case detail::OccupancyMapDepthStatus::kOk:
      break;
  }
  return "occupancy_map_depth_missing";
}

const char* mesh_depth_failure_code(const detail::MeshDepthStatus status) noexcept {
  return status == detail::MeshDepthStatus::kMeshNotClosed
             ? "mesh_not_closed"
             : "mesh_depth_vertex_cap_reached";
}

bool requests_distance_capability(const core::CollisionQuery& query) noexcept {
  return std::find(query.required_capabilities.begin(),
                   query.required_capabilities.end(),
                   "distance") != query.required_capabilities.end() ||
         std::find(query.required_capabilities.begin(),
                   query.required_capabilities.end(),
                   "penetration_depth") != query.required_capabilities.end();
}

core::Pose3DTO pose_from_se3(const pinocchio::SE3& pose) {
  const Eigen::Quaterniond orientation(pose.rotation());
  return {
      {pose.translation().x(), pose.translation().y(), pose.translation().z()},
      {orientation.x(), orientation.y(), orientation.z(), orientation.w()},
  };
}

/// invariant_violation with the typed problem (arm validation_problem).
core::Result<RetainedComponentCollisionProjection> projection_error(
    std::string path, const core::ProblemKind kind) {
  return core::Result<RetainedComponentCollisionProjection>::Err(
      core::ProblemError("component_collision_projection." + std::move(path), kind)
          .AsError(core::error_codes::kInvariantViolation));
}

core::Result<RetainedCarriedObjectParentProjection>
carried_parent_projection_error(std::string path, const core::ProblemKind kind,
                                std::optional<core::ErrorReason> reason = std::nullopt) {
  auto error = core::ProblemError("carried_object_parent." + std::move(path), kind)
                   .AsError(core::error_codes::kInvariantViolation);
  // A lean cause carries a reason without the problem's field path.
  if (reason) error.reason = *reason;
  return core::Result<RetainedCarriedObjectParentProjection>::Err(std::move(error));
}

std::string component_collision_body_id(
    const RetainedComponentCollisionBodyProjectionInput& input) {
  return "component/" + input.controllable_component_id.value() +
         "/model/" + input.model_instance_id.value() + "/body/" +
         input.collision_body_role_id.value() + "/collision/" +
         std::to_string(input.collision_index);
}

void add_quality_label(core::CollisionGeometryDescriptor& descriptor,
                       std::string label) {
  descriptor.quality_labels.push_back(std::move(label));
  std::sort(descriptor.quality_labels.begin(),
            descriptor.quality_labels.end());
  descriptor.quality_labels.erase(
      std::unique(descriptor.quality_labels.begin(),
                  descriptor.quality_labels.end()),
      descriptor.quality_labels.end());
}

core::Vector3DTO vector3_from_eigen(const Eigen::Vector3d& value) {
  return {value.x(), value.y(), value.z()};
}

core::CollisionGeometryDescriptor retained_geometry_descriptor(
    const core::CollisionBodyId& body_id,
    const RetainedComponentCollisionBodyProjectionInput& input,
    const pinocchio::Model& model,
    const pinocchio::GeometryObject& geometry_object) {
  if (geometry_object.parentFrame >= model.frames.size()) {
    throw std::invalid_argument(
        "retained native geometry has an invalid parent frame");
  }
  const auto& frame = model.frames[geometry_object.parentFrame];
  const pinocchio::SE3 frame_from_geometry =
      frame.placement.inverse() * geometry_object.placement;

  core::CollisionGeometryDescriptor descriptor;
  descriptor.body_id = body_id;
  descriptor.owner_kind = core::CollisionOwnerKind::kComponentModelBody;
  descriptor.local_pose = pose_from_se3(frame_from_geometry);
  descriptor.quality_labels = {"exact_retained_geometry"};

  const auto& geometry = geometry_object.geometry;
  if (geometry != nullptr) {
    if (const auto* box = dynamic_cast<const coal::Box*>(geometry.get());
        box != nullptr) {
      descriptor.geometry_kind = core::CollisionGeometryKind::kBox;
      descriptor.box_dimensions_m = vector3_from_eigen(2.0 * box->halfSide);
      add_quality_label(descriptor, "primitive");
      return descriptor;
    }
    if (const auto* sphere =
            dynamic_cast<const coal::Sphere*>(geometry.get());
        sphere != nullptr) {
      descriptor.geometry_kind = core::CollisionGeometryKind::kSphere;
      descriptor.sphere_radius_m = sphere->radius;
      add_quality_label(descriptor, "primitive");
      return descriptor;
    }
    if (const auto* cylinder =
            dynamic_cast<const coal::Cylinder*>(geometry.get());
        cylinder != nullptr) {
      descriptor.geometry_kind = core::CollisionGeometryKind::kCylinder;
      descriptor.cylinder_radius_m = cylinder->radius;
      descriptor.cylinder_height_m = 2.0 * cylinder->halfLength;
      add_quality_label(descriptor, "primitive");
      return descriptor;
    }
    if (const auto* capsule =
            dynamic_cast<const coal::Capsule*>(geometry.get());
        capsule != nullptr) {
      descriptor.geometry_kind = core::CollisionGeometryKind::kCapsule;
      descriptor.capsule_radius_m = capsule->radius;
      descriptor.capsule_height_m = 2.0 * capsule->halfLength;
      add_quality_label(descriptor, "primitive");
      return descriptor;
    }
  }

  const std::string generated_source =
      "retained://component/" +
      input.controllable_component_id.value() + "/model/" +
      input.model_instance_id.value() + "/frame/" +
      input.compiled_frame_name + "/geometry/" + geometry_object.name;
  descriptor.source_uri = generated_source;
  descriptor.source_hash = input.model_revision.value();
  if (geometry != nullptr &&
      dynamic_cast<const coal::ConvexBase*>(geometry.get()) != nullptr) {
    descriptor.geometry_kind = core::CollisionGeometryKind::kConvexMesh;
    descriptor.mesh_scale =
        vector3_from_eigen(geometry_object.meshScale);
    add_quality_label(descriptor, "convex");
  } else if (geometry != nullptr &&
             dynamic_cast<const coal::BVHModelBase*>(geometry.get()) !=
                 nullptr) {
    descriptor.geometry_kind = core::CollisionGeometryKind::kTriangleMesh;
    descriptor.mesh_scale =
        vector3_from_eigen(geometry_object.meshScale);
    add_quality_label(descriptor, "collision_mesh");
  } else {
    descriptor.geometry_kind = core::CollisionGeometryKind::kCompound;
    add_quality_label(descriptor, "backend_compound");
  }
  return descriptor;
}

}  // namespace

std::string scene_mesh_store_path(const std::string_view content_digest) {
  if (!core::IsExactLowercaseSha256Digest(content_digest)) {
    return {};
  }
  return "raw-artifacts/sha256/" +
         std::string(content_digest.substr(core::kSha256DigestPrefix.size())) +
         ".blob";
}

bool is_plain_relative_resource_path(const std::string_view path) noexcept {
  try {
    if (path.empty() || path.size() > 4096U ||
        path.find("://") != std::string_view::npos ||
        path.find('\0') != std::string_view::npos) {
      return false;
    }
    const std::filesystem::path relative{std::string(path)};
    if (relative.is_absolute() || relative != relative.lexically_normal()) {
      return false;
    }
    return std::none_of(relative.begin(), relative.end(),
                        [](const std::filesystem::path& part) {
                          return part.empty() || part == "." || part == "..";
                        });
  } catch (...) {
    return false;
  }
}

OpenedSceneMesh::OpenedSceneMesh(const int descriptor,
                                 std::string content_digest) noexcept
    : descriptor_(descriptor), content_digest_(std::move(content_digest)) {}

OpenedSceneMesh::OpenedSceneMesh(OpenedSceneMesh&& other) noexcept
    : descriptor_(std::exchange(other.descriptor_, -1)),
      content_digest_(std::move(other.content_digest_)) {}

OpenedSceneMesh& OpenedSceneMesh::operator=(OpenedSceneMesh&& other) noexcept {
  if (this != &other) {
    if (descriptor_ >= 0) {
      static_cast<void>(::close(descriptor_));
    }
    descriptor_ = std::exchange(other.descriptor_, -1);
    content_digest_ = std::move(other.content_digest_);
  }
  return *this;
}

OpenedSceneMesh::~OpenedSceneMesh() {
  if (descriptor_ >= 0) {
    static_cast<void>(::close(descriptor_));
  }
}

std::filesystem::path OpenedSceneMesh::loader_path() const {
  return std::filesystem::path("/proc/self/fd") / std::to_string(descriptor_);
}

std::optional<OpenedSceneMesh> OpenedSceneMesh::open(
    const int root_fd, const std::string_view relative_uri,
    std::string& error) {
  const std::string uri(relative_uri);
  if (!is_plain_relative_resource_path(relative_uri)) {
    error = "scene mesh URI is not a plain relative path: " + uri;
    return std::nullopt;
  }
  struct stat root_status {};
  if (root_fd < 0 || ::fstat(root_fd, &root_status) != 0 ||
      !S_ISDIR(root_status.st_mode)) {
    error = "scene content root descriptor is unavailable";
    return std::nullopt;
  }
  struct Owned final {
    int descriptor{-1};
    ~Owned() {
      if (descriptor >= 0) {
        static_cast<void>(::close(descriptor));
      }
    }
  } current;
  const std::filesystem::path relative(uri);
  for (auto part = relative.begin(); part != relative.end(); ++part) {
    const bool last = std::next(part) == relative.end();
    const int base = current.descriptor >= 0 ? current.descriptor : root_fd;
    // O_NONBLOCK keeps a FIFO leaf from blocking the open; S_ISREG below
    // rejects every non-regular leaf.
    const int next =
        ::openat(base, part->c_str(),
                 O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NOCTTY |
                     (last ? O_NONBLOCK : O_DIRECTORY));
    if (next < 0) {
      error = "scene mesh is unavailable below the scene content root "
              "(missing, symlinked, or not a directory path): " +
              uri;
      return std::nullopt;
    }
    if (current.descriptor >= 0) {
      static_cast<void>(::close(current.descriptor));
    }
    current.descriptor = next;
  }
  struct stat status {};
  if (::fstat(current.descriptor, &status) != 0 || !S_ISREG(status.st_mode)) {
    error = "scene mesh is not a regular file: " + uri;
    return std::nullopt;
  }
  if (status.st_size < 0 ||
      static_cast<std::uint64_t>(status.st_size) > kMaximumSceneMeshBytes) {
    error = "scene mesh exceeds its byte bound: " + uri;
    return std::nullopt;
  }

  struct DigestContext final {
    EVP_MD_CTX* value{EVP_MD_CTX_new()};
    ~DigestContext() { EVP_MD_CTX_free(value); }
  } context;
  if (context.value == nullptr ||
      EVP_DigestInit_ex(context.value, EVP_sha256(), nullptr) != 1) {
    error = "scene mesh digest could not be initialized";
    return std::nullopt;
  }
  std::vector<unsigned char> buffer(64U * 1024U);
  std::uint64_t total = 0U;
  for (;;) {
    const auto count = ::pread(current.descriptor, buffer.data(), buffer.size(),
                               static_cast<off_t>(total));
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count < 0) {
      error = "scene mesh could not be read: " + uri;
      return std::nullopt;
    }
    if (count == 0) {
      break;
    }
    total += static_cast<std::uint64_t>(count);
    if (total > kMaximumSceneMeshBytes) {
      error = "scene mesh exceeds its byte bound: " + uri;
      return std::nullopt;
    }
    if (EVP_DigestUpdate(context.value, buffer.data(),
                         static_cast<std::size_t>(count)) != 1) {
      error = "scene mesh digest could not be updated";
      return std::nullopt;
    }
  }
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int digest_size = 0U;
  if (EVP_DigestFinal_ex(context.value, digest, &digest_size) != 1 ||
      digest_size != 32U) {
    error = "scene mesh digest could not be finalized";
    return std::nullopt;
  }
  constexpr char kHex[] = "0123456789abcdef";
  std::string text = "sha256:";
  text.reserve(text.size() + 64U);
  for (unsigned int index = 0U; index < digest_size; ++index) {
    text.push_back(kHex[(digest[index] >> 4U) & 0x0fU]);
    text.push_back(kHex[digest[index] & 0x0fU]);
  }
  const int descriptor = std::exchange(current.descriptor, -1);
  return OpenedSceneMesh(descriptor, std::move(text));
}

struct ManyForgeCollisionEngine::SharedModel {
  SharedModel() = default;
  SharedModel(const SharedModel&) = delete;
  SharedModel& operator=(const SharedModel&) = delete;
  ~SharedModel() {
    if (scene_content_root_fd >= 0) {
      static_cast<void>(::close(scene_content_root_fd));
    }
  }

  std::string model_name;
  pinocchio::Model model;
  pinocchio::GeometryModel base_collision_model;
  /// Per base geometry object: its mesh prepared for depth (OD-363), or
  /// null when it is not a triangle mesh.
  std::vector<std::shared_ptr<const detail::MeshDepthShape>> base_mesh_depth;
  std::vector<std::filesystem::path> package_paths;
  std::vector<std::string> group_joint_names;
  std::string group_name;
  /// Model-owned duplicate of the activation (scene content) root, or -1.
  int scene_content_root_fd{-1};
  /// What own bodies check the occupancy map with (OD-649), and per base
  /// geometry object that shape.
  OccupancyMapPairGeometry occupancy_map_pair_geometry{OccupancyMapPairGeometry::kExact};
  std::vector<std::shared_ptr<const coal::CollisionGeometry>> base_occupancy_map_shapes;

  struct CachedMesh {
    std::shared_ptr<coal::CollisionGeometry> geometry;
    std::shared_ptr<const detail::MeshDepthShape> depth;
  };
  mutable std::mutex mesh_cache_mutex;
  mutable std::map<SceneMeshKey, CachedMesh> mesh_geometry_cache;
};

namespace {

/// Opens one captured scene mesh from the model's content root by its digest
/// and verifies the bytes read against that digest. The URI only names the
/// mesh in refusals; it is never opened.
std::optional<OpenedSceneMesh> open_captured_scene_mesh(
    const ManyForgeCollisionEngine::SharedModel& model,
    const std::string& resource_uri, const std::string& content_digest,
    std::string& error) {
  const auto refuse = [&](const std::string& detail) {
    error = "scene_mesh_unavailable: scene mesh " + resource_uri +
            " (content " + content_digest + ") " + detail;
    return std::nullopt;
  };
  if (model.scene_content_root_fd < 0) {
    return refuse("has no scene content root");
  }
  const auto store_path = scene_mesh_store_path(content_digest);
  if (store_path.empty()) {
    return refuse("has no exact sha256 content digest");
  }
  std::string open_error;
  auto opened =
      OpenedSceneMesh::open(model.scene_content_root_fd, store_path, open_error);
  if (!opened.has_value()) {
    return refuse("is not in the content store: " + open_error);
  }
  if (opened->content_digest() != content_digest) {
    return refuse("store bytes do not match the digest (read " +
                  opened->content_digest() + ")");
  }
  return opened;
}

std::variant<ManyForgeCollisionEngine::SharedModel::CachedMesh, std::string>
scene_mesh_geometry(const ManyForgeCollisionEngine::SharedModel& model,
                    const std::string& body_id,
                    const std::optional<std::string>& resource_uri,
                    const std::optional<std::string>& content_digest,
                    const Eigen::Vector3d& scale, bool allow_resource_io) {
  if (!resource_uri || resource_uri->empty()) {
    return "triangle mesh geometry missing source_uri: " + body_id;
  }
  if (!content_digest || !core::IsExactLowercaseSha256Digest(*content_digest)) {
    return "scene_mesh_unavailable: triangle mesh geometry of " + body_id +
           " (" + *resource_uri + ") has no captured content digest";
  }
  if (!(scale.array().isFinite()).all() || !(scale.array() > 0.0).all()) {
    return "triangle mesh geometry has invalid mesh_scale: " + body_id;
  }
  const SceneMeshKey key{*content_digest, {scale.x(), scale.y(), scale.z()}};
  constexpr auto full = "prepared triangle-mesh cache exceeds qualified body bound";
  {
    std::lock_guard lock(model.mesh_cache_mutex);
    const auto cached = model.mesh_geometry_cache.find(key);
    if (cached != model.mesh_geometry_cache.end()) return cached->second;
    if (!allow_resource_io) {
      return "runtime snapshot references an unprepared triangle mesh: " + body_id;
    }
    if (model.mesh_geometry_cache.size() >= kRuntimeQueryMaximumWorldBodies) {
      return std::string(full);
    }
  }

  // The descriptor pins the verified bytes until the loader returns. Cold
  // workers may prepare the same mesh concurrently; the map keeps one copy.
  std::string mesh_error;
  const auto opened = open_captured_scene_mesh(
      model, *resource_uri, *content_digest, mesh_error);
  if (!opened) {
    return "triangle mesh geometry could not be read for " + body_id + ": " + mesh_error;
  }
  coal::MeshLoader loader;
  auto shape = loader.load(opened->loader_path().string(), scale);
  if (!shape) {
    return "triangle mesh loader returned null for " + body_id + ": " + *resource_uri;
  }
  auto depth = detail::prepare_mesh_depth(shape);
  std::lock_guard lock(model.mesh_cache_mutex);
  const auto cached = model.mesh_geometry_cache.find(key);
  if (cached != model.mesh_geometry_cache.end()) return cached->second;
  if (model.mesh_geometry_cache.size() >= kRuntimeQueryMaximumWorldBodies) {
    return std::string(full);
  }
  return model.mesh_geometry_cache.emplace(
      key, ManyForgeCollisionEngine::SharedModel::CachedMesh{std::move(shape), std::move(depth)})
      .first->second;
}

}  // namespace

struct ManyForgeCollisionEngine::PreparedScene {
  struct RuntimePairBinding {
    bool mapped = false;
    core::CollisionPairId pair;
    /// The geometry pair's first object belongs to `pair.body_b`.
    bool swapped = false;
  };

  std::string publisher_id;
  core::CollisionWorldRevision revision;
  pinocchio::GeometryModel collision_model;
  std::vector<std::string> scene_geometry_names;
  std::map<std::string, core::CollisionBodyId> raw_name_to_body_id;
  std::map<std::string, core::CollisionBodyId> raw_to_body_map;
  std::vector<RuntimePairBinding> runtime_pair_bindings;
  std::map<core::CollisionBodyId, bool> motion_relevant_by_body;
  /// Per geometry object of `collision_model`: its mesh prepared for depth,
  /// or null.
  std::vector<std::shared_ptr<const detail::MeshDepthShape>> mesh_depth;

  /// One own geometry (robot link, carried object) against the occupancy
  /// map (OD-649). The map is world-fixed, so only own bodies pair with it,
  /// as with every other world-fixed body (OD-359).
  struct OccupancyMapPair {
    std::size_t geometry = 0;
    core::CollisionPairId pair;
    /// The map is `pair.body_a`.
    bool swapped = false;
    /// No earlier map pair has the same logical pair (counters).
    bool first_of_logical_pair = true;
    /// What the geometry checks the map with (OccupancyMapPairGeometry).
    std::shared_ptr<const coal::CollisionGeometry> shape;
  };
  /// The world has an occupancy map body; its geometry is bound per query.
  bool has_occupancy_map = false;
  /// The map's cell frame in the model frame.
  coal::Transform3s occupancy_map_placement;
  std::vector<OccupancyMapPair> occupancy_map_pairs;
};

struct ManyForgeCollisionEngine::SharedSceneCache {
  explicit SharedSceneCache(SharedModelPtr model)
      : shared_model(std::move(model)) {}

  SharedModelPtr shared_model;
  std::atomic<std::shared_ptr<const PreparedScene>> latest;
  std::atomic<std::uint64_t> build_count{0};
};

ManyForgeCollisionEngine::SharedModelPtr
ManyForgeCollisionEngine::load_shared_model(
    const std::string& model_name,
    const std::filesystem::path& urdf_path,
    const std::filesystem::path& srdf_path,
    const std::vector<std::filesystem::path>& package_paths,
    std::string group_name, const std::optional<int> scene_content_root_fd,
    const OccupancyMapPairGeometry occupancy_map_pair_geometry) {
  auto shared = std::make_shared<SharedModel>();
  shared->occupancy_map_pair_geometry = occupancy_map_pair_geometry;
  shared->model_name = model_name;
  shared->package_paths = package_paths;
  shared->group_name = std::move(group_name);
  if (scene_content_root_fd.has_value()) {
    struct stat root_status {};
    if (*scene_content_root_fd < 0 ||
        ::fstat(*scene_content_root_fd, &root_status) != 0 ||
        !S_ISDIR(root_status.st_mode)) {
      throw std::invalid_argument(
          "collision scene content root descriptor is not a directory");
    }
    shared->scene_content_root_fd =
        ::fcntl(*scene_content_root_fd, F_DUPFD_CLOEXEC, 3);
    if (shared->scene_content_root_fd < 0) {
      throw std::runtime_error(
          "collision scene content root descriptor could not be duplicated");
    }
  }
  const auto urdf_bytes = read_text_file(urdf_path);
  const auto urdf_tree = ::urdf::parseURDF(urdf_bytes);
  if (!urdf_tree) {
    throw std::invalid_argument("collision model URDF is invalid");
  }
  std::size_t geometry_count = 0;
  for (const auto& [name, link] : urdf_tree->links_) {
    const auto count = link->collision_array.size();
    if (count > kMaximumRetainedCollisionGeometries - geometry_count) {
      throw std::invalid_argument(
          "retained collision geometry count exceeds "
          "qualified cold-model bound");
    }
    geometry_count += count;
  }
  pinocchio::urdf::buildModel(urdf_tree, shared->model,
                              /*verbose=*/false,
                              /*mimic=*/true);
  std::vector<std::string> package_path_strings;
  package_path_strings.reserve(package_paths.size());
  for (const auto& path : package_paths) {
    package_path_strings.push_back(path.string());
  }
  std::istringstream geometry_source(urdf_bytes);
  pinocchio::urdf::buildGeom(shared->model, geometry_source, pinocchio::COLLISION,
                             shared->base_collision_model, package_path_strings);
  for (const auto& object : shared->base_collision_model.geometryObjects) {
    shared->base_mesh_depth.push_back(detail::prepare_mesh_depth(object.geometry));
    shared->base_occupancy_map_shapes.push_back(
        occupancy_map_pair_shape(object.geometry, occupancy_map_pair_geometry));
  }
  // buildGeom loads shapes, not their pair inventory. SRDF removal must start
  // from the full inventory or every component self-collision is omitted.
  shared->base_collision_model.addAllCollisionPairs();
  if (!srdf_path.empty() && std::filesystem::exists(srdf_path)) {
    pinocchio::srdf::removeCollisionPairs(shared->model,
                                          shared->base_collision_model,
                                          srdf_path.string(), false);
  }
  shared->group_joint_names =
      group_joint_names_from_srdf(srdf_path, urdf_path, shared->group_name);
  return shared;
}

ManyForgeCollisionEngine::SharedModelPtr
ManyForgeCollisionEngine::bind_shared_model_group(
    const SharedModelPtr& loaded, const std::string& urdf_xml,
    const std::string& srdf_xml, std::string group_name) {
  if (!loaded) {
    throw std::invalid_argument("collision group binding requires a model");
  }
  auto shared = std::make_shared<SharedModel>();
  shared->model_name = loaded->model_name;
  shared->package_paths = loaded->package_paths;
  shared->model = loaded->model;
  // Copies the geometry inventory and pairs; the loaded collision shapes stay
  // shared, exactly as every prepared scene already shares them.
  shared->base_collision_model = loaded->base_collision_model;
  shared->base_mesh_depth = loaded->base_mesh_depth;
  shared->occupancy_map_pair_geometry = loaded->occupancy_map_pair_geometry;
  shared->base_occupancy_map_shapes = loaded->base_occupancy_map_shapes;
  shared->group_name = std::move(group_name);
  if (loaded->scene_content_root_fd >= 0) {
    shared->scene_content_root_fd =
        ::fcntl(loaded->scene_content_root_fd, F_DUPFD_CLOEXEC, 3);
    if (shared->scene_content_root_fd < 0) {
      throw std::runtime_error(
          "collision scene content root descriptor could not be duplicated");
    }
  }
  shared->group_joint_names = group_joint_names_from_srdf_xml(
      srdf_xml, [&] { return urdf_xml; }, shared->group_name);
  return shared;
}

core::Result<void> ManyForgeCollisionEngine::prepare_scene_meshes(
    SharedModelPtr shared_model, const core::LogicalSceneSnapshotDTO& scene) {
  if (!shared_model) {
    return core::Result<void>::Err(core::ErrorCode::kMissingReference);
  }
  for (const auto& object : scene.objects) {
    for (std::size_t index = 0; index < object.collision_shapes.size(); ++index) {
      const auto* mesh = std::get_if<core::MeshShapeDTO>(&object.collision_shapes[index]);
      if (!mesh) continue;
      const auto fail = [&](std::string_view diagnostic) {
        link::ErrorDetailsSceneMeshT details;
        details.scene_resource_id = object.scene_resource_id.value();
        details.resource_uri = mesh->resource_uri;
        details.content_digest = mesh->content_digest;
        auto error = core::MakeError(core::error_codes::kSceneMeshUnavailable, std::move(details));
        core::SetExternalText(error, diagnostic);
        return core::Result<void>::Err(std::move(error));
      };
      try {
        const auto loaded = scene_mesh_geometry(
            *shared_model,
            core::make_scene_collision_body_id(object.scene_resource_id, index),
            mesh->resource_uri, mesh->content_digest, effective_mesh_scale(mesh->scale),
            /*allow_resource_io=*/true);
        if (const auto* error = std::get_if<std::string>(&loaded)) return fail(*error);
      } catch (const std::exception& error) {
        return fail(error.what());
      }
    }
  }
  return core::Result<void>::Ok();
}

ManyForgeCollisionEngine::SharedSceneCachePtr
ManyForgeCollisionEngine::make_shared_scene_cache(SharedModelPtr shared_model) {
  if (!shared_model) {
    throw std::invalid_argument("collision scene cache requires a shared model");
  }
  return std::make_shared<SharedSceneCache>(std::move(shared_model));
}

core::Result<core::Pose3DTO> ManyForgeCollisionEngine::resolve_retained_frame_pose(
    SharedModelPtr shared_model, const std::string& compiled_cell_frame_name,
    const std::string& compiled_target_frame_name,
    const std::span<const RetainedKinematicCoordinateValue> coordinates) {
  const auto fail = [](const std::string &path, const core::ProblemKind kind,
                       const char *external_text = nullptr) {
    link::ErrorDetailsSceneObjectT details;
    details.problem = std::make_unique<link::ValidationProblemT>();
    details.problem->path = path;
    details.problem->problem = kind;
    auto error = core::MakeError(core::error_codes::kMissingReference,
                                 core::ErrorReason::retained_frame_resolution_failed,
                                 std::move(details));
    if (external_text != nullptr) core::SetExternalText(error, external_text);
    return core::Result<core::Pose3DTO>::Err(std::move(error));
  };
  if (!shared_model || compiled_cell_frame_name.empty() || compiled_target_frame_name.empty() ||
      !shared_model->model.existFrame(compiled_cell_frame_name) ||
      !shared_model->model.existFrame(compiled_target_frame_name)) {
    return fail("model.frame", core::ProblemKind::unknown_reference);
  }

  Eigen::VectorXd q = pinocchio::neutral(shared_model->model);
  std::set<pinocchio::JointIndex> assigned;
  for (const auto& coordinate : coordinates) {
    if (coordinate.compiled_joint_name.empty() || !std::isfinite(coordinate.position_si) ||
        !shared_model->model.existJointName(coordinate.compiled_joint_name)) {
      return fail("coordinates.joint", core::ProblemKind::invalid_value);
    }
    const auto joint = shared_model->model.getJointId(coordinate.compiled_joint_name);
    if (joint >= shared_model->model.idx_qs.size() || joint >= shared_model->model.nqs.size() ||
        shared_model->model.nqs[joint] != 1 || !assigned.insert(joint).second) {
      return fail("coordinates.joint_index", core::ProblemKind::duplicate);
    }
    const auto index = shared_model->model.idx_qs[joint];
    if (index < 0 || index >= q.size()) {
      return fail("coordinates.q_index", core::ProblemKind::out_of_range);
    }
    q[index] = coordinate.position_si;
  }

  try {
    pinocchio::Data data(shared_model->model);
    pinocchio::framesForwardKinematics(shared_model->model, data, q);
    const auto cell = shared_model->model.getFrameId(compiled_cell_frame_name);
    const auto target = shared_model->model.getFrameId(compiled_target_frame_name);
    if (cell >= data.oMf.size() || target >= data.oMf.size()) {
      return fail("model.frame_index", core::ProblemKind::out_of_range);
    }
    return core::Result<core::Pose3DTO>::Ok(
        pose_from_se3(data.oMf[cell].inverse() * data.oMf[target]));
  } catch (const std::exception& error) {
    return fail("model.kinematics", core::ProblemKind::invalid_value, error.what());
  } catch (...) {
    return fail("model.kinematics", core::ProblemKind::invalid_value);
  }
}

std::vector<RetainedMovedLinkPose> ManyForgeCollisionEngine::retained_moved_link_poses(
    const SharedModelPtr& shared_model, const std::string& compiled_joint_name,
    const double position_si) {
  std::vector<RetainedMovedLinkPose> result;
  if (!shared_model || !std::isfinite(position_si) ||
      !shared_model->model.existJointName(compiled_joint_name))
    return result;
  const auto& model = shared_model->model;
  const auto joint = model.getJointId(compiled_joint_name);
  if (joint == 0 || joint >= model.nqs.size() || model.nqs[joint] != 1) return result;
  const auto index = model.idx_qs[joint];
  if (index < 0 || index >= model.nq) return result;
  // The joint itself and every joint that mimics it, through any chain.
  const auto moved_by_joint = [&](pinocchio::JointIndex candidate) {
    for (std::size_t hop = 0; hop <= model.joints.size(); ++hop) {
      if (candidate == joint) return true;
      const auto mimic =
          std::find(model.mimicking_joints.begin(), model.mimicking_joints.end(), candidate);
      if (mimic == model.mimicking_joints.end()) return false;
      candidate = model.mimicked_joints.at(
          static_cast<std::size_t>(mimic - model.mimicking_joints.begin()));
    }
    return false;
  };
  try {
    pinocchio::Data data(model);
    Eigen::VectorXd q = pinocchio::neutral(model);
    q[index] = position_si;
    pinocchio::framesForwardKinematics(model, data, q);
    for (pinocchio::FrameIndex frame = 0; frame < model.frames.size(); ++frame) {
      if (model.frames[frame].type != pinocchio::FrameType::BODY ||
          !moved_by_joint(model.frames[frame].parentJoint))
        continue;
      // The parent link: the first link frame up the tree.
      auto parent = model.frames[frame].parentFrame;
      for (std::size_t hop = 0; parent < model.frames.size() &&
                                model.frames[parent].type != pinocchio::FrameType::BODY;
           ++hop) {
        if (hop >= model.frames.size() || model.frames[parent].parentFrame == parent) {
          parent = model.frames.size();
          break;
        }
        parent = model.frames[parent].parentFrame;
      }
      if (parent >= model.frames.size()) continue;
      result.push_back({model.frames[parent].name, model.frames[frame].name,
                        pose_from_se3(data.oMf[parent].inverse() * data.oMf[frame])});
    }
  } catch (const std::exception&) {
    result.clear();
  }
  return result;
}

core::Result<std::vector<double>> ManyForgeCollisionEngine::retained_neutral_scalar_joint_positions(
    SharedModelPtr shared_model, const std::span<const std::string> compiled_joint_names) {
  const auto fail = [](std::string path, const core::ProblemKind kind) {
    return core::Result<std::vector<double>>::Err(
        core::ProblemError("retained_neutral_state." + std::move(path), kind)
            .AsError(core::error_codes::kInvariantViolation,
                     core::ErrorReason::retained_neutral_state_projection_failed));
  };
  if (!shared_model) {
    return fail("model", core::ProblemKind::missing);
  }
  const Eigen::VectorXd neutral = pinocchio::neutral(shared_model->model);
  std::set<pinocchio::JointIndex> selected;
  std::vector<double> values;
  values.reserve(compiled_joint_names.size());
  for (const auto& name : compiled_joint_names) {
    if (name.empty() || !shared_model->model.existJointName(name)) {
      return fail("joints", core::ProblemKind::unknown_reference);
    }
    const auto joint = shared_model->model.getJointId(name);
    if (joint >= shared_model->model.idx_qs.size() || joint >= shared_model->model.nqs.size() ||
        shared_model->model.nqs[joint] != 1 || !selected.insert(joint).second) {
      return fail("joints", core::ProblemKind::duplicate);
    }
    const auto index = shared_model->model.idx_qs[joint];
    if (index < 0 || index >= neutral.size() || !std::isfinite(neutral[index])) {
      return fail("joints.model_index", core::ProblemKind::out_of_range);
    }
    values.push_back(neutral[index]);
  }
  return core::Result<std::vector<double>>::Ok(std::move(values));
}

const pinocchio::GeometryModel& ManyForgeCollisionEngine::retained_collision_geometry(
    const SharedModelPtr& shared_model) noexcept {
  return shared_model->base_collision_model;
}

const std::string& ManyForgeCollisionEngine::retained_frame_name(
    const SharedModelPtr& shared_model, const pinocchio::FrameIndex frame) noexcept {
  return shared_model->model.frames[frame].name;
}

std::shared_ptr<const coal::CollisionGeometry> ManyForgeCollisionEngine::prepared_scene_mesh(
    const SharedModelPtr& shared_model, const core::CollisionGeometryDescriptor& descriptor) {
  if (!shared_model || descriptor.geometry_kind != core::CollisionGeometryKind::kTriangleMesh) {
    return nullptr;
  }
  auto cached = scene_mesh_geometry(*shared_model, descriptor.body_id, descriptor.source_uri,
                                    descriptor.source_hash,
                                    effective_mesh_scale(descriptor.mesh_scale), false);
  if (auto* mesh = std::get_if<SharedModel::CachedMesh>(&cached)) return std::move(mesh->geometry);
  return nullptr;
}

bool ManyForgeCollisionEngine::retained_frame_exists(
    SharedModelPtr shared_model, const std::string& compiled_frame_name) noexcept {
  return shared_model && !compiled_frame_name.empty() &&
         shared_model->model.existFrame(compiled_frame_name);
}

core::Result<std::vector<core::CollisionBodyId>>
ManyForgeCollisionEngine::select_retained_static_component_bodies(
    SharedModelPtr shared_model,
    const std::span<const RetainedComponentCollisionBodyProjectionInput> bodies,
    const std::span<const std::string> dynamic_compiled_joint_names) {
  const auto fail = [](std::string path, const core::ProblemKind kind) {
    return core::Result<std::vector<core::CollisionBodyId>>::Err(
        core::ProblemError("retained_static_bodies." + std::move(path), kind)
            .AsError(core::error_codes::kInvariantViolation,
                     core::ErrorReason::retained_static_body_projection_failed));
  };
  if (!shared_model) {
    return fail("model", core::ProblemKind::missing);
  }
  std::set<pinocchio::JointIndex> dynamic_joints;
  for (const auto& name : dynamic_compiled_joint_names) {
    if (name.empty() || !shared_model->model.existJointName(name) ||
        !dynamic_joints.insert(shared_model->model.getJointId(name)).second) {
      return fail("dynamic_joints", core::ProblemKind::invalid_value);
    }
  }

  std::vector<core::CollisionBodyId> result;
  std::set<core::CollisionBodyId> ids;
  for (const auto& body : bodies) {
    if (body.compiled_frame_name.empty() ||
        !shared_model->model.existFrame(body.compiled_frame_name)) {
      return fail("bodies.compiled_frame", core::ProblemKind::unknown_reference);
    }
    auto joint =
        shared_model->model.frames[shared_model->model.getFrameId(body.compiled_frame_name)]
            .parentJoint;
    bool dynamic = false;
    while (joint != 0U) {
      if (dynamic_joints.contains(joint)) {
        dynamic = true;
        break;
      }
      if (joint >= shared_model->model.parents.size() ||
          shared_model->model.parents[joint] == joint) {
        return fail("bodies.kinematic_ancestry", core::ProblemKind::invalid_value);
      }
      joint = shared_model->model.parents[joint];
    }
    if (!dynamic) {
      core::CollisionBodyId id(component_collision_body_id(body));
      if (!ids.insert(id).second) {
        return fail("bodies", core::ProblemKind::duplicate);
      }
      result.push_back(std::move(id));
    }
  }
  std::sort(result.begin(), result.end());
  return core::Result<std::vector<core::CollisionBodyId>>::Ok(std::move(result));
}

core::Result<RetainedComponentCollisionProjection>
ManyForgeCollisionEngine::project_retained_component_collision(
    SharedModelPtr shared_model,
    const std::string& compiled_cell_frame_name,
    std::span<const RetainedComponentCollisionBodyProjectionInput> bodies,
    std::span<const RetainedComponentModelFrameProjectionInput> frames) {
  if (!shared_model) {
    return projection_error("model", core::ProblemKind::missing);
  }
  if (compiled_cell_frame_name.empty() ||
      !shared_model->model.existFrame(compiled_cell_frame_name)) {
    return projection_error("cell_frame", core::ProblemKind::unknown_reference);
  }
  if (bodies.empty()) {
    return projection_error("component_bodies", core::ProblemKind::empty);
  }

  std::map<std::string, std::size_t> body_index_by_compiled_frame;
  RetainedComponentCollisionProjection projection;
  projection.component_bodies.reserve(bodies.size());

  for (const auto& input : bodies) {
    if (input.controllable_component_id.empty() ||
        input.model_instance_id.empty() || input.model_revision.empty() ||
        input.collision_body_role_id.empty() ||
        input.compiled_frame_name.empty() ||
        !shared_model->model.existFrame(input.compiled_frame_name)) {
      return projection_error("component_bodies.compiled_frame", core::ProblemKind::unknown_reference);
    }
    if (!body_index_by_compiled_frame
             .emplace(input.compiled_frame_name,
                      projection.component_bodies.size())
             .second) {
      return projection_error(
          "component_bodies[" + input.compiled_frame_name + "]", core::ProblemKind::duplicate);
    }
    core::CollisionWorldBody body;
    body.body_id = component_collision_body_id(input);
    body.owner_kind = core::CollisionOwnerKind::kComponentModelBody;
    body.frame_id = input.compiled_frame_name;
    body.pose = {{0.0, 0.0, 0.0}, {0.0, 0.0, 0.0, 1.0}};
    projection.component_bodies.push_back(std::move(body));
  }

  std::set<std::string> native_geometry_names;
  for (const auto& geometry_object :
       shared_model->base_collision_model.geometryObjects) {
    if (geometry_object.parentFrame >= shared_model->model.frames.size()) {
      return projection_error("geometries[" + geometry_object.name + "].parent_frame",
                              core::ProblemKind::out_of_range);
    }
    if (!native_geometry_names.insert(geometry_object.name).second) {
      return projection_error("geometries[" + geometry_object.name + "]",
                              core::ProblemKind::duplicate);
    }
    const std::string& compiled_frame_name =
        shared_model->model.frames[geometry_object.parentFrame].name;
    const auto body_match =
        body_index_by_compiled_frame.find(compiled_frame_name);
    if (body_match == body_index_by_compiled_frame.end()) {
      return projection_error("geometries[" + geometry_object.name + "].collision_body",
                              core::ProblemKind::missing);
    }
    auto& body = projection.component_bodies[body_match->second];
    try {
      body.geometries.push_back(retained_geometry_descriptor(
          body.body_id, bodies[body_match->second], shared_model->model,
          geometry_object));
    } catch (const std::exception&) {
      // retained_geometry_descriptor's only refusal: an invalid parent frame.
      return projection_error("geometries[" + geometry_object.name + "].parent_frame",
                              core::ProblemKind::out_of_range);
    }
  }
  for (const auto& body : projection.component_bodies) {
    if (body.geometries.empty()) {
      return projection_error("component_bodies[" + body.body_id + "].geometries",
                              core::ProblemKind::empty);
    }
  }

  pinocchio::Data neutral_data(shared_model->model);
  const Eigen::VectorXd neutral = pinocchio::neutral(shared_model->model);
  pinocchio::framesForwardKinematics(shared_model->model, neutral_data,
                                    neutral);
  const auto cell_frame_id =
      shared_model->model.getFrameId(compiled_cell_frame_name);
  if (cell_frame_id >= neutral_data.oMf.size()) {
    return projection_error("cell_frame", core::ProblemKind::out_of_range);
  }
  const pinocchio::SE3 world_from_model =
      neutral_data.oMf[cell_frame_id].inverse();

  using FrameKey =
      std::tuple<core::ControllableComponentId, core::ModelInstanceId,
                 core::FrameRoleId>;
  std::set<FrameKey> frame_keys;
  projection.component_model_frames.reserve(frames.size());
  for (const auto& input : frames) {
    // The frames serve frame targets and anchor the model in the cell. They
    // are independent of the bodies: an occurrence may have frames and no
    // collision body (OD-350: a visual-only passive tool still projects its
    // tcp frame) or a collision body and no frame (a camera with a collision
    // box and no command target); a body is placed by its compiled frame.
    if (input.controllable_component_id.empty() ||
        input.model_instance_id.empty() || input.model_revision.empty() ||
        input.frame_role_id.empty() || input.compiled_frame_name.empty() ||
        !shared_model->model.existFrame(input.compiled_frame_name)) {
      return projection_error("component_model_frames.compiled_frame", core::ProblemKind::unknown_reference);
    }
    const FrameKey frame_key{input.controllable_component_id,
                             input.model_instance_id, input.frame_role_id};
    if (!frame_keys.insert(frame_key).second) {
      return projection_error("component_model_frames", core::ProblemKind::duplicate);
    }
    const auto frame_id =
        shared_model->model.getFrameId(input.compiled_frame_name);
    if (frame_id >= neutral_data.oMf.size()) {
      return projection_error(
          "component_model_frames[" + input.compiled_frame_name + "]", core::ProblemKind::out_of_range);
    }
    const pinocchio::SE3 world_from_frame =
        world_from_model * neutral_data.oMf[frame_id];
    projection.component_model_frames.push_back({
        input.controllable_component_id,
        input.model_instance_id,
        input.frame_role_id,
        input.compiled_frame_name,
        input.model_revision,
        pose_from_se3(world_from_frame),
    });
  }

  std::sort(
      projection.component_model_frames.begin(),
      projection.component_model_frames.end(),
      [](const core::CollisionComponentModelFrame& left,
         const core::CollisionComponentModelFrame& right) {
        return std::tie(left.controllable_component_id,
                        left.model_instance_id, left.frame_role_id) <
               std::tie(right.controllable_component_id,
                        right.model_instance_id, right.frame_role_id);
      });
  std::sort(projection.component_bodies.begin(),
            projection.component_bodies.end(),
            [](const core::CollisionWorldBody& left,
               const core::CollisionWorldBody& right) {
              return left.body_id < right.body_id;
            });
  return core::Result<RetainedComponentCollisionProjection>::Ok(
      std::move(projection));
}

core::Result<RetainedCarriedObjectParentProjection>
ManyForgeCollisionEngine::resolve_retained_carried_object_parent(
    SharedModelPtr shared_model,
    const std::string& compiled_carrier_frame_name,
    std::span<const RetainedComponentCollisionBodyProjectionInput>
        target_bodies) {
  if (!shared_model) {
    return carried_parent_projection_error("model", core::ProblemKind::missing);
  }
  if (compiled_carrier_frame_name.empty() ||
      !shared_model->model.existFrame(compiled_carrier_frame_name)) {
    return carried_parent_projection_error("carrier_frame", core::ProblemKind::unknown_reference);
  }
  if (target_bodies.empty()) {
    return carried_parent_projection_error("target_bodies", core::ProblemKind::empty);
  }

  const auto carrier_frame_id =
      shared_model->model.getFrameId(compiled_carrier_frame_name);
  if (carrier_frame_id >= shared_model->model.frames.size()) {
    return carried_parent_projection_error("carrier_frame", core::ProblemKind::out_of_range);
  }
  const auto& carrier_frame = shared_model->model.frames[carrier_frame_id];

  std::map<pinocchio::FrameIndex, const RetainedComponentCollisionBodyProjectionInput*>
      rigid_candidates_by_frame;
  for (const auto& candidate : target_bodies) {
    if (candidate.controllable_component_id.empty() ||
        candidate.model_instance_id.empty() ||
        candidate.model_revision.empty() ||
        candidate.collision_body_role_id.empty() ||
        candidate.compiled_frame_name.empty() ||
        !shared_model->model.existFrame(candidate.compiled_frame_name)) {
      return carried_parent_projection_error("target_bodies.compiled_frame", core::ProblemKind::unknown_reference);
    }
    const auto candidate_frame_id =
        shared_model->model.getFrameId(candidate.compiled_frame_name);
    if (candidate_frame_id >= shared_model->model.frames.size()) {
      return carried_parent_projection_error("target_bodies.compiled_frame", core::ProblemKind::out_of_range);
    }
    const auto& candidate_frame =
        shared_model->model.frames[candidate_frame_id];
    if (candidate_frame.parentJoint != carrier_frame.parentJoint) {
      continue;
    }
    const auto [existing, inserted] =
        rigid_candidates_by_frame.emplace(candidate_frame_id, &candidate);
    if (!inserted &&
        component_collision_body_id(candidate) <
            component_collision_body_id(*existing->second)) {
      existing->second = &candidate;
    }
  }

  if (rigid_candidates_by_frame.empty()) {
    return carried_parent_projection_error("carrier_frame.parent_body", core::ProblemKind::missing,
                                            core::ErrorReason::carried_object_physical_parent_missing);
  }
  // A custom TCP can be a fixed frame without geometry. Prefer the
  // carrier itself, then its nearest rigid ancestor. Never cross a joint.
  const auto& frames = shared_model->model.frames;
  auto frame = carrier_frame_id;
  auto found = rigid_candidates_by_frame.find(frame);
  for (std::size_t hops = 0; found == rigid_candidates_by_frame.end() && hops < frames.size(); ++hops) {
    const auto parent = frames[frame].parentFrame;
    if (parent == frame || parent >= frames.size() || frames[parent].parentJoint != carrier_frame.parentJoint)
      break;
    frame = parent;
    found = rigid_candidates_by_frame.find(frame);
  }
  if (found == rigid_candidates_by_frame.end()) {
    if (rigid_candidates_by_frame.size() != 1U)
      return carried_parent_projection_error("carrier_frame.parent_body", core::ProblemKind::ambiguous_reference,
                                            core::ErrorReason::carried_object_physical_parent_ambiguous);
    found = rigid_candidates_by_frame.begin();
  }
  const auto* selected = found->second;
  const auto selected_frame_id = found->first;
  const auto& selected_frame = shared_model->model.frames[selected_frame_id];
  const pinocchio::SE3 parent_frame_from_carrier =
      selected_frame.placement.inverse() * carrier_frame.placement;
  return core::Result<RetainedCarriedObjectParentProjection>::Ok({
      component_collision_body_id(*selected),
      selected->compiled_frame_name,
      pose_from_se3(parent_frame_from_carrier),
  });
}

ManyForgeCollisionEngine::ManyForgeCollisionEngine(
    const std::string& model_name,
    const std::filesystem::path& urdf_path,
    const std::filesystem::path& srdf_path,
    const std::vector<std::filesystem::path>& package_paths,
    std::string group_name)
    : ManyForgeCollisionEngine(
          load_shared_model(model_name, urdf_path, srdf_path, package_paths,
                            std::move(group_name)),
          nullptr) {}

ManyForgeCollisionEngine::ManyForgeCollisionEngine(
    SharedModelPtr shared_model, SharedSceneCachePtr scene_cache)
    : shared_model_(std::move(shared_model)),
      scene_cache_(std::move(scene_cache)),
      engine_id_(shared_model_ ? "manyforge_collision/" + shared_model_->model_name
                               : "manyforge_collision/invalid"),
      engine_version_(MANYFORGE_COLLISION_ENGINE_VERSION) {
  if (!shared_model_) {
    throw std::invalid_argument("collision engine requires a shared model");
  }
  if (!scene_cache_) {
    scene_cache_ = make_shared_scene_cache(shared_model_);
  }
  if (scene_cache_->shared_model.get() != shared_model_.get()) {
    throw std::invalid_argument(
        "collision engine scene cache belongs to a different shared model");
  }
  reusable_model_data_.emplace(shared_model_->model);

  capability_.engine_id = engine_id_;
  capability_.engine_version = engine_version_;
  capability_.library_lineage = "manyforge_collision_pinocchio_coal";
  capability_.mutable_context_id =
      engine_id_ + "/context/" +
      std::to_string(reinterpret_cast<std::uintptr_t>(this));
  capability_.supported_geometry_kinds = {
      "box", "sphere", "cylinder", "triangle_mesh", "octree"};
  capability_.supports_distance_query = true;
  capability_.supported_distance_request_modes = {
      core::CollisionDistanceRequestMode::kNone,
      core::CollisionDistanceRequestMode::kSelectedCollidingPairs,
      core::CollisionDistanceRequestMode::kAllCollidingPairs,
      core::CollisionDistanceRequestMode::kAllActivePairs};
  capability_.supports_contact_points = false;
  capability_.supports_penetration_depth = true;
  capability_.supports_continuous_collision = false;
  capability_.thread_safety =
      core::CollisionEngineThreadSafetyClass::kSingleContextExclusive;
  capability_.deterministic_ordering = true;
  capability_.diagnostic_reports_all_collision_pairs = true;
  capability_.runtime_query_memory_model =
      core::RuntimeCollisionQueryMemoryModel::kMeasuredBounded;
  capability_.runtime_query_max_joints = 256;
  capability_.runtime_query_max_world_bodies = kRuntimeQueryMaximumWorldBodies;
  capability_.runtime_query_max_collision_pairs = 2048;
  capability_.runtime_query_clean_allocation_upper_bound = 4096;
  capability_.runtime_query_snapshot_change_may_allocate = true;
  capability_.runtime_query_snapshot_change_allocation_upper_bound = 65'536;
  capability_.runtime_query_qualified_wcet_ns = 10'000'000;
  capability_.runtime_query_snapshot_change_qualified_wcet_ns = 50'000'000;
  capability_.known_unsupported_cases = {"retained_model_collision_geometries_above_1024",
                                         "convex_mesh_without_qualified_decomposition",
                                         "scene_object_compound_geometry", "contact_points",
                                         "continuous_collision"};
}

void ManyForgeCollisionEngine::apply_clearance_margins_locked(
    const std::shared_ptr<const core::CollisionClearanceMargins>& margins) noexcept {
  if (margins == applied_clearance_margins_ || !active_prepared_scene_ ||
      !active_collision_data_) {
    return;
  }
  const auto& bindings = active_prepared_scene_->runtime_pair_bindings;
  auto& requests = active_collision_data_->collisionRequests;
  for (std::size_t pair_index = 0;
       pair_index < requests.size() && pair_index < bindings.size(); ++pair_index) {
    requests[pair_index].security_margin =
        margins && bindings[pair_index].mapped
            ? margins->margin_for(bindings[pair_index].pair)
            : 0.0;
  }
  const auto& map_pairs = active_prepared_scene_->occupancy_map_pairs;
  for (std::size_t index = 0;
       index < map_pairs.size() && index < occupancy_queries_.size(); ++index) {
    occupancy_queries_.set_security_margin(
        index, margins ? margins->margin_for(map_pairs[index].pair) : 0.0);
  }
  applied_clearance_margins_ = margins;
}

core::OccupancyMapPin ManyForgeCollisionEngine::pin_occupancy_map(
    const core::CollisionWorldSnapshot& snapshot,
    const core::CarriedOccupancyMapPin& pinned) noexcept {
  if (pinned) {
    return pinned->Share();
  }
  if (!snapshot.occupancy_map_source) {
    return {};
  }
  return snapshot.occupancy_map_source->Read();
}

const coal::OcTree* ManyForgeCollisionEngine::bound_occupancy_map_locked(
    const core::OccupancyMapPin& map) const noexcept {
  // Preparing the scene checked the world carries its map's source.
  return active_prepared_scene_ && active_prepared_scene_->has_occupancy_map ? map.collision
                                                                             : nullptr;
}

bool ManyForgeCollisionEngine::collide_occupancy_map_locked(const coal::OcTree* map) {
  const auto& scene = *active_prepared_scene_;
  if (map == nullptr) {
    occupancy_queries_.clear_results();
    return false;
  }
  bool any = false;
  for (std::size_t index = 0; index < scene.occupancy_map_pairs.size(); ++index) {
    const auto& entry = scene.occupancy_map_pairs[index];
    any = occupancy_queries_.collide(index,
                                     coal_transform(active_collision_data_->oMg[entry.geometry]),
                                     *map, scene.occupancy_map_placement) ||
          any;
  }
  return any;
}

detail::OccupancyMapDepth ManyForgeCollisionEngine::occupancy_map_pair_depth_locked(
    const std::size_t index, const coal::OcTree& map, const double reach_m) {
  const auto& scene = *active_prepared_scene_;
  return occupancy_queries_.depth(
      index, coal_transform(active_collision_data_->oMg[scene.occupancy_map_pairs[index].geometry]),
      map, scene.occupancy_map_placement, reach_m);
}

const void* ManyForgeCollisionEngine::internal_model_identity() const {
  return static_cast<const void*>(shared_model_.get());
}

const void* ManyForgeCollisionEngine::internal_scene_cache_identity() const {
  return static_cast<const void*>(scene_cache_.get());
}

const void* ManyForgeCollisionEngine::internal_prepared_scene_identity() const {
  std::lock_guard<std::mutex> lock(scene_mutex_);
  return static_cast<const void*>(active_prepared_scene_.get());
}

std::uint64_t ManyForgeCollisionEngine::internal_prepared_scene_build_count() const {
  return scene_cache_->build_count.load(std::memory_order_acquire);
}

ManyForgeCollisionEngine::QueryMechanismCounters
ManyForgeCollisionEngine::internal_last_query_mechanism_counters() const {
  std::lock_guard<std::mutex> lock(scene_mutex_);
  return last_query_mechanism_counters_;
}

std::optional<bool> ManyForgeCollisionEngine::IsBodyStaticWrtGroup(
    const core::CollisionWorldSnapshot& snapshot,
    const core::CollisionBodyId& body) const {
  std::lock_guard<std::mutex> lock(scene_mutex_);
  const auto& prepared = active_prepared_scene_;
  if (!prepared || prepared->revision.content_hash != snapshot.revision.content_hash ||
      (prepared->publisher_id == snapshot.publisher_id &&
       prepared->revision.revision_id != snapshot.revision.revision_id))
    return std::nullopt;
  const auto found = prepared->motion_relevant_by_body.find(body);
  return found == prepared->motion_relevant_by_body.end()
             ? std::nullopt : std::optional<bool>(!found->second);
}

bool ManyForgeCollisionEngine::runtime_query_covers_full_configuration() const {
  std::lock_guard<std::mutex> lock(scene_mutex_);
  return runtime_query_prepared_ &&
         static_cast<Eigen::Index>(runtime_joint_q_indices_.size()) ==
             shared_model_->model.nq;
}

core::RuntimeCollisionQueryPrepareStatus
ManyForgeCollisionEngine::prepare_runtime_query(
    std::span<const std::string> canonical_joint_names) noexcept {
  try {
    if (canonical_joint_names.empty() ||
        canonical_joint_names.size() > capability_.runtime_query_max_joints) {
      return canonical_joint_names.empty()
                 ? core::RuntimeCollisionQueryPrepareStatus::kInvalidJointOrder
                 : core::RuntimeCollisionQueryPrepareStatus::kJointCountExceeded;
    }
    std::lock_guard<std::mutex> scene_lock(scene_mutex_);
    runtime_joint_q_indices_.clear();
    runtime_joint_q_indices_.reserve(canonical_joint_names.size());
    for (const auto& joint_name : canonical_joint_names) {
      if (!shared_model_->model.existJointName(joint_name)) {
        runtime_query_prepared_ = false;
        return core::RuntimeCollisionQueryPrepareStatus::kInvalidJointOrder;
      }
      const auto joint_id = shared_model_->model.getJointId(joint_name);
      if (joint_id >= shared_model_->model.idx_qs.size() ||
          joint_id >= shared_model_->model.nqs.size() ||
          shared_model_->model.nqs[joint_id] != 1) {
        runtime_query_prepared_ = false;
        return core::RuntimeCollisionQueryPrepareStatus::kInvalidJointOrder;
      }
      const auto q_index = shared_model_->model.idx_qs[joint_id];
      if (std::find(runtime_joint_q_indices_.begin(),
                    runtime_joint_q_indices_.end(), q_index) !=
          runtime_joint_q_indices_.end()) {
        runtime_query_prepared_ = false;
        return core::RuntimeCollisionQueryPrepareStatus::kInvalidJointOrder;
      }
      runtime_joint_q_indices_.push_back(q_index);
    }
    runtime_query_is_full_configuration_ =
        static_cast<Eigen::Index>(canonical_joint_names.size()) ==
        shared_model_->model.nq;
    if (runtime_query_is_full_configuration_) {
      for (std::size_t i = 0; i < runtime_joint_q_indices_.size(); ++i) {
        if (runtime_joint_q_indices_[i] != i) {
          runtime_query_is_full_configuration_ = false;
          break;
        }
      }
    }
    runtime_q_neutral_ = pinocchio::neutral(shared_model_->model);
    runtime_q_scratch_ = runtime_q_neutral_;
    runtime_query_prepared_ = true;
    return core::RuntimeCollisionQueryPrepareStatus::kReady;
  } catch (...) {
    runtime_query_prepared_ = false;
    return core::RuntimeCollisionQueryPrepareStatus::kEngineError;
  }
}

core::RuntimeCollisionQueryPrepareStatus
ManyForgeCollisionEngine::prepare_runtime_snapshot(
    const core::CollisionWorldSnapshot& snapshot) noexcept {
  try {
    if (snapshot.bodies.size() > capability_.runtime_query_max_world_bodies) {
      return core::RuntimeCollisionQueryPrepareStatus::kEngineError;
    }
    std::lock_guard<std::mutex> scene_lock(scene_mutex_);
    if (auto error = sync_snapshot_locked(snapshot, /*allow_resource_io=*/true)) {
      return core::RuntimeCollisionQueryPrepareStatus::kEngineError;
    }
    return core::RuntimeCollisionQueryPrepareStatus::kReady;
  } catch (...) {
    return core::RuntimeCollisionQueryPrepareStatus::kEngineError;
  }
}

core::RuntimeCollisionQueryResultView ManyForgeCollisionEngine::check_runtime(
    const core::CollisionWorldSnapshot& snapshot,
    const core::RuntimeCollisionQueryRequest& request) noexcept {
  const auto started = std::chrono::steady_clock::now();
  core::RuntimeCollisionQueryResultView out;
  const auto finish_without_evidence =
      [&](core::RuntimeCollisionQueryStatus status,
          core::RuntimeCollisionQueryFailureReason reason,
          core::CollisionEngineStatus engine_status) {
    out.status = status;
    out.failure_reason = reason;
    out.engine_status = engine_status;
    out.query_duration_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - started)
            .count();
    return out;
  };
  if (snapshot.bodies.size() > capability_.runtime_query_max_world_bodies) {
    return finish_without_evidence(
        core::RuntimeCollisionQueryStatus::kInconclusive,
        core::RuntimeCollisionQueryFailureReason::kSnapshotBodyLimitExceeded,
        core::CollisionEngineStatus::kDiagnosticIncomplete);
  }
  if (request.timeout_budget_ns <= 0) {
    return finish_without_evidence(
        core::RuntimeCollisionQueryStatus::kInconclusive,
        core::RuntimeCollisionQueryFailureReason::kTimeout,
        core::CollisionEngineStatus::kTimeout);
  }

  try {
    std::unique_lock<std::mutex> scene_lock(scene_mutex_, std::try_to_lock);
    if (!scene_lock.owns_lock()) {
      // Another owner may be changing the scratch vectors while holding the
      // mutex. A busy result therefore exposes no view into those vectors.
      return finish_without_evidence(
          core::RuntimeCollisionQueryStatus::kInconclusive,
          core::RuntimeCollisionQueryFailureReason::kEngineBusy,
          core::CollisionEngineStatus::kTimeout);
    }
    // The newest occupancy map, read once for this tick (OD-649) under the
    // scene lock and released under it (pin_occupancy_map).
    const auto occupancy_map = pin_occupancy_map(snapshot, {});
    runtime_collision_observations_.clear();
    runtime_clearance_observations_.clear();
    last_query_mechanism_counters_ = {};
    last_query_mechanism_counters_.distance_request_mode =
        request.distance_request_mode;
    auto finish = [&](core::RuntimeCollisionQueryStatus status,
                      core::RuntimeCollisionQueryFailureReason reason,
                      core::CollisionEngineStatus engine_status) {
      auto result = finish_without_evidence(status, reason, engine_status);
      result.collision_pairs = runtime_collision_observations_;
      result.clearance_pairs = runtime_clearance_observations_;
      return result;
    };
    if (validate_selected_distance_pairs(request.distance_request_mode,
                                         request.selected_distance_pairs) !=
        SelectedDistancePairsValidation::kValid) {
      return finish(
          core::RuntimeCollisionQueryStatus::kInconclusive,
          core::RuntimeCollisionQueryFailureReason::kPairDiagnosticsIncomplete,
          core::CollisionEngineStatus::kDiagnosticIncomplete);
    }
    if (!runtime_query_prepared_) {
      return finish(core::RuntimeCollisionQueryStatus::kInconclusive,
                    core::RuntimeCollisionQueryFailureReason::kUnsupported,
                    core::CollisionEngineStatus::kDiagnosticIncomplete);
    }
    const std::size_t expected_positions =
        runtime_query_is_full_configuration_
            ? static_cast<std::size_t>(shared_model_->model.nq)
            : runtime_joint_q_indices_.size();
    if (request.positions_rad.size() != expected_positions) {
      return finish(
          core::RuntimeCollisionQueryStatus::kInconclusive,
          core::RuntimeCollisionQueryFailureReason::kObservedStateShapeMismatch,
          core::CollisionEngineStatus::kDiagnosticIncomplete);
    }
    if (!std::all_of(request.positions_rad.begin(), request.positions_rad.end(),
                     [](double value) { return std::isfinite(value); })) {
      return finish(
          core::RuntimeCollisionQueryStatus::kInconclusive,
          core::RuntimeCollisionQueryFailureReason::kObservedStateNotFinite,
          core::CollisionEngineStatus::kDiagnosticIncomplete);
    }
    if (auto error =
            sync_snapshot_locked(snapshot, /*allow_resource_io=*/false)) {
      runtime_sync_error_ = std::move(*error);
      auto result = finish(
          core::RuntimeCollisionQueryStatus::kInconclusive,
          core::RuntimeCollisionQueryFailureReason::kSnapshotSyncFailed,
          core::CollisionEngineStatus::kDiagnosticIncomplete);
      result.failure_text = runtime_sync_error_;
      return result;
    }
    const auto prepared_scene = active_prepared_scene_;
    const bool distance_requested =
        request.distance_request_mode !=
        core::CollisionDistanceRequestMode::kNone;
    if (!prepared_scene || !active_collision_data_ ||
        prepared_scene->runtime_pair_bindings.size() !=
            prepared_scene->collision_model.collisionPairs.size() ||
        active_collision_data_->collisionResults.size() !=
            prepared_scene->collision_model.collisionPairs.size() ||
        occupancy_queries_.size() != prepared_scene->occupancy_map_pairs.size() ||
        (distance_requested &&
         (active_collision_data_->distanceResults.size() !=
              prepared_scene->collision_model.collisionPairs.size() ||
          active_collision_data_->distanceRequests.size() !=
              prepared_scene->collision_model.collisionPairs.size()))) {
      return finish(
          core::RuntimeCollisionQueryStatus::kInconclusive,
          core::RuntimeCollisionQueryFailureReason::kSnapshotInvalid,
          core::CollisionEngineStatus::kDiagnosticIncomplete);
    }

    const auto pair_count =
        prepared_scene->collision_model.collisionPairs.size();
    const auto& map_pairs = prepared_scene->occupancy_map_pairs;
    if (runtime_collision_observations_.capacity() < pair_count + map_pairs.size() ||
        (distance_requested &&
         runtime_clearance_observations_.capacity() < pair_count + map_pairs.size())) {
      return finish(
          core::RuntimeCollisionQueryStatus::kInconclusive,
          core::RuntimeCollisionQueryFailureReason::kObservationCapacityExceeded,
          core::CollisionEngineStatus::kDiagnosticIncomplete);
    }

    if (runtime_query_is_full_configuration_) {
      for (std::size_t i = 0; i < request.positions_rad.size(); ++i) {
        runtime_q_scratch_(static_cast<Eigen::Index>(i)) =
            request.positions_rad[i];
      }
    } else {
      runtime_q_scratch_ = runtime_q_neutral_;
      for (std::size_t i = 0; i < request.positions_rad.size(); ++i) {
        runtime_q_scratch_(runtime_joint_q_indices_[i]) =
            request.positions_rad[i];
      }
    }

    const coal::OcTree* const map_tree = bound_occupancy_map_locked(occupancy_map);
    if (prepared_scene->has_occupancy_map) {
      out.occupancy_map_revision = occupancy_map.revision;
    }
    // The runtime surfaces detect real contact only: margin 0.
    apply_clearance_margins_locked(nullptr);
    const bool scene_in_collision = pinocchio::computeCollisions(
        shared_model_->model, *reusable_model_data_,
        prepared_scene->collision_model,
        *active_collision_data_, runtime_q_scratch_,
        /*stop_at_first_collision=*/false);
    // The map's pairs at the placements just computed.
    const bool map_in_collision =
        collide_occupancy_map_locked(map_tree);
    const bool in_collision = scene_in_collision || map_in_collision;
    last_query_mechanism_counters_.collision_api_call_count = 1;
    last_query_mechanism_counters_
        .collision_enumeration_completion_ordinal = 1;
    last_query_mechanism_counters_.fk_placement_invocation_count = 1;

    const auto pair_equal = [](const core::CollisionPairId& lhs,
                               const core::CollisionPairId& rhs) {
      return lhs == rhs;
    };
    const auto observation_less = [](const auto& lhs, const auto& rhs) {
      return *lhs.pair < *rhs.pair;
    };
    auto find_collision_observation = [&](const core::CollisionPairId& pair) {
      return std::find_if(
          runtime_collision_observations_.begin(),
          runtime_collision_observations_.end(), [&](const auto& observation) {
            return observation.pair != nullptr &&
                   pair_equal(*observation.pair, pair);
          });
    };
    // The engine's normal points from the geometry pair's first object to
    // its second (coal: p2 = p1 + distance * normal); as body_a -> body_b.
    auto normal_a_to_b = [](const auto& binding, const coal::Vec3s& normal)
        -> std::optional<std::array<double, 3>> {
      const double norm = normal.norm();
      if (!std::isfinite(norm) || norm < 0.5) {
        return std::nullopt;
      }
      const double sign = binding.swapped ? -1.0 : 1.0;
      return std::array<double, 3>{sign * normal[0] / norm, sign * normal[1] / norm,
                                   sign * normal[2] / norm};
    };
    auto merge_finite_distance =
        [&](const core::CollisionPairId* pair, double distance,
            std::optional<std::array<double, 3>> normal) {
      if (pair == nullptr || !std::isfinite(distance)) {
        return;
      }
      auto clearance = std::find_if(
          runtime_clearance_observations_.begin(),
          runtime_clearance_observations_.end(), [&](const auto& observation) {
            return observation.pair != nullptr &&
                   pair_equal(*observation.pair, *pair);
          });
      if (clearance == runtime_clearance_observations_.end()) {
        runtime_clearance_observations_.push_back({pair, distance, normal});
      } else if (!clearance->signed_clearance_m ||
                 distance < *clearance->signed_clearance_m) {
        clearance->signed_clearance_m = distance;
        clearance->normal_a_to_b = normal;
      }
      auto collision = find_collision_observation(*pair);
      if (collision != runtime_collision_observations_.end() &&
          (!collision->signed_clearance_m ||
           distance < *collision->signed_clearance_m)) {
        collision->signed_clearance_m = distance;
        collision->normal_a_to_b = normal;
      }
    };

    // First materialize the complete colliding logical-pair set. Distance scope
    // must never alter collision coverage.
    for (std::size_t i = 0; i < pair_count; ++i) {
      if (i >= active_collision_data_->activeCollisionPairs.size() ||
          !active_collision_data_->activeCollisionPairs[i]) {
        continue;
      }
      ++last_query_mechanism_counters_.active_collision_pair_count;
      if (!active_collision_data_->collisionResults[i].isCollision()) {
        continue;
      }
      ++last_query_mechanism_counters_.colliding_geometry_pair_count;
      if (i >= prepared_scene->runtime_pair_bindings.size() ||
          !prepared_scene->runtime_pair_bindings[i].mapped) {
        return finish(
            core::RuntimeCollisionQueryStatus::kInconclusive,
            core::RuntimeCollisionQueryFailureReason::kPairDiagnosticsIncomplete,
            core::CollisionEngineStatus::kDiagnosticIncomplete);
      }
      const auto* pair = &prepared_scene->runtime_pair_bindings[i].pair;
      if (find_collision_observation(*pair) ==
          runtime_collision_observations_.end()) {
        runtime_collision_observations_.push_back({pair, std::nullopt, std::nullopt});
      }
    }
    for (std::size_t i = 0; map_tree && i < map_pairs.size(); ++i) {
      ++last_query_mechanism_counters_.active_collision_pair_count;
      if (!occupancy_queries_.in_collision(i)) {
        continue;
      }
      ++last_query_mechanism_counters_.colliding_geometry_pair_count;
      const auto* pair = &map_pairs[i].pair;
      if (find_collision_observation(*pair) ==
          runtime_collision_observations_.end()) {
        runtime_collision_observations_.push_back({pair, std::nullopt, std::nullopt});
      }
    }
    std::sort(runtime_collision_observations_.begin(),
              runtime_collision_observations_.end(), observation_less);
    last_query_mechanism_counters_.colliding_logical_pair_count =
        runtime_collision_observations_.size();
    if (in_collision && runtime_collision_observations_.empty()) {
      return finish(
          core::RuntimeCollisionQueryStatus::kInconclusive,
          core::RuntimeCollisionQueryFailureReason::kPairDiagnosticsIncomplete,
          core::CollisionEngineStatus::kDiagnosticIncomplete);
    }

    if (request.distance_request_mode ==
        core::CollisionDistanceRequestMode::kAllActivePairs) {
      last_query_mechanism_counters_.first_distance_evaluation_ordinal = 2;
      for (std::size_t i = 0; i < pair_count; ++i) {
        if (i < active_collision_data_->activeCollisionPairs.size() &&
            active_collision_data_->activeCollisionPairs[i]) {
          reset_distance_warm_start(
              active_collision_data_->distanceRequests[i]);
          active_collision_data_->distanceRequests[i].enable_signed_distance =
              true;
        }
      }
      pinocchio::computeDistances(shared_model_->model, *reusable_model_data_,
                                  prepared_scene->collision_model,
                                  *active_collision_data_, runtime_q_scratch_);
      last_query_mechanism_counters_.distance_api_call_count = 1;
      ++last_query_mechanism_counters_.fk_placement_invocation_count;

      for (std::size_t i = 0; i < pair_count; ++i) {
        if (i >= active_collision_data_->activeCollisionPairs.size() ||
            !active_collision_data_->activeCollisionPairs[i]) {
          continue;
        }
        ++last_query_mechanism_counters_
              .distance_evaluated_geometry_pair_count;
        if (i >= prepared_scene->runtime_pair_bindings.size() ||
            !prepared_scene->runtime_pair_bindings[i].mapped) {
          // Preserve the legacy runtime behavior: an unmapped non-colliding
          // active distance pair is omitted, while any colliding pair already
          // failed closed during complete collision materialization above.
          continue;
        }
        const auto* pair = &prepared_scene->runtime_pair_bindings[i].pair;
        bool first_logical_pair = true;
        for (std::size_t prior = 0; prior < i; ++prior) {
          if (prior < active_collision_data_->activeCollisionPairs.size() &&
              active_collision_data_->activeCollisionPairs[prior] &&
              prepared_scene->runtime_pair_bindings[prior].mapped &&
              prepared_scene->runtime_pair_bindings[prior].pair == *pair) {
            first_logical_pair = false;
            break;
          }
        }
        if (first_logical_pair) {
          ++last_query_mechanism_counters_
                .distance_evaluated_logical_pair_count;
        }
        merge_finite_distance(
            pair, active_collision_data_->distanceResults[i].min_distance,
            normal_a_to_b(prepared_scene->runtime_pair_bindings[i],
                          active_collision_data_->distanceResults[i].normal));
      }
      // The map's pairs within the largest clearance a rule may ask for; a
      // pair farther from every occupied leaf reports no clearance, as an
      // unmapped non-colliding pair.
      for (std::size_t i = 0; map_tree && i < map_pairs.size(); ++i) {
        ++last_query_mechanism_counters_.distance_api_call_count;
        ++last_query_mechanism_counters_.distance_evaluated_geometry_pair_count;
        if (map_pairs[i].first_of_logical_pair) {
          ++last_query_mechanism_counters_.distance_evaluated_logical_pair_count;
        }
        const auto depth = occupancy_map_pair_depth_locked(i, *map_tree,
                                                           core::kMaxCollisionClearanceM);
        if (depth.status == detail::OccupancyMapDepthStatus::kOk) {
          merge_finite_distance(&map_pairs[i].pair, depth.distance_m,
                                normal_a_to_b(map_pairs[i], depth.normal_geometry_to_map));
        } else if (depth.status != detail::OccupancyMapDepthStatus::kNoLeafWithinReach ||
                   occupancy_queries_.in_collision(i)) {
          return finish(core::RuntimeCollisionQueryStatus::kInconclusive,
                        occupancy_map_depth_failure_reason(depth.status),
                        core::CollisionEngineStatus::kDiagnosticIncomplete);
        }
      }
    } else if (request.distance_request_mode ==
                   core::CollisionDistanceRequestMode::kAllCollidingPairs ||
               request.distance_request_mode ==
                   core::CollisionDistanceRequestMode::kSelectedCollidingPairs) {
      bool selected_distance_evidence_complete = true;
      std::optional<detail::MeshDepthStatus> mesh_depth_failure;
      for (const auto& collision : runtime_collision_observations_) {
        if (request.distance_request_mode ==
                core::CollisionDistanceRequestMode::kAllCollidingPairs ||
            pair_is_selected(*collision.pair,
                             request.selected_distance_pairs)) {
          ++last_query_mechanism_counters_
                .distance_evaluated_logical_pair_count;
        }
      }
      for (std::size_t i = 0; i < pair_count; ++i) {
        if (i >= active_collision_data_->activeCollisionPairs.size() ||
            !active_collision_data_->activeCollisionPairs[i] ||
            !active_collision_data_->collisionResults[i].isCollision()) {
          continue;
        }
        const auto& binding = prepared_scene->runtime_pair_bindings[i];
        const bool selected =
            request.distance_request_mode ==
                core::CollisionDistanceRequestMode::kAllCollidingPairs ||
            pair_is_selected(binding.pair, request.selected_distance_pairs);
        if (!selected) {
          continue;
        }
        if (last_query_mechanism_counters_.distance_api_call_count == 0) {
          last_query_mechanism_counters_.first_distance_evaluation_ordinal = 2;
        }
        reset_distance_warm_start(
            active_collision_data_->distanceRequests[i]);
        active_collision_data_->distanceRequests[i].enable_signed_distance =
            true;
        auto& distance_result = pinocchio::computeDistance(
            prepared_scene->collision_model, *active_collision_data_, i);
        ++last_query_mechanism_counters_.distance_api_call_count;
        ++last_query_mechanism_counters_
              .distance_evaluated_geometry_pair_count;
        double distance = distance_result.min_distance;
        coal::Vec3s normal = distance_result.normal;
        const auto& geometry_pair =
            prepared_scene->collision_model.collisionPairs[i];
        const auto mesh_status = deepen_mesh_pair(
            prepared_scene->mesh_depth[geometry_pair.first].get(),
            prepared_scene->mesh_depth[geometry_pair.second].get(),
            *active_collision_data_, i, geometry_pair, distance, normal);
        if (mesh_status != detail::MeshDepthStatus::kOk) {
          if (!mesh_depth_failure) mesh_depth_failure = mesh_status;
          selected_distance_evidence_complete = false;
          continue;
        }
        detail::SelectedCollidingDistanceEvidence selected_evidence;
        selected_evidence.observe(distance);
        if (!selected_evidence.complete ||
            !selected_evidence.deepest_finite_m) {
          selected_distance_evidence_complete = false;
          continue;
        }
        merge_finite_distance(&binding.pair,
                              *selected_evidence.deepest_finite_m,
                              normal_a_to_b(binding, normal));
      }
      // The map's colliding pairs: the deepest signed distance over every
      // occupied leaf the geometry's bound meets, each leaf by the ordinary
      // geometry-against-box depth (surface semantics and a mesh's depth
      // within one voxel: see OccupancyMapQueries).
      std::optional<detail::OccupancyMapDepthStatus> map_depth_failure;
      for (std::size_t i = 0; map_tree && i < map_pairs.size(); ++i) {
        if (!occupancy_queries_.in_collision(i)) {
          continue;
        }
        const auto& entry = map_pairs[i];
        if (request.distance_request_mode ==
                core::CollisionDistanceRequestMode::kSelectedCollidingPairs &&
            !pair_is_selected(entry.pair, request.selected_distance_pairs)) {
          continue;
        }
        if (last_query_mechanism_counters_.distance_api_call_count == 0) {
          last_query_mechanism_counters_.first_distance_evaluation_ordinal = 2;
        }
        ++last_query_mechanism_counters_.distance_api_call_count;
        ++last_query_mechanism_counters_.distance_evaluated_geometry_pair_count;
        const auto depth = occupancy_map_pair_depth_locked(
            i, *map_tree, occupancy_queries_.security_margin(i));
        if (depth.status != detail::OccupancyMapDepthStatus::kOk) {
          if (!map_depth_failure) map_depth_failure = depth.status;
          selected_distance_evidence_complete = false;
          continue;
        }
        merge_finite_distance(&entry.pair, depth.distance_m,
                              normal_a_to_b(entry, depth.normal_geometry_to_map));
      }

      if (!selected_distance_evidence_complete) {
        for (auto& observation : runtime_collision_observations_) {
          observation.signed_clearance_m.reset();
          observation.normal_a_to_b.reset();
        }
        runtime_clearance_observations_.clear();
        return finish(
            core::RuntimeCollisionQueryStatus::kInconclusive,
            mesh_depth_failure ? mesh_depth_failure_reason(*mesh_depth_failure)
            : map_depth_failure
                ? occupancy_map_depth_failure_reason(*map_depth_failure)
                : core::RuntimeCollisionQueryFailureReason::kPairDiagnosticsIncomplete,
            core::CollisionEngineStatus::kDiagnosticIncomplete);
      }

      // Every selected colliding geometry component must have contributed
      // finite evidence; only then may the deepest logical metric be used.
      for (const auto& collision : runtime_collision_observations_) {
        const bool selected =
            request.distance_request_mode ==
                core::CollisionDistanceRequestMode::kAllCollidingPairs ||
            pair_is_selected(*collision.pair,
                             request.selected_distance_pairs);
        if (selected &&
            (!collision.signed_clearance_m ||
             *collision.signed_clearance_m > 0.0)) {
          return finish(
              core::RuntimeCollisionQueryStatus::kInconclusive,
              core::RuntimeCollisionQueryFailureReason::kPairDiagnosticsIncomplete,
              core::CollisionEngineStatus::kDiagnosticIncomplete);
        }
      }
    }
    std::sort(runtime_clearance_observations_.begin(),
              runtime_clearance_observations_.end(), observation_less);

    const auto elapsed =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - started)
            .count();
    if (elapsed > request.timeout_budget_ns) {
      return finish(core::RuntimeCollisionQueryStatus::kInconclusive,
                    core::RuntimeCollisionQueryFailureReason::kTimeout,
                    core::CollisionEngineStatus::kTimeout);
    }
    return finish(in_collision ? core::RuntimeCollisionQueryStatus::kCollision
                               : core::RuntimeCollisionQueryStatus::kClear,
                  core::RuntimeCollisionQueryFailureReason::kNone,
                  core::CollisionEngineStatus::kOk);
  } catch (...) {
    return finish_without_evidence(
        core::RuntimeCollisionQueryStatus::kInconclusive,
        core::RuntimeCollisionQueryFailureReason::kEngineException,
        core::CollisionEngineStatus::kEngineError);
  }
}

core::CollisionResult ManyForgeCollisionEngine::check(
    const core::CollisionWorldSnapshot& snapshot,
    const core::CollisionQuery& query,
    const core::CollisionPolicySnapshot& policy,
    const core::CollisionCancellationToken& cancel) {
  static_cast<void>(policy);
  core::CollisionResult result;
  result.query_id = query.query_id;
  result.surface = query.surface;
  result.policy_revision = query.policy_revision;
  result.state_time_ns = query.state_time_ns;
  result.sampling_mode = query.sampling_mode;
  result.engine_id = engine_id_;
  result.engine_version = engine_version_;
  result.collision_world_revision = snapshot.revision;

  const auto t_start = std::chrono::steady_clock::now();
  auto elapsed_ns_since =
      [](const std::chrono::steady_clock::time_point& start) {
        const auto t_end = std::chrono::steady_clock::now();
        return std::chrono::duration_cast<std::chrono::nanoseconds>(t_end -
                                                                    start)
            .count();
      };
  auto finish_with_duration = [&]() {
    result.query_duration_ns = elapsed_ns_since(t_start);
  };

  if (cancel.is_cancel_requested()) {
    finish_with_duration();
    result.engine_status = core::CollisionEngineStatus::kCancelled;
    result.decision = core::CollisionDecisionResult::kInconclusiveFail;
    result.raw_diagnostics["cancel_reason"] = cancel.reason();
    return result;
  }
  if (snapshot.snapshot_format_version != 1 || snapshot.revision.revision_id == 0) {
    finish_with_duration();
    result.engine_status = core::CollisionEngineStatus::kDiagnosticIncomplete;
    result.decision = core::CollisionDecisionResult::kInconclusiveFail;
    result.raw_diagnostics["snapshot_format_version"] =
        std::to_string(snapshot.snapshot_format_version);
    return result;
  }
  if (query.collision_world_revision.revision_id != 0 &&
      query.collision_world_revision.revision_id != snapshot.revision.revision_id) {
    finish_with_duration();
    result.engine_status = core::CollisionEngineStatus::kDiagnosticIncomplete;
    result.decision = core::CollisionDecisionResult::kInconclusiveFail;
    result.raw_diagnostics["query_revision_id"] =
        std::to_string(query.collision_world_revision.revision_id);
    result.raw_diagnostics["snapshot_revision_id"] =
        std::to_string(snapshot.revision.revision_id);
    return result;
  }
  for (const auto& capability : query.required_capabilities) {
    if (!supported_required_capability(capability, true)) {
      finish_with_duration();
      result.engine_status = core::CollisionEngineStatus::kDiagnosticIncomplete;
      result.decision = core::CollisionDecisionResult::kInconclusiveFail;
      result.raw_diagnostics["required_capability"] = capability;
      return result;
    }
  }
  if (query.timeout_budget_ns && *query.timeout_budget_ns <= 0) {
    finish_with_duration();
    record_timeout_budget(result, query);
    result.engine_status = core::CollisionEngineStatus::kTimeout;
    result.decision = core::CollisionDecisionResult::kInconclusiveFail;
    return result;
  }

  try {
    std::string configuration_error;
    std::string configuration_error_reason;
    auto configuration = full_configuration_from_query(
        query, configuration_error, configuration_error_reason);
    if (!configuration.has_value()) {
      finish_with_duration();
      result.engine_status =
          core::CollisionEngineStatus::kDiagnosticIncomplete;
      result.decision = core::CollisionDecisionResult::kInconclusiveFail;
      result.raw_diagnostics["robot_state_error"] =
          std::move(configuration_error);
      result.raw_diagnostics["robot_state_error_reason"] =
          std::move(configuration_error_reason);
      return result;
    }
    std::lock_guard<std::mutex> scene_lock(scene_mutex_);
    // The occupancy map this query checks (OD-649): its pass's pinned
    // revision, or the newest; taken under the scene lock and released
    // under it (pin_occupancy_map).
    const auto occupancy_map = pin_occupancy_map(snapshot, query.occupancy_map);
    const auto sync_start = std::chrono::steady_clock::now();
    if (auto sync_error = sync_snapshot_locked(snapshot, /*allow_resource_io=*/true);
        sync_error.has_value()) {
      finish_with_duration();
      result.engine_status = core::CollisionEngineStatus::kUnsupportedGeometry;
      result.decision = core::CollisionDecisionResult::kInconclusiveFail;
      result.raw_diagnostics["snapshot_sync_error"] = *sync_error;
      result.raw_diagnostics["snapshot_sync_duration_ns"] =
          std::to_string(elapsed_ns_since(sync_start));
      return result;
    }
    const auto snapshot_sync_duration_ns = elapsed_ns_since(sync_start);
    if (cancel.is_cancel_requested()) {
      finish_with_duration();
      result.engine_status = core::CollisionEngineStatus::kCancelled;
      result.decision = core::CollisionDecisionResult::kInconclusiveFail;
      result.raw_diagnostics["cancel_reason"] = cancel.reason();
      result.raw_diagnostics["snapshot_sync_duration_ns"] =
          std::to_string(snapshot_sync_duration_ns);
      return result;
    }
    if (timeout_budget_covers_snapshot_sync(query.surface) &&
        query.timeout_budget_ns &&
        snapshot_sync_duration_ns > *query.timeout_budget_ns) {
      result.raw_diagnostics["snapshot_sync_duration_ns"] =
          std::to_string(snapshot_sync_duration_ns);
      result.raw_diagnostics["total_call_duration_ns"] =
          std::to_string(elapsed_ns_since(t_start));
      result.query_duration_ns = snapshot_sync_duration_ns;
      record_timeout_exceeded(result, query,
                              /*includes_snapshot_sync=*/true);
      result.engine_status = core::CollisionEngineStatus::kTimeout;
      result.decision = core::CollisionDecisionResult::kInconclusiveFail;
      return result;
    }
    result = check_locked(query, &snapshot, occupancy_map, &cancel, *configuration);
    const auto total_call_duration_ns = elapsed_ns_since(t_start);
    result.raw_diagnostics["snapshot_sync_duration_ns"] =
        std::to_string(snapshot_sync_duration_ns);
    result.raw_diagnostics["total_call_duration_ns"] =
        std::to_string(total_call_duration_ns);
    // Offline validation treats snapshot ingestion as part of the blocking
    // validation call. Observed runtime surfaces have a different contract:
    // the per-state budget measures the already-synchronized collision query,
    // while each owning session independently bounds the complete tick/job and
    // verifies scene freshness. Counting cold snapshot ingestion as a query
    // timeout causes false runtime interrupts when a live object publishes a
    // new revision with no robot collision.
    if (timeout_budget_covers_snapshot_sync(query.surface)) {
      result.query_duration_ns = total_call_duration_ns;
    }
    if ((result.engine_status == core::CollisionEngineStatus::kOk ||
         result.engine_status == core::CollisionEngineStatus::kTimeout) &&
        query.timeout_budget_ns &&
        result.query_duration_ns &&
        *result.query_duration_ns > *query.timeout_budget_ns) {
      record_timeout_exceeded(
          result, query, timeout_budget_covers_snapshot_sync(query.surface));
      result.engine_status = core::CollisionEngineStatus::kTimeout;
      result.decision = core::CollisionDecisionResult::kInconclusiveFail;
      return result;
    }
  } catch (const std::exception& exc) {
    finish_with_duration();
    result.engine_status = core::CollisionEngineStatus::kEngineError;
    result.decision = core::CollisionDecisionResult::kInconclusiveFail;
    result.raw_diagnostics["engine_exception"] = exc.what();
    return result;
  } catch (...) {
    finish_with_duration();
    result.engine_status = core::CollisionEngineStatus::kEngineError;
    result.decision = core::CollisionDecisionResult::kInconclusiveFail;
    return result;
  }
  return result;
}

core::CollisionResult ManyForgeCollisionEngine::check_locked(
    const core::CollisionQuery& query,
    const core::CollisionWorldSnapshot* snapshot,
    const core::OccupancyMapPin& occupancy_map,
    const core::CollisionCancellationToken* cancel,
    const Eigen::VectorXd& configuration) {
  core::CollisionResult result;
  result.query_id = query.query_id;
  result.surface = query.surface;
  result.policy_revision = query.policy_revision;
  result.state_time_ns = query.state_time_ns;
  result.sampling_mode = query.sampling_mode;
  result.engine_id = engine_id_;
  result.engine_version = engine_version_;
  if (snapshot != nullptr) {
    result.collision_world_revision = snapshot->revision;
  } else if (query.collision_world_revision.revision_id != 0 ||
             !query.collision_world_revision.content_hash.empty()) {
    result.collision_world_revision = query.collision_world_revision;
  }

  const auto distance_request_mode = effective_distance_request_mode(query);
  last_query_mechanism_counters_ = {};
  last_query_mechanism_counters_.distance_request_mode =
      distance_request_mode;

  const auto t_start = std::chrono::steady_clock::now();
  auto finish_with_duration = [&]() {
    const auto t_end = std::chrono::steady_clock::now();
    result.query_duration_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(t_end - t_start)
            .count();
  };

  const auto selected_pair_validation = validate_selected_distance_pairs(
      distance_request_mode,
      std::span<const core::CollisionPairId>(query.selected_distance_pairs));
  if (selected_pair_validation != SelectedDistancePairsValidation::kValid) {
    finish_with_duration();
    result.engine_status = core::CollisionEngineStatus::kDiagnosticIncomplete;
    result.decision = core::CollisionDecisionResult::kInconclusiveFail;
    result.raw_diagnostics["distance_scope_error"] =
        selected_distance_pairs_validation_reason(selected_pair_validation);
    return result;
  }
  if (distance_request_mode ==
          core::CollisionDistanceRequestMode::kNone &&
      requests_distance_capability(query)) {
    finish_with_duration();
    result.engine_status = core::CollisionEngineStatus::kDiagnosticIncomplete;
    result.decision = core::CollisionDecisionResult::kInconclusiveFail;
    result.raw_diagnostics["distance_scope_error"] =
        "distance or penetration_depth capability requires an explicit typed "
        "distance request scope";
    return result;
  }

  for (const auto& capability : query.required_capabilities) {
    if (!supported_required_capability(capability, snapshot != nullptr)) {
      finish_with_duration();
      result.engine_status = core::CollisionEngineStatus::kDiagnosticIncomplete;
      result.decision = core::CollisionDecisionResult::kInconclusiveFail;
      result.raw_diagnostics["required_capability"] = capability;
      return result;
    }
  }
  if (query.timeout_budget_ns && *query.timeout_budget_ns <= 0) {
    finish_with_duration();
    record_timeout_budget(result, query);
    result.engine_status = core::CollisionEngineStatus::kTimeout;
    result.decision = core::CollisionDecisionResult::kInconclusiveFail;
    return result;
  }

  try {
    const auto prepared_scene = active_prepared_scene_;
    const Eigen::VectorXd& q = configuration;
    // The occupancy map this query checks (OD-649): `occupancy_map`, its
    // pass's pinned revision or the newest, taken by the caller before the
    // scene lock; null while no snapshot is bound.
    const coal::OcTree* map_tree = nullptr;

    if (snapshot != nullptr) {
      if (!prepared_scene || !active_collision_data_) {
        finish_with_duration();
        result.engine_status =
            core::CollisionEngineStatus::kDiagnosticIncomplete;
        result.decision = core::CollisionDecisionResult::kInconclusiveFail;
        result.raw_diagnostics["snapshot_sync_error"] =
            "snapshot collision model is not initialized";
        return result;
      }
      const auto pair_count =
          prepared_scene->collision_model.collisionPairs.size();
      if (prepared_scene->runtime_pair_bindings.size() != pair_count ||
          active_collision_data_->collisionResults.size() != pair_count ||
          active_collision_data_->activeCollisionPairs.size() != pair_count ||
          occupancy_queries_.size() != prepared_scene->occupancy_map_pairs.size() ||
          ((distance_request_mode !=
                core::CollisionDistanceRequestMode::kNone ||
            query.clearance_margins) &&
           (active_collision_data_->distanceResults.size() != pair_count ||
            active_collision_data_->distanceRequests.size() != pair_count))) {
        finish_with_duration();
        result.engine_status =
            core::CollisionEngineStatus::kDiagnosticIncomplete;
        result.decision = core::CollisionDecisionResult::kInconclusiveFail;
        result.raw_diagnostics["snapshot_sync_error"] =
            "snapshot collision data is inconsistent with the prepared model";
        return result;
      }
      map_tree = bound_occupancy_map_locked(occupancy_map);
      if (prepared_scene->has_occupancy_map) {
        result.occupancy_map_revision = occupancy_map.revision;
      }
      apply_clearance_margins_locked(query.clearance_margins);
      result.in_collision =
          pinocchio::computeCollisions(shared_model_->model,
                                       *reusable_model_data_,
                                       prepared_scene->collision_model,
                                       *active_collision_data_,
                                       q,
                                       /* stop_at_first_collision */ false);
      if (collide_occupancy_map_locked(map_tree)) {
        result.in_collision = true;
      }
      last_query_mechanism_counters_.collision_api_call_count = 1;
      last_query_mechanism_counters_
          .collision_enumeration_completion_ordinal = 1;
      last_query_mechanism_counters_.fk_placement_invocation_count = 1;
    } else {
      finish_with_duration();
      result.engine_status = core::CollisionEngineStatus::kDiagnosticIncomplete;
      result.decision = core::CollisionDecisionResult::kInconclusiveFail;
      result.raw_diagnostics["snapshot_required"] =
          "ManyForgeCollisionEngine requires CollisionWorldSnapshot";
      return result;
    }
    if (cancel != nullptr && cancel->is_cancel_requested()) {
      finish_with_duration();
      result.engine_status = core::CollisionEngineStatus::kCancelled;
      result.decision = core::CollisionDecisionResult::kInconclusiveFail;
      result.raw_diagnostics["cancel_reason"] = cancel->reason();
      return result;
    }

    const auto pair_count =
        prepared_scene->collision_model.collisionPairs.size();
    auto raw_pair_description = [&](std::size_t pair_index) {
      if (pair_index >= prepared_scene->collision_model.collisionPairs.size()) {
        return std::string("invalid geometry pair index");
      }
      const auto& geometry_pair =
          prepared_scene->collision_model.collisionPairs[pair_index];
      if (geometry_pair.first >=
              prepared_scene->collision_model.geometryObjects.size() ||
          geometry_pair.second >=
              prepared_scene->collision_model.geometryObjects.size()) {
        return std::string("invalid geometry object index");
      }
      return prepared_scene->collision_model
                 .geometryObjects[geometry_pair.first]
                 .name +
             " <-> " +
             prepared_scene->collision_model
                 .geometryObjects[geometry_pair.second]
                 .name;
    };

    bool any_unknown_collision = false;
    // Per colliding logical pair with a margin: the smallest signed clearance
    // over its geometry pairs. Positive and below the margin: a clearance
    // violation, not a contact. Coal's collision result does not carry this
    // distance: its distance_lower_bound is the distance minus the security
    // margin, and a mesh query stops at the first triangle within the margin.
    // So the exact signed distance is computed for these pairs.
    std::map<core::CollisionPairId, double> margin_pair_clearance;
    for (std::size_t pair_index = 0; pair_index < pair_count; ++pair_index) {
      if (!active_collision_data_->activeCollisionPairs[pair_index]) {
        continue;
      }
      ++last_query_mechanism_counters_.active_collision_pair_count;
      if (!active_collision_data_->collisionResults[pair_index].isCollision()) {
        continue;
      }
      ++last_query_mechanism_counters_.colliding_geometry_pair_count;
      const auto& binding =
          prepared_scene->runtime_pair_bindings[pair_index];
      if (!binding.mapped) {
        any_unknown_collision = true;
        result.raw_diagnostics["unknown_collision_pairs"] +=
            raw_pair_description(pair_index) + ";";
        continue;
      }
      result.normalized_pairs.push_back(binding.pair);
      const double margin =
          active_collision_data_->collisionRequests[pair_index].security_margin;
      if (margin > 0.0) {
        auto& distance_request =
            active_collision_data_->distanceRequests[pair_index];
        reset_distance_warm_start(distance_request);
        distance_request.enable_signed_distance = true;
        const double clearance =
            pinocchio::computeDistance(prepared_scene->collision_model,
                                       *active_collision_data_, pair_index)
                .min_distance;
        auto [entry, inserted] =
            margin_pair_clearance.emplace(binding.pair, clearance);
        if (!inserted) {
          entry->second = std::min(entry->second, clearance);
        }
      }
    }
    const auto& map_pairs = prepared_scene->occupancy_map_pairs;
    for (std::size_t i = 0; map_tree && i < map_pairs.size(); ++i) {
      ++last_query_mechanism_counters_.active_collision_pair_count;
      if (!occupancy_queries_.in_collision(i)) {
        continue;
      }
      ++last_query_mechanism_counters_.colliding_geometry_pair_count;
      result.normalized_pairs.push_back(map_pairs[i].pair);
      const double margin = occupancy_queries_.security_margin(i);
      if (margin > 0.0) {
        const auto depth = occupancy_map_pair_depth_locked(i, *map_tree, margin);
        if (depth.status != detail::OccupancyMapDepthStatus::kOk) {
          // Within its margin by the collision test, unmeasured here.
          any_unknown_collision = true;
          result.raw_diagnostics["occupancy_map_depth_inconclusive"] =
              occupancy_map_depth_failure_code(depth.status);
          continue;
        }
        auto [entry, inserted] =
            margin_pair_clearance.emplace(map_pairs[i].pair, depth.distance_m);
        if (!inserted) {
          entry->second = std::min(entry->second, depth.distance_m);
        }
      }
    }
    for (const auto& [pair, clearance] : margin_pair_clearance) {
      if (clearance > 0.0 &&
          clearance < query.clearance_margins->margin_for(pair)) {
        result.clearance_violations.push_back(
            core::CollisionPairClearance{pair, clearance});
      }
    }
    std::sort(result.normalized_pairs.begin(), result.normalized_pairs.end());
    result.normalized_pairs.erase(
        std::unique(result.normalized_pairs.begin(),
                    result.normalized_pairs.end()),
        result.normalized_pairs.end());
    last_query_mechanism_counters_.colliding_logical_pair_count =
        result.normalized_pairs.size();
    if (result.in_collision &&
        last_query_mechanism_counters_.colliding_geometry_pair_count == 0) {
      any_unknown_collision = true;
      result.raw_diagnostics["collision_diagnostics_available"] = "false";
    }
    if (!result.normalized_pairs.empty()) {
      result.contact_body_a = result.normalized_pairs.front().body_a;
      result.contact_body_b = result.normalized_pairs.front().body_b;
    }
    if (any_unknown_collision) {
      finish_with_duration();
      result.engine_status = core::CollisionEngineStatus::kDiagnosticIncomplete;
      result.decision = core::CollisionDecisionResult::kInconclusiveFail;
      return result;
    }

    std::map<core::CollisionPairId, double> min_clearance_by_pair;
    std::map<core::CollisionPairId,
             detail::SelectedCollidingDistanceEvidence>
        selected_distance_evidence_by_pair;
    bool incomplete_distance_evidence = false;
    if (distance_request_mode ==
        core::CollisionDistanceRequestMode::kAllActivePairs) {
      last_query_mechanism_counters_.first_distance_evaluation_ordinal = 2;
      for (std::size_t pair_index = 0; pair_index < pair_count; ++pair_index) {
        if (active_collision_data_->activeCollisionPairs[pair_index]) {
          reset_distance_warm_start(
              active_collision_data_->distanceRequests[pair_index]);
          active_collision_data_->distanceRequests[pair_index]
              .enable_signed_distance = true;
        }
      }
      pinocchio::computeDistances(shared_model_->model,
                                  *reusable_model_data_,
                                  prepared_scene->collision_model,
                                  *active_collision_data_, q);
      last_query_mechanism_counters_.distance_api_call_count = 1;
      ++last_query_mechanism_counters_.fk_placement_invocation_count;
      std::set<core::CollisionPairId> evaluated_logical_pairs;
      for (std::size_t pair_index = 0; pair_index < pair_count; ++pair_index) {
        if (!active_collision_data_->activeCollisionPairs[pair_index]) {
          continue;
        }
        ++last_query_mechanism_counters_
              .distance_evaluated_geometry_pair_count;
        const auto& binding =
            prepared_scene->runtime_pair_bindings[pair_index];
        if (!binding.mapped) {
          incomplete_distance_evidence = true;
          result.raw_diagnostics["unknown_distance_pairs"] +=
              raw_pair_description(pair_index) + ";";
          continue;
        }
        evaluated_logical_pairs.insert(binding.pair);
        const double distance =
            active_collision_data_->distanceResults[pair_index].min_distance;
        if (!std::isfinite(distance)) {
          result.raw_diagnostics["nonfinite_distance_pairs"] +=
              raw_pair_description(pair_index) + ";";
          continue;
        }
        auto [it, inserted] =
            min_clearance_by_pair.emplace(binding.pair, distance);
        if (!inserted && distance < it->second) {
          it->second = distance;
        }
      }
      for (std::size_t i = 0; map_tree && i < map_pairs.size(); ++i) {
        ++last_query_mechanism_counters_.distance_api_call_count;
        ++last_query_mechanism_counters_.distance_evaluated_geometry_pair_count;
        evaluated_logical_pairs.insert(map_pairs[i].pair);
        // Within the largest clearance a rule may ask for; farther from
        // every occupied leaf, the pair reports no clearance.
        const auto depth = occupancy_map_pair_depth_locked(i, *map_tree,
                                                           core::kMaxCollisionClearanceM);
        if (depth.status == detail::OccupancyMapDepthStatus::kNoLeafWithinReach &&
            !occupancy_queries_.in_collision(i)) {
          continue;
        }
        if (depth.status != detail::OccupancyMapDepthStatus::kOk) {
          incomplete_distance_evidence = true;
          result.raw_diagnostics["occupancy_map_depth_inconclusive"] =
              occupancy_map_depth_failure_code(depth.status);
          continue;
        }
        auto [it, inserted] = min_clearance_by_pair.emplace(map_pairs[i].pair, depth.distance_m);
        if (!inserted && depth.distance_m < it->second) {
          it->second = depth.distance_m;
        }
      }
      last_query_mechanism_counters_.distance_evaluated_logical_pair_count =
          evaluated_logical_pairs.size();
    } else if (
        distance_request_mode ==
            core::CollisionDistanceRequestMode::kAllCollidingPairs ||
        distance_request_mode ==
            core::CollisionDistanceRequestMode::kSelectedCollidingPairs) {
      for (std::size_t pair_index = 0; pair_index < pair_count; ++pair_index) {
        if (!active_collision_data_->activeCollisionPairs[pair_index] ||
            !active_collision_data_->collisionResults[pair_index]
                 .isCollision()) {
          continue;
        }
        const auto& binding =
            prepared_scene->runtime_pair_bindings[pair_index];
        const bool selected =
            distance_request_mode ==
                core::CollisionDistanceRequestMode::kAllCollidingPairs ||
            pair_is_selected(
                binding.pair,
                std::span<const core::CollisionPairId>(
                    query.selected_distance_pairs));
        if (!selected) {
          continue;
        }
        if (cancel != nullptr && cancel->is_cancel_requested()) {
          finish_with_duration();
          result.engine_status = core::CollisionEngineStatus::kCancelled;
          result.decision = core::CollisionDecisionResult::kInconclusiveFail;
          result.raw_diagnostics["cancel_reason"] = cancel->reason();
          return result;
        }
        if (last_query_mechanism_counters_.distance_api_call_count == 0) {
          last_query_mechanism_counters_.first_distance_evaluation_ordinal = 2;
        }
        reset_distance_warm_start(
            active_collision_data_->distanceRequests[pair_index]);
        active_collision_data_->distanceRequests[pair_index]
            .enable_signed_distance = true;
        auto& distance_result = pinocchio::computeDistance(
            prepared_scene->collision_model, *active_collision_data_,
            pair_index);
        ++last_query_mechanism_counters_.distance_api_call_count;
        ++last_query_mechanism_counters_
              .distance_evaluated_geometry_pair_count;
        double distance = distance_result.min_distance;
        coal::Vec3s normal = distance_result.normal;
        const auto& geometry_pair =
            prepared_scene->collision_model.collisionPairs[pair_index];
        const auto mesh_status = deepen_mesh_pair(
            prepared_scene->mesh_depth[geometry_pair.first].get(),
            prepared_scene->mesh_depth[geometry_pair.second].get(),
            *active_collision_data_, pair_index, geometry_pair, distance,
            normal);
        auto& selected_evidence =
            selected_distance_evidence_by_pair[binding.pair];
        if (mesh_status != detail::MeshDepthStatus::kOk) {
          // The pair has no depth: its evidence stays incomplete.
          selected_evidence.complete = false;
          incomplete_distance_evidence = true;
          result.raw_diagnostics["mesh_depth_inconclusive"] =
              mesh_depth_failure_code(mesh_status);
          result.raw_diagnostics["mesh_depth_inconclusive_pairs"] +=
              raw_pair_description(pair_index) + ";";
          continue;
        }
        selected_evidence.observe(distance);
        if (!std::isfinite(distance)) {
          incomplete_distance_evidence = true;
          result.raw_diagnostics["nonfinite_distance_pairs"] +=
              raw_pair_description(pair_index) + ";";
          continue;
        }
      }
      // The map's colliding pairs: the deepest signed distance over every
      // occupied leaf near the geometry, each leaf by the ordinary
      // geometry-against-box depth (surface semantics and a mesh's depth
      // within one voxel: see OccupancyMapQueries); a positive one is
      // contradictory below.
      for (std::size_t i = 0; map_tree && i < map_pairs.size(); ++i) {
        if (!occupancy_queries_.in_collision(i)) {
          continue;
        }
        const auto& entry = map_pairs[i];
        if (distance_request_mode ==
                core::CollisionDistanceRequestMode::kSelectedCollidingPairs &&
            !pair_is_selected(entry.pair, std::span<const core::CollisionPairId>(
                                              query.selected_distance_pairs))) {
          continue;
        }
        if (cancel != nullptr && cancel->is_cancel_requested()) {
          finish_with_duration();
          result.engine_status = core::CollisionEngineStatus::kCancelled;
          result.decision = core::CollisionDecisionResult::kInconclusiveFail;
          result.raw_diagnostics["cancel_reason"] = cancel->reason();
          return result;
        }
        if (last_query_mechanism_counters_.distance_api_call_count == 0) {
          last_query_mechanism_counters_.first_distance_evaluation_ordinal = 2;
        }
        ++last_query_mechanism_counters_.distance_api_call_count;
        ++last_query_mechanism_counters_.distance_evaluated_geometry_pair_count;
        const auto depth = occupancy_map_pair_depth_locked(
            i, *map_tree, occupancy_queries_.security_margin(i));
        auto& selected_evidence = selected_distance_evidence_by_pair[entry.pair];
        if (depth.status != detail::OccupancyMapDepthStatus::kOk) {
          // The pair has no depth: its evidence stays incomplete.
          selected_evidence.complete = false;
          incomplete_distance_evidence = true;
          result.raw_diagnostics["occupancy_map_depth_inconclusive"] =
              occupancy_map_depth_failure_code(depth.status);
          continue;
        }
        selected_evidence.observe(depth.distance_m);
      }
      for (const auto& [pair, evidence] :
           selected_distance_evidence_by_pair) {
        if (evidence.complete && evidence.deepest_finite_m) {
          min_clearance_by_pair.emplace(pair, *evidence.deepest_finite_m);
        }
      }
      for (const auto& pair : result.normalized_pairs) {
        const bool selected =
            distance_request_mode ==
                core::CollisionDistanceRequestMode::kAllCollidingPairs ||
            pair_is_selected(
                pair, std::span<const core::CollisionPairId>(
                          query.selected_distance_pairs));
        if (!selected) {
          continue;
        }
        ++last_query_mechanism_counters_
              .distance_evaluated_logical_pair_count;
        const auto aggregate =
            selected_distance_evidence_by_pair.find(pair);
        if (aggregate != selected_distance_evidence_by_pair.end() &&
            !aggregate->second.complete) {
          continue;
        }
        const auto evidence = min_clearance_by_pair.find(pair);
        if (evidence == min_clearance_by_pair.end()) {
          incomplete_distance_evidence = true;
          result.raw_diagnostics["missing_selected_distance_pairs"] +=
              pair.body_a + " <-> " + pair.body_b + ";";
        } else if (evidence->second > 0.0) {
          incomplete_distance_evidence = true;
          result.raw_diagnostics["contradictory_selected_distance_pairs"] +=
              pair.body_a + " <-> " + pair.body_b + ";";
        }
      }
    }

    for (const auto& [pair, distance] : min_clearance_by_pair) {
      result.pair_clearances.push_back(core::CollisionPairClearance{
          pair,
          distance,
      });
      if (!result.min_clearance_m || distance < *result.min_clearance_m) {
        result.min_clearance_m = distance;
        result.min_clearance_pair = pair;
      }
    }
    if (cancel != nullptr && cancel->is_cancel_requested()) {
      finish_with_duration();
      result.engine_status = core::CollisionEngineStatus::kCancelled;
      result.decision = core::CollisionDecisionResult::kInconclusiveFail;
      result.raw_diagnostics["cancel_reason"] = cancel->reason();
      return result;
    }
    if (incomplete_distance_evidence) {
      finish_with_duration();
      result.engine_status = core::CollisionEngineStatus::kDiagnosticIncomplete;
      result.decision = core::CollisionDecisionResult::kInconclusiveFail;
      return result;
    }
  } catch (const std::exception& exc) {
    finish_with_duration();
    result.engine_status = core::CollisionEngineStatus::kEngineError;
    result.decision = core::CollisionDecisionResult::kInconclusiveFail;
    result.raw_diagnostics["engine_exception"] = exc.what();
    return result;
  } catch (...) {
    finish_with_duration();
    result.engine_status = core::CollisionEngineStatus::kEngineError;
    result.decision = core::CollisionDecisionResult::kInconclusiveFail;
    return result;
  }
  finish_with_duration();
  if (query.timeout_budget_ns &&
      result.query_duration_ns &&
      *result.query_duration_ns > *query.timeout_budget_ns) {
    record_timeout_exceeded(result, query, /*includes_snapshot_sync=*/false);
    result.engine_status = core::CollisionEngineStatus::kTimeout;
    result.decision = core::CollisionDecisionResult::kInconclusiveFail;
    return result;
  }
  result.engine_status = core::CollisionEngineStatus::kOk;
  result.decision = result.in_collision ? core::CollisionDecisionResult::kFail
                                         : core::CollisionDecisionResult::kPass;
  return result;
}

std::optional<Eigen::VectorXd>
ManyForgeCollisionEngine::full_configuration_from_query(
    const core::CollisionQuery& query,
    std::string& error,
    std::string& reason) const {
  const auto& positions = query.robot_state.positions_rad;
  const auto& names = query.robot_state.joint_names;
  const auto& model = shared_model_->model;
  const auto refuse = [&](std::string refused_reason, std::string message) {
    reason = std::move(refused_reason);
    error = std::move(message);
    return std::optional<Eigen::VectorXd>{};
  };
  if (positions.empty()) {
    return refuse("robot_state_positions_empty",
                  "robot_state.positions_rad is empty");
  }
  if (!names.empty() && names.size() != positions.size()) {
    return refuse("robot_state_joint_name_count_mismatch",
                  "robot_state.joint_names count " +
                      std::to_string(names.size()) +
                      " differs from robot_state.positions_rad count " +
                      std::to_string(positions.size()));
  }
  // Coordinates are identified only by joint name against this model. A
  // vector whose length happens to equal model.nq (or the SRDF group size)
  // carries no coordinate identity of its own; an unnamed state may use only
  // the current model's own SRDF group order.
  const std::vector<std::string>* selected = &names;
  if (names.empty()) {
    if (shared_model_->group_joint_names.size() != positions.size()) {
      return refuse(
          "robot_state_joint_names_required",
          "unnamed robot_state.positions_rad count " +
              std::to_string(positions.size()) +
              " does not match SRDF group '" + shared_model_->group_name +
              "'; full or foreign coordinates require joint names");
    }
    selected = &shared_model_->group_joint_names;
  }

  Eigen::VectorXd q = pinocchio::neutral(model);
  std::vector<bool> assigned(static_cast<std::size_t>(model.nq), false);
  for (std::size_t i = 0; i < positions.size(); ++i) {
    const auto& joint_name = (*selected)[i];
    if (joint_name.empty() || !model.existJointName(joint_name)) {
      return refuse("robot_state_joint_unknown",
                    "joint not present in model: " + joint_name);
    }
    const auto joint_id = model.getJointId(joint_name);
    if (joint_id >= model.idx_qs.size() || joint_id >= model.nqs.size()) {
      return refuse("robot_state_joint_index_invalid",
                    "joint index out of range for: " + joint_name);
    }
    if (model.nqs[joint_id] != 1) {
      return refuse("robot_state_joint_not_scalar",
                    "joint is not scalar in current primitive profile: " +
                        joint_name);
    }
    const auto q_index = model.idx_qs[joint_id];
    if (q_index < 0 || q_index >= model.nq ||
        assigned[static_cast<std::size_t>(q_index)]) {
      return refuse("robot_state_joint_duplicate",
                    "joint is named more than once: " + joint_name);
    }
    assigned[static_cast<std::size_t>(q_index)] = true;
    q(q_index) = positions[i];
  }
  return q;
}

std::optional<std::string> ManyForgeCollisionEngine::sync_snapshot_locked(
    const core::CollisionWorldSnapshot& snapshot, bool allow_resource_io) {
  const auto snapshot_matches = [&](const std::shared_ptr<const PreparedScene>& prepared) {
    if (!prepared ||
        prepared->revision.content_hash != snapshot.revision.content_hash) {
      return false;
    }
    // Revision numbers are comparable only within one publisher incarnation.
    // Equal content from another publisher is still safe to reuse.
    return prepared->publisher_id != snapshot.publisher_id ||
           prepared->revision.revision_id == snapshot.revision.revision_id;
  };
  const auto bind_prepared_scene = [&](std::shared_ptr<const PreparedScene> prepared) {
    active_prepared_scene_ = std::move(prepared);
    active_collision_data_.emplace(active_prepared_scene_->collision_model);
    applied_clearance_margins_.reset();
    runtime_collision_observations_.clear();
    runtime_clearance_observations_.clear();
    const auto& map_pairs = active_prepared_scene_->occupancy_map_pairs;
    std::vector<std::shared_ptr<const coal::CollisionGeometry>> map_shapes;
    map_shapes.reserve(map_pairs.size());
    for (const auto& entry : map_pairs) map_shapes.push_back(entry.shape);
    occupancy_queries_.bind(map_shapes);
    const auto map_pair_count = map_pairs.size();
    const auto pair_count =
        active_prepared_scene_->collision_model.collisionPairs.size() + map_pair_count;
    runtime_collision_observations_.reserve(pair_count);
    runtime_clearance_observations_.reserve(pair_count);
  };

  if (snapshot_matches(active_prepared_scene_)) {
    return std::nullopt;
  }
  if (auto cached = scene_cache_->latest.load(std::memory_order_acquire);
      snapshot_matches(cached)) {
    bind_prepared_scene(std::move(cached));
    return std::nullopt;
  }

  active_prepared_scene_.reset();
  active_collision_data_.reset();
  applied_clearance_margins_.reset();
  runtime_collision_observations_.clear();
  runtime_clearance_observations_.clear();
  occupancy_queries_.clear();
  auto prepared = std::make_shared<PreparedScene>();
  prepared->publisher_id = snapshot.publisher_id;
  prepared->revision = snapshot.revision;
  prepared->collision_model = shared_model_->base_collision_model;
  prepared->mesh_depth = shared_model_->base_mesh_depth;
  // Rebuild the active subset below using the retained SRDF inventory plus
  // logical-body and motion-relevance filters (including selected subgroups).
  prepared->collision_model.removeAllCollisionPairs();

  std::map<core::CollisionBodyId, const core::CollisionWorldBody*> body_by_id;
  std::map<std::string, core::CollisionBodyId> component_id_by_frame;
  std::map<core::CollisionBodyId, bool> motion_relevant_by_body;
  bool has_world_fixed_body = false;
  for (const auto& body : snapshot.bodies) {
    if (!body_by_id.emplace(body.body_id, &body).second) {
      return "duplicate collision body id: " + body.body_id;
    }
    if (body.owner_kind != core::CollisionOwnerKind::kComponentModelBody) {
      continue;
    }
    const auto collision_index =
        component_body_collision_index(body.body_id);
    if (!collision_index) {
      return "invalid component-model collision body id: " + body.body_id;
    }
    if (body.frame_id.empty() ||
        !shared_model_->model.existFrame(body.frame_id)) {
      return "component-model body frame not present in engine model: " +
             body.frame_id + " for body " + body.body_id;
    }
    if (!component_id_by_frame.emplace(body.frame_id, body.body_id).second) {
      return "multiple component-model collision bodies resolve to compiled "
             "frame: " +
             body.frame_id;
    }
    motion_relevant_by_body[body.body_id] = !link_is_static_wrt_group(
        shared_model_->model, body.frame_id,
        shared_model_->group_joint_names);
  }

  for (const auto& body : snapshot.bodies) {
    if (body.owner_kind == core::CollisionOwnerKind::kComponentModelBody) {
      if (body.parent_body_id.has_value()) {
        return "component-model body cannot declare parent_body_id: " +
               body.body_id;
      }
      continue;
    }
    if (body.parent_body_id.has_value()) {
      if (body.owner_kind != core::CollisionOwnerKind::kSceneResource) {
        return "only scene-resource bodies may declare parent_body_id: " +
               body.body_id;
      }
      const auto parent = body_by_id.find(*body.parent_body_id);
      if (parent == body_by_id.end() ||
          parent->second->owner_kind !=
              core::CollisionOwnerKind::kComponentModelBody) {
        return "scene-resource parent_body_id is not a component-model body: " +
               body.body_id;
      }
      motion_relevant_by_body[body.body_id] =
          motion_relevant_by_body[parent->first];
    } else {
      motion_relevant_by_body[body.body_id] = false;
      has_world_fixed_body = true;
    }
  }

  prepared->motion_relevant_by_body = motion_relevant_by_body;

  std::map<std::string, core::CollisionBodyId> builtin_raw_to_body_id;
  std::map<core::CollisionBodyId, std::size_t> native_geometry_count_by_body;
  for (const auto& geometry_object :
       shared_model_->base_collision_model.geometryObjects) {
    if (geometry_object.parentFrame >= shared_model_->model.frames.size()) {
      return "retained native geometry has an invalid parent frame: " +
             geometry_object.name;
    }
    const auto frame_name =
        shared_model_->model.frames[geometry_object.parentFrame].name;
    const auto frame_it = component_id_by_frame.find(frame_name);
    if (frame_it == component_id_by_frame.end()) {
      return "retained native geometry has no component-model body: " +
             geometry_object.name + " (frame=" + frame_name + ")";
    }
    if (!builtin_raw_to_body_id
             .emplace(geometry_object.name, frame_it->second)
             .second) {
      return "retained native geometry name is not unique: " +
             geometry_object.name;
    }
    ++native_geometry_count_by_body[frame_it->second];
  }
  for (const auto& [frame_name, body_id] : component_id_by_frame) {
    const auto body = body_by_id.find(body_id);
    const auto native_count = native_geometry_count_by_body.find(body_id);
    if (body == body_by_id.end() ||
        native_count == native_geometry_count_by_body.end()) {
      return "component-model body has no retained native geometry mapping: " +
             body_id + " (frame=" + frame_name + ")";
    }
    if (body->second->geometries.size() != native_count->second) {
      return "component-model body geometry count differs from the retained "
             "native model: " +
             body_id;
    }
  }

  std::set<std::pair<std::string, std::string>> active_component_body_pairs;
  for (const auto& pair : shared_model_->base_collision_model.collisionPairs) {
    if (pair.first >= shared_model_->base_collision_model.geometryObjects.size() ||
        pair.second >= shared_model_->base_collision_model.geometryObjects.size()) {
      continue;
    }
    auto a = builtin_raw_to_body_id.find(
        shared_model_->base_collision_model.geometryObjects[pair.first].name);
    auto b = builtin_raw_to_body_id.find(
        shared_model_->base_collision_model.geometryObjects[pair.second].name);
    if (a == builtin_raw_to_body_id.end() ||
        b == builtin_raw_to_body_id.end()) {
      continue;
    }
    active_component_body_pairs.insert(canonical_pair(a->second, b->second));
  }

  pinocchio::SE3 model_from_world = pinocchio::SE3::Identity();
  std::optional<pinocchio::SE3> world_from_model;
  if (!snapshot.component_model_frames.empty()) {
    pinocchio::Data neutral_data(shared_model_->model);
    const Eigen::VectorXd q_neutral = pinocchio::neutral(shared_model_->model);
    pinocchio::framesForwardKinematics(shared_model_->model, neutral_data, q_neutral);
    for (const auto& frame : snapshot.component_model_frames) {
      if (!shared_model_->model.existFrame(frame.compiled_frame_name)) {
        return "component_model_frame compiled frame not present in engine model: " +
               frame.compiled_frame_name;
      }
      const auto frame_id =
          shared_model_->model.getFrameId(frame.compiled_frame_name);
      if (frame_id >= neutral_data.oMf.size()) {
        return "component_model_frame index out of range: " +
               frame.compiled_frame_name;
      }
      const pinocchio::SE3 model_from_frame = neutral_data.oMf[frame_id];
      const pinocchio::SE3 candidate_world_from_model =
          pose_to_se3(frame.world_pose) * model_from_frame.inverse();
      if (world_from_model.has_value() &&
          !world_from_model->toHomogeneousMatrix().isApprox(
              candidate_world_from_model.toHomogeneousMatrix(), 1e-9)) {
        return "component_model_frames imply inconsistent collision-world "
               "transforms";
      }
      world_from_model = candidate_world_from_model;
    }
    model_from_world = world_from_model->inverse();
  } else if (has_world_fixed_body) {
    return "world-fixed scene/runtime bodies require component_model_frames";
  }

  std::size_t index = 0;
  const core::CollisionWorldBody* occupancy_map_body = nullptr;
  for (const auto& body : snapshot.bodies) {
    if (body.geometries.empty()) {
      return "manyforge_collision requires at least one geometry per body: " +
             body.body_id;
    }
    if (body.owner_kind == core::CollisionOwnerKind::kComponentModelBody) {
      // Component-model geometry is already present in the exact retained
      // Pinocchio geometry model. The snapshot body supplies stable logical
      // identity and revision binding; adding its descriptors again would
      // duplicate physical geometry and distort collision results.
      continue;
    }
    if (body.owner_kind == core::CollisionOwnerKind::kOccupancyMap) {
      // The occupancy map (OD-649): its geometry is bound per query from the
      // world's source, never prepared here; its pairs follow below.
      if (occupancy_map_body != nullptr || body.parent_body_id.has_value() ||
          body.geometries.size() != 1U ||
          body.geometries.front().geometry_kind != core::CollisionGeometryKind::kOcTree) {
        return "occupancy map body is not one world-fixed octree: " + body.body_id;
      }
      if (!snapshot.occupancy_map_source) {
        return "occupancy map body has no map source: " + body.body_id;
      }
      occupancy_map_body = &body;
      continue;
    }
    std::string target_frame;
    if (body.parent_body_id.has_value()) {
      const auto parent = body_by_id.find(*body.parent_body_id);
      if (parent == body_by_id.end()) {
        return "carried scene-resource parent is absent: " + body.body_id;
      }
      target_frame = parent->second->frame_id;
    } else {
      target_frame = "universe";
    }
    if (target_frame.empty()) {
      return "body has invalid target frame for manyforge_collision: " +
             body.body_id;
    }

    for (const auto& geom : body.geometries) {
      const std::string raw_name =
          sanitized_geometry_name(body.body_id, index++);
      std::shared_ptr<coal::CollisionGeometry> shape;
      std::shared_ptr<const detail::MeshDepthShape> mesh_depth;
      switch (geom.geometry_kind) {
        case core::CollisionGeometryKind::kBox: {
          if (!geom.box_dimensions_m) {
            return "box geometry missing dimensions: " + body.body_id;
          }
          shape = std::make_shared<coal::Box>(
              geom.box_dimensions_m->x_m, geom.box_dimensions_m->y_m,
              geom.box_dimensions_m->z_m);
          break;
        }
        case core::CollisionGeometryKind::kSphere: {
          if (!geom.sphere_radius_m) {
            return "sphere geometry missing radius: " + body.body_id;
          }
          shape = std::make_shared<coal::Sphere>(*geom.sphere_radius_m);
          break;
        }
        case core::CollisionGeometryKind::kCylinder: {
          if (!geom.cylinder_radius_m || !geom.cylinder_height_m) {
            return "cylinder geometry missing dimensions: " + body.body_id;
          }
          shape = std::make_shared<coal::Cylinder>(
              *geom.cylinder_radius_m, *geom.cylinder_height_m);
          break;
        }
        case core::CollisionGeometryKind::kTriangleMesh: {
          auto loaded = scene_mesh_geometry(
              *shared_model_, body.body_id, geom.source_uri, geom.source_hash,
              effective_mesh_scale(geom.mesh_scale), allow_resource_io);
          if (auto* error = std::get_if<std::string>(&loaded)) return std::move(*error);
          auto& cached = std::get<SharedModel::CachedMesh>(loaded);
          shape = std::move(cached.geometry);
          mesh_depth = std::move(cached.depth);
          break;
        }
        case core::CollisionGeometryKind::kCapsule:
        case core::CollisionGeometryKind::kConvexMesh:
        case core::CollisionGeometryKind::kCompound:
        case core::CollisionGeometryKind::kOcTree:
          return "unsupported scene geometry kind for manyforge_collision: " +
                 body.body_id;
      }

      std::optional<pinocchio::GeometryObject> object;
      if (target_frame != "universe") {
        if (!shared_model_->model.existFrame(target_frame)) {
          return "target frame not present in model: " + target_frame +
                 " for body " + body.body_id;
        }
        const auto frame_id = shared_model_->model.getFrameId(target_frame);
        const auto& frame = shared_model_->model.frames[frame_id];
        const auto frame_relative_placement =
            compose_pose_to_se3(body.pose, geom.local_pose);
        const auto placement = frame.placement * frame_relative_placement;
        object.emplace(raw_name, frame.parentJoint, frame_id, placement, shape);
      } else {
        const pinocchio::SE3 body_geometry_in_model =
            model_from_world * compose_pose_to_se3(body.pose, geom.local_pose);
        object.emplace(raw_name, pinocchio::JointIndex(0),
                       pinocchio::FrameIndex(0), body_geometry_in_model, shape);
      }
      prepared->collision_model.addGeometryObject(*object,
                                                  shared_model_->model);
      prepared->mesh_depth.push_back(std::move(mesh_depth));
      prepared->scene_geometry_names.push_back(raw_name);
      prepared->raw_name_to_body_id[raw_name] = body.body_id;
    }
  }

  // Revision-stable logical mapping for both retained native model geometry
  // and snapshot-added scene/runtime geometry. Public body IDs never encode
  // generated link or backend geometry names.
  prepared->raw_to_body_map = std::move(builtin_raw_to_body_id);
  for (const auto& [raw_name, body_id] : prepared->raw_name_to_body_id) {
    if (!prepared->raw_to_body_map.emplace(raw_name, body_id).second) {
      return "snapshot-added geometry aliases retained native geometry: " +
             raw_name;
    }
  }

  std::map<std::string, std::size_t> mapped_index_by_name;
  for (std::size_t i = 0; i < prepared->collision_model.geometryObjects.size();
       ++i) {
    const auto& name = prepared->collision_model.geometryObjects[i].name;
    if (prepared->raw_to_body_map.count(name) > 0) {
      mapped_index_by_name[name] = i;
    }
  }
  std::set<std::pair<std::size_t, std::size_t>> active_pair_indices;
  for (const auto& pair : prepared->collision_model.collisionPairs) {
    const auto first = std::min(pair.first, pair.second);
    const auto second = std::max(pair.first, pair.second);
    active_pair_indices.insert({first, second});
  }
  for (auto it_a = mapped_index_by_name.begin();
       it_a != mapped_index_by_name.end(); ++it_a) {
    auto body_a = prepared->raw_to_body_map.find(it_a->first);
    if (body_a == prepared->raw_to_body_map.end()) {
      continue;
    }
    auto it_b = it_a;
    ++it_b;
    for (; it_b != mapped_index_by_name.end(); ++it_b) {
      auto body_b = prepared->raw_to_body_map.find(it_b->first);
      if (body_b == prepared->raw_to_body_map.end()) {
        continue;
      }
      if (body_a->second == body_b->second) {
        // Geometry elements belonging to one logical collision body are a
        // compound shape, not a policy-visible self-collision pair.
        continue;
      }
      const bool a_motion_relevant = motion_relevant_by_body[body_a->second];
      const bool b_motion_relevant = motion_relevant_by_body[body_b->second];
      if (!a_motion_relevant && !b_motion_relevant) {
        // Neither body is the group's own: the owning component's rules and
        // checks govern this pair (OD-359).
        continue;
      }

      const auto logical_a = body_by_id.find(body_a->second);
      const auto logical_b = body_by_id.find(body_b->second);
      if (logical_a == body_by_id.end() || logical_b == body_by_id.end()) {
        return "native collision geometry maps to an unknown logical body";
      }
      const bool a_component_body =
          logical_a->second->owner_kind ==
          core::CollisionOwnerKind::kComponentModelBody;
      const bool b_component_body =
          logical_b->second->owner_kind ==
          core::CollisionOwnerKind::kComponentModelBody;
      if (a_component_body && b_component_body &&
          active_component_body_pairs.count(
              canonical_pair(body_a->second, body_b->second)) == 0) {
        continue;
      }
      const auto first = std::min(it_a->second, it_b->second);
      const auto second = std::max(it_a->second, it_b->second);
      if (active_pair_indices.find({first, second}) ==
          active_pair_indices.end()) {
        if (active_pair_indices.size() >=
            capability_.runtime_query_max_collision_pairs) {
          return "runtime collision-pair count exceeds qualified bound";
        }
        active_pair_indices.insert({first, second});
        prepared->collision_model.addCollisionPair(
            pinocchio::CollisionPair(first, second));
      }
    }
  }

  const auto pair_count = prepared->collision_model.collisionPairs.size();
  if (pair_count > capability_.runtime_query_max_collision_pairs) {
    return "runtime collision-pair count exceeds qualified bound";
  }
  prepared->runtime_pair_bindings.resize(pair_count);
  for (std::size_t i = 0; i < pair_count; ++i) {
    const auto& pair = prepared->collision_model.collisionPairs[i];
    if (pair.first >= prepared->collision_model.geometryObjects.size() ||
        pair.second >= prepared->collision_model.geometryObjects.size()) {
      continue;
    }
    const auto& raw_a =
        prepared->collision_model.geometryObjects[pair.first].name;
    const auto& raw_b =
        prepared->collision_model.geometryObjects[pair.second].name;
    const auto body_a = prepared->raw_to_body_map.find(raw_a);
    const auto body_b = prepared->raw_to_body_map.find(raw_b);
    if (body_a == prepared->raw_to_body_map.end() ||
        body_b == prepared->raw_to_body_map.end()) {
      continue;
    }
    auto& binding = prepared->runtime_pair_bindings[i];
    binding.mapped = true;
    binding.pair = {body_a->second, body_b->second};
    if (binding.pair.body_b < binding.pair.body_a) {
      std::swap(binding.pair.body_a, binding.pair.body_b);
      binding.swapped = true;
    }
  }

  if (occupancy_map_body != nullptr) {
    prepared->has_occupancy_map = true;
    // The map's octree is in its body's frame: the builder keeps the
    // geometry's local pose the identity, as the planner projects it.
    prepared->occupancy_map_placement =
        coal_transform(model_from_world * pose_to_se3(occupancy_map_body->pose));
    const auto& objects = prepared->collision_model.geometryObjects;
    for (std::size_t geometry = 0; geometry < objects.size(); ++geometry) {
      const auto body = prepared->raw_to_body_map.find(objects[geometry].name);
      if (body == prepared->raw_to_body_map.end() ||
          !motion_relevant_by_body[body->second]) {
        continue;
      }
      if (pair_count + prepared->occupancy_map_pairs.size() >=
          capability_.runtime_query_max_collision_pairs) {
        return "runtime collision-pair count exceeds qualified bound";
      }
      PreparedScene::OccupancyMapPair entry;
      entry.geometry = geometry;
      entry.pair = {body->second, occupancy_map_body->body_id};
      if (entry.pair.body_b < entry.pair.body_a) {
        std::swap(entry.pair.body_a, entry.pair.body_b);
        entry.swapped = true;
      }
      entry.first_of_logical_pair =
          std::none_of(prepared->occupancy_map_pairs.begin(), prepared->occupancy_map_pairs.end(),
                       [&](const auto& prior) { return prior.pair == entry.pair; });
      entry.shape = geometry < shared_model_->base_occupancy_map_shapes.size()
                        ? shared_model_->base_occupancy_map_shapes[geometry]
                        : occupancy_map_pair_shape(objects[geometry].geometry,
                                                   shared_model_->occupancy_map_pair_geometry);
      prepared->occupancy_map_pairs.push_back(std::move(entry));
    }
  }

  // Publish immutable preparation with monotonic revision ownership. Parallel
  // cold misses may build equivalent candidates, but only one becomes the
  // shared value. Publication itself is lock-free; mesh-resource reuse remains
  // serialized only inside this NRT cache domain.
  std::shared_ptr<const PreparedScene> selected = prepared;
  auto observed = scene_cache_->latest.load(std::memory_order_acquire);
  for (;;) {
    if (snapshot_matches(observed)) {
      selected = std::move(observed);
      break;
    }
    if (observed &&
        observed->publisher_id == snapshot.publisher_id &&
        observed->revision.revision_id == snapshot.revision.revision_id &&
        observed->revision.content_hash != snapshot.revision.content_hash) {
      return "collision snapshot revision reused with different content hash";
    }
    if (observed &&
        observed->publisher_id == snapshot.publisher_id &&
        observed->revision.revision_id > snapshot.revision.revision_id) {
      // An older in-flight validation may finish after a newer publication.
      // Use its prepared value locally without regressing the shared cache.
      break;
    }
    if (scene_cache_->latest.compare_exchange_weak(
            observed, prepared, std::memory_order_release,
            std::memory_order_acquire)) {
      scene_cache_->build_count.fetch_add(1, std::memory_order_relaxed);
      break;
    }
  }

  bind_prepared_scene(std::move(selected));
  return std::nullopt;
}

}  // namespace manyforge::collision
