// The occupancy map in the collision engine (OD-649): one world body whose
// geometry each query binds from the world's map source. A map update is no
// new world revision: the runtime tick reads the newest map without
// rebuilding or rebinding its scene and without allocating; a validation pass
// checks the revision it pinned. The map collides with the robot's links and
// carried objects like any other object, under the same clearance margins;
// its depth is the deepest over every occupied leaf; a mesh is its surface;
// an empty or far map changes nothing.

#include <execinfo.h>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <octomap/OcTree.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <dlfcn.h>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <latch>
#include <fstream>
#include <memory>
#include <numbers>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <coal/octree.h>
#include <manyforge_collision/manyforge_collision_engine.hpp>
#include <manyforge_collision/scene_asset_root.hpp>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/collision/collision_world_snapshot_builder.hpp>
#include <manyforge_core/types/collision.hpp>
#include <manyforge_core/types/collision_world_snapshot.hpp>
#include <manyforge_occupancy_map/occupancy_map.hpp>
#include <pinocchio/algorithm/frames.hpp>
#include <pinocchio/algorithm/geometry.hpp>
#include <pinocchio/parsers/urdf.hpp>

// Every allocation on the measuring thread, through any path (operator new,
// malloc, Eigen's and Coal's aligned allocations): glibc's allocator behind
// counting entry points. Sanitizers own the allocator; there the allocation
// tests skip.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define MANYFORGE_OCCUPANCY_COUNTS_ALLOCATIONS 0
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || \
    __has_feature(memory_sanitizer)
#define MANYFORGE_OCCUPANCY_COUNTS_ALLOCATIONS 0
#endif
#endif
#ifndef MANYFORGE_OCCUPANCY_COUNTS_ALLOCATIONS
#define MANYFORGE_OCCUPANCY_COUNTS_ALLOCATIONS 1
#endif

namespace {
thread_local bool counting_allocations = false;
thread_local std::size_t counted_allocations = 0U;
// Of those, the allocations made on behalf of Coal (a Coal frame on the
// allocation's own call stack). See kCoalAllocationCap.
thread_local std::size_t counted_coal_allocations = 0U;
// Opt-in diagnosis (MANYFORGE_ALLOC_TRACE=1): the first 40 counted
// allocations print their size and a raw backtrace to stderr. The tracer's own
// allocations are neither counted nor traced.
thread_local bool tracing_allocation = false;
// True when any frame of the stack is Coal's: a function in namespace coal or
// an address inside libcoal.
inline bool stack_is_in_coal() noexcept {
  void* frames[64];
  const int depth = ::backtrace(frames, 64);
  for (int i = 0; i < depth; ++i) {
    Dl_info info{};
    if (::dladdr(frames[i], &info) == 0) continue;
    if (info.dli_sname != nullptr && std::strstr(info.dli_sname, "4coal") != nullptr) return true;
    if (info.dli_fname != nullptr && std::strstr(info.dli_fname, "libcoal") != nullptr) return true;
  }
  return false;
}
inline void note_allocation(std::size_t size) noexcept {
  if (!counting_allocations || tracing_allocation) return;
  ++counted_allocations;
  tracing_allocation = true;  // backtrace and dladdr may allocate: not counted
  if (stack_is_in_coal()) ++counted_coal_allocations;
  tracing_allocation = false;
  static const bool trace = [] {
    const char* value = std::getenv("MANYFORGE_ALLOC_TRACE");
    return value != nullptr && value[0] == '1';
  }();
  if (!trace || counted_allocations > 40U) return;
  tracing_allocation = true;
  char line[64];
  const int length = std::snprintf(line, sizeof line, "== allocation %zu: %zu bytes\n",
                                   counted_allocations, size);
  if (length > 0) (void)!::write(2, line, static_cast<std::size_t>(length));
  void* frames[48];
  ::backtrace_symbols_fd(frames, ::backtrace(frames, 48), 2);
  tracing_allocation = false;
}
}  // namespace

#if MANYFORGE_OCCUPANCY_COUNTS_ALLOCATIONS
extern "C" {
void* __libc_malloc(std::size_t);
void* __libc_calloc(std::size_t, std::size_t);
void* __libc_realloc(void*, std::size_t);
void* __libc_memalign(std::size_t, std::size_t);
void __libc_free(void*);

void* malloc(std::size_t size) noexcept {
  note_allocation(size);
  return __libc_malloc(size);
}
void* calloc(std::size_t count, std::size_t size) noexcept {
  note_allocation(count * size);
  return __libc_calloc(count, size);
}
void* realloc(void* memory, std::size_t size) noexcept {
  note_allocation(size);
  return __libc_realloc(memory, size);
}
void free(void* memory) noexcept { __libc_free(memory); }
void* aligned_alloc(std::size_t alignment, std::size_t size) noexcept {
  note_allocation(size);
  return __libc_memalign(alignment, size);
}
void* memalign(std::size_t alignment, std::size_t size) noexcept {
  note_allocation(size);
  return __libc_memalign(alignment, size);
}
int posix_memalign(void** out, std::size_t alignment, std::size_t size) noexcept {
  note_allocation(size);
  void* memory = __libc_memalign(alignment, size);
  if (memory == nullptr) return ENOMEM;
  *out = memory;
  return 0;
}
}  // extern "C"
#endif

namespace {

namespace core = manyforge::core;
namespace collision = manyforge::collision;
namespace occupancy = manyforge::occupancy_map;
using collision::ManyForgeCollisionEngine;

// KNOWN LIMITATION (OD-666): on Coal 3.0.3 the collision tick allocates inside
// Coal, from two sources ManyForge cannot remove without patching Coal:
//  (1) Release-build asserts construct an exception object on every call
//      without throwing (fixed upstream in Coal's fwd.hh / assert macro in
//      April 2025, not in any release yet);
//  (2) box-against-mesh queries rebuild a bounding volume in a heap
//      std::vector on every call (not fixed upstream).
// The tests therefore assert that ManyForge's own code allocates nothing
// (allocations with no Coal frame on their stack: exactly zero) and bound
// Coal's own count by kCoalAllocationCap, so a new Coal allocation source
// still fails. Tighten to zero, and delete the Coal accounting, when a Coal
// release includes the fixes (OD-666; OPEN_ITEMS).
constexpr std::size_t kCoalAllocationCap = 512U;  // about 2x the largest count measured on Thor (252)

// These tests check results and allocations, never speed: the allocation
// counter walks and names a call stack per allocation inside the query, which
// takes tens of milliseconds on a slow machine.
constexpr std::int64_t kQueryBudgetNs = 10'000'000'000;

struct TickAllocations {
  std::size_t own = 0U;   // not attributable to Coal
  std::size_t coal = 0U;  // inside Coal frames
};

template <typename Call>
TickAllocations MeasureAllocations(Call&& call) {
  static const bool warmed = [] {  // the first backtrace loads libgcc (allocates)
    void* frame[2];
    ::backtrace(frame, 2);
    Dl_info info{};
    ::dladdr(reinterpret_cast<void*>(&::backtrace), &info);
    return true;
  }();
  (void)warmed;
  struct Measurement {
    Measurement() {
      counted_allocations = 0U;
      counted_coal_allocations = 0U;
      counting_allocations = true;
    }
    ~Measurement() { counting_allocations = false; }
  } measurement;
  call();
  counting_allocations = false;
  return {counted_allocations - counted_coal_allocations, counted_coal_allocations};
}

// ManyForge's own allocations in the call: asserted zero (see above).
template <typename Call>
std::size_t AllocationsDuring(Call&& call) {
  const TickAllocations counts = MeasureAllocations(std::forward<Call>(call));
  if (counts.coal != 0U) {
    std::fprintf(stderr, "[coal-allocations] %zu inside Coal, %zu own\n", counts.coal, counts.own);
  }
  EXPECT_LE(counts.coal, kCoalAllocationCap)
      << "Coal allocates more than its two known sources (OD-666)";
  return counts.own;
}

#define SKIP_WITHOUT_ALLOCATION_COUNTS()                                   \
  if (!MANYFORGE_OCCUPANCY_COUNTS_ALLOCATIONS) {                           \
    GTEST_SKIP() << "allocation counts need glibc's allocator (no sanitizer)"; \
  }

const core::ControllableComponentId kMapId("cell");

const core::CollisionBodyId& map_body() {
  static const auto id = core::make_occupancy_collision_body_id(kMapId);
  return id;
}

bool touches_map(const core::CollisionPairId& pair) {
  return pair.body_a == map_body() || pair.body_b == map_body();
}

bool tick_touches_map(const core::RuntimeCollisionQueryResultView& tick) {
  return std::any_of(tick.collision_pairs.begin(), tick.collision_pairs.end(),
                     [](const auto& observation) {
                       return observation.pair != nullptr && touches_map(*observation.pair);
                     });
}

/// A fixture map source: the newest map, as a producer publishes it. Its
/// pins hold their tree by a shared owner (a producer's own hold, as the map
/// core's CollisionPin is the host's), so a pin outlives a newer publication.
class MapSource final : public core::IOccupancyMapSource {
 public:
  [[nodiscard]] core::OccupancyMapPin Read() const noexcept override {
    return core::OccupancyMapPin::Held(revision_, tree_.get(), SharedTree{tree_});
  }
  void publish(std::shared_ptr<const coal::OcTree> collision) {
    ++revision_;
    tree_ = std::move(collision);
  }

 private:
  struct SharedTree {
    std::shared_ptr<const coal::OcTree> tree;
    [[nodiscard]] SharedTree Share() const noexcept { return {tree}; }
  };
  std::uint64_t revision_ = 0;
  std::shared_ptr<const coal::OcTree> tree_;
};

/// The real map core's newest snapshot as a collision source: the same
/// reads the host's source runs over the map component's gated control
/// (manyforge_roboplan OccupancyMapCollisionSourceOwner), here over the core map
/// itself, which this package does not depend on. The returned pin carries
/// the revision's CollisionPin: the snapshot's `collision` owns nothing.
class CoreMapSource final : public core::IOccupancyMapSource {
 public:
  explicit CoreMapSource(std::shared_ptr<const occupancy::Map> map) : map_(std::move(map)) {}
  [[nodiscard]] core::OccupancyMapPin Read() const noexcept override {
    const auto snapshot = map_->Read();
    auto collision = occupancy::PinCollision(snapshot);
    const coal::OcTree* const tree = collision.get();
    return core::OccupancyMapPin::Held(snapshot->revision, tree, std::move(collision));
  }

 private:
  std::shared_ptr<const occupancy::Map> map_;
};

/// The real map (core r5).
struct RealMap {
  std::shared_ptr<occupancy::Map> map;
  core::OccupancyMapSourcePtr source;
  std::optional<occupancy::Updater> updater;
  std::int64_t stamp_ns = 1'000'000'000;
  /// Bumped and notified by the core's release signal (Config::on_release):
  /// the last pin of a revision was dropped, so its slot may be reused.
  std::shared_ptr<std::atomic<std::uint32_t>> releases =
      std::make_shared<std::atomic<std::uint32_t>>(0U);
  /// Run inside the core's release signal, on the releasing thread, when
  /// set (set only while no pin is released).
  std::shared_ptr<std::function<void()>> on_release_probe =
      std::make_shared<std::function<void()>>();

  explicit RealMap(const double resolution_m, const std::size_t max_snapshots = 4U) {
    occupancy::Config config;
    config.frame = "world";
    config.resolution_m = resolution_m;
    config.min_m = {-1.0, -1.0, -1.0};
    config.max_m = {1.0, 1.0, 1.0};
    config.max_nodes = 1U << 20U;
    config.max_snapshots = max_snapshots;
    config.on_release = [releases = releases, probe = on_release_probe] {
      if (*probe) (*probe)();
      releases->fetch_add(1U);
      releases->notify_all();
    };
    auto created = occupancy::Map::Create(config);
    if (!std::holds_alternative<std::unique_ptr<occupancy::Map>>(created)) {
      throw std::runtime_error("occupancy map refused its configuration");
    }
    map = std::move(std::get<std::unique_ptr<occupancy::Map>>(created));
    source = std::make_shared<const CoreMapSource>(map);
    updater.emplace(*map, occupancy::SensorConfig{5.0});
  }

  /// One cloud: the points occupy their voxels; published at once.
  occupancy::Error insert(const std::vector<occupancy::Point>& points) {
    stamp_ns += 1'000'000;
    const auto inserted = updater->Insert({0.0, 0.0, 0.9}, points, {}, stamp_ns);
    if (inserted != occupancy::Error::kNone) return inserted;
    return map->PublishDue(stamp_ns);
  }

  /// One cloud, published as soon as a slot is released: a refusal for
  /// capacity sleeps until the core's next release signal (no polling).
  occupancy::Error insert_when_released(const std::vector<occupancy::Point>& points) {
    for (;;) {
      const auto seen = releases->load();
      const auto inserted = insert(points);
      if (inserted != occupancy::Error::kCapacityExceeded) return inserted;
      releases->wait(seen);
    }
  }

  occupancy::Error clear() {
    stamp_ns += 1'000'000;
    return map->Clear(stamp_ns);
  }
};

/// Points 2.5 mm apart filling a box of half-size `half` around `centre`.
std::vector<occupancy::Point> cloud_box(const Eigen::Vector3d& centre, const Eigen::Vector3d& half) {
  std::vector<occupancy::Point> points;
  for (double x = -half.x(); x <= half.x() + 1e-12; x += 0.0025)
    for (double y = -half.y(); y <= half.y() + 1e-12; y += 0.0025)
      for (double z = -half.z(); z <= half.z() + 1e-12; z += 0.0025)
        points.push_back({centre.x() + x, centre.y() + y, centre.z() + z});
  return points;
}

core::CollisionWorldBody occupancy_body(const core::Pose3DTO& pose = {},
                                        const std::string& frame = "world") {
  core::CollisionWorldBody body;
  body.body_id = map_body();
  body.owner_kind = core::CollisionOwnerKind::kOccupancyMap;
  body.frame_id = frame;
  body.pose = pose;
  core::CollisionGeometryDescriptor geometry;
  geometry.body_id = body.body_id;
  geometry.owner_kind = body.owner_kind;
  geometry.geometry_kind = core::CollisionGeometryKind::kOcTree;
  body.geometries.push_back(std::move(geometry));
  return body;
}

// ---------------------------------------------------------------------------
// A rig of exact geometry: a plate on a prismatic z joint (link "arm_link",
// a 10 x 10 x 2 cm box), a closed 6 cm mesh shell on a fixed child link 25 cm
// along -x, and two carried objects: a tool of two 4 x 4 x 2 cm boxes at
// x = 0.2 and 0.3, and a closed 6 cm mesh shell at y = 0.25.
// ---------------------------------------------------------------------------

constexpr double kVoxel = 0.005;

coal::Vec3s voxel(const int i, const int j, const int k) {
  return {(i + 0.5) * kVoxel, (j + 0.5) * kVoxel, (k + 0.5) * kVoxel};
}

/// One hit per point's voxel (in the map frame); OctoMap prunes equal siblings.
std::shared_ptr<const coal::OcTree> tree_of(const std::vector<coal::Vec3s>& points,
                                            const double resolution = kVoxel) {
  auto tree = std::make_shared<octomap::OcTree>(resolution);
  for (const auto& point : points) {
    tree->updateNode(octomap::point3d(static_cast<float>(point[0]), static_cast<float>(point[1]),
                                      static_cast<float>(point[2])),
                     true);
  }
  tree->updateInnerOccupancy();
  auto map = std::make_shared<coal::OcTree>(std::shared_ptr<const octomap::OcTree>(tree));
  map->computeLocalAABB();
  return map;
}

std::string shell_obj(const double half) {
  std::ostringstream out;
  out.precision(17);
  for (int corner = 0; corner < 8; ++corner) {
    out << "v " << (corner & 1 ? half : -half) << ' ' << (corner & 2 ? half : -half) << ' '
        << (corner & 4 ? half : -half) << '\n';
  }
  for (const auto& face : std::vector<std::array<int, 3>>{
           {0, 2, 1}, {1, 2, 3}, {4, 5, 6}, {5, 7, 6}, {0, 1, 4}, {1, 5, 4},
           {2, 6, 3}, {3, 6, 7}, {0, 4, 2}, {2, 4, 6}, {1, 3, 5}, {3, 7, 5}}) {
    out << "f " << face[0] + 1 << ' ' << face[1] + 1 << ' ' << face[2] + 1 << '\n';
  }
  return out.str();
}

class Rig {
 public:
  Rig() {
    auto pattern = (std::filesystem::temp_directory_path() / "occupancy-rig-XXXXXX").string();
    if (::mkdtemp(pattern.data()) == nullptr) throw std::runtime_error("no temp dir");
    root_ = pattern;
    std::ofstream(root_ / "shell.obj") << shell_obj(0.03);
    std::ofstream(root_ / "robot.urdf") << R"(<robot name="robot"><link name="base"/>
      <link name="arm_link"><collision><geometry><box size="0.1 0.1 0.02"/></geometry></collision></link>
      <link name="shell_link"><collision><geometry><mesh filename=")"
                                        << (root_ / "shell.obj").string() << R"("/></geometry></collision></link>
      <joint name="joint" type="prismatic"><parent link="base"/><child link="arm_link"/>
      <axis xyz="0 0 1"/><limit lower="-1" upper="1" effort="1" velocity="1"/></joint>
      <joint name="shell_mount" type="fixed"><parent link="arm_link"/><child link="shell_link"/>
      <origin xyz="-0.25 0 0"/></joint></robot>)";
    std::ofstream(root_ / "robot.srdf")
        << R"(<robot name="robot"><group name="arm"><joint name="joint"/></group>
             <disable_collisions link1="arm_link" link2="shell_link" reason="Adjacent"/></robot>)";
    std::filesystem::create_directories(root_ / "content");
    const auto bytes = shell_obj(0.03);
    shell_digest_ = manyforge::content_identity::sha256_digest(bytes);
    const auto path = root_ / "content" / collision::scene_mesh_store_path(shell_digest_);
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << bytes;
    exact_ = load(ManyForgeCollisionEngine::OccupancyMapPairGeometry::kExact);
    hulls_ = load(ManyForgeCollisionEngine::OccupancyMapPairGeometry::kConvexHull);
    cache_ = ManyForgeCollisionEngine::make_shared_scene_cache(exact_);
  }
  ~Rig() { std::filesystem::remove_all(root_); }
  Rig(const Rig&) = delete;
  Rig& operator=(const Rig&) = delete;

  /// A world with the map body at `map_pose`, reading `source`. The tool's
  /// second box turned by `tool_yaw_rad` about z; the robot's base at
  /// `base_in_cell` in the cell (world) frame.
  [[nodiscard]] core::CollisionWorldSnapshot world(core::OccupancyMapSourcePtr source,
                                                   const core::Pose3DTO& map_pose = {},
                                                   const std::uint64_t revision = 1U,
                                                   const double tool_yaw_rad = 0.0,
                                                   const core::Pose3DTO& base_in_cell = {}) const {
    const std::vector<collision::RetainedComponentCollisionBodyProjectionInput> bodies{
        {core::ControllableComponentId("robot"), core::ModelInstanceId("robot"),
         core::ModelRevision("r1"), core::CollisionBodyRoleId("arm_link"), 0, "arm_link"},
        {core::ControllableComponentId("robot"), core::ModelInstanceId("robot"),
         core::ModelRevision("r1"), core::CollisionBodyRoleId("shell_link"), 0, "shell_link"}};
    const std::vector<collision::RetainedComponentModelFrameProjectionInput> frames{
        {core::ControllableComponentId("robot"), core::ModelInstanceId("robot"),
         core::ModelRevision("r1"), core::FrameRoleId("base"), "base"}};
    const auto projection =
        ManyForgeCollisionEngine::project_retained_component_collision(exact_, "base", bodies, frames);
    if (!projection.ok()) throw std::runtime_error("rig projection failed");
    core::CollisionWorldSnapshot out;
    out.publisher_id = "occupancy-rig";
    out.revision.revision_id = revision;
    out.revision.content_hash = "sha256:occupancy-rig-" + std::to_string(revision);
    out.all_bodies_have_geometry = true;
    out.bodies = projection.value().component_bodies;
    out.component_model_frames = projection.value().component_model_frames;
    for (auto& frame : out.component_model_frames) frame.world_pose = base_in_cell;
    const auto carried = [&](const std::string& id) {
      core::CollisionWorldBody body;
      body.body_id = id;
      body.owner_kind = core::CollisionOwnerKind::kSceneResource;
      body.frame_id = "arm_link";
      body.parent_body_id = arm();
      return body;
    };
    auto tool = carried("scene/tool/shape/0");
    for (const double x : {0.2, 0.3}) {
      core::CollisionGeometryDescriptor box;
      box.body_id = tool.body_id;
      box.owner_kind = tool.owner_kind;
      box.geometry_kind = core::CollisionGeometryKind::kBox;
      box.local_pose.position_m = {x, 0.0, 0.0};
      if (x > 0.25) {
        box.local_pose.orientation = {0.0, 0.0, std::sin(tool_yaw_rad / 2.0),
                                      std::cos(tool_yaw_rad / 2.0)};
      }
      box.box_dimensions_m = core::Vector3DTO{0.04, 0.04, 0.02};
      tool.geometries.push_back(box);
    }
    auto shell = carried("scene/shell/shape/0");
    core::CollisionGeometryDescriptor mesh;
    mesh.body_id = shell.body_id;
    mesh.owner_kind = shell.owner_kind;
    mesh.geometry_kind = core::CollisionGeometryKind::kTriangleMesh;
    mesh.local_pose.position_m = {0.0, 0.25, 0.0};
    mesh.source_uri = "shell.obj";
    mesh.source_hash = shell_digest_;
    mesh.mesh_scale = core::Vector3DTO{1.0, 1.0, 1.0};
    shell.geometries.push_back(mesh);
    out.bodies.push_back(std::move(tool));
    out.bodies.push_back(std::move(shell));
    if (source) out.bodies.push_back(occupancy_body(map_pose));
    std::sort(out.bodies.begin(), out.bodies.end(),
              [](const auto& lhs, const auto& rhs) { return lhs.body_id < rhs.body_id; });
    out.body_count = static_cast<std::int64_t>(out.bodies.size());
    out.geometry_count = 0;
    for (const auto& body : out.bodies) {
      out.geometry_count += static_cast<std::int64_t>(body.geometries.size());
    }
    out.component_model_body_count = 2;
    out.scene_resource_count = 2;
    out.occupancy_map_count = source ? 1 : 0;
    out.contains_mesh_geometry = true;
    out.occupancy_map_source = std::move(source);
    return out;
  }

  [[nodiscard]] std::unique_ptr<ManyForgeCollisionEngine> engine(bool hulls = false) const {
    auto engine = hulls ? std::make_unique<ManyForgeCollisionEngine>(
                              hulls_, ManyForgeCollisionEngine::make_shared_scene_cache(hulls_))
                        : std::make_unique<ManyForgeCollisionEngine>(exact_, cache_);
    if (engine->prepare_runtime_query(kJoints) != core::RuntimeCollisionQueryPrepareStatus::kReady) {
      throw std::runtime_error("rig runtime query not prepared");
    }
    return engine;
  }

  [[nodiscard]] core::CollisionBodyId arm() const {
    return core::make_component_collision_body_id(core::ControllableComponentId("robot"),
                                                  core::ModelInstanceId("robot"),
                                                  core::CollisionBodyRoleId("arm_link"), 0);
  }
  [[nodiscard]] core::CollisionBodyId shell_link() const {
    return core::make_component_collision_body_id(core::ControllableComponentId("robot"),
                                                  core::ModelInstanceId("robot"),
                                                  core::CollisionBodyRoleId("shell_link"), 0);
  }
  [[nodiscard]] static core::CollisionPairId with_map(const core::CollisionBodyId& body) {
    core::CollisionPairId pair{body, map_body()};
    if (pair.body_b < pair.body_a) std::swap(pair.body_a, pair.body_b);
    return pair;
  }

  inline static const std::vector<std::string> kJoints{"joint"};

 private:
  ManyForgeCollisionEngine::SharedModelPtr load(
      const ManyForgeCollisionEngine::OccupancyMapPairGeometry geometry) const {
    const int fd = ::open((root_ / "content").c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) throw std::runtime_error("no content root");
    auto shared = ManyForgeCollisionEngine::load_shared_model(
        "robot", root_ / "robot.urdf", root_ / "robot.srdf", {}, "arm", fd, geometry);
    ::close(fd);
    return shared;
  }

  std::filesystem::path root_;
  std::string shell_digest_;
  ManyForgeCollisionEngine::SharedModelPtr exact_;
  ManyForgeCollisionEngine::SharedModelPtr hulls_;
  ManyForgeCollisionEngine::SharedSceneCachePtr cache_;
};

core::CollisionQuery rig_query(const core::CollisionWorldSnapshot& world, const double q) {
  core::CollisionQuery query;
  query.query_id = "occupancy-rig";
  query.collision_world_revision = world.revision;
  query.robot_state.joint_names = Rig::kJoints;
  query.robot_state.positions_rad = {q};
  return query;
}

core::CollisionResult check(ManyForgeCollisionEngine& engine,
                            const core::CollisionWorldSnapshot& world,
                            const core::CollisionQuery& query) {
  return engine.check(world, query, core::CollisionPolicySnapshot{},
                      core::CollisionCancellationToken{});
}

std::optional<double> clearance_of(const core::CollisionResult& result,
                                   const core::CollisionPairId& pair) {
  for (const auto& clearance : result.pair_clearances) {
    if (clearance.pair == pair) return clearance.signed_clearance_m;
  }
  return std::nullopt;
}

const core::RuntimeCollisionPairObservation* observation_of(
    const core::RuntimeCollisionQueryResultView& tick, const core::CollisionPairId& pair) {
  for (const auto& observation : tick.collision_pairs) {
    if (observation.pair != nullptr && *observation.pair == pair) return &observation;
  }
  return nullptr;
}

/// The plate's height where its underside is 1 mm below z = 0.
constexpr double kPressed = 0.009;

/// Leaves (world frame) under the rig at kPressed: under the plate one 1 mm
/// deep and one 6 mm deep; under the tool's boxes one 1 mm deep and one 6 mm
/// deep. `swap` exchanges which side holds the deep one.
std::vector<coal::Vec3s> shallow_and_deep(const bool swap) {
  const int plate_shallow = swap ? 4 : -4;
  const int tool_shallow = swap ? 60 : 40;
  return {voxel(plate_shallow, 0, -1), voxel(-plate_shallow, 0, 0), voxel(tool_shallow, 0, -1),
          voxel(swap ? 40 : 60, 0, 0)};
}

TEST(OccupancyRig, TheDeepestLeafOverEveryGeometryWinsInCanonicalPairOrder) {
  Rig rig;
  const auto arm_map = Rig::with_map(rig.arm());
  const auto map_tool = Rig::with_map(core::CollisionBodyId("scene/tool/shape/0"));
  ASSERT_EQ(arm_map.body_b, map_body());   // "component/..." < "occupancy/..."
  ASSERT_EQ(map_tool.body_a, map_body());  // "occupancy/..." < "scene/..."
  std::vector<core::CollisionPairId> selected{arm_map, map_tool};
  std::sort(selected.begin(), selected.end());

  // Identity and a non-identity map frame (a quarter turn about z, moved):
  // the same leaves in the world either way.
  const core::Pose3DTO turned{{0.5, -0.3, 0.1}, {0.0, 0.0, std::sqrt(0.5), std::sqrt(0.5)}};
  const coal::Transform3s turned_pose(
      Eigen::AngleAxis<double>(std::numbers::pi / 2.0, coal::Vec3s::UnitZ()).toRotationMatrix(),
      coal::Vec3s(0.5, -0.3, 0.1));
  for (const bool non_identity : {false, true}) {
    for (const bool swap : {false, true}) {
      SCOPED_TRACE(::testing::Message() << "non_identity=" << non_identity << " swap=" << swap);
      std::vector<coal::Vec3s> in_map;
      for (const auto& world_point : shallow_and_deep(swap)) {
        in_map.push_back(non_identity ? turned_pose.inverseTransform(world_point) : world_point);
      }
      auto source = std::make_shared<MapSource>();
      source->publish(tree_of(in_map));
      // Another map pose is other world content: another revision (the
      // rig's engines share one scene cache, keyed by revision).
      const auto world =
          rig.world(source, non_identity ? turned : core::Pose3DTO{}, non_identity ? 2U : 1U);
      const auto engine = rig.engine();

      // Validation: the pair's evidence is its deepest leaf over both boxes.
      auto query = rig_query(world, kPressed);
      query.distance_request_mode = core::CollisionDistanceRequestMode::kSelectedCollidingPairs;
      query.selected_distance_pairs = selected;
      const auto validated = check(*engine, world, query);
      ASSERT_EQ(validated.engine_status, core::CollisionEngineStatus::kOk);
      ASSERT_TRUE(clearance_of(validated, arm_map).has_value());
      EXPECT_NEAR(*clearance_of(validated, arm_map), -0.006, 1e-6);
      ASSERT_TRUE(clearance_of(validated, map_tool).has_value());
      EXPECT_NEAR(*clearance_of(validated, map_tool), -0.006, 1e-6);

      // The runtime tick, with the normal from each pair's body_a to body_b:
      // the map leaves the plate downward; the tool leaves the map upward.
      const std::array<double, 1> pressed{kPressed};
      const auto tick = engine->check_runtime(
          world, {pressed, 0, kQueryBudgetNs,
                  core::CollisionDistanceRequestMode::kSelectedCollidingPairs, selected});
      ASSERT_EQ(tick.failure_reason, core::RuntimeCollisionQueryFailureReason::kNone);
      ASSERT_EQ(tick.status, core::RuntimeCollisionQueryStatus::kCollision);
      const auto* arm = observation_of(tick, arm_map);
      ASSERT_NE(arm, nullptr);
      ASSERT_TRUE(arm->signed_clearance_m && arm->normal_a_to_b);
      EXPECT_NEAR(*arm->signed_clearance_m, -0.006, 1e-6);
      EXPECT_NEAR((*arm->normal_a_to_b)[2], -1.0, 1e-6);
      const auto* tool = observation_of(tick, map_tool);
      ASSERT_NE(tool, nullptr);
      ASSERT_TRUE(tool->signed_clearance_m && tool->normal_a_to_b);
      EXPECT_NEAR(*tool->signed_clearance_m, -0.006, 1e-6);
      EXPECT_NEAR((*tool->normal_a_to_b)[2], 1.0, 1e-6);
    }
  }
}

TEST(OccupancyRig, ADepthLimitSeesTheDeepLeafEitherSideOfIt) {
  Rig rig;
  const auto arm_map = Rig::with_map(rig.arm());
  const std::vector<core::CollisionPairId> selected{arm_map};
  constexpr double kLimit = 0.003;  // A contact rule's max_penetration_m.
  const auto depth_with = [&](const std::vector<coal::Vec3s>& leaves) {
    auto source = std::make_shared<MapSource>();
    source->publish(tree_of(leaves));
    const auto world = rig.world(source);
    const auto engine = rig.engine();
    auto query = rig_query(world, kPressed);
    query.distance_request_mode = core::CollisionDistanceRequestMode::kSelectedCollidingPairs;
    query.selected_distance_pairs = selected;
    const auto result = check(*engine, world, query);
    EXPECT_EQ(result.engine_status, core::CollisionEngineStatus::kOk);
    return -clearance_of(result, arm_map).value_or(1.0);
  };
  // 1 mm alone stays within the limit; with a 6 mm leaf beside it, it does
  // not, whichever leaf a one-hit query would have met first.
  EXPECT_LT(depth_with({voxel(-4, 0, -1)}), kLimit);
  EXPECT_GT(depth_with({voxel(-4, 0, -1), voxel(4, 0, 0)}), kLimit);
  EXPECT_GT(depth_with({voxel(4, 0, 0), voxel(-4, 0, -1)}), kLimit);
}

TEST(OccupancyRig, ClearanceHoldsEitherSideOfTheMarginAndOnlyWithinReach) {
  Rig rig;
  const auto arm_map = Rig::with_map(rig.arm());
  const auto map_tool = Rig::with_map(core::CollisionBodyId("scene/tool/shape/0"));
  // One leaf 2 mm below the plate (plate underside at z = 0.002).
  auto source = std::make_shared<MapSource>();
  source->publish(tree_of({voxel(0, 0, -1)}));
  const auto world = rig.world(source);
  const auto engine = rig.engine();
  constexpr double kRaised = 0.012;

  const auto with_margin = [&](const double margin_m) {
    auto margins = std::make_shared<core::CollisionClearanceMargins>();
    margins->pairs.push_back({arm_map, margin_m, 0U});
    margins->rule_ids.push_back("keep-clear");
    auto query = rig_query(world, kRaised);
    query.clearance_margins = std::move(margins);
    return check(*engine, world, query);
  };
  const auto inside = with_margin(0.003);
  ASSERT_EQ(inside.engine_status, core::CollisionEngineStatus::kOk);
  ASSERT_EQ(inside.clearance_violations.size(), 1U);
  EXPECT_EQ(inside.clearance_violations.front().pair, arm_map);
  EXPECT_NEAR(inside.clearance_violations.front().signed_clearance_m, 0.002, 1e-6);
  const auto outside = with_margin(0.001);
  ASSERT_EQ(outside.engine_status, core::CollisionEngineStatus::kOk);
  EXPECT_TRUE(outside.clearance_violations.empty());

  // All active pairs: the plate's clearance; the tool, farther from every
  // leaf than any rule's clearance, reports none.
  auto all = rig_query(world, kRaised);
  all.distance_request_mode = core::CollisionDistanceRequestMode::kAllActivePairs;
  const auto measured = check(*engine, world, all);
  ASSERT_EQ(measured.engine_status, core::CollisionEngineStatus::kOk);
  ASSERT_TRUE(clearance_of(measured, arm_map).has_value());
  EXPECT_NEAR(*clearance_of(measured, arm_map), 0.002, 1e-6);
  EXPECT_FALSE(clearance_of(measured, map_tool).has_value());
}

TEST(OccupancyRig, AVoxelInsideAClosedMeshIsNotReportedAsMoveItDoes) {
  // Surface semantics (OD-649): a voxel strictly inside a closed robot link
  // mesh or a carried closed shell, touching none of its faces, is not
  // reported. A primitive (the plate) or a convex hull is solid.
  Rig rig;
  constexpr double kHeight = 0.3025;  // A voxel centre.
  const auto shell_link_centre = voxel(-50, 0, 60);   // (-0.2475, 0.0025, 0.3025)
  const auto carried_centre = voxel(0, 50, 60);       // (0.0025, 0.2525, 0.3025)
  const auto plate_centre = voxel(0, 0, 60);
  const auto shell_link = Rig::with_map(rig.shell_link());
  const auto carried = Rig::with_map(core::CollisionBodyId("scene/shell/shape/0"));
  const auto arm_map = Rig::with_map(rig.arm());

  auto source = std::make_shared<MapSource>();
  source->publish(tree_of({shell_link_centre, carried_centre, plate_centre}));
  const auto world = rig.world(source);
  const auto engine = rig.engine();
  const auto validated = check(*engine, world, rig_query(world, kHeight));
  ASSERT_EQ(validated.engine_status, core::CollisionEngineStatus::kOk);
  const auto reported = [&](const core::CollisionPairId& pair) {
    return std::find(validated.normalized_pairs.begin(), validated.normalized_pairs.end(), pair) !=
           validated.normalized_pairs.end();
  };
  EXPECT_FALSE(reported(shell_link));
  EXPECT_FALSE(reported(carried));
  EXPECT_TRUE(reported(arm_map));

  const std::array<double, 1> height{kHeight};
  const auto tick = engine->check_runtime(
      world, {height, 0, kQueryBudgetNs, core::CollisionDistanceRequestMode::kNone, {}});
  ASSERT_EQ(tick.status, core::RuntimeCollisionQueryStatus::kCollision);
  EXPECT_EQ(observation_of(tick, shell_link), nullptr);
  EXPECT_EQ(observation_of(tick, carried), nullptr);
  EXPECT_NE(observation_of(tick, arm_map), nullptr);

  // The experimental hull mode fills the link's mesh: the voxel is inside.
  // Its own scene cache: bound (the carried mesh loaded) before its tick.
  const auto hull_engine = rig.engine(/*hulls=*/true);
  ASSERT_EQ(hull_engine->prepare_runtime_snapshot(world),
            core::RuntimeCollisionQueryPrepareStatus::kReady);
  const auto hull_tick = hull_engine->check_runtime(
      world, {height, 0, kQueryBudgetNs, core::CollisionDistanceRequestMode::kNone, {}});
  EXPECT_NE(observation_of(hull_tick, shell_link), nullptr);
}

TEST(OccupancyRig, TheTickAllocatesNothingWithTheRealMapThroughHitDepthAndClear) {
  SKIP_WITHOUT_ALLOCATION_COUNTS();
  Rig rig;
  RealMap real(0.01);
  const auto world = rig.world(real.source);
  const auto engine = rig.engine();
  ASSERT_EQ(engine->prepare_runtime_snapshot(world), core::RuntimeCollisionQueryPrepareStatus::kReady);
  const auto arm_map = Rig::with_map(rig.arm());
  const std::vector<core::CollisionPairId> selected{arm_map};
  const std::array<double, 1> pressed{kPressed};
  const core::RuntimeCollisionQueryRequest plain{pressed, 0, kQueryBudgetNs,
                                                 core::CollisionDistanceRequestMode::kNone, {}};
  const core::RuntimeCollisionQueryRequest depth{
      pressed, 0, kQueryBudgetNs, core::CollisionDistanceRequestMode::kSelectedCollidingPairs,
      selected};
  // Armed: the scene is bound and both request shapes have run once on the
  // empty map. Nothing is warmed against an occupied map.
  ASSERT_EQ(engine->check_runtime(world, plain).engine_status, core::CollisionEngineStatus::kOk);
  ASSERT_EQ(engine->check_runtime(world, depth).engine_status, core::CollisionEngineStatus::kOk);
  const auto* scene = engine->internal_prepared_scene_identity();
  const auto builds = engine->internal_prepared_scene_build_count();

  core::RuntimeCollisionQueryResultView tick;
  EXPECT_EQ(AllocationsDuring([&] { tick = engine->check_runtime(world, plain); }), 0U);
  EXPECT_EQ(tick.status, core::RuntimeCollisionQueryStatus::kClear);
  EXPECT_EQ(tick.occupancy_map_revision, std::optional<std::uint64_t>(0U));

  // An obstacle appears under the plate: the first hit.
  ASSERT_EQ(real.insert(cloud_box({0.0, 0.0, -0.01}, {0.03, 0.03, 0.01})), occupancy::Error::kNone);
  EXPECT_EQ(AllocationsDuring([&] { tick = engine->check_runtime(world, plain); }), 0U);
  EXPECT_EQ(tick.status, core::RuntimeCollisionQueryStatus::kCollision);
  EXPECT_TRUE(tick_touches_map(tick));
  EXPECT_EQ(tick.occupancy_map_revision, std::optional<std::uint64_t>(1U));

  // A rule that needs depth: every leaf near the plate is measured.
  EXPECT_EQ(AllocationsDuring([&] { tick = engine->check_runtime(world, depth); }), 0U);
  ASSERT_EQ(tick.failure_reason, core::RuntimeCollisionQueryFailureReason::kNone);
  const auto* pressed_pair = observation_of(tick, arm_map);
  ASSERT_NE(pressed_pair, nullptr);
  ASSERT_TRUE(pressed_pair->signed_clearance_m.has_value());
  EXPECT_LT(*pressed_pair->signed_clearance_m, 0.0);

  // Clear: the map is empty again.
  ASSERT_EQ(real.clear(), occupancy::Error::kNone);
  EXPECT_EQ(AllocationsDuring([&] { tick = engine->check_runtime(world, plain); }), 0U);
  EXPECT_EQ(tick.status, core::RuntimeCollisionQueryStatus::kClear);
  EXPECT_EQ(AllocationsDuring([&] { tick = engine->check_runtime(world, depth); }), 0U);
  EXPECT_EQ(tick.status, core::RuntimeCollisionQueryStatus::kClear);

  // No map update rebuilt or rebound the scene.
  EXPECT_EQ(engine->internal_prepared_scene_identity(), scene);
  EXPECT_EQ(engine->internal_prepared_scene_build_count(), builds);
}

/// Test threads that are always stopped and joined, also when an assertion
/// returns early: a joinable std::thread would terminate the process.
/// Declared after the state its threads use, so it joins them first.
class Workers {
 public:
  Workers() = default;
  Workers(const Workers&) = delete;
  Workers& operator=(const Workers&) = delete;
  ~Workers() { stop(); }
  template <typename Work>
  void start(Work&& work) {
    threads_.emplace_back(std::forward<Work>(work));
  }
  [[nodiscard]] bool stopping() const noexcept { return stop_.load(std::memory_order_acquire); }
  void stop() {
    stop_.store(true, std::memory_order_release);
    for (auto& thread : threads_) {
      if (thread.joinable()) thread.join();
    }
  }

 private:
  std::atomic<bool> stop_{false};
  std::vector<std::thread> threads_;
};

TEST(OccupancyRig, ATickAndTwoValidatorsShareOneRealPinThroughRetirement) {
  // Run under TSan in the sanitizer job: the tick reads the newest map while
  // two validators check one pinned revision and the producer publishes,
  // clears and retires snapshots.
  Rig rig;
  RealMap real(0.01, 3U);
  ASSERT_EQ(real.insert(cloud_box({0.0, 0.0, -0.01}, {0.03, 0.03, 0.01})), occupancy::Error::kNone);
  const auto world = rig.world(real.source);
  auto pinned = std::optional<core::OccupancyMapPin>(real.source->Read());
  ASSERT_TRUE(pinned->collision);
  const coal::OcTree* const pinned_tree = pinned->collision;
  const auto pinned_boxes = pinned_tree->toBoxes().size();
  const auto tick_engine = rig.engine();
  // The tick never loads resources: its scene is bound first, as when armed.
  ASSERT_EQ(tick_engine->prepare_runtime_snapshot(world),
            core::RuntimeCollisionQueryPrepareStatus::kReady);
  const auto first = rig.engine();
  const auto second = rig.engine();

  std::atomic<int> failures{0};
  std::latch started(3);  // One completed check by each thread.
  std::size_t refused = 0;
  {
    Workers workers;
    const auto validator = [&](ManyForgeCollisionEngine& engine) {
      auto query = rig_query(world, kPressed);
      query.occupancy_map = pinned->Share();
      bool counted = false;
      do {
        const auto result = check(engine, world, query);
        if (result.engine_status != core::CollisionEngineStatus::kOk ||
            result.occupancy_map_revision != query.occupancy_map->revision ||
            !result.in_collision) {
          failures.fetch_add(1, std::memory_order_relaxed);
        }
        if (!counted) {
          started.count_down();
          counted = true;
        }
      } while (!workers.stopping());
    };
    workers.start([&] {
      const std::array<double, 1> pressed{kPressed};
      std::uint64_t newest = 0;
      bool counted = false;
      do {
        const auto tick = tick_engine->check_runtime(
            world, {pressed, 0, kQueryBudgetNs, core::CollisionDistanceRequestMode::kNone, {}});
        if (tick.engine_status != core::CollisionEngineStatus::kOk ||
            !tick.occupancy_map_revision || *tick.occupancy_map_revision < newest) {
          failures.fetch_add(1, std::memory_order_relaxed);
        } else {
          newest = *tick.occupancy_map_revision;
        }
        if (!counted) {
          started.count_down();
          counted = true;
        }
      } while (!workers.stopping());
    });
    workers.start([&] { validator(*first); });
    workers.start([&] { validator(*second); });
    started.wait();

    for (int round = 0; round < 200; ++round) {
      const double x = round % 2 == 0 ? 0.0 : 0.02;
      const auto published = round % 25 == 24 ? real.clear()
                                               : real.insert(cloud_box({x, 0.0, -0.01},
                                                                       {0.02, 0.02, 0.01}));
      if (published == occupancy::Error::kCapacityExceeded) {
        ++refused;  // Every slot held at once: the producer retries later.
      } else {
        EXPECT_EQ(published, occupancy::Error::kNone);
      }
      // Held by the validators' pins: the slot is never reused under them.
      EXPECT_EQ(pinned->collision, pinned_tree);
    }
  }  // Workers joined.
  EXPECT_EQ(failures.load(), 0);
  EXPECT_LT(refused, 200U);

  EXPECT_EQ(pinned_tree->toBoxes().size(), pinned_boxes);  // Untouched while pinned.

  // The last pin released (the validators' queries are gone): the core is
  // told, and the slot is free for the next publications.
  const auto released = real.releases->load();
  pinned.reset();
  EXPECT_GT(real.releases->load(), released);
  for (int round = 0; round < 3; ++round) {
    ASSERT_EQ(real.insert(cloud_box({0.0, 0.0, -0.01}, {0.02, 0.02, 0.01})),
              occupancy::Error::kNone);
  }
}

TEST(OccupancyRig, TheReturnedCollisionPinHoldsItsRevisionThroughReusePressure) {
  // Two slots, the fewest the core allows. The source's own read of the
  // snapshot is dropped inside Read(); only the returned pin's CollisionPin
  // holds the revision. While it is held its slot is never reused: once it
  // is no longer current, every publication is refused (never waited for),
  // and its tree stays as it was; released, the next publication fits.
  Rig rig;
  RealMap real(0.01, 2U);
  ASSERT_EQ(real.insert({{0.0, 0.0, -0.005}}), occupancy::Error::kNone);  // Under the plate.
  auto pinned = std::optional<core::OccupancyMapPin>(real.source->Read());
  ASSERT_TRUE(pinned->collision);
  const coal::OcTree* const pinned_tree = pinned->collision;
  const auto pinned_boxes = pinned_tree->toBoxes().size();
  const auto world = rig.world(real.source);
  const auto engine = rig.engine();

  // One far obstacle fills the other slot; from then on every slot is
  // current or pinned.
  ASSERT_EQ(real.insert({{0.6, 0.0, -0.005}}), occupancy::Error::kNone);
  std::size_t refused = 0;
  for (int round = 0; round < 50; ++round) {
    const occupancy::Point far{round % 2 == 0 ? 0.6 : -0.6, -0.5 + 0.02 * round, 0.0};
    if (real.insert({far}) == occupancy::Error::kCapacityExceeded) ++refused;
    if (round % 10 == 9 && real.clear() == occupancy::Error::kCapacityExceeded) ++refused;
  }
  EXPECT_EQ(refused, 55U);
  EXPECT_EQ(pinned->collision, pinned_tree);
  EXPECT_EQ(pinned_tree->toBoxes().size(), pinned_boxes);
  auto query = rig_query(world, kPressed);
  query.occupancy_map = pinned->Share();
  const auto result = check(*engine, world, query);
  ASSERT_EQ(result.engine_status, core::CollisionEngineStatus::kOk);
  EXPECT_EQ(result.occupancy_map_revision, pinned->revision);
  EXPECT_TRUE(result.in_collision);

  // The query's share and the pin released: the slot is free again.
  query.occupancy_map.reset();
  pinned.reset();
  EXPECT_EQ(real.insert({{0.6, 0.5, 0.0}}), occupancy::Error::kNone);
}

TEST(OccupancyRig, TheSteadyTickAllocatesNothingForMeshesTurnedGeometryAndMixedShapes) {
  // Steady state: the scene is bound (binding allocates) and every request
  // shape has run once on the empty map. Then, on the one shared distance
  // solver within one tick: the first penetration of a robot link mesh and
  // of a carried mesh, a box link, and a carried box turned about z.
  SKIP_WITHOUT_ALLOCATION_COUNTS();
  Rig rig;
  RealMap real(0.01);
  const auto world = rig.world(real.source, {}, 1U, std::numbers::pi / 6.0);
  const auto engine = rig.engine();
  ASSERT_EQ(engine->prepare_runtime_snapshot(world), core::RuntimeCollisionQueryPrepareStatus::kReady);
  const auto arm_map = Rig::with_map(rig.arm());
  const auto shell_link = Rig::with_map(rig.shell_link());
  const auto map_tool = Rig::with_map(core::CollisionBodyId("scene/tool/shape/0"));
  const auto map_shell = Rig::with_map(core::CollisionBodyId("scene/shell/shape/0"));
  std::vector<core::CollisionPairId> selected{arm_map, shell_link, map_tool, map_shell};
  std::sort(selected.begin(), selected.end());
  const std::array<double, 1> pressed{kPressed};
  const core::RuntimeCollisionQueryRequest plain{pressed, 0, kQueryBudgetNs,
                                                 core::CollisionDistanceRequestMode::kNone, {}};
  const core::RuntimeCollisionQueryRequest depth{
      pressed, 0, kQueryBudgetNs, core::CollisionDistanceRequestMode::kSelectedCollidingPairs,
      selected};
  const core::RuntimeCollisionQueryRequest all{
      pressed, 0, kQueryBudgetNs, core::CollisionDistanceRequestMode::kAllActivePairs, {}};
  for (const auto* request : {&plain, &depth, &all}) {
    ASSERT_EQ(engine->check_runtime(world, *request).engine_status,
              core::CollisionEngineStatus::kOk);
  }

  // At kPressed the plate's and the tool's undersides are at z = -0.001 and
  // both shells' bottom faces at z = -0.021: each obstacle point's 1 cm
  // voxel crosses one of them (the shells' faces 1 mm into the voxel).
  ASSERT_EQ(real.insert({{0.0, 0.0, -0.005},
                         {0.3, 0.0, -0.005},
                         {-0.25, 0.0, -0.025},
                         {0.0, 0.25, -0.025}}),
            occupancy::Error::kNone);
  core::RuntimeCollisionQueryResultView tick;
  EXPECT_EQ(AllocationsDuring([&] { tick = engine->check_runtime(world, depth); }), 0U);
  ASSERT_EQ(tick.failure_reason, core::RuntimeCollisionQueryFailureReason::kNone);
  ASSERT_EQ(tick.status, core::RuntimeCollisionQueryStatus::kCollision);
  for (const auto& pair : selected) {
    SCOPED_TRACE(pair.body_a + " <-> " + pair.body_b);
    const auto* observed = observation_of(tick, pair);
    ASSERT_NE(observed, nullptr);
    ASSERT_TRUE(observed->signed_clearance_m.has_value());
    EXPECT_LT(*observed->signed_clearance_m, 0.0);
  }
  EXPECT_EQ(AllocationsDuring([&] { tick = engine->check_runtime(world, all); }), 0U);
  EXPECT_EQ(tick.failure_reason, core::RuntimeCollisionQueryFailureReason::kNone);
  EXPECT_EQ(AllocationsDuring([&] { tick = engine->check_runtime(world, plain); }), 0U);
  EXPECT_EQ(tick.status, core::RuntimeCollisionQueryStatus::kCollision);
}

TEST(OccupancyRig, TheLeafCapIsTypedInBothEnginesAndTheNextGeometryIsStillMeasured) {
  // A checkerboard of 2.5 mm leaves (nothing prunes) fills the plate's bound
  // with more than kOccupancyMapLeafCap leaves; one leaf lies 2.5 mm inside
  // the tool's first box, far from it.
  constexpr double kFine = 0.0025;
  constexpr double kLowered = -0.005;  // Plate and tool span z -0.015..0.005.
  std::vector<coal::Vec3s> points;
  for (int i = -24; i < 24; ++i)
    for (int j = -24; j < 24; ++j)
      for (int k = -8; k < 0; ++k)
        if (((i + j + k) % 2 + 2) % 2 == 0)
          points.emplace_back((i + 0.5) * kFine, (j + 0.5) * kFine, (k + 0.5) * kFine);
  ASSERT_GT(points.size(), 2U * collision::detail::kOccupancyMapLeafCap);
  points.emplace_back(0.20125, 0.00125, -0.01375);
  const auto map = tree_of(points, kFine);

  Rig rig;
  const auto arm_map = Rig::with_map(rig.arm());
  const auto map_tool = Rig::with_map(core::CollisionBodyId("scene/tool/shape/0"));
  std::vector<core::CollisionPairId> selected{arm_map, map_tool};
  std::sort(selected.begin(), selected.end());
  for (const bool hulls : {false, true}) {
    SCOPED_TRACE(hulls ? "hull engine" : "exact engine");
    auto source = std::make_shared<MapSource>();
    source->publish(map);
    const auto world = rig.world(source);
    const auto engine = rig.engine(hulls);

    // Validation: the plate's pair is incomplete (typed), the tool's pair,
    // measured after it, has its depth.
    auto query = rig_query(world, kLowered);
    query.distance_request_mode = core::CollisionDistanceRequestMode::kSelectedCollidingPairs;
    query.selected_distance_pairs = selected;
    const auto validated = check(*engine, world, query);
    EXPECT_EQ(validated.engine_status, core::CollisionEngineStatus::kDiagnosticIncomplete);
    EXPECT_EQ(validated.decision, core::CollisionDecisionResult::kInconclusiveFail);
    ASSERT_TRUE(validated.raw_diagnostics.contains("occupancy_map_depth_inconclusive"));
    EXPECT_EQ(validated.raw_diagnostics.at("occupancy_map_depth_inconclusive"),
              "occupancy_map_leaf_cap_reached");
    EXPECT_FALSE(clearance_of(validated, arm_map).has_value());
    ASSERT_TRUE(clearance_of(validated, map_tool).has_value());
    EXPECT_NEAR(*clearance_of(validated, map_tool), -0.0025, 1e-6);

    // The tick: inconclusive for the capacity; with the tool's pair alone
    // selected, its depth.
    const std::array<double, 1> lowered{kLowered};
    const auto capped = engine->check_runtime(
        world, {lowered, 0, kQueryBudgetNs,
                core::CollisionDistanceRequestMode::kSelectedCollidingPairs, selected});
    EXPECT_EQ(capped.status, core::RuntimeCollisionQueryStatus::kInconclusive);
    EXPECT_EQ(capped.failure_reason,
              core::RuntimeCollisionQueryFailureReason::kObservationCapacityExceeded);
    const std::vector<core::CollisionPairId> tool_only{map_tool};
    const auto measured = engine->check_runtime(
        world, {lowered, 0, kQueryBudgetNs,
                core::CollisionDistanceRequestMode::kSelectedCollidingPairs, tool_only});
    ASSERT_EQ(measured.failure_reason, core::RuntimeCollisionQueryFailureReason::kNone);
    const auto* tool = observation_of(measured, map_tool);
    ASSERT_NE(tool, nullptr);
    ASSERT_TRUE(tool->signed_clearance_m.has_value());
    EXPECT_NEAR(*tool->signed_clearance_m, -0.0025, 1e-6);
  }
}

TEST(OccupancyRig, TheMapSitsAtTheCellOriginWhereverTheRobotStands) {
  // The one generated map body: the cell frame's origin (identity pose),
  // the map's cells in cell coordinates. The robot's base stands 0.5 m above
  // the cell origin, as in the planner's test with the same cell
  // (ProcessContainedCandidateClientTest, model under "cell_root"): a voxel
  // under the plate in cell coordinates is hit; the same voxel in the
  // robot's own coordinates is not.
  Rig rig;
  const core::Pose3DTO base_in_cell{{0.0, 0.0, 0.5}, {}};
  const auto arm_map = Rig::with_map(rig.arm());
  const std::array<double, 1> pressed{kPressed};
  for (const bool in_cell : {true, false}) {
    SCOPED_TRACE(in_cell ? "voxel in cell coordinates" : "voxel in robot coordinates");
    auto source = std::make_shared<MapSource>();
    source->publish(tree_of({voxel(0, 0, in_cell ? 99 : -1)}));  // z 0.495..0.5 or -0.005..0
    const auto world = rig.world(source, {}, 1U, 0.0, base_in_cell);
    const auto engine = rig.engine();
    const auto validated = check(*engine, world, rig_query(world, kPressed));
    ASSERT_EQ(validated.engine_status, core::CollisionEngineStatus::kOk);
    const bool reported =
        std::find(validated.normalized_pairs.begin(), validated.normalized_pairs.end(), arm_map) !=
        validated.normalized_pairs.end();
    EXPECT_EQ(reported, in_cell);
    const auto tick = engine->check_runtime(
        world, {pressed, 0, kQueryBudgetNs, core::CollisionDistanceRequestMode::kNone, {}});
    EXPECT_EQ(observation_of(tick, arm_map) != nullptr, in_cell);
  }
}

TEST(OccupancyRig, PinnedRevisionsFitTheSlotsTheyAreSizedFor) {
  // The slot arithmetic, without other readers: the current revision, the
  // one being published and three pinned older ones fit five slots; a
  // fourth pinned older revision does not (the publication is refused,
  // never waited for) until a pin is released.
  Rig rig;
  RealMap real(0.01, 2U + 3U);
  // Revision 1: only a far obstacle (the robot is clear); 2 and 3 add one
  // under the plate (it collides) and another far one.
  ASSERT_EQ(real.insert({{0.6, 0.0, -0.005}}), occupancy::Error::kNone);
  std::array<std::optional<core::OccupancyMapPin>, 3> pins;
  pins[0] = real.source->Read();
  ASSERT_EQ(real.insert({{0.0, 0.0, -0.005}}), occupancy::Error::kNone);
  pins[1] = real.source->Read();
  ASSERT_EQ(real.insert({{-0.6, 0.5, 0.0}}), occupancy::Error::kNone);
  pins[2] = real.source->Read();
  ASSERT_EQ(pins[0]->revision + 1U, pins[1]->revision);
  ASSERT_EQ(pins[1]->revision + 1U, pins[2]->revision);

  // Each pinned revision is checked as it was.
  const auto world = rig.world(real.source);
  const auto engine = rig.engine();
  for (std::size_t index = 0; index < pins.size(); ++index) {
    auto query = rig_query(world, kPressed);
    query.occupancy_map = pins[index]->Share();
    const auto result = check(*engine, world, query);
    ASSERT_EQ(result.engine_status, core::CollisionEngineStatus::kOk);
    EXPECT_EQ(result.occupancy_map_revision, pins[index]->revision);
    EXPECT_EQ(result.in_collision, index != 0U);
  }

  // Revision 4, pinned as a fourth reader, and 5: both fit.
  ASSERT_EQ(real.insert({{0.6, 0.5, 0.0}}), occupancy::Error::kNone);
  auto fourth = std::optional<core::OccupancyMapPin>(real.source->Read());
  ASSERT_EQ(fourth->revision, pins[2]->revision + 1U);
  ASSERT_EQ(real.insert({{-0.6, -0.5, 0.0}}), occupancy::Error::kNone);
  // Four older revisions pinned besides the current one: refused.
  EXPECT_EQ(real.insert({{0.6, -0.5, 0.0}}), occupancy::Error::kCapacityExceeded);
  // One pin released: it fits.
  pins[0].reset();
  EXPECT_EQ(real.insert({{0.6, -0.5, 0.0}}), occupancy::Error::kNone);
}

TEST(OccupancyRig, DistinctPinnedRevisionsStayCheckableWhileTheMapTurnsOver) {
  // Stress, under TSan in the sanitizer job: three validators each check
  // their own pinned revision while the tick reads the newest and the
  // producer keeps publishing. Slots: current, publishing, the three pins
  // and the tick's read (it may hold a revision that has just retired).
  Rig rig;
  RealMap real(0.01, 2U + 3U + 1U);
  ASSERT_EQ(real.insert({{0.6, 0.0, -0.005}}), occupancy::Error::kNone);
  std::array<core::OccupancyMapPin, 3> pins;
  pins[0] = real.source->Read();
  ASSERT_EQ(real.insert({{0.0, 0.0, -0.005}}), occupancy::Error::kNone);
  pins[1] = real.source->Read();
  ASSERT_EQ(real.insert({{-0.6, 0.5, 0.0}}), occupancy::Error::kNone);
  pins[2] = real.source->Read();
  const auto world = rig.world(real.source);
  std::array<std::unique_ptr<ManyForgeCollisionEngine>, 3> engines{rig.engine(), rig.engine(),
                                                                   rig.engine()};
  const auto tick_engine = rig.engine();
  // The tick never loads resources: its scene is bound first, as when armed.
  ASSERT_EQ(tick_engine->prepare_runtime_snapshot(world),
            core::RuntimeCollisionQueryPrepareStatus::kReady);

  std::atomic<int> failures{0};
  std::latch started(4);  // One completed check by each validator and the tick.
  int published = 0;
  {
    Workers workers;
    for (std::size_t index = 0; index < pins.size(); ++index) {
      workers.start([&, index] {
        auto query = rig_query(world, kPressed);
        query.occupancy_map = pins[index].Share();
        bool counted = false;
        do {
          const auto result = check(*engines[index], world, query);
          if (result.engine_status != core::CollisionEngineStatus::kOk ||
              result.occupancy_map_revision != pins[index].revision ||
              result.in_collision != (index != 0U)) {
            failures.fetch_add(1, std::memory_order_relaxed);
          }
          if (!counted) {
            started.count_down();
            counted = true;
          }
        } while (!workers.stopping());
      });
    }
    workers.start([&] {
      const std::array<double, 1> pressed{kPressed};
      std::uint64_t newest = 0;
      bool counted = false;
      do {
        const auto tick = tick_engine->check_runtime(
            world, {pressed, 0, kQueryBudgetNs, core::CollisionDistanceRequestMode::kNone, {}});
        if (tick.engine_status != core::CollisionEngineStatus::kOk ||
            !tick.occupancy_map_revision || *tick.occupancy_map_revision < newest) {
          failures.fetch_add(1, std::memory_order_relaxed);
        } else {
          newest = *tick.occupancy_map_revision;
        }
        if (!counted) {
          started.count_down();
          counted = true;
        }
      } while (!workers.stopping());
    });
    started.wait();

    // Twenty publications. A refusal (the tick holds a just-retired
    // revision, or a reader is acquiring at that instant) waits for the
    // core's release signal, which that reader's release sends.
    for (int round = 0; round < 20; ++round) {
      const occupancy::Point far{round % 2 == 0 ? 0.6 : -0.6, -0.5 + 0.05 * round, 0.0};
      const auto result = real.insert_when_released({far});
      EXPECT_EQ(result, occupancy::Error::kNone);
      if (result == occupancy::Error::kNone) ++published;
    }
  }  // Workers joined.
  EXPECT_EQ(failures.load(), 0);
  EXPECT_EQ(published, 20);
}

TEST(OccupancyRig, ALoadMaskedViewIsWhatTheEngineChecks) {
  // The engine reads whatever its source shows. The host's source reads the
  // map component's gated control, which shows the empty revision 0 at once
  // on a Load while the map core still holds the previous cell's tree.
  class GatedSource final : public core::IOccupancyMapSource {
   public:
    explicit GatedSource(core::OccupancyMapSourcePtr live) : live_(std::move(live)) {}
    [[nodiscard]] core::OccupancyMapPin Read() const noexcept override {
      return masked.load(std::memory_order_acquire) ? core::OccupancyMapPin{} : live_->Read();
    }
    std::atomic<bool> masked{false};

   private:
    core::OccupancyMapSourcePtr live_;
  };
  Rig rig;
  RealMap real(0.01);
  ASSERT_EQ(real.insert({{0.0, 0.0, -0.005}}), occupancy::Error::kNone);
  auto gated = std::make_shared<GatedSource>(real.source);
  const auto world = rig.world(gated);
  const auto engine = rig.engine();
  ASSERT_EQ(engine->prepare_runtime_snapshot(world),
            core::RuntimeCollisionQueryPrepareStatus::kReady);
  const std::array<double, 1> pressed{kPressed};
  const core::RuntimeCollisionQueryRequest plain{pressed, 0, kQueryBudgetNs,
                                                 core::CollisionDistanceRequestMode::kNone, {}};
  auto tick = engine->check_runtime(world, plain);
  EXPECT_EQ(tick.status, core::RuntimeCollisionQueryStatus::kCollision);
  gated->masked.store(true, std::memory_order_release);
  tick = engine->check_runtime(world, plain);
  EXPECT_EQ(tick.status, core::RuntimeCollisionQueryStatus::kClear);
  EXPECT_EQ(tick.occupancy_map_revision, std::optional<std::uint64_t>(0U));
  ASSERT_TRUE(real.map->Read()->collision);  // The core still holds the tree.
}

/// Whether `use` (which takes the engine's scene lock) returns within
/// `wait` on another thread: false while the calling thread holds that lock.
/// The thread is joined either way once the lock is free.
bool LockFreeWithin(std::function<void()> use, std::vector<std::thread>& joined_later,
                    const std::chrono::milliseconds wait = std::chrono::seconds(1)) {
  auto done = std::make_shared<std::atomic<bool>>(false);
  joined_later.emplace_back([use = std::move(use), done] {
    use();
    done->store(true);
    done->notify_all();
  });
  const auto until = std::chrono::steady_clock::now() + wait;
  while (!done->load() && std::chrono::steady_clock::now() < until) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return done->load();
}

TEST(OccupancyRig, AQueryTakesAndReleasesItsMapPinUnderTheSceneLock) {
  // OD-649 (SX DX-4847 (2)): both query paths pin the newest revision under
  // the engine's scene lock and release it under it, so an engine holds at
  // most one revision whichever threads query it (one reader of the host's
  // budget). The pin's last release runs inside the core's release signal:
  // there the scene lock is still held.
  Rig rig;
  RealMap real(0.01);
  ASSERT_EQ(real.insert({{0.0, 0.0, -0.005}}), occupancy::Error::kNone);
  const auto world = rig.world(real.source);
  const auto engine = rig.engine();
  ASSERT_EQ(engine->prepare_runtime_snapshot(world),
            core::RuntimeCollisionQueryPrepareStatus::kReady);
  std::vector<std::thread> joined_later;
  std::atomic<int> probes{0};
  std::atomic<int> lock_free{0};
  *real.on_release_probe = [&] {
    probes.fetch_add(1);
    if (LockFreeWithin([&] { static_cast<void>(engine->internal_last_query_mechanism_counters()); },
                       joined_later, std::chrono::milliseconds(100))) {
      lock_free.fetch_add(1);
    }
  };
  const std::array<double, 1> pressed{kPressed};
  const core::RuntimeCollisionQueryRequest plain{pressed, 0, kQueryBudgetNs,
                                                 core::CollisionDistanceRequestMode::kNone, {}};
  EXPECT_EQ(engine->check_runtime(world, plain).status,
            core::RuntimeCollisionQueryStatus::kCollision);
  EXPECT_TRUE(check(*engine, world, rig_query(world, kPressed)).in_collision);
  *real.on_release_probe = nullptr;
  for (auto& thread : joined_later) thread.join();
  EXPECT_EQ(probes.load(), 2);
  EXPECT_EQ(lock_free.load(), 0);
}

TEST(OccupancyRig, OneEngineHoldsOneRevisionHoweverManyThreadsQueryIt) {
  // OD-649 (SX DX-4847 (2)): the tick and the immediate queries share the
  // runtime engine, one reader of the host's budget. A map sized for that
  // one reader (2 + 1 slots) is never refused a publication while both
  // query it from their own threads and the producer keeps publishing: no
  // release of theirs ever has an owner waiting for a slot to wake.
  Rig rig;
  RealMap real(0.01, 2U + 1U);
  ASSERT_EQ(real.insert({{0.0, 0.0, -0.005}}), occupancy::Error::kNone);
  const auto world = rig.world(real.source);
  const auto engine = rig.engine();
  // The tick never loads resources: its scene is bound first, as when armed.
  ASSERT_EQ(engine->prepare_runtime_snapshot(world),
            core::RuntimeCollisionQueryPrepareStatus::kReady);
  std::atomic<int> failures{0};
  std::latch started(2);
  int refused = 0;
  {
    Workers workers;
    workers.start([&] {
      const std::array<double, 1> pressed{kPressed};
      bool counted = false;
      do {
        const auto tick = engine->check_runtime(
            world, {pressed, 0, kQueryBudgetNs, core::CollisionDistanceRequestMode::kNone, {}});
        // The engine may be busy with the immediate query (no evidence).
        if (tick.engine_status != core::CollisionEngineStatus::kOk &&
            tick.engine_status != core::CollisionEngineStatus::kTimeout)
          failures.fetch_add(1, std::memory_order_relaxed);
        if (!counted) {
          started.count_down();
          counted = true;
        }
      } while (!workers.stopping());
    });
    workers.start([&] {
      bool counted = false;
      do {
        if (check(*engine, world, rig_query(world, kPressed)).engine_status !=
            core::CollisionEngineStatus::kOk)
          failures.fetch_add(1, std::memory_order_relaxed);
        if (!counted) {
          started.count_down();
          counted = true;
        }
      } while (!workers.stopping());
    });
    started.wait();
    for (int round = 0; round < 200; ++round) {
      const occupancy::Point far{round % 2 == 0 ? 0.6 : -0.6, -0.5 + 0.005 * round, 0.0};
      if (real.insert({far}) == occupancy::Error::kCapacityExceeded) ++refused;
    }
  }  // Workers joined.
  EXPECT_EQ(failures.load(), 0);
  EXPECT_EQ(refused, 0);
}

// ---------------------------------------------------------------------------
// The UR10e: real link meshes.
// ---------------------------------------------------------------------------

std::filesystem::path repo_root() {
  return std::filesystem::path(MANYFORGE_COLLISION_TEST_SOURCE_ROOT);
}

std::filesystem::path model_dir() {
  return repo_root() / "manyforge_example_models" / "models" / "ur10e_robotiq_2f_140";
}

const std::vector<std::string> kJoints{"shoulder_pan_joint", "shoulder_lift_joint",
                                       "elbow_joint",        "wrist_1_joint",
                                       "wrist_2_joint",      "wrist_3_joint"};
const std::vector<double> kPose{0.0, -1.2, 1.4, -1.8, -1.57, 0.0};

/// The UR10e as one component, its cell frame at base_link.
struct Ur10e {
  ManyForgeCollisionEngine::SharedModelPtr shared;
  ManyForgeCollisionEngine::SharedModelPtr hulls;
  pinocchio::Model model;
  collision::RetainedComponentCollisionProjection projection;

  Ur10e() {
    const auto urdf = model_dir() / "ur10e_robotiq_2f_140.urdf";
    const auto srdf = model_dir() / "ur10e_robotiq_2f_140.srdf";
    shared = ManyForgeCollisionEngine::load_shared_model("ur10e_robotiq_2f_140", urdf, srdf,
                                                         {repo_root()}, "arm");
    hulls = ManyForgeCollisionEngine::load_shared_model(
        "ur10e_robotiq_2f_140", urdf, srdf, {repo_root()}, "arm", std::nullopt,
        ManyForgeCollisionEngine::OccupancyMapPairGeometry::kConvexHull);
    pinocchio::GeometryModel geometry;
    pinocchio::urdf::buildModel(urdf.string(), model, false, true);
    pinocchio::urdf::buildGeom(model, urdf.string(), pinocchio::COLLISION, geometry,
                               std::vector<std::string>{repo_root().string()});
    std::set<std::string> frames;
    std::vector<collision::RetainedComponentCollisionBodyProjectionInput> bodies;
    for (const auto& object : geometry.geometryObjects) {
      const auto& frame = model.frames[object.parentFrame].name;
      if (frames.insert(frame).second) {
        bodies.push_back({core::ControllableComponentId("arm"), core::ModelInstanceId("robot"),
                          core::ModelRevision("model-1"), core::CollisionBodyRoleId(frame), 0,
                          frame});
      }
    }
    const std::vector<collision::RetainedComponentModelFrameProjectionInput> model_frames{
        {core::ControllableComponentId("arm"), core::ModelInstanceId("robot"),
         core::ModelRevision("model-1"), core::FrameRoleId("base"), "base_link"}};
    auto projected = ManyForgeCollisionEngine::project_retained_component_collision(
        shared, "base_link", bodies, model_frames);
    if (!projected.ok()) throw std::runtime_error("UR10e projection failed");
    projection = std::move(projected.value());
  }

  /// Where `frame` is in the cell (base_link) frame at kPose.
  [[nodiscard]] Eigen::Vector3d frame_in_cell(const std::string& frame) const {
    pinocchio::Data data(model);
    Eigen::VectorXd q = pinocchio::neutral(model);
    for (std::size_t i = 0; i < kJoints.size(); ++i) {
      const auto joint = model.getJointId(kJoints[i]);
      q[model.idx_qs[joint]] = kPose[i];
    }
    pinocchio::framesForwardKinematics(model, data, q);
    const auto cell = data.oMf[model.getFrameId("base_link")];
    return cell.actInv(data.oMf[model.getFrameId(frame)]).translation();
  }
};

const Ur10e& ur10e() {
  static const Ur10e loaded;
  return loaded;
}

/// A filled cube of points (1 cm apart) of half-size `half_m` around `centre`,
/// as the map core publishes it: an immutable tree, local AABB computed.
std::shared_ptr<const coal::OcTree> cube_map(const Eigen::Vector3d& centre, const double half_m) {
  const int steps = static_cast<int>(half_m / 0.01);
  std::vector<coal::Vec3s> points;
  for (int x = -steps; x <= steps; ++x)
    for (int y = -steps; y <= steps; ++y)
      for (int z = -steps; z <= steps; ++z)
        points.push_back(centre + 0.01 * Eigen::Vector3d(double(x), double(y), double(z)));
  return tree_of(points, 0.02);
}

std::shared_ptr<const coal::OcTree> far_map() { return cube_map({5.0, 5.0, 5.0}, 0.05); }

std::shared_ptr<const coal::OcTree> wrist_map() {
  return cube_map(ur10e().frame_in_cell("wrist_3_link"), 0.08);
}

core::Result<core::CollisionWorldSnapshot> build_world(
    const std::uint64_t revision, const bool with_map,
    std::vector<core::CollisionWorldBody> extra = {}) {
  core::CollisionWorldSnapshotBuilder builder;
  builder.set_publisher_id("occupancy-test").set_revision_id(revision);
  for (const auto& frame : ur10e().projection.component_model_frames) {
    builder.add_component_model_frame(frame);
  }
  for (const auto& body : ur10e().projection.component_bodies) builder.add_body(body);
  if (with_map) builder.add_body(occupancy_body({}, "base_link"));
  for (auto& body : extra) builder.add_body(std::move(body));
  return builder.build();
}

/// A world revision; with `source`, it holds the map body and reads `source`.
core::CollisionWorldSnapshot world(const std::uint64_t revision,
                                   std::shared_ptr<const core::IOccupancyMapSource> source) {
  auto built = build_world(revision, source != nullptr);
  if (!built.ok()) throw std::runtime_error("occupancy test world refused");
  built.value().occupancy_map_source = std::move(source);
  return std::move(built.value());
}

core::CollisionQuery query_at_pose(const core::CollisionWorldSnapshot& snapshot) {
  core::CollisionQuery query;
  query.query_id = "occupancy";
  query.collision_world_revision = snapshot.revision;
  query.robot_state.joint_names = kJoints;
  query.robot_state.positions_rad = kPose;
  return query;
}

core::CollisionResult check(ManyForgeCollisionEngine& engine,
                            const core::CollisionWorldSnapshot& snapshot) {
  return check(engine, snapshot, query_at_pose(snapshot));
}

core::RuntimeCollisionQueryResultView check_runtime(ManyForgeCollisionEngine& engine,
                                                    const core::CollisionWorldSnapshot& snapshot) {
  return engine.check_runtime(
      snapshot, {kPose, 0, kQueryBudgetNs, core::CollisionDistanceRequestMode::kNone, {}});
}

std::unique_ptr<ManyForgeCollisionEngine> fresh_engine(
    const ManyForgeCollisionEngine::SharedModelPtr& shared = ur10e().shared) {
  auto engine = std::make_unique<ManyForgeCollisionEngine>(
      shared, ManyForgeCollisionEngine::make_shared_scene_cache(shared));
  if (engine->prepare_runtime_query(kJoints) != core::RuntimeCollisionQueryPrepareStatus::kReady) {
    throw std::runtime_error("runtime query not prepared");
  }
  return engine;
}

TEST(OccupancyCollision, AnOccupiedVoxelOnALinkCollidesWithIt) {
  auto source = std::make_shared<MapSource>();
  source->publish(wrist_map());
  const auto mapped = world(1U, source);
  EXPECT_EQ(mapped.occupancy_map_count, 1);

  const auto engine = fresh_engine();
  const auto validated = check(*engine, mapped);
  ASSERT_EQ(validated.engine_status, core::CollisionEngineStatus::kOk);
  EXPECT_TRUE(validated.in_collision);
  EXPECT_TRUE(std::any_of(validated.normalized_pairs.begin(), validated.normalized_pairs.end(),
                          touches_map));
  EXPECT_EQ(validated.occupancy_map_revision, std::optional<std::uint64_t>(1U));

  // The observed runtime monitor sees the map too (maintainer decision).
  const auto tick = check_runtime(*engine, mapped);
  ASSERT_EQ(tick.engine_status, core::CollisionEngineStatus::kOk);
  EXPECT_EQ(tick.status, core::RuntimeCollisionQueryStatus::kCollision);
  EXPECT_TRUE(tick_touches_map(tick));
  EXPECT_EQ(tick.occupancy_map_revision, std::optional<std::uint64_t>(1U));

  // Fallback F2 (experimental): the hull of each mesh holds the mesh.
  const auto hull_engine = fresh_engine(ur10e().hulls);
  const auto hull_tick = check_runtime(*hull_engine, mapped);
  ASSERT_EQ(hull_tick.engine_status, core::CollisionEngineStatus::kOk);
  EXPECT_TRUE(tick_touches_map(hull_tick));
}

TEST(OccupancyCollision, NoMapAnEmptyMapOrAFarMapChangesNothing) {
  const auto engine = fresh_engine();
  const auto plain = check(*engine, world(1U, nullptr));
  ASSERT_EQ(plain.engine_status, core::CollisionEngineStatus::kOk);
  EXPECT_FALSE(plain.occupancy_map_revision.has_value());

  // The map body is there, its map empty (null tree): no map pair at all.
  auto source = std::make_shared<MapSource>();
  const auto mapped = world(2U, source);
  const auto empty = check(*engine, mapped);
  ASSERT_EQ(empty.engine_status, core::CollisionEngineStatus::kOk);
  EXPECT_EQ(empty.in_collision, plain.in_collision);
  EXPECT_EQ(empty.occupancy_map_revision, std::optional<std::uint64_t>(0U));
  EXPECT_EQ(check_runtime(*engine, mapped).status,
            check_runtime(*engine, world(1U, nullptr)).status);

  // Occupied voxels 5 m away; all space near the robot is unknown, and
  // unknown space never blocks.
  source->publish(far_map());
  const auto far = check(*engine, mapped);
  ASSERT_EQ(far.engine_status, core::CollisionEngineStatus::kOk);
  EXPECT_EQ(far.in_collision, plain.in_collision);
  EXPECT_TRUE(std::none_of(far.normalized_pairs.begin(), far.normalized_pairs.end(), touches_map));
  EXPECT_FALSE(tick_touches_map(check_runtime(*engine, mapped)));
}

TEST(OccupancyCollision, AMapUpdateNeitherChangesTheWorldNorRebuildsNorAllocatesOnTheTick) {
  SKIP_WITHOUT_ALLOCATION_COUNTS();
  auto source = std::make_shared<MapSource>();
  source->publish(far_map());
  const auto mapped = world(1U, source);
  const auto revision = mapped.revision;

  const auto engine = fresh_engine();
  // Bind the scene and run the query once, as the monitor does when armed.
  ASSERT_EQ(engine->prepare_runtime_snapshot(mapped), core::RuntimeCollisionQueryPrepareStatus::kReady);
  ASSERT_EQ(check_runtime(*engine, mapped).engine_status, core::CollisionEngineStatus::kOk);
  const auto builds = engine->internal_prepared_scene_build_count();
  const auto* scene = engine->internal_prepared_scene_identity();

  EXPECT_EQ(AllocationsDuring([&] { (void)check_runtime(*engine, mapped); }), 0U);

  // The map changes under the same world: an obstacle appears at the wrist
  // (the link meshes' first hit), moves, and leaves again.
  source->publish(wrist_map());
  core::RuntimeCollisionQueryResultView hit;
  EXPECT_EQ(AllocationsDuring([&] { hit = check_runtime(*engine, mapped); }), 0U);
  EXPECT_EQ(hit.status, core::RuntimeCollisionQueryStatus::kCollision);
  EXPECT_TRUE(tick_touches_map(hit));
  EXPECT_EQ(hit.occupancy_map_revision, std::optional<std::uint64_t>(2U));
  source->publish(wrist_map());
  EXPECT_EQ(AllocationsDuring([&] { (void)check_runtime(*engine, mapped); }), 0U);
  source->publish(far_map());
  core::RuntimeCollisionQueryResultView clear;
  EXPECT_EQ(AllocationsDuring([&] { clear = check_runtime(*engine, mapped); }), 0U);
  EXPECT_FALSE(tick_touches_map(clear));

  // Neither the world nor the prepared scene changed.
  EXPECT_EQ(mapped.revision.revision_id, revision.revision_id);
  EXPECT_EQ(mapped.revision.content_hash, revision.content_hash);
  EXPECT_EQ(engine->internal_prepared_scene_build_count(), builds);
  EXPECT_EQ(engine->internal_prepared_scene_identity(), scene);
}

TEST(OccupancyCollision, AQueryChecksTheRevisionItsPassPinned) {
  auto source = std::make_shared<MapSource>();
  source->publish(far_map());
  const auto pinned = source->Read();
  const auto mapped = world(1U, source);
  source->publish(wrist_map());  // Newer than the pass's pin.

  const auto engine = fresh_engine();
  auto query = query_at_pose(mapped);
  query.occupancy_map = pinned.Share();
  const auto at_pin = check(*engine, mapped, query);
  ASSERT_EQ(at_pin.engine_status, core::CollisionEngineStatus::kOk);
  EXPECT_TRUE(std::none_of(at_pin.normalized_pairs.begin(), at_pin.normalized_pairs.end(),
                           touches_map));
  EXPECT_EQ(at_pin.occupancy_map_revision, std::optional<std::uint64_t>(1U));

  // Unpinned, a query reads the newest map.
  const auto newest = check(*engine, mapped);
  EXPECT_TRUE(std::any_of(newest.normalized_pairs.begin(), newest.normalized_pairs.end(),
                          touches_map));
  EXPECT_EQ(newest.occupancy_map_revision, std::optional<std::uint64_t>(2U));
}

TEST(OccupancyCollision, TheBuilderTakesOneMapWhoseContentIsNeverTheWorlds) {
  auto with_hash = occupancy_body({}, "base_link");
  with_hash.geometries.front().source_hash = "sha256:" + std::string(64U, 'f');
  EXPECT_FALSE(build_world(1U, false, {with_hash}).ok());

  auto on_scene_object = occupancy_body({}, "base_link");
  on_scene_object.body_id = "scene/map/shape/0";
  on_scene_object.owner_kind = core::CollisionOwnerKind::kSceneResource;
  on_scene_object.geometries.front().body_id = on_scene_object.body_id;
  on_scene_object.geometries.front().owner_kind = on_scene_object.owner_kind;
  EXPECT_FALSE(build_world(1U, false, {on_scene_object}).ok());

  // The tree is in its body's frame: the geometry's local pose stays the
  // identity, as the planner projects it.
  auto offset = occupancy_body({}, "base_link");
  offset.geometries.front().local_pose.position_m = {0.1, 0.0, 0.0};
  EXPECT_FALSE(build_world(1U, false, {offset}).ok());

  // One map per cell (MoveIt's one shared tree).
  auto second = occupancy_body({}, "base_link");
  second.body_id = core::make_occupancy_collision_body_id(core::ControllableComponentId("second"));
  second.geometries.front().body_id = second.body_id;
  EXPECT_FALSE(build_world(1U, true, {second}).ok());

  // The map's presence is world content; its source and content never are.
  auto first = std::make_shared<MapSource>();
  auto other = std::make_shared<MapSource>();
  other->publish(wrist_map());
  EXPECT_EQ(world(1U, first).revision.content_hash, world(2U, other).revision.content_hash);
  EXPECT_NE(world(1U, first).revision.content_hash, world(1U, nullptr).revision.content_hash);
}

}  // namespace
