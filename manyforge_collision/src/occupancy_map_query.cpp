#include <manyforge_collision/occupancy_map_query.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace manyforge::collision::detail {
namespace {

/// Every collision functor's octree operand between queries: Coal binds a
/// functor to its operands' node types when it is built, so one tree of the
/// right type stands in until a query retargets it to the map it reads.
const coal::OcTree& placeholder_map() {
  static const coal::OcTree tree(0.1);
  return tree;
}

}  // namespace

/// Coal's collision functor with its map operand retargeted per query.
class OccupancyMapQueries::Collide final : public coal::ComputeCollision {
 public:
  explicit Collide(const coal::CollisionGeometry* shape)
      : coal::ComputeCollision(shape, &placeholder_map()) {}

  std::size_t run(const coal::Transform3s& shape_pose, const coal::OcTree& map,
                  const coal::Transform3s& map_pose, const coal::CollisionRequest& request,
                  coal::CollisionResult& result) const {
    o2 = &map;
    const auto contacts = (*this)(shape_pose, map_pose, request, result);
    o2 = &placeholder_map();
    return contacts;
  }
};

/// Coal's distance functor of one geometry against the one leaf box. The
/// per-pair instances only resolve the geometry's distance function; the one
/// shared instance takes a pair's operand and function before each use and
/// keeps the only warmed solver (its EPA storage sized once, so a
/// penetration never allocates).
class OccupancyMapQueries::LeafDistance final : public coal::ComputeDistance {
 public:
  LeafDistance(const coal::CollisionGeometry* shape, const coal::Box* leaf)
      : coal::ComputeDistance(shape, leaf) {}

  void warm(const coal::DistanceRequest& request) {
    solver.epa.reset(request.epa_max_iterations, request.epa_tolerance);
  }

  void take(const LeafDistance& pair) noexcept {
    o1 = pair.o1;
    func = pair.func;
    swap_geoms = pair.swap_geoms;
  }
};

struct OccupancyMapQueries::Pair {
  std::shared_ptr<const coal::CollisionGeometry> shape;
  std::unique_ptr<Collide> collide;
  std::unique_ptr<LeafDistance> distance;
  coal::CollisionRequest request{coal::NO_REQUEST, 1};
  coal::CollisionResult result;
};

OccupancyMapQueries::OccupancyMapQueries() {
  distance_request_.enable_signed_distance = true;
  distance_request_.enable_nearest_points = true;
}

OccupancyMapQueries::~OccupancyMapQueries() = default;

void OccupancyMapQueries::bind(
    const std::span<const std::shared_ptr<const coal::CollisionGeometry>> shapes) {
  if (shapes.empty()) {
    pairs_.clear();
    return;
  }
  // The first scene with a map: the leaf box, the leaf storage and the
  // warmed solver, kept for every later scene of this context. A context
  // whose scenes never have a map allocates none of it.
  if (!leaf_) {
    leaf_ = std::make_unique<coal::Box>(1.0, 1.0, 1.0);
    leaves_.reserve(kOccupancyMapLeafCap);
  }
  std::vector<Pair> pairs;
  pairs.reserve(shapes.size());
  for (const auto& shape : shapes) {
    Pair pair;
    pair.shape = shape;
    pair.collide = std::make_unique<Collide>(shape.get());
    pair.distance = std::make_unique<LeafDistance>(shape.get(), leaf_.get());
    // One contact's storage: Coal's clear() keeps the capacity.
    pair.result.addContact(coal::Contact());
    pair.result.clear();
    pairs.push_back(std::move(pair));
  }
  if (!leaf_distance_) {
    leaf_distance_ = std::make_unique<LeafDistance>(pairs.front().shape.get(), leaf_.get());
    leaf_distance_->warm(distance_request_);
  }
  pairs_ = std::move(pairs);
}

void OccupancyMapQueries::clear() noexcept { pairs_.clear(); }

std::size_t OccupancyMapQueries::size() const noexcept { return pairs_.size(); }

void OccupancyMapQueries::set_security_margin(const std::size_t index,
                                              const double margin_m) noexcept {
  pairs_[index].request.security_margin = margin_m;
}

double OccupancyMapQueries::security_margin(const std::size_t index) const noexcept {
  return pairs_[index].request.security_margin;
}

void OccupancyMapQueries::clear_results() noexcept {
  for (auto& pair : pairs_) pair.result.clear();
}

bool OccupancyMapQueries::collide(const std::size_t index, const coal::Transform3s& shape_pose,
                                  const coal::OcTree& map, const coal::Transform3s& map_pose) {
  auto& pair = pairs_[index];
  pair.result.clear();
  return pair.collide->run(shape_pose, map, map_pose, pair.request, pair.result) > 0U;
}

bool OccupancyMapQueries::in_collision(const std::size_t index) const noexcept {
  return pairs_[index].result.isCollision();
}

OccupancyMapDepth OccupancyMapQueries::depth(const std::size_t index,
                                             const coal::Transform3s& shape_pose,
                                             const coal::OcTree& map,
                                             const coal::Transform3s& map_pose,
                                             const double reach_m) {
  const auto& pair = pairs_[index];
  // The geometry's bound in the map frame, and that bound grown by the reach.
  const coal::Transform3s map_from_shape = map_pose.inverseTimes(shape_pose);
  const coal::AABB& local = pair.shape->aabb_local;
  const coal::Vec3s centre = map_from_shape.transform(local.center());
  const coal::Vec3s half =
      map_from_shape.getRotation().cwiseAbs() * ((local.max_ - local.min_) * 0.5);
  const coal::AABB bound(centre - half, centre + half);
  const coal::Vec3s grow = coal::Vec3s::Constant(std::max(0.0, reach_m));
  const coal::AABB query(bound.min_ - grow, bound.max_ + grow);

  // Every occupied leaf meeting the grown bound, each at its own size.
  leaves_.clear();
  std::size_t top = 0;
  if (const auto* root = map.getRoot()) {
    stack_[top++] = Node{root, map.getRootBV()};
  }
  while (top > 0U) {
    const Node entry = stack_[--top];
    if (!entry.bound.overlap(query) || !map.isNodeOccupied(entry.node)) {
      continue;
    }
    if (!map.nodeHasChildren(entry.node)) {
      if (leaves_.size() == kOccupancyMapLeafCap) {
        return {OccupancyMapDepthStatus::kLeafCapReached};
      }
      leaves_.push_back(entry.bound);
      continue;
    }
    for (unsigned child = 0; child < 8U; ++child) {
      if (!map.nodeChildExists(entry.node, child)) {
        continue;
      }
      Node next;
      next.node = map.getNodeChild(entry.node, child);
      coal::computeChildBV(entry.bound, child, next.bound);
      stack_[top++] = next;
    }
  }
  if (leaves_.empty()) {
    return {};
  }

  // The geometry's signed distance to each leaf box, reduced to the minimum.
  OccupancyMapDepth out;
  out.status = OccupancyMapDepthStatus::kOk;
  out.distance_m = std::numeric_limits<double>::infinity();
  leaf_distance_->take(*pair.distance);
  for (const auto& leaf : leaves_) {
    // Only a positive minimum prunes, and only a leaf provably farther.
    if (out.distance_m > 0.0 && leaf.distance(bound) >= out.distance_m) {
      continue;
    }
    leaf_->halfSide = (leaf.max_ - leaf.min_) * 0.5;
    leaf_->computeLocalAABB();
    const coal::Transform3s leaf_pose(map_pose.getRotation(), map_pose.transform(leaf.center()));
    // A fixed start, as for every policy-visible distance (no warm start).
    distance_request_.cached_gjk_guess = coal::Vec3s(1.0, 0.0, 0.0);
    distance_request_.cached_support_func_guess = coal::support_func_guess_t::Zero();
    distance_result_.clear();
    const double distance =
        (*leaf_distance_)(shape_pose, leaf_pose, distance_request_, distance_result_);
    if (!std::isfinite(distance)) {
      return {OccupancyMapDepthStatus::kNotFinite};
    }
    if (distance < out.distance_m) {
      out.distance_m = distance;
      const double norm = distance_result_.normal.norm();
      out.normal_geometry_to_map = std::isfinite(norm) && norm >= 0.5
                                       ? coal::Vec3s(distance_result_.normal / norm)
                                       : coal::Vec3s::Zero();
    }
  }
  // A minimum beyond the reach is no measurement: a leaf outside the grown
  // bound may be nearer.
  if (out.distance_m > reach_m) {
    return {};
  }
  return out;
}

}  // namespace manyforge::collision::detail
