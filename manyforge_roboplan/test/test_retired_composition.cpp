#include "retired_composition_release.hpp"
#include <manyforge_core/testing/heap_resource_addressed_kernel.hpp>
#include <manyforge_core/sqlite_operation_journal.hpp>
#include <manyforge_roboplan/execution_host_support.hpp>
#include <manyforge_roboplan/retained_ros2_control_runtime_handle.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <atomic>
#include <stdexcept>
#include <unistd.h>
#include <string>
#include <variant>

namespace manyforge::roboplan_backend {
// The existing handle test peer observes the real close state under its mutex.
class RetainedRos2ControlRuntimeHandleTestAccess final {
 public:
  static bool Closing(const RetainedRos2ControlRuntimeHandle &handle) {
    std::lock_guard lock(handle.mutex_);
    return handle.closing_;
  }
  static bool ShutdownComplete(const RetainedRos2ControlRuntimeHandle &handle) {
    std::lock_guard lock(handle.mutex_);
    return handle.shutdown_complete_;
  }
};
namespace host_detail {
namespace {

// Real Composition trees use the same constructor as the host-composition
// ownership tests; runtime owners are installed explicitly by each case.
std::unique_ptr<Composition> View(const std::string &component) {
  return std::make_unique<Composition>(
      core::ControllableComponentId(component), nullptr, nullptr, nullptr, nullptr, nullptr,
      std::nullopt, std::nullopt, std::nullopt, CanonicalValue(nullptr), CanonicalValue(nullptr),
      nullptr, nullptr, core::ProjectionRevisionDTO{}, core::ActiveBundlePublicationGeneration(1U),
      std::nullopt, std::nullopt);
}

// Empty registration inventory is valid for these handle-only compositions;
// no execution engine or controller process is installed in this fixture.
// An empty-runtime Kernel must carry its exact bootstrap graph identity.
inline core::ResourceAddressedExecutionKernelConfig retirement_kernel_config() {
  core::ResourceAddressedExecutionKernelConfig config{
      core::ApplicationStartId{1U}, core::CellId("retired-test"), 16U};
  config.empty_runtime_retained_bundle_id = core::RetainedBundleId("retired-test-bundle");
  config.empty_runtime_graph_revision = core::GraphRevision("retired-test-graph");
  return config;
}

struct RetirementFixture : ::testing::Test {
  WallClock clock;
  SimpleScheduler scheduler;
  std::filesystem::path path = std::filesystem::temp_directory_path() /
      ("manyforge-retired-" + std::to_string(::getpid()) + ".sqlite");
  core::SqliteOperationJournal journal{path, core::CellId("retired-test"), 16U};
  std::unique_ptr<core::ResourceAddressedExecutionKernel> kernel =
      core::testing::make_heap_resource_addressed_kernel(
          {}, clock, scheduler, journal, retirement_kernel_config());
  std::mutex mutex;
  std::unique_ptr<Composition> active, prepared, failed, retired;
  std::set<core::IResolvedParticipantExecutionEngine *> retired_engines;
  const Composition *logged = nullptr;
  std::optional<RetiringOccupancyMap> retiring_map;
  int reclaimed = 0;

  void Release() {
    TryReleaseRetiredComposition(
        mutex, active, prepared, failed, retired, retired_engines, logged, retiring_map,
        [&] { return kernel.get(); },
        [](const Composition &view) {
          EXPECT_FALSE(view.runtime);
          EXPECT_FALSE(view.gripper_runtime);
          return std::set<core::IResolvedParticipantExecutionEngine *>{};
        },
        [](const Composition &view) {
          // These cases carry no controller process: only the root is needed.
          EXPECT_FALSE(view.controller_process);
          return std::vector<std::pair<int, const Composition *>>{{0, &view}};
        },
        [](const auto &) { ADD_FAILURE() << "unexpected controller retirement"; return true; },
        [&] { ++reclaimed; },
        [](bool condition, const char *message) { if (!condition) throw std::runtime_error(message); });
  }
  ~RetirementFixture() override {
    // Keep a retained test handle destructible if an assertion exits early.
    if (retired && retired->ros2_control_runtime_handle)
      static_cast<void>(retired->ros2_control_runtime_handle->SetOwnerShutdownTimeout(1'000'000'000));
    kernel.reset();
    journal.Close();
    std::error_code ec;
    std::filesystem::remove(path, ec);
    std::filesystem::remove(path.string() + "-wal", ec);
    std::filesystem::remove(path.string() + "-shm", ec);
  }
};

TEST_F(RetirementFixture, ProtectedRootsNeverCloseTheSharedHandle) {
  for (int root = 0; root < 3; ++root) {
    auto handle = RetainedRos2ControlRuntimeHandle::Create();
    ASSERT_TRUE(handle->SetOwnerShutdownTimeout(1'000'000'000).ok());
    retired = View("retired");
    retired->ros2_control_runtime_handle = handle;
    auto protected_view = View("protected");
    protected_view->ros2_control_runtime_handle = handle;
    auto *slot = root == 0 ? &active : root == 1 ? &prepared : &failed;
    *slot = std::move(protected_view);
    Release();
    EXPECT_FALSE(retired);
    EXPECT_FALSE(RetainedRos2ControlRuntimeHandleTestAccess::Closing(*handle));
    slot->reset();
  }
  EXPECT_EQ(reclaimed, 3);
}

TEST_F(RetirementFixture, FailedPreparedRootPinsSharedHandleAfterRetirement) {
  auto handle = RetainedRos2ControlRuntimeHandle::Create();
  ASSERT_TRUE(handle->SetOwnerShutdownTimeout(1'000'000'000).ok());
  const std::weak_ptr<RetainedRos2ControlRuntimeHandle> weak = handle;
  failed = View("failed-prepared");
  failed->ros2_control_runtime_handle = handle;
  retired = View("retired");
  retired->ros2_control_runtime_handle = handle;

  Release();
  EXPECT_FALSE(retired);
  EXPECT_EQ(reclaimed, 1);
  EXPECT_FALSE(RetainedRos2ControlRuntimeHandleTestAccess::Closing(*handle));
  handle.reset();
  EXPECT_FALSE(weak.expired());

  failed.reset();
  EXPECT_TRUE(weak.expired());
  Release();
  EXPECT_EQ(reclaimed, 2);
}

TEST_F(RetirementFixture, UniqueHandleQuiescesBeforeRetiredSlotReclaimed) {
  auto handle = RetainedRos2ControlRuntimeHandle::Create();
  ASSERT_TRUE(handle->SetOwnerShutdownTimeout(1'000'000'000).ok());
  retired = View("retired");
  retired->ros2_control_runtime_handle = handle;
  Release();
  // An owner-less handle has nothing to join: quiesce closes it and settles
  // without setting the all-owners-joined flag.
  EXPECT_TRUE(RetainedRos2ControlRuntimeHandleTestAccess::Closing(*handle));
  EXPECT_FALSE(retired);
  EXPECT_EQ(reclaimed, 1);
}

/// A map control nothing reads here but the planner feed's initial (empty)
/// encoding, which MakeOccupancyMapHost makes: only its lifetime matters.
class UnreadControl final : public IOccupancyMapControl {
 public:
  UnreadControl() {
    occupancy_map::Config config;
    config.frame = frame_;
    config.resolution_m = 0.05;
    config.min_m = {-1.0, -1.0, -1.0};
    config.max_m = {1.0, 1.0, 1.0};
    config.max_nodes = 1U << 16U;
    config.max_snapshots = 2U;
    auto created = occupancy_map::Map::Create(config);
    if (!std::holds_alternative<std::unique_ptr<occupancy_map::Map>>(created))
      throw std::runtime_error("occupancy map refused its configuration");
    map_ = std::move(std::get<std::unique_ptr<occupancy_map::Map>>(created));
  }
  [[nodiscard]] OccupancyMapView Read() const noexcept override { std::abort(); }
  [[nodiscard]] std::uint64_t Incarnation() const noexcept override { return 0U; }
  [[nodiscard]] std::size_t MaxSerializedBytes() const noexcept override { return 0U; }
  [[nodiscard]] occupancy_map::SnapshotPin Empty() const noexcept override {
    return map_->Empty();
  }
  [[nodiscard]] const std::string &Frame() const noexcept override { return frame_; }
  [[nodiscard]] CheckedOccupancyMask CheckMask(std::shared_ptr<const OccupancyMask>) const override {
    std::abort();
  }
  [[nodiscard]] OccupancyMaskRefusal SetMask(std::uint64_t, CheckedOccupancyMask) override {
    std::abort();
  }
  void SetMaskRequest(std::function<void()>) override {}
  [[nodiscard]] bool MasksSceneObjects() const override { return false; }
  std::uint64_t Clear() override { return 0U; }
  [[nodiscard]] std::uint64_t AppliedClear() const override { return 0U; }
  void Install() override {}
  void AfterCommit() noexcept override {}
  void Retire() override {}

 private:
  std::string frame_{"cell"};
  std::unique_ptr<occupancy_map::Map> map_;
};

/// A map as the host makes it (MakeOccupancyMapHost): its planner feed
/// holds the source, so the composition that carries it is itself a holder.
std::shared_ptr<OccupancyMapHost> RetiredMap(std::atomic<int> &wakes,
                                             std::weak_ptr<IOccupancyMapControl> *watched = nullptr) {
  auto control = std::make_shared<UnreadControl>();
  if (watched) *watched = control;
  auto made = MakeOccupancyMapHost(core::ControllableComponentId("map"), std::move(control),
                                   {[] { return std::int64_t{0}; }, [] { return false; }},
                                   [&wakes] { wakes.fetch_add(1); });
  EXPECT_TRUE(made.ok());
  return std::move(made.value());
}

// OD-649, SX DX-4847 (1): a Load to empty retires the map while the
// composition's own parts (here its planner feed; in the host also its
// projections, publishers and mask authority) still hold the source. The
// composition is released at once, with no outside event: only the source
// owner and the control wait in the retiring-map hold, and with no reader
// outside the composition the hold is released in the same pass, on this
// thread. A second retirement then finds the hold free; with one abandoned
// pass holding its world, only the hold waits, and the pass's return wakes
// the owner, whose next pass releases it.
TEST_F(RetirementFixture, ARetiredMapNeverHoldsItsOwnCompositionAndWaitsOnlyForOutsideReaders) {
  std::atomic<int> wakes = 0;
  {
    // A Load to empty, no reader outside the composition.
    std::weak_ptr<IOccupancyMapControl> control;
    auto map = RetiredMap(wakes, &control);
    ASSERT_TRUE(map->source->held());  // The feed holds it.
    map->source->StopIssuing();
    const std::weak_ptr<OccupancyMapHost> weak = map;
    retired = View("retired");
    retired->cell_occupancy_map = std::move(map);
    Release();
    EXPECT_FALSE(retired);
    EXPECT_EQ(reclaimed, 1);
    EXPECT_EQ(wakes.load(), 1);  // The feed was the last holder.
    EXPECT_FALSE(retiring_map);
    EXPECT_TRUE(weak.expired());
    EXPECT_TRUE(control.expired());
  }
  {
    // The next Load retires another map, read by one abandoned pass.
    std::weak_ptr<IOccupancyMapControl> control;
    auto map = RetiredMap(wakes, &control);
    auto pass_world = map->source->source();  // The pass's world.
    map->source->StopIssuing();
    const std::weak_ptr<OccupancyMapHost> weak = map;
    retired = View("retired");
    retired->cell_occupancy_map = std::move(map);
    Release();
    EXPECT_FALSE(retired);         // The composition never waits.
    EXPECT_EQ(reclaimed, 2);
    EXPECT_TRUE(weak.expired());   // Nor does its map's feed or authority.
    ASSERT_TRUE(retiring_map);     // Only the hold.
    EXPECT_FALSE(control.expired());
    EXPECT_EQ(wakes.load(), 1);
    std::thread pass([&] { pass_world.reset(); });  // The pass returns.
    pass.join();
    EXPECT_EQ(wakes.load(), 2);
    EXPECT_FALSE(control.expired());  // Its release only woke the owner.
    Release();                        // Woken: the owner thread settles.
    EXPECT_FALSE(retiring_map);
    EXPECT_TRUE(control.expired());
    EXPECT_EQ(reclaimed, 3);
  }
}

// A map the active composition keeps is not retiring: its held source
// keeps nothing.
TEST_F(RetirementFixture, AKeptMapDoesNotHoldTheRetiredComposition) {
  std::atomic<int> wakes = 0;
  const auto map = RetiredMap(wakes);
  active = View("active");
  active->cell_occupancy_map = map;
  retired = View("retired");
  retired->cell_occupancy_map = map;
  Release();
  EXPECT_FALSE(retired);
  EXPECT_EQ(reclaimed, 1);
  EXPECT_FALSE(retiring_map);  // Not retiring: no hold.
  EXPECT_TRUE(map->source->held());
  active.reset();
}


}  // namespace
}  // namespace host_detail
}  // namespace manyforge::roboplan_backend
