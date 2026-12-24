#include <gtest/gtest.h>

#include "collision_rule_test_helpers.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <functional>
#include <manyforge_core/execution_collision_support.hpp>
#include <manyforge_core/runtime_collision_lookahead_session.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_core/time/fake_clock.hpp>
#include <manyforge_core/time/manual_scheduler.hpp>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace manyforge::core {
namespace {

using ContactRuleDetails = link::ErrorDetailsExecutionAbortContactRuleT;
using LookaheadDetails = link::ErrorDetailsExecutionAbortLookaheadT;

class TestPublisher final : public ICollisionWorldSnapshotPublisher {
 public:
  CollisionWorldSnapshotPtr snapshot() const override { return bundle ? bundle->world : nullptr; }
  RuntimeCollisionQueryBundlePtr published_runtime_collision_query_bundle() const override {
    std::lock_guard<std::mutex> lock(mutex);
    return bundle;
  }

  mutable std::mutex mutex;
  RuntimeCollisionQueryBundlePtr bundle;
};

class TestLookaheadEngine final : public ICollisionQueryEngine {
 public:
  explicit TestLookaheadEngine(std::string context_id) {
    capability_.engine_id = "lookahead_test";
    capability_.engine_version = "test";
    capability_.library_lineage = "unit_test";
    capability_.supports_distance_query = true;
    capability_.supported_distance_request_modes = {
        CollisionDistanceRequestMode::kNone,
        CollisionDistanceRequestMode::kSelectedCollidingPairs,
        CollisionDistanceRequestMode::kAllCollidingPairs,
        CollisionDistanceRequestMode::kAllActivePairs};
    capability_.supports_penetration_depth = true;
    capability_.thread_safety = CollisionEngineThreadSafetyClass::kSingleContextExclusive;
    capability_.mutable_context_id = std::move(context_id);
    capability_.deterministic_ordering = true;
  }

  const CollisionEngineCapabilityDescriptor& capability() const override { return capability_; }

  RuntimeCollisionQueryPrepareStatus prepare_runtime_snapshot(
      const CollisionWorldSnapshot&) noexcept override {
    prepare_calls.fetch_add(1, std::memory_order_relaxed);
    return prepare_status;
  }

  CollisionResult check(const CollisionWorldSnapshot& snapshot, const CollisionQuery& query,
                        const CollisionPolicySnapshot&,
                        const CollisionCancellationToken&) override {
    check_calls.fetch_add(1, std::memory_order_relaxed);
    if (clock_to_advance != nullptr && simulated_query_duration_ns > 0) {
      clock_to_advance->advance(simulated_query_duration_ns);
    }
    auto selected_result =
        result_for_query ? result_for_query(query) : forced_result;
    if (selected_result.has_value()) {
      auto result = *selected_result;
      result.query_id = query.query_id;
      result.surface = query.surface;
      result.state_time_ns = query.state_time_ns;
      result.collision_world_revision = snapshot.revision;
      result.engine_id = capability_.engine_id;
      result.engine_version = capability_.engine_version;
      if (on_check) {
        on_check();
      }
      return result;
    }
    CollisionResult result;
    result.query_id = query.query_id;
    result.surface = query.surface;
    result.state_time_ns = query.state_time_ns;
    result.collision_world_revision = snapshot.revision;
    result.engine_id = capability_.engine_id;
    result.engine_version = capability_.engine_version;
    result.engine_status = CollisionEngineStatus::kOk;
    if (query.timeout_budget_ns && simulated_query_duration_ns > *query.timeout_budget_ns) {
      result.engine_status = CollisionEngineStatus::kTimeout;
      result.decision = CollisionDecisionResult::kInconclusiveFail;
      result.raw_diagnostics["simulated_query_duration_ns"] =
          std::to_string(simulated_query_duration_ns);
      if (on_check) {
        on_check();
      }
      return result;
    }
    if (collision_local_waypoint && query.waypoint_index == collision_local_waypoint) {
      result.in_collision = true;
      result.normalized_pairs = {collision_pair};
      result.pair_clearances = {CollisionPairClearance{collision_pair, collision_clearance_m}};
      result.min_clearance_m = collision_clearance_m;
      result.min_clearance_pair = collision_pair;
      result.decision = CollisionDecisionResult::kFail;
    } else {
      result.decision = CollisionDecisionResult::kPass;
    }
    if (on_check) {
      on_check();
    }
    return result;
  }

  std::string engine_id() const override { return capability_.engine_id; }
  std::string engine_version() const override { return capability_.engine_version; }

  CollisionEngineCapabilityDescriptor capability_;
  std::optional<std::int64_t> collision_local_waypoint;
  CollisionPairId collision_pair{"robot", "obstacle"};
  double collision_clearance_m = -0.001;
  std::optional<CollisionResult> forced_result;
  std::function<std::optional<CollisionResult>(const CollisionQuery&)>
      result_for_query;
  std::function<void()> on_check;
  std::atomic<std::uint64_t> prepare_calls{0};
  std::atomic<std::uint64_t> check_calls{0};
  FakeClock* clock_to_advance = nullptr;
  std::int64_t simulated_query_duration_ns = 0;
  RuntimeCollisionQueryPrepareStatus prepare_status =
      RuntimeCollisionQueryPrepareStatus::kUnsupported;
};

TrajectoryDTO trajectory() {
  TrajectoryDTO value;
  value.joint_names = {"j1"};
  value.waypoints = {
      TrajectoryWaypointDTO{0.0, {0.0}, {}, {}}, TrajectoryWaypointDTO{0.1, {0.1}, {}, {}},
      TrajectoryWaypointDTO{0.2, {0.2}, {}, {}}, TrajectoryWaypointDTO{0.3, {0.3}, {}, {}},
      TrajectoryWaypointDTO{0.4, {0.4}, {}, {}},
  };
  return value;
}

RuntimeCollisionQueryBundlePtr make_bundle(std::uint64_t revision,
                                           CollisionPolicySnapshot policy) {
  auto world = std::make_shared<CollisionWorldSnapshot>();
  world->revision = {revision, "world-" + std::to_string(revision)};
  world->snapshot_format_version = 1;
  return build_runtime_collision_query_bundle(
      CollisionWorldPolicySnapshotBundle{world, std::move(policy)});
}

RuntimeCollisionQueryBundlePtr make_bundle(std::uint64_t revision) {
  CollisionPolicySnapshot policy;
  policy.policy_id = "free";
  policy.revision = {1, "policy"};
  return make_bundle(revision, std::move(policy));
}

ProjectionRevisionDTO make_projection_revision(
    std::uint64_t revision, char content_digit = '2',
    std::string retained_bundle_id = "bundle:lookahead",
    std::string graph_revision = "graph:lookahead",
    char scene_digit = '1') {
  return ProjectionRevisionDTO{
      RetainedBundleId(std::move(retained_bundle_id)),
      GraphRevision(std::move(graph_revision)),
      SceneRevision{SceneId("sha256:" + std::string(64U, scene_digit)), revision,
                    ContentDigest("sha256:" +
                                  std::string(64U, content_digit))}};
}

RuntimeCollisionQueryBundlePtr with_projection_revision(
    RuntimeCollisionQueryBundlePtr source, ProjectionRevisionDTO revision) {
  auto bundle = std::make_shared<RuntimeCollisionQueryBundle>(*source);
  bundle->projection_revision = std::move(revision);
  return bundle;
}

RuntimeCollisionQueryBundlePtr with_contact_world_bodies(
    RuntimeCollisionQueryBundlePtr source) {
  auto bundle = std::make_shared<RuntimeCollisionQueryBundle>(*source);
  auto world = std::make_shared<CollisionWorldSnapshot>(*source->world);
  CollisionWorldBody object;
  object.body_id = "scene/part/shape/0";
  CollisionWorldBody finger;
  finger.body_id =
      "component/arm/model/arm_model/body/finger_left/collision/0";
  world->bodies = {std::move(object), std::move(finger)};
  world->body_count = static_cast<std::int64_t>(world->bodies.size());
  bundle->world = std::move(world);
  return bundle;
}

CollisionResult support_contact_result(const CollisionPairId& pair,
                                       double signed_clearance_m) {
  CollisionResult result;
  result.in_collision = true;
  result.normalized_pairs = {pair};
  result.pair_clearances = {{pair, signed_clearance_m}};
  result.min_clearance_m = signed_clearance_m;
  result.min_clearance_pair = pair;
  result.engine_status = CollisionEngineStatus::kOk;
  result.decision = CollisionDecisionResult::kFail;
  return result;
}

RuntimeContactReleaseStateSnapshot active_contact_release_state(
    const RuntimeCollisionQueryBundlePtr& bundle, double depth_m) {
  RuntimeContactReleaseStateSnapshot snapshot;
  snapshot.valid = bundle && bundle->policy_index &&
                   bundle->policy_index->contact_rule_index.size() == 1;
  if (!snapshot.valid) {
    return snapshot;
  }
  snapshot.binding_owner = bundle;
  snapshot.count = 1;
  auto& entry = snapshot.entries[0];
  entry.pair = &bundle->policy_index->contact_rule_index.begin()->first;
  entry.support_state = SupportContactEvaluationState::kContactActive;
  entry.release_state.initialized = true;
  entry.release_state.started_in_contact = true;
  entry.release_state.in_contact = true;
  entry.release_state.initial_depth_m = depth_m;
  entry.release_state.previous_depth_m = depth_m;
  entry.release_state.best_depth_m = depth_m;
  return snapshot;
}

RuntimeContactReleaseStateSnapshot clear_contact_release_state(
    const RuntimeCollisionQueryBundlePtr& bundle) {
  RuntimeContactReleaseStateSnapshot snapshot;
  snapshot.valid = bundle && bundle->policy_index &&
                   bundle->policy_index->contact_rule_index.size() == 1;
  if (!snapshot.valid) {
    return snapshot;
  }
  snapshot.binding_owner = bundle;
  snapshot.count = 1;
  auto& entry = snapshot.entries[0];
  entry.pair = &bundle->policy_index->contact_rule_index.begin()->first;
  entry.support_state = SupportContactEvaluationState::kNotInContact;
  entry.release_state.initialized = true;
  entry.release_state.started_in_contact = false;
  entry.release_state.in_contact = false;
  return snapshot;
}

RuntimeContactReleaseStateSnapshot separated_contact_release_state(
    const RuntimeCollisionQueryBundlePtr& bundle, double initial_depth_m,
    double previous_depth_m) {
  RuntimeContactReleaseStateSnapshot snapshot;
  snapshot.valid = bundle && bundle->policy_index &&
                   bundle->policy_index->contact_rule_index.size() == 1;
  if (!snapshot.valid) {
    return snapshot;
  }
  snapshot.binding_owner = bundle;
  snapshot.count = 1;
  auto& entry = snapshot.entries[0];
  entry.pair = &bundle->policy_index->contact_rule_index.begin()->first;
  entry.support_state = SupportContactEvaluationState::kSeparated;
  entry.release_state.initialized = true;
  entry.release_state.started_in_contact = true;
  entry.release_state.in_contact = false;
  entry.release_state.separated = true;
  entry.release_state.initial_depth_m = initial_depth_m;
  entry.release_state.previous_depth_m = previous_depth_m;
  entry.release_state.best_depth_m = 0.0;
  return snapshot;
}

struct ResultSink {
  void push(RuntimeCollisionLookaheadResult value) {
    std::lock_guard<std::mutex> lock(mutex);
    result = std::move(value);
    cv.notify_all();
  }

  RuntimeCollisionLookaheadResult wait() {
    std::unique_lock<std::mutex> lock(mutex);
    if (!cv.wait_for(lock, std::chrono::seconds(2), [this]() { return result.has_value(); })) {
      ADD_FAILURE() << "lookahead result callback timed out";
      return {};
    }
    return *result;
  }

  std::mutex mutex;
  std::condition_variable cv;
  std::optional<RuntimeCollisionLookaheadResult> result;
};

struct ResultHistory {
  void push(RuntimeCollisionLookaheadResult value) {
    std::lock_guard<std::mutex> lock(mutex);
    results.push_back(std::move(value));
    cv.notify_all();
  }

  bool wait_for_size(std::size_t count) {
    std::unique_lock<std::mutex> lock(mutex);
    return cv.wait_for(lock, std::chrono::seconds(2),
                       [&]() { return results.size() >= count; });
  }

  std::mutex mutex;
  std::condition_variable cv;
  std::vector<RuntimeCollisionLookaheadResult> results;
};

RuntimeCollisionLookaheadSession::AuthorityCallback accept_test_authority() {
  return [](const RuntimeCollisionLookaheadSession*,
            RuntimeCollisionLookaheadResult&) {
    return RuntimeCollisionLookaheadAuthorityDisposition::kAccepted;
  };
}

// Schedules through ManualScheduler and records the host containment that a
// production scheduler would hand to the addressed Kernel.
class FaultRecordingScheduler final : public IScheduler {
 public:
  ScheduleHandle schedule(TimePoint deadline, std::function<void()> callback,
                          SchedulerPriority priority = SchedulerPriority::Lifecycle) override {
    return inner.schedule(deadline, std::move(callback), priority);
  }
  void cancel(ScheduleHandle handle) override { inner.cancel(handle); }
  void contain_safety_path_fault(std::string_view reason_code) noexcept override {
    std::lock_guard<std::mutex> lock(mutex);
    reasons.emplace_back(reason_code);
    cv.notify_all();
  }

  std::vector<std::string> wait_for_reasons(std::size_t count) {
    std::unique_lock<std::mutex> lock(mutex);
    if (!cv.wait_for(lock, std::chrono::seconds(2), [&] { return reasons.size() >= count; })) {
      ADD_FAILURE() << "lookahead fault containment timed out";
    }
    return reasons;
  }

  ManualScheduler inner;
  std::mutex mutex;
  std::condition_variable cv;
  std::vector<std::string> reasons;
};

TrajectoryDTO dense_trajectory(std::size_t waypoint_count,
                               double step_s = 0.01) {
  TrajectoryDTO value;
  value.joint_names = {"j1"};
  value.waypoints.reserve(waypoint_count);
  for (std::size_t index = 0; index < waypoint_count; ++index) {
    const auto time_s = static_cast<double>(index) * step_s;
    value.waypoints.push_back(
        TrajectoryWaypointDTO{time_s, {time_s}, {}, {}});
  }
  return value;
}

bool request_until_started(
    RuntimeCollisionLookaheadSession& session, FakeClock& clock,
    TestPublisher& publisher,
    const RuntimeContactReleaseStateSnapshot& contact_state = {}) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (std::chrono::steady_clock::now() < deadline) {
    const auto status = session.status();
    if (status.jobs_started_total > 0) {
      return true;
    }
    if (!status.permit_pending) {
      session.request(clock.now(),
                      publisher.published_runtime_collision_query_bundle(),
                      contact_state);
    }
    // request() is non-blocking by contract. If its try-lock races the worker
    // parking, the next immediate clear tick retries the latest request instead
    // of making the runtime-safety thread wait.
    std::this_thread::yield();
  }
  return false;
}

RuntimeCollisionLookaheadResult run_bounded_handoff_case(
    double final_penetration_m) {
  const CollisionPairId pair{"gripper", "object"};
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  CollisionPolicySnapshot policy;
  policy.policy_id = "bounded-lookahead-handoff";
  policy.revision = {10, "bounded-lookahead-handoff"};
  // Whole-move contact with a 5 mm depth limit.
  testing::add_contact_rule(
      policy, testing::contact_rule(pair, 0.005, std::nullopt, "bounded-lookahead-handoff"));
  publisher.bundle = make_bundle(10, std::move(policy));

  ExecutionProgressPublication progress(
      ExecutionProgressSourceKind::kBackendCommanded,
      ExecutionProgressAuthorityProfile::kCommandedSimulation, "isaac", 0);
  EXPECT_TRUE(progress.publish(3, 0, clock.now(), clock.now()).published);

  auto engine =
      std::make_shared<TestLookaheadEngine>("bounded-lookahead-handoff");
  const std::array<std::optional<double>, 4> penetration_by_waypoint{
      0.003, std::nullopt, 0.002, final_penetration_m};
  engine->result_for_query =
      [pair, penetration_by_waypoint](const CollisionQuery& query)
      -> std::optional<CollisionResult> {
    if (!query.waypoint_index.has_value() || *query.waypoint_index < 0 ||
        static_cast<std::size_t>(*query.waypoint_index) >=
            penetration_by_waypoint.size()) {
      return std::nullopt;
    }
    const auto depth = penetration_by_waypoint[static_cast<std::size_t>(
        *query.waypoint_index)];
    if (!depth.has_value()) {
      return std::nullopt;
    }
    return support_contact_result(pair, -*depth);
  };

  ResultSink sink;
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  config.horizon_ns = 400'000'000;
  config.max_samples = 4;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&sink](const RuntimeCollisionLookaheadSession*,
              RuntimeCollisionLookaheadResult result) {
        sink.push(std::move(result));
      },
      accept_test_authority());
  session.arm(42, 3, std::make_shared<const TrajectoryDTO>(trajectory()));

  // This is the state an immediate RuntimeCollisionQuerySession publishes
  // after its first clear bounded-contact tick. Any configured allowed pair
  // may first appear later, disappear, reappear, and remain at the end while
  // under the cap; bounded mode has no initial-set or recontact restriction.
  const auto entering_state = clear_contact_release_state(publisher.bundle);
  EXPECT_TRUE(entering_state.valid);
  if (!request_until_started(session, clock, publisher, entering_state)) {
    ADD_FAILURE() << "bounded lookahead handoff request did not start";
    return {};
  }
  return sink.wait();
}

TEST(RuntimeCollisionLookaheadSelectionTest,
     PreservesFittingSourceKnotsAndSamplesTheExactTimeHorizon) {
  const auto fitting =
      select_runtime_collision_lookahead_samples(trajectory(), 50'000'000, 200'000'000, 3);
  ASSERT_EQ(fitting.termination, RuntimeCollisionLookaheadTermination::kTimeHorizon);
  EXPECT_FALSE(fitting.sampling_reduced);
  EXPECT_EQ(fitting.eligible_source_waypoints, 2u);
  EXPECT_EQ(fitting.sample_times_ns,
            (std::vector<std::int64_t>{100'000'000, 200'000'000, 250'000'000}));
  EXPECT_EQ(fitting.source_waypoint_indices,
            (std::vector<std::int64_t>{1, 2, -1}));
  ASSERT_EQ(fitting.original_trajectory_sample_fractions.size(), 3u);
  EXPECT_DOUBLE_EQ(fitting.original_trajectory_sample_fractions[0], 0.25);
  EXPECT_DOUBLE_EQ(fitting.original_trajectory_sample_fractions[1], 0.5);
  EXPECT_DOUBLE_EQ(fitting.original_trajectory_sample_fractions[2], 0.625);
  EXPECT_EQ(fitting.covered_until_time_ns, 250'000'000);

  const auto reduced =
      select_runtime_collision_lookahead_samples(trajectory(), 50'000'000, 300'000'000, 2);
  EXPECT_EQ(reduced.termination, RuntimeCollisionLookaheadTermination::kTimeHorizon);
  EXPECT_TRUE(reduced.sampling_reduced);
  EXPECT_EQ(reduced.sample_times_ns,
            (std::vector<std::int64_t>{125'000'000, 350'000'000}));
  EXPECT_EQ(reduced.source_waypoint_indices,
            (std::vector<std::int64_t>{-1, -1}));
  EXPECT_EQ(reduced.covered_until_time_ns, 350'000'000);
}

// OD-658: a joined path's successor rules govern it from the hand-over knot,
// and a contact rule's end window ("from fraction f of the move") runs over
// the successor's own part, from that knot to the end: the whole path's 0.75
// is the successor's 0.5.
TEST(RuntimeCollisionLookaheadSelectionTest, AJoinedPathsWindowFractionsStartAtTheHandOverKnot) {
  const auto joined =
      select_runtime_collision_lookahead_samples(trajectory(), 150'000'000, 200'000'000, 3, 2U);
  ASSERT_EQ(joined.termination, RuntimeCollisionLookaheadTermination::kTimeHorizon);
  EXPECT_EQ(joined.sample_times_ns,
            (std::vector<std::int64_t>{200'000'000, 300'000'000, 350'000'000}));
  ASSERT_EQ(joined.original_trajectory_sample_fractions.size(), 3u);
  EXPECT_DOUBLE_EQ(joined.original_trajectory_sample_fractions[0], 0.0);
  EXPECT_DOUBLE_EQ(joined.original_trajectory_sample_fractions[1], 0.5);
  EXPECT_DOUBLE_EQ(joined.original_trajectory_sample_fractions[2], 0.75);
  const auto whole =
      select_runtime_collision_lookahead_samples(trajectory(), 150'000'000, 200'000'000, 3);
  EXPECT_DOUBLE_EQ(whole.original_trajectory_sample_fractions[2], 0.875);
  // The knot must leave the successor a part.
  const auto outside =
      select_runtime_collision_lookahead_samples(trajectory(), 150'000'000, 200'000'000, 3, 5U);
  EXPECT_EQ(outside.error_reason, ErrorReason::lookahead_selection_invalid_arguments);
  EXPECT_THROW(static_cast<void>(RuntimeCollisionLookaheadSession::prepare_arm(
                   1U, 0U, std::make_shared<const TrajectoryDTO>(trajectory()), {}, 5U)),
               ProblemError);
}

TEST(RuntimeCollisionLookaheadSelectionTest, ReusedOutputDoesNotRetainSamplesFromThePreviousCursor) {
  RuntimeCollisionLookaheadSelection output;
  select_runtime_collision_lookahead_samples(trajectory(), 50'000'000, 200'000'000, 3, output);
  ASSERT_EQ(output.trajectory.waypoints.size(), 3u);

  select_runtime_collision_lookahead_samples(trajectory(), 350'000'000,
                                             200'000'000, 2, output);

  EXPECT_EQ(output.termination, RuntimeCollisionLookaheadTermination::kTrajectoryEnd);
  EXPECT_EQ(output.source_waypoint_indices,
            (std::vector<std::int64_t>{-1, 4}));
  ASSERT_EQ(output.trajectory.waypoints.size(), 2u);
  EXPECT_DOUBLE_EQ(output.trajectory.waypoints.back().time_from_start_s, 0.4);
}

TEST(RuntimeCollisionLookaheadSelectionTest,
     SparseTrajectoryPreservesEverySourceKnotAndFillsUnusedCapacity) {
  const auto sparse = dense_trajectory(3, 1.0);
  const auto selection =
      select_runtime_collision_lookahead_samples(sparse, 0, 2'000'000'000, 8);

  ASSERT_EQ(selection.termination,
            RuntimeCollisionLookaheadTermination::kTrajectoryEnd);
  EXPECT_FALSE(selection.sampling_reduced);
  EXPECT_EQ(selection.eligible_source_waypoints, 2u);
  ASSERT_EQ(selection.sample_times_ns.size(), 8u);
  EXPECT_TRUE(std::binary_search(selection.sample_times_ns.begin(),
                                 selection.sample_times_ns.end(),
                                 1'000'000'000));
  EXPECT_EQ(selection.sample_times_ns.back(), 2'000'000'000);
  EXPECT_TRUE(std::adjacent_find(selection.sample_times_ns.begin(),
                                 selection.sample_times_ns.end()) ==
              selection.sample_times_ns.end());
}

TEST(RuntimeCollisionLookaheadSelectionTest,
     SparseSourceKnotsOverlappingQuadraticTargetsStillFillTheSampleCap) {
  TrajectoryDTO sparse;
  sparse.joint_names = {"j1"};
  // These knots intentionally overlap the K=8 quadratic schedule that used
  // to supply too few distinct extras after mandatory-knot merging.
  for (const auto time_s : {0.0, 0.03125, 0.125, 0.28125, 2.0}) {
    sparse.waypoints.push_back(
        TrajectoryWaypointDTO{time_s, {time_s}, {}, {}});
  }

  const auto selection = select_runtime_collision_lookahead_samples(
      sparse, 0, 2'000'000'000, 8);

  ASSERT_EQ(selection.termination,
            RuntimeCollisionLookaheadTermination::kTrajectoryEnd);
  ASSERT_EQ(selection.sample_times_ns.size(), 8u);
  EXPECT_TRUE(std::adjacent_find(selection.sample_times_ns.begin(),
                                 selection.sample_times_ns.end()) ==
              selection.sample_times_ns.end());
  for (const auto required_ns :
       {31'250'000LL, 125'000'000LL, 281'250'000LL, 2'000'000'000LL}) {
    EXPECT_TRUE(std::binary_search(selection.sample_times_ns.begin(),
                                   selection.sample_times_ns.end(),
                                   required_ns));
  }
}

TEST(RuntimeCollisionLookaheadSelectionTest,
     DenseTrajectoryUsesSixteenFrontLoadedSamplesThroughExactEndpoint) {
  const auto dense = dense_trajectory(101, 0.01);
  const auto selection =
      select_runtime_collision_lookahead_samples(dense, 0, 1'000'000'000, 16);

  ASSERT_EQ(selection.sample_times_ns.size(), 16u);
  EXPECT_TRUE(selection.sampling_reduced);
  EXPECT_EQ(selection.eligible_source_waypoints, 100u);
  EXPECT_EQ(selection.sample_times_ns.back(), 1'000'000'000);
  EXPECT_LT(selection.sample_times_ns[1] - selection.sample_times_ns[0],
            selection.sample_times_ns[15] - selection.sample_times_ns[14]);
  EXPECT_TRUE(std::is_sorted(selection.sample_times_ns.begin(),
                             selection.sample_times_ns.end()));
}

TEST(RuntimeCollisionLookaheadSelectionTest,
     ExactSourceEndpointAndShortRemainderRetainTimeDefinedExtent) {
  const auto exact =
      select_runtime_collision_lookahead_samples(trajectory(), 0, 200'000'000, 2);
  EXPECT_EQ(exact.sample_times_ns,
            (std::vector<std::int64_t>{100'000'000, 200'000'000}));
  EXPECT_EQ(exact.source_waypoint_indices,
            (std::vector<std::int64_t>{1, 2}));

  const auto short_remainder = select_runtime_collision_lookahead_samples(
      trajectory(), 350'000'000, 2'000'000'000, 2);
  ASSERT_EQ(short_remainder.termination,
            RuntimeCollisionLookaheadTermination::kTrajectoryEnd);
  EXPECT_EQ(short_remainder.sample_times_ns.back(), 400'000'000);
  EXPECT_EQ(short_remainder.covered_until_time_ns, 400'000'000);
  EXPECT_TRUE(short_remainder.reaches_trajectory_end);
}

TEST(RuntimeCollisionLookaheadSelectionTest,
     CursorBetweenKnotsNeverSelectsPastOrDuplicateTimes) {
  const auto selection = select_runtime_collision_lookahead_samples(
      trajectory(), 155'000'000, 175'000'000, 4);
  ASSERT_FALSE(selection.sample_times_ns.empty());
  EXPECT_GT(selection.sample_times_ns.front(), 155'000'000);
  EXPECT_EQ(selection.sample_times_ns.back(), 330'000'000);
  EXPECT_TRUE(std::adjacent_find(selection.sample_times_ns.begin(),
                                 selection.sample_times_ns.end()) ==
              selection.sample_times_ns.end());
}

TEST(RuntimeCollisionLookaheadSelectionTest,
     MalformedAndNonFiniteTrajectoryInputsFailClosed) {
  auto nonfinite = trajectory();
  nonfinite.waypoints[2].positions_rad[0] =
      std::numeric_limits<double>::quiet_NaN();
  const auto invalid = select_runtime_collision_lookahead_samples(
      nonfinite, 0, 200'000'000, 4);
  EXPECT_EQ(invalid.termination,
            RuntimeCollisionLookaheadTermination::kInvalidInput);
  EXPECT_EQ(invalid.error_reason, ErrorReason::lookahead_trajectory_malformed);

  auto regressing = trajectory();
  regressing.waypoints[2].time_from_start_s = 0.05;
  EXPECT_EQ(select_runtime_collision_lookahead_samples(
                regressing, 0, 200'000'000, 4)
                .termination,
            RuntimeCollisionLookaheadTermination::kInvalidInput);

  const auto undersized_cap = select_runtime_collision_lookahead_samples(
      trajectory(), 0, 200'000'000, 1);
  EXPECT_EQ(undersized_cap.termination,
            RuntimeCollisionLookaheadTermination::kInvalidInput);
  EXPECT_EQ(undersized_cap.error_reason, ErrorReason::lookahead_selection_invalid_arguments);
}

TEST(RuntimeCollisionLookaheadSelectionTest,
     DenseOracleCanIdentifyAnIntentionallyUnexaminedSourceState) {
  const auto dense = dense_trajectory(101, 0.01);
  const auto selection =
      select_runtime_collision_lookahead_samples(dense, 0, 1'000'000'000, 8);
  ASSERT_TRUE(selection.sampling_reduced);
  const auto oracle_collision_time_ns = 500'000'000;
  EXPECT_FALSE(std::binary_search(selection.sample_times_ns.begin(),
                                  selection.sample_times_ns.end(),
                                  oracle_collision_time_ns));
  EXPECT_EQ(selection.covered_until_time_ns, 1'000'000'000);
  // The endpoint proves the sampled time extent only. This deliberately
  // unexamined dense-oracle state prevents a continuous-clearance claim.
}

// The moving robot's joint j1 and another component's joint j2, which the
// accepted trajectory carries at 0.
TrajectoryDTO trajectory_beside_another_component() {
  TrajectoryDTO value;
  value.joint_names = {"j1", "j2"};
  value.waypoints = {
      TrajectoryWaypointDTO{0.0, {0.0, 0.0}, {}, {}}, TrajectoryWaypointDTO{0.1, {0.1, 0.0}, {}, {}},
      TrajectoryWaypointDTO{0.2, {0.2, 0.0}, {}, {}}, TrajectoryWaypointDTO{0.3, {0.3, 0.0}, {}, {}},
      TrajectoryWaypointDTO{0.4, {0.4, 0.0}, {}, {}},
  };
  return value;
}

struct AnotherComponent final {
  std::shared_ptr<ObservedRobotStatePublication> publication{
      std::make_shared<ObservedRobotStatePublication>(
          std::vector<std::string>{"j2"},
          std::vector<ObservedRobotStateSourceConfig>{ObservedRobotStateSourceConfig{
              ObservedRobotStateSourceKind::kCommandedState, "peer",
              ObservedRobotStateAuthorityProfile::kCommandedSimulation, 0}})};
  std::shared_ptr<ComponentStreamStaleFlag> stream_stale{
      std::make_shared<ComponentStreamStaleFlag>()};

  [[nodiscard]] std::vector<BoundCellModelStateSource> bound(const TrajectoryDTO& curve) const {
    const std::vector<std::string> own{"j1"};
    return bind_cell_model_state(
        CellModelStateSources{{ControllableComponentId("robot_b"), publication, stream_stale}},
        curve.joint_names, own);
  }
  [[nodiscard]] bool publish(double position, std::int64_t now_ns) const {
    const std::vector<std::string> names{"j2"};
    const std::vector<double> positions{position};
    return publication
        ->publish(ObservedRobotStateSourceKind::kCommandedState, names, positions, {}, now_ns,
                  now_ns)
        .published;
  }
};

TEST(RuntimeCollisionLookaheadSessionTest, EverySampleHasTheOtherComponentWhereItIsNow) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  publisher.bundle = make_bundle(10);
  ExecutionProgressPublication progress(ExecutionProgressSourceKind::kBackendCommanded,
                                        ExecutionProgressAuthorityProfile::kCommandedSimulation,
                                        "isaac", 0);
  ASSERT_TRUE(progress.publish(3, 50'000'000, clock.now(), clock.now()).published);
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-1");
  std::mutex queried_mutex;
  std::vector<std::vector<double>> queried;
  engine->result_for_query = [&](const CollisionQuery& query) -> std::optional<CollisionResult> {
    std::lock_guard<std::mutex> lock(queried_mutex);
    queried.push_back(query.robot_state.positions_rad);
    return std::nullopt;
  };
  ResultSink sink;
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  config.horizon_ns = 300'000'000;
  config.max_samples = 4;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&sink](const RuntimeCollisionLookaheadSession*, RuntimeCollisionLookaheadResult result) {
        sink.push(std::move(result));
      }, accept_test_authority());
  const auto curve =
      std::make_shared<const TrajectoryDTO>(trajectory_beside_another_component());
  const AnotherComponent other;
  // Armed while the other component was at 0.4; it has moved to 0.9 since.
  ASSERT_TRUE(other.publish(0.4, clock.now()));
  session.arm(42, 3, curve, other.bound(*curve));
  ASSERT_TRUE(other.publish(0.9, clock.now()));
  ASSERT_TRUE(request_until_started(session, clock, publisher));

  const auto result = sink.wait();
  EXPECT_EQ(result.status, RuntimeCollisionLookaheadResultStatus::kClear);
  std::lock_guard<std::mutex> lock(queried_mutex);
  ASSERT_FALSE(queried.empty());
  for (const auto& positions : queried) {
    ASSERT_EQ(positions.size(), 2U);
    EXPECT_GT(positions[0], 0.0);
    EXPECT_DOUBLE_EQ(positions[1], 0.9);
  }
  // The accepted trajectory itself is not rewritten.
  EXPECT_DOUBLE_EQ(curve->waypoints[2].positions_rad[1], 0.0);
}

TEST(RuntimeCollisionLookaheadSessionTest, AnotherComponentsLostStateEndsTheCycleUnchecked) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  publisher.bundle = make_bundle(10);
  ExecutionProgressPublication progress(ExecutionProgressSourceKind::kBackendCommanded,
                                        ExecutionProgressAuthorityProfile::kCommandedSimulation,
                                        "isaac", 0);
  ASSERT_TRUE(progress.publish(3, 50'000'000, clock.now(), clock.now()).published);
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-1");
  ResultSink sink;
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  config.horizon_ns = 300'000'000;
  config.max_samples = 4;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&sink](const RuntimeCollisionLookaheadSession*, RuntimeCollisionLookaheadResult result) {
        sink.push(std::move(result));
      }, accept_test_authority());
  const auto curve =
      std::make_shared<const TrajectoryDTO>(trajectory_beside_another_component());
  const AnotherComponent other;
  ASSERT_TRUE(other.publish(0.4, clock.now()));
  other.stream_stale->value.store(true);
  session.arm(42, 3, curve, other.bound(*curve));
  ASSERT_TRUE(request_until_started(session, clock, publisher));

  // That component's stream condition, naming the component; nothing was
  // checked.
  const auto result = sink.wait();
  EXPECT_EQ(result.status, RuntimeCollisionLookaheadResultStatus::kInconclusive);
  EXPECT_EQ(result.reason, ErrorReason::component_stream_stale);
  EXPECT_EQ(result.details.peer_component_id, "robot_b");
  EXPECT_EQ(engine->check_calls.load(), 0U);
}

TEST(RuntimeCollisionLookaheadSessionTest, MapsEarliestFailureBackToOriginalTrajectoryIndex) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  publisher.bundle = make_bundle(10);
  ExecutionProgressPublication progress(ExecutionProgressSourceKind::kBackendCommanded,
                                        ExecutionProgressAuthorityProfile::kCommandedSimulation,
                                        "isaac", 0);
  ASSERT_TRUE(progress.publish(3, 50'000'000, clock.now(), clock.now()).published);
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-1");
  engine->collision_local_waypoint = 1;
  ResultSink sink;
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  config.horizon_ns = 300'000'000;
  config.max_samples = 4;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&sink](const RuntimeCollisionLookaheadSession*, RuntimeCollisionLookaheadResult result) {
        sink.push(std::move(result));
      }, accept_test_authority());
  session.arm(42, 3, std::make_shared<const TrajectoryDTO>(trajectory()));
  ASSERT_TRUE(request_until_started(session, clock, publisher));

  const auto result = sink.wait();
  EXPECT_EQ(result.status, RuntimeCollisionLookaheadResultStatus::kCollision);
  ASSERT_TRUE(result.first_failing_waypoint.has_value());
  EXPECT_EQ(*result.first_failing_waypoint, 2);
  ASSERT_TRUE(result.first_failing_pair.has_value());
  EXPECT_EQ(result.first_failing_pair->body_a, "obstacle");
  EXPECT_EQ(result.first_failing_pair->body_b, "robot");
}

TEST(RuntimeCollisionLookaheadSessionTest,
     EnforcesAuthoredReleaseEndOnlyWhenSelectionReachesTrajectoryEnd) {
  const CollisionPairId pair{"gripper", "object"};
  auto run_case = [&](std::int64_t cursor_time_ns,
                      std::int64_t horizon_ns) {
    FakeClock clock;
    clock.set(1'000'000'000);
    ManualScheduler scheduler;
    TestPublisher publisher;
    CollisionPolicySnapshot policy;
    policy.policy_id = "contact-release";
    policy.revision = {8, "lookahead-release-end"};
    auto release = testing::release_rule(pair);
    testing::release_of(release).max_start_penetration_m = 0.01;
    testing::release_of(release).require_separation_by_end = true;
    testing::release_of(release).require_strictly_decreasing_penetration = false;
    testing::add_contact_rule(policy, release);
    publisher.bundle = make_bundle(10, std::move(policy));

    ExecutionProgressPublication progress(
        ExecutionProgressSourceKind::kBackendCommanded,
        ExecutionProgressAuthorityProfile::kCommandedSimulation, "isaac", 0);
    EXPECT_TRUE(progress.publish(3, cursor_time_ns, clock.now(), clock.now())
                    .published);
    auto engine =
        std::make_shared<TestLookaheadEngine>("lookahead-release-end");
    engine->forced_result = support_contact_result(pair, -0.004);
    ResultSink sink;
    RuntimeCollisionLookaheadSession::Config config;
    config.workers = 1;
    config.horizon_ns = horizon_ns;
    config.max_samples = 2;
    RuntimeCollisionLookaheadSession session(
        config, clock, scheduler, publisher, progress, {engine},
        [&sink](const RuntimeCollisionLookaheadSession*,
                RuntimeCollisionLookaheadResult result) {
          sink.push(std::move(result));
        },
        accept_test_authority());
    session.arm(42, 3, std::make_shared<const TrajectoryDTO>(trajectory()));
    const auto contact_state =
        active_contact_release_state(publisher.bundle, 0.004);
    EXPECT_TRUE(contact_state.valid);
    if (!request_until_started(session, clock, publisher, contact_state)) {
      ADD_FAILURE() << "lookahead request did not start";
      return RuntimeCollisionLookaheadResult{};
    }
    return sink.wait();
  };

  const auto prefix = run_case(/*cursor_time_ns=*/0,
                               /*horizon_ns=*/150'000'000);
  EXPECT_EQ(prefix.termination,
            RuntimeCollisionLookaheadTermination::kTimeHorizon);
  EXPECT_EQ(prefix.status, RuntimeCollisionLookaheadResultStatus::kClear);

  const auto terminal = run_case(/*cursor_time_ns=*/300'000'000,
                                 /*horizon_ns=*/150'000'000);
  EXPECT_EQ(terminal.termination,
            RuntimeCollisionLookaheadTermination::kTrajectoryEnd);
  EXPECT_EQ(terminal.status,
            RuntimeCollisionLookaheadResultStatus::kCollision);
  EXPECT_EQ(terminal.reason, ErrorReason::runtime_lookahead_collision);
  ASSERT_NE(terminal.details.collision_result, nullptr);
  EXPECT_EQ(terminal.details.collision_result->contact_release_violation,
            ErrorReason::final_sample_not_separated);
}

CollisionResult clear_lookahead_result() {
  CollisionResult result;
  result.engine_status = CollisionEngineStatus::kOk;
  result.decision = CollisionDecisionResult::kPass;
  return result;
}

// Runs one release lookahead from cursor 0 with the monitor's entering state
// and one engine result per local sample index (the last entry repeats).
RuntimeCollisionLookaheadResult run_release_handoff_case(
    CollisionPairContactRule release,
    const std::function<RuntimeContactReleaseStateSnapshot(
        const RuntimeCollisionQueryBundlePtr&)>& entering_state,
    std::vector<std::optional<double>> clearances_by_sample,
    std::int64_t horizon_ns, std::size_t max_samples) {
  const CollisionPairId pair{"gripper", "object"};
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  CollisionPolicySnapshot policy;
  policy.policy_id = "contact-release";
  policy.revision = {9, "lookahead-entering-release-state"};
  release.pair = pair;
  testing::add_contact_rule(policy, release);
  publisher.bundle = make_bundle(10, std::move(policy));

  ExecutionProgressPublication progress(
      ExecutionProgressSourceKind::kBackendCommanded,
      ExecutionProgressAuthorityProfile::kCommandedSimulation, "isaac", 0);
  EXPECT_TRUE(progress.publish(3, 0, clock.now(), clock.now()).published);
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-entering-state");
  engine->result_for_query =
      [pair, clearances_by_sample](const CollisionQuery& query) -> std::optional<CollisionResult> {
    const auto index = std::min<std::size_t>(
        static_cast<std::size_t>(std::max<std::int64_t>(query.waypoint_index.value_or(0), 0)),
        clearances_by_sample.size() - 1);
    const auto clearance = clearances_by_sample[index];
    return clearance ? support_contact_result(pair, *clearance) : clear_lookahead_result();
  };
  ResultSink sink;
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  config.horizon_ns = horizon_ns;
  config.max_samples = max_samples;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&sink](const RuntimeCollisionLookaheadSession*,
              RuntimeCollisionLookaheadResult result) {
        sink.push(std::move(result));
      },
      accept_test_authority());
  session.arm(42, 3, std::make_shared<const TrajectoryDTO>(trajectory()));
  const auto contact_state = entering_state(publisher.bundle);
  EXPECT_TRUE(contact_state.valid);
  if (!request_until_started(session, clock, publisher, contact_state)) {
    ADD_FAILURE() << "lookahead request did not start";
    return RuntimeCollisionLookaheadResult{};
  }
  return sink.wait();
}

std::optional<ErrorReason> release_violation(const RuntimeCollisionLookaheadResult& result) {
  const auto* failure = result.details.collision_result.get();
  if (failure == nullptr || !failure->contact_release_violation.has_value()) {
    return std::nullopt;
  }
  return *failure->contact_release_violation;
}

TEST(RuntimeCollisionLookaheadSessionTest,
     SeedsSeparationFromFirstPlannedSampleAndRejectsPlannedRecontact) {
  // LKA-1: the monitor observed separation, but the cursor trails it; the
  // planned samples from the cursor are still in contact. That is the plan's
  // own continued contact, not a recontact.
  auto release = testing::release_rule();
  testing::release_of(release).max_start_penetration_m = 0.01;
  testing::release_of(release).require_separation_by_end = false;
  testing::release_of(release).require_strictly_decreasing_penetration = false;
  const auto separated = [](const RuntimeCollisionQueryBundlePtr& bundle) {
    return separated_contact_release_state(bundle, 0.004, 0.002);
  };
  const auto lagging = run_release_handoff_case(release, separated, {-0.001}, 150'000'000, 3);
  EXPECT_EQ(lagging.termination, RuntimeCollisionLookaheadTermination::kTimeHorizon);
  EXPECT_EQ(lagging.status, RuntimeCollisionLookaheadResultStatus::kClear);
  EXPECT_FALSE(release_violation(lagging).has_value());

  // A recontact within the plan itself is still rejected.
  const auto planned = run_release_handoff_case(
      release, separated, {-0.001, std::nullopt, -0.001}, 150'000'000, 3);
  EXPECT_EQ(planned.status, RuntimeCollisionLookaheadResultStatus::kCollision);
  EXPECT_EQ(planned.reason, ErrorReason::runtime_lookahead_collision);
  EXPECT_EQ(release_violation(planned),
            std::optional<ErrorReason>{ErrorReason::recontact_after_release});
}

TEST(RuntimeCollisionLookaheadSessionTest,
     WithdrawalObservedAfterMotionStartWithCursorAtZeroIsNotStopped) {
  // mock_lite6_signal_moves end_rest: the monitor's first tick observed the
  // withdrawal 0-40 ms in (0.8 mm), while the cursor is still 0, so the first
  // planned samples are deeper (0.98 mm) than that observation. The plan
  // itself withdraws strictly and separates by its end.
  auto release = testing::release_rule();
  testing::release_of(release).max_start_penetration_m = 0.002;
  const auto observed = [](const RuntimeCollisionQueryBundlePtr& bundle) {
    return active_contact_release_state(bundle, 0.0008);
  };
  const auto withdrawal = run_release_handoff_case(
      release, observed, {-0.00098, -0.00083, -0.00047, std::nullopt}, 1'000'000'000, 4);
  EXPECT_EQ(withdrawal.termination, RuntimeCollisionLookaheadTermination::kTrajectoryEnd);
  EXPECT_EQ(withdrawal.status, RuntimeCollisionLookaheadResultStatus::kClear);
  EXPECT_FALSE(release_violation(withdrawal).has_value());

  // A planned increase beyond the tolerance is still rejected.
  const auto increase = run_release_handoff_case(
      release, observed, {-0.00098, -0.00100, -0.00047, std::nullopt}, 1'000'000'000, 4);
  EXPECT_EQ(increase.status, RuntimeCollisionLookaheadResultStatus::kCollision);
  EXPECT_EQ(release_violation(increase),
            std::optional<ErrorReason>{ErrorReason::penetration_increased});

  // The plan must still separate by its end.
  const auto stays = run_release_handoff_case(
      release, observed, {-0.00098, -0.00083, -0.00047, -0.0002}, 1'000'000'000, 4);
  EXPECT_EQ(stays.status, RuntimeCollisionLookaheadResultStatus::kCollision);
  EXPECT_EQ(release_violation(stays),
            std::optional<ErrorReason>{ErrorReason::final_sample_not_separated});
}

TEST(RuntimeCollisionLookaheadSessionTest,
     BoundedHandoffAllowsAnyAllowedPairToAppearDisappearReappearAndEndInContact) {
  const auto result = run_bounded_handoff_case(0.002);

  EXPECT_EQ(result.termination,
            RuntimeCollisionLookaheadTermination::kTrajectoryEnd);
  EXPECT_EQ(result.checked_samples, 4u);
  EXPECT_EQ(result.status, RuntimeCollisionLookaheadResultStatus::kClear);
  EXPECT_EQ(result.reason, ErrorReason::runtime_lookahead_clear);
  EXPECT_FALSE(result.first_failing_waypoint.has_value());
  EXPECT_EQ(result.details.collision_result, nullptr);
  EXPECT_EQ(result.details.contact_rule, nullptr);
}

TEST(RuntimeCollisionLookaheadSessionTest,
     BoundedHandoffRejectsAnyLaterContactThatExceedsTheCap) {
  const auto result = run_bounded_handoff_case(0.006);

  EXPECT_EQ(result.termination,
            RuntimeCollisionLookaheadTermination::kTrajectoryEnd);
  EXPECT_EQ(result.checked_samples, 4u);
  EXPECT_EQ(result.status,
            RuntimeCollisionLookaheadResultStatus::kCollision);
  EXPECT_EQ(result.reason, ErrorReason::runtime_lookahead_collision);
  ASSERT_TRUE(result.first_failing_waypoint.has_value());
  EXPECT_EQ(*result.first_failing_waypoint, 4);
  EXPECT_EQ(release_violation(result), ErrorReason::contact_penetration_exceeded);
  ASSERT_NE(result.details.contact_rule, nullptr);
  EXPECT_EQ(result.details.contact_rule->contact_rule_violation,
            ErrorReason::contact_penetration_exceeded);
  EXPECT_EQ(result.details.contact_rule->collision_rule_id, "bounded-lookahead-handoff");
  EXPECT_EQ(result.details.contact_rule->policy_mode,
            decltype(ContactRuleDetails::policy_mode)::value_type::contact);
  EXPECT_EQ(result.details.contact_rule->contact_body_a, "gripper");
  EXPECT_EQ(result.details.contact_rule->contact_body_b, "object");
  EXPECT_EQ(result.details.contact_rule->contact_present, true);
  EXPECT_EQ(result.details.contact_rule->initial_contact_pair_count, 0U);
  EXPECT_EQ(result.details.contact_rule->current_contact_pair_count, 1U);
  EXPECT_EQ(
      result.details.contact_rule->distance_request_mode,
      decltype(ContactRuleDetails::distance_request_mode)::value_type::selected_colliding_pairs);
  EXPECT_EQ(result.details.contact_rule->evaluated_distance_pair_count, 1U);
  EXPECT_DOUBLE_EQ(*result.details.contact_rule->penetration_depth_m, 0.006);
  EXPECT_DOUBLE_EQ(*result.details.contact_rule->max_penetration_m, 0.005);
  EXPECT_EQ(result.details.contact_rule->within_penetration_bound, false);
  EXPECT_EQ(result.details.contact_rule->response,
            decltype(ContactRuleDetails::response)::value_type::preempt_trajectory);
  EXPECT_EQ(result.details.contact_rule->surface,
            decltype(ContactRuleDetails::surface)::value_type::observed_runtime_lookahead);
  EXPECT_FALSE(result.details.contact_rule->release_evidence_mode.has_value());
}

TEST(RuntimeCollisionLookaheadSessionTest,
     TerminalProgressMarkerDoesNotAdmitNewLookaheadWork) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  publisher.bundle = make_bundle(10);
  ExecutionProgressPublication progress(
      ExecutionProgressSourceKind::kBackendCommanded,
      ExecutionProgressAuthorityProfile::kCommandedSimulation, "isaac", 0);
  ASSERT_TRUE(progress.publish(3, 300'000'000, clock.now(), clock.now())
                  .published);
  ASSERT_TRUE(progress.publish_terminal(
                          3, 400'000'000, clock.now(), clock.now())
                  .published);
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-terminal");
  std::atomic<int> result_calls{0};
  std::atomic<int> authority_calls{0};
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  config.horizon_ns = 300'000'000;
  config.max_samples = 4;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&result_calls](const RuntimeCollisionLookaheadSession*,
                      RuntimeCollisionLookaheadResult) {
        result_calls.fetch_add(1, std::memory_order_relaxed);
      },
      [&authority_calls](const RuntimeCollisionLookaheadSession*,
                         RuntimeCollisionLookaheadResult&) {
        authority_calls.fetch_add(1, std::memory_order_relaxed);
        return RuntimeCollisionLookaheadAuthorityDisposition::kAccepted;
      });
  session.arm(42, 3, std::make_shared<const TrajectoryDTO>(trajectory()));

  session.request(clock.now(),
                  publisher.published_runtime_collision_query_bundle(), {});
  std::this_thread::sleep_for(std::chrono::milliseconds(10));

  const auto status = session.status();
  EXPECT_EQ(status.jobs_started_total, 0u);
  EXPECT_FALSE(status.permit_pending);
  EXPECT_EQ(engine->check_calls.load(std::memory_order_relaxed), 0u);
  EXPECT_EQ(authority_calls.load(std::memory_order_relaxed), 0);
  EXPECT_EQ(result_calls.load(std::memory_order_relaxed), 0);
}

TEST(RuntimeCollisionLookaheadSessionTest,
     TerminalProgressMarkerFencesInFlightCollisionBeforeAuthority) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  publisher.bundle = make_bundle(10);
  ExecutionProgressPublication progress(
      ExecutionProgressSourceKind::kBackendCommanded,
      ExecutionProgressAuthorityProfile::kCommandedSimulation, "isaac", 0);
  ASSERT_TRUE(progress.publish(3, 50'000'000, clock.now(), clock.now())
                  .published);
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-terminal-race");
  engine->collision_local_waypoint = 0;
  engine->on_check = [&]() {
    (void)progress.publish_terminal(
        3, 400'000'000, clock.now(), clock.now());
  };
  std::atomic<int> result_calls{0};
  std::atomic<int> authority_calls{0};
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  config.horizon_ns = 300'000'000;
  config.max_samples = 4;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&result_calls](const RuntimeCollisionLookaheadSession*,
                      RuntimeCollisionLookaheadResult) {
        result_calls.fetch_add(1, std::memory_order_relaxed);
      },
      [&authority_calls](const RuntimeCollisionLookaheadSession*,
                         RuntimeCollisionLookaheadResult&) {
        authority_calls.fetch_add(1, std::memory_order_relaxed);
        return RuntimeCollisionLookaheadAuthorityDisposition::kAccepted;
      });
  session.arm(42, 3, std::make_shared<const TrajectoryDTO>(trajectory()));
  ASSERT_TRUE(request_until_started(session, clock, publisher));

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (std::chrono::steady_clock::now() < deadline &&
         session.status().job_active) {
    std::this_thread::yield();
  }

  const auto status = session.status();
  EXPECT_FALSE(status.job_active);
  EXPECT_GT(status.stale_generation_results_total, 0u);
  EXPECT_GT(engine->check_calls.load(std::memory_order_relaxed), 0u);
  EXPECT_EQ(authority_calls.load(std::memory_order_relaxed), 0);
  EXPECT_EQ(result_calls.load(std::memory_order_relaxed), 0);
}

TEST(RuntimeCollisionLookaheadSessionTest, PreparesChangedSnapshotOnceBeforeWorkerFanout) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  publisher.bundle = make_bundle(10);
  ExecutionProgressPublication progress(ExecutionProgressSourceKind::kBackendCommanded,
                                        ExecutionProgressAuthorityProfile::kCommandedSimulation,
                                        "isaac", 0);
  ASSERT_TRUE(progress.publish(3, 0, clock.now(), clock.now()).published);
  auto first_engine = std::make_shared<TestLookaheadEngine>("lookahead-prepare-1");
  auto second_engine = std::make_shared<TestLookaheadEngine>("lookahead-prepare-2");
  first_engine->prepare_status = RuntimeCollisionQueryPrepareStatus::kReady;
  ResultSink sink;
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 2;
  config.min_waypoints_for_parallel = 1;
  config.horizon_ns = 300'000'000;
  config.max_samples = 4;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {first_engine, second_engine},
      [&sink](const RuntimeCollisionLookaheadSession*, RuntimeCollisionLookaheadResult result) {
        sink.push(std::move(result));
      }, accept_test_authority());
  session.arm(42, 3, std::make_shared<const TrajectoryDTO>(trajectory()));
  ASSERT_TRUE(request_until_started(session, clock, publisher));

  const auto result = sink.wait();
  EXPECT_EQ(result.status, RuntimeCollisionLookaheadResultStatus::kClear);
  EXPECT_EQ(result.workers_used, 2);
  EXPECT_EQ(first_engine->prepare_calls.load(std::memory_order_relaxed), 1u);
  EXPECT_EQ(second_engine->prepare_calls.load(std::memory_order_relaxed), 0u);
}

TEST(RuntimeCollisionLookaheadSessionTest, FailsClosedWhenSnapshotPreparationFails) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  publisher.bundle = make_bundle(10);
  ExecutionProgressPublication progress(ExecutionProgressSourceKind::kBackendCommanded,
                                        ExecutionProgressAuthorityProfile::kCommandedSimulation,
                                        "isaac", 0);
  ASSERT_TRUE(progress.publish(3, 0, clock.now(), clock.now()).published);
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-prepare-failure");
  engine->prepare_status = RuntimeCollisionQueryPrepareStatus::kEngineError;
  ResultSink sink;
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&sink](const RuntimeCollisionLookaheadSession*, RuntimeCollisionLookaheadResult result) {
        sink.push(std::move(result));
      }, accept_test_authority());
  session.arm(42, 3, std::make_shared<const TrajectoryDTO>(trajectory()));
  ASSERT_TRUE(request_until_started(session, clock, publisher));

  const auto result = sink.wait();
  EXPECT_EQ(result.status, RuntimeCollisionLookaheadResultStatus::kInconclusive);
  EXPECT_EQ(result.reason, ErrorReason::runtime_lookahead_snapshot_prepare_failed);
  EXPECT_EQ(result.details.lookahead->prepare_status,
            decltype(LookaheadDetails::prepare_status)::value_type::engine_error);
  EXPECT_EQ(engine->prepare_calls.load(std::memory_order_relaxed), 1u);
}

TEST(RuntimeCollisionLookaheadSessionTest,
     QueryTimeoutPreservesBoundedEngineDiagnostics) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  publisher.bundle = make_bundle(10);
  ExecutionProgressPublication progress(
      ExecutionProgressSourceKind::kBackendCommanded,
      ExecutionProgressAuthorityProfile::kCommandedSimulation, "isaac", 0);
  ASSERT_TRUE(progress.publish(3, 50'000'000, clock.now(), clock.now()).published);
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-timeout-details");
  CollisionResult timeout;
  timeout.engine_status = CollisionEngineStatus::kTimeout;
  timeout.decision = CollisionDecisionResult::kInconclusiveFail;
  timeout.raw_diagnostics = {
      {"snapshot_sync_duration_ns", "61000000"},
      {"timeout_budget_ns", "50000000"},
      {"timeout_includes_snapshot_sync", "false"},
  };
  engine->forced_result = std::move(timeout);
  ResultSink sink;
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&sink](const RuntimeCollisionLookaheadSession*,
              RuntimeCollisionLookaheadResult result) {
        sink.push(std::move(result));
      }, accept_test_authority());
  session.arm(42, 3, std::make_shared<const TrajectoryDTO>(trajectory()));
  ASSERT_TRUE(request_until_started(session, clock, publisher));

  const auto result = sink.wait();
  EXPECT_EQ(result.status, RuntimeCollisionLookaheadResultStatus::kInconclusive);
  EXPECT_EQ(result.reason, ErrorReason::runtime_lookahead_query_timeout);
  ASSERT_NE(result.details.collision_result, nullptr);
  EXPECT_EQ(result.details.collision_result->engine_status, CollisionEngineStatusMember::timeout);
  const auto& raw = result.details.collision_result->raw_diagnostics;
  const auto sync = std::find_if(raw.begin(), raw.end(), [](const auto& entry) {
    return entry->key == "timeout_includes_snapshot_sync";
  });
  ASSERT_NE(sync, raw.end());
  EXPECT_EQ((*sync)->value, "false");
  // CHANGED-BY: error-text slice (OD-516/518): runtime_collision_lookahead_error_message is
  // deleted; the reason above is the result's identity.
}

TEST(RuntimeCollisionLookaheadSessionTest,
     ContactWindowRemainsBoundToTheCompleteAcceptedTrajectory) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  CollisionPolicySnapshot policy;
  policy.policy_id = "windowed_contact";
  policy.revision = {1, "windowed-contact-rule"};
  policy.require_full_diagnostics = true;
  testing::add_contact_rule(
      policy,
      testing::contact_rule(
          {"component/arm/model/arm_model/body/finger_left/collision/0", "scene/part/shape/0"},
          0.003, 0.8, "finger_on_part"));
  publisher.bundle = with_contact_world_bodies(
      make_bundle(10, std::move(policy)));
  ExecutionProgressPublication progress(ExecutionProgressSourceKind::kBackendCommanded,
                                        ExecutionProgressAuthorityProfile::kCommandedSimulation,
                                        "isaac", 0);
  ASSERT_TRUE(progress.publish(3, 50'000'000, clock.now(), clock.now()).published);
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-contact");
  engine->collision_local_waypoint = 2;
  engine->collision_pair = {
      "component/arm/model/arm_model/body/finger_left/collision/0",
      "scene/part/shape/0"};
  ResultSink sink;
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  config.horizon_ns = 300'000'000;
  config.max_samples = 4;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&sink](const RuntimeCollisionLookaheadSession*, RuntimeCollisionLookaheadResult result) {
        sink.push(std::move(result));
      }, accept_test_authority());
  session.arm(42, 3, std::make_shared<const TrajectoryDTO>(trajectory()));
  ASSERT_TRUE(request_until_started(session, clock, publisher));

  const auto result = sink.wait();
  EXPECT_EQ(result.status, RuntimeCollisionLookaheadResultStatus::kCollision);
  ASSERT_TRUE(result.first_failing_waypoint.has_value());
  EXPECT_EQ(*result.first_failing_waypoint, 3);
  ASSERT_NE(result.details.contact_rule, nullptr);
  EXPECT_EQ(result.details.contact_rule->contact_rule_violation,
            ErrorReason::grasp_contact_before_terminal_window);
  EXPECT_EQ(result.details.contact_rule->collision_rule_id, "finger_on_part");
  EXPECT_EQ(result.details.contact_rule->policy_mode,
            decltype(ContactRuleDetails::policy_mode)::value_type::contact);
  EXPECT_EQ(result.details.contact_rule->contact_body_a,
            "component/arm/model/arm_model/body/finger_left/collision/0");
  EXPECT_EQ(result.details.contact_rule->contact_body_b, "scene/part/shape/0");
  EXPECT_EQ(result.details.contact_rule->contact_present, true);
  EXPECT_EQ(
      result.details.contact_rule->distance_request_mode,
      decltype(ContactRuleDetails::distance_request_mode)::value_type::selected_colliding_pairs);
  EXPECT_EQ(result.details.contact_rule->evaluated_distance_pair_count, 1U);
  EXPECT_DOUBLE_EQ(*result.details.contact_rule->penetration_depth_m, 0.001);
  EXPECT_DOUBLE_EQ(*result.details.contact_rule->max_penetration_m, 0.003);
  EXPECT_EQ(result.details.contact_rule->inside_window, false);
  EXPECT_EQ(result.details.contact_rule->response,
            decltype(ContactRuleDetails::response)::value_type::preempt_trajectory);
  EXPECT_EQ(result.details.contact_rule->surface,
            decltype(ContactRuleDetails::surface)::value_type::observed_runtime_lookahead);
  EXPECT_FALSE(result.details.contact_rule->initial_contact_pair_count.has_value());
  EXPECT_FALSE(result.details.contact_rule->release_evidence_mode.has_value());
}

TEST(RuntimeCollisionLookaheadSessionTest,
     WindowedContactMissingMetricCarriesViolationWithoutFabricatedDepth) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  CollisionPolicySnapshot policy;
  policy.policy_id = "windowed_contact";
  policy.revision = {1, "windowed-contact-rule"};
  policy.require_full_diagnostics = true;
  testing::add_contact_rule(
      policy,
      testing::contact_rule(
          {"component/arm/model/arm_model/body/finger_left/collision/0", "scene/part/shape/0"},
          0.003, 0.8, "finger_on_part"));
  publisher.bundle = with_contact_world_bodies(
      make_bundle(10, std::move(policy)));
  ExecutionProgressPublication progress(
      ExecutionProgressSourceKind::kBackendCommanded,
      ExecutionProgressAuthorityProfile::kCommandedSimulation, "isaac", 0);
  ASSERT_TRUE(
      progress.publish(3, 50'000'000, clock.now(), clock.now()).published);
  auto engine =
      std::make_shared<TestLookaheadEngine>("lookahead-contact-missing-metric");
  const CollisionPairId pair{
      "component/arm/model/arm_model/body/finger_left/collision/0",
      "scene/part/shape/0"};
  CollisionResult incomplete;
  incomplete.in_collision = true;
  incomplete.normalized_pairs = {pair};
  incomplete.engine_status = CollisionEngineStatus::kDiagnosticIncomplete;
  incomplete.decision = CollisionDecisionResult::kInconclusiveFail;
  incomplete.raw_diagnostics["missing_selected_distance_pairs"] =
      "component/arm/model/arm_model/body/finger_left/collision/0 <-> "
      "scene/part/shape/0";
  engine->forced_result = std::move(incomplete);
  ResultSink sink;
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  config.horizon_ns = 300'000'000;
  config.max_samples = 4;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&sink](const RuntimeCollisionLookaheadSession*,
              RuntimeCollisionLookaheadResult result) {
        sink.push(std::move(result));
      },
      accept_test_authority());
  session.arm(42, 3, std::make_shared<const TrajectoryDTO>(trajectory()));
  ASSERT_TRUE(request_until_started(session, clock, publisher));

  const auto result = sink.wait();
  EXPECT_EQ(result.status,
            RuntimeCollisionLookaheadResultStatus::kInconclusive);
  EXPECT_EQ(result.reason, ErrorReason::runtime_lookahead_diagnostic_incomplete);
  ASSERT_NE(result.details.contact_rule, nullptr);
  EXPECT_EQ(result.details.contact_rule->contact_rule_violation,
            ErrorReason::missing_grasp_contact_clearance);
  EXPECT_EQ(result.details.contact_rule->collision_rule_id, "finger_on_part");
  EXPECT_EQ(result.details.contact_rule->policy_mode,
            decltype(ContactRuleDetails::policy_mode)::value_type::contact);
  EXPECT_EQ(result.details.contact_rule->contact_body_a,
            "component/arm/model/arm_model/body/finger_left/collision/0");
  EXPECT_EQ(result.details.contact_rule->contact_body_b, "scene/part/shape/0");
  EXPECT_EQ(result.details.contact_rule->classification,
            decltype(ContactRuleDetails::classification)::value_type::diagnostic_incomplete);
  EXPECT_EQ(result.details.contact_rule->contact_present, true);
  EXPECT_EQ(
      result.details.contact_rule->distance_request_mode,
      decltype(ContactRuleDetails::distance_request_mode)::value_type::selected_colliding_pairs);
  EXPECT_EQ(result.details.contact_rule->evaluated_distance_pair_count, 0U);
  EXPECT_DOUBLE_EQ(*result.details.contact_rule->max_penetration_m, 0.003);
  EXPECT_EQ(result.details.contact_rule->response,
            decltype(ContactRuleDetails::response)::value_type::preempt_trajectory);
  EXPECT_EQ(result.details.contact_rule->surface,
            decltype(ContactRuleDetails::surface)::value_type::observed_runtime_lookahead);
  EXPECT_FALSE(result.details.contact_rule->penetration_depth_m.has_value());
  EXPECT_FALSE(result.details.contact_rule->current_penetration_m.has_value());
  EXPECT_FALSE(result.details.contact_rule->initial_contact_pair_count.has_value());
  EXPECT_FALSE(result.details.contact_rule->release_evidence_mode.has_value());
}

TEST(RuntimeCollisionLookaheadSessionTest, ClearResultCannotCertifyARevisionPublishedDuringTheJob) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  publisher.bundle = make_bundle(10);
  ExecutionProgressPublication progress(ExecutionProgressSourceKind::kBackendCommanded,
                                        ExecutionProgressAuthorityProfile::kCommandedSimulation,
                                        "isaac", 0);
  ASSERT_TRUE(progress.publish(9, 0, clock.now(), clock.now()).published);
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-2");
  std::atomic<bool> replaced{false};
  engine->on_check = [&]() {
    if (!replaced.exchange(true)) {
      std::lock_guard<std::mutex> lock(publisher.mutex);
      publisher.bundle = make_bundle(11);
    }
  };
  ResultSink sink;
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&sink](const RuntimeCollisionLookaheadSession*, RuntimeCollisionLookaheadResult result) {
        sink.push(std::move(result));
      }, accept_test_authority());
  session.arm(7, 9, std::make_shared<const TrajectoryDTO>(trajectory()));
  ASSERT_TRUE(request_until_started(session, clock, publisher));

  const auto result = sink.wait();
  EXPECT_EQ(result.status, RuntimeCollisionLookaheadResultStatus::kSupersededRevision);
  EXPECT_EQ(result.reason, ErrorReason::runtime_lookahead_revision_superseded);
}

TEST(RuntimeCollisionLookaheadSessionTest,
     StampsTheObservedProjectionOnTheResult) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  const auto forward = make_projection_revision(11U, '3');
  publisher.bundle = with_projection_revision(make_bundle(10), forward);
  ExecutionProgressPublication progress(
      ExecutionProgressSourceKind::kBackendCommanded,
      ExecutionProgressAuthorityProfile::kCommandedSimulation, "isaac", 0);
  ASSERT_TRUE(progress.publish(9, 0, clock.now(), clock.now()).published);
  auto engine =
      std::make_shared<TestLookaheadEngine>("lookahead-projection-forward");
  ResultSink sink;
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&sink](const RuntimeCollisionLookaheadSession*,
              RuntimeCollisionLookaheadResult result) {
        sink.push(std::move(result));
      },
      accept_test_authority());
  session.arm(7, 9, std::make_shared<const TrajectoryDTO>(trajectory()));
  // A resolved motion bundle differs from its source even with no later publication.
  auto resolved = std::make_shared<RuntimeCollisionQueryBundle>(*publisher.bundle);
  resolved->source_publication = publisher.bundle;
  TestPublisher motion;
  motion.bundle = std::move(resolved);
  ASSERT_TRUE(request_until_started(session, clock, motion));

  const auto result = sink.wait();
  EXPECT_EQ(result.status, RuntimeCollisionLookaheadResultStatus::kClear);
  ASSERT_TRUE(result.projection_revision.has_value());
  EXPECT_EQ(*result.projection_revision, forward);
}

TEST(RuntimeCollisionLookaheadSessionTest,
     ClearResultCannotCertifyAProjectionSupersededDuringTheJob) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  const auto admission = make_projection_revision(10U, '2');
  publisher.bundle =
      with_projection_revision(make_bundle(10), admission);
  ExecutionProgressPublication progress(
      ExecutionProgressSourceKind::kBackendCommanded,
      ExecutionProgressAuthorityProfile::kCommandedSimulation, "isaac", 0);
  ASSERT_TRUE(progress.publish(9, 0, clock.now(), clock.now()).published);
  auto engine = std::make_shared<TestLookaheadEngine>(
      "lookahead-projection-superseded");
  std::atomic<bool> replaced{false};
  engine->on_check = [&]() {
    if (!replaced.exchange(true)) {
      std::lock_guard<std::mutex> lock(publisher.mutex);
      publisher.bundle = with_projection_revision(
          publisher.bundle, make_projection_revision(11U, '3'));
    }
  };
  ResultSink sink;
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&sink](const RuntimeCollisionLookaheadSession*,
              RuntimeCollisionLookaheadResult result) {
        sink.push(std::move(result));
      },
      accept_test_authority());
  session.arm(7, 9, std::make_shared<const TrajectoryDTO>(trajectory()));
  ASSERT_TRUE(request_until_started(session, clock, publisher));

  const auto result = sink.wait();
  EXPECT_EQ(result.status,
            RuntimeCollisionLookaheadResultStatus::kSupersededRevision);
  EXPECT_EQ(result.reason, ErrorReason::runtime_lookahead_revision_superseded);
}

TEST(RuntimeCollisionLookaheadSessionTest,
     AuthorityBoundaryRejectsResultFromPreviousArmGeneration) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  publisher.bundle = make_bundle(10);
  ExecutionProgressPublication progress(ExecutionProgressSourceKind::kBackendCommanded,
                                        ExecutionProgressAuthorityProfile::kCommandedSimulation,
                                        "isaac", 0);
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-generation");
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [](const RuntimeCollisionLookaheadSession*, RuntimeCollisionLookaheadResult) {},
      accept_test_authority());

  session.arm(7, 9, std::make_shared<const TrajectoryDTO>(trajectory()));
  const auto first = session.status();
  ASSERT_TRUE(first.armed);
  EXPECT_TRUE(session.accept_result_for_current_arm(first.execution_id, first.execution_generation,
                                                    first.arm_generation,
                                                    first.permit_generation));

  session.arm(7, 10, std::make_shared<const TrajectoryDTO>(trajectory()));
  const auto second = session.status();
  ASSERT_NE(second.arm_generation, first.arm_generation);
  EXPECT_FALSE(session.accept_result_for_current_arm(first.execution_id, first.execution_generation,
                                                     first.arm_generation,
                                                     first.permit_generation));
  EXPECT_TRUE(session.accept_result_for_current_arm(
      second.execution_id, second.execution_generation, second.arm_generation,
      second.permit_generation));
  EXPECT_EQ(session.status().stale_generation_results_total, 1u);
}

TEST(RuntimeCollisionLookaheadSessionTest, PreparingReplacementArmDoesNotReplaceCurrentAuthority) {
  FakeClock clock;
  ManualScheduler scheduler;
  TestPublisher publisher;
  ExecutionProgressPublication progress(ExecutionProgressSourceKind::kBackendCommanded,
                                        ExecutionProgressAuthorityProfile::kCommandedSimulation,
                                        "isaac", 0);
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-staged");
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [](const RuntimeCollisionLookaheadSession*, RuntimeCollisionLookaheadResult) {},
      accept_test_authority());
  auto curve = std::make_shared<const TrajectoryDTO>(trajectory());
  session.arm(7, 9, curve);
  const auto old = session.status();
  auto prepared = RuntimeCollisionLookaheadSession::prepare_arm(8, 10, curve);
  EXPECT_EQ(session.status().execution_id, 7U);
  EXPECT_EQ(session.status().arm_generation, old.arm_generation);
  EXPECT_TRUE(session.accept_result_for_current_arm(old.execution_id, old.execution_generation,
                                                    old.arm_generation, old.permit_generation));
  session.publish_prepared_arm(std::move(prepared));
  const auto next = session.status();
  EXPECT_EQ(next.execution_id, 8U);
  EXPECT_EQ(next.execution_generation, 10U);
  EXPECT_TRUE(next.armed);
  EXPECT_FALSE(session.accept_result_for_current_arm(old.execution_id, old.execution_generation,
                                                     old.arm_generation, old.permit_generation));
  EXPECT_TRUE(session.accept_result_for_current_arm(next.execution_id, next.execution_generation,
                                                    next.arm_generation, next.permit_generation));
  EXPECT_THROW((void)RuntimeCollisionLookaheadSession::prepare_arm(0, 11, curve),
               std::invalid_argument);
  EXPECT_EQ(session.status().execution_id, 8U);
}

// A motion joined at a blend has no cursor until its first report. The checks
// requested before it start no cycle, stop nothing and leave the lookahead
// open: the motion is checked ahead from its first report on.
TEST(RuntimeCollisionLookaheadSessionTest, AJoinedMotionIsCheckedAheadFromItsFirstReport) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  publisher.bundle = make_bundle(42);
  ExecutionProgressPublication progress(ExecutionProgressSourceKind::kBackendCommanded,
                                        ExecutionProgressAuthorityProfile::kCommandedSimulation,
                                        "isaac", 0);
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-joined");
  ResultSink sink;
  std::atomic<int> refused{0};
  std::atomic<int> stops{0};
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&sink](const RuntimeCollisionLookaheadSession*, RuntimeCollisionLookaheadResult result) {
        sink.push(std::move(result));
      },
      // As the Kernel: only a claim on the motion's own progress stops it.
      [&](const RuntimeCollisionLookaheadSession*, RuntimeCollisionLookaheadResult& result) {
        ++refused;
        if (progress.claim_hazard_authority(result.execution_generation) !=
            ExecutionProgressHazardClaimResult::kClaimed)
          return RuntimeCollisionLookaheadAuthorityDisposition::kStale;
        ++stops;
        return RuntimeCollisionLookaheadAuthorityDisposition::kAccepted;
      });
  const auto curve = std::make_shared<const TrajectoryDTO>(trajectory());
  ASSERT_TRUE(progress.publish(9, 30'000'000, clock.now(), clock.now()).published);
  session.arm(7, 9, curve);
  // The blend: the predecessor's progress is retired, then the motion is armed.
  progress.invalidate();
  session.publish_prepared_arm(RuntimeCollisionLookaheadSession::prepare_arm(8, 10, curve));

  const auto gap = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
  while (std::chrono::steady_clock::now() < gap) {
    session.request(clock.now(), publisher.bundle, {});
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_EQ(session.status().jobs_started_total, 0U);
  EXPECT_EQ(refused.load(), 0);
  EXPECT_TRUE(session.status().accepting_clear_permits);

  ASSERT_TRUE(progress.publish(10, 30'000'000, clock.now(), clock.now()).published);
  const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (session.status().jobs_started_total == 0U && std::chrono::steady_clock::now() < limit) {
    session.request(clock.now(), publisher.bundle, {});
    std::this_thread::yield();
  }
  const auto result = sink.wait();
  EXPECT_EQ(result.execution_id, 8U);
  EXPECT_TRUE(result.selection_computed);
  EXPECT_GT(engine->check_calls.load(), 0U);
  EXPECT_EQ(stops.load(), 0);

  // Only the time before the first report is exempt: its own cursor lost
  // afterwards still stops the motion.
  progress.invalidate();
  const auto lost = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (stops.load() == 0 && std::chrono::steady_clock::now() < lost) {
    session.request(clock.now(), publisher.bundle, {});
    std::this_thread::yield();
  }
  EXPECT_EQ(stops.load(), 1);
}

TEST(RuntimeCollisionLookaheadSessionTest, RejectsQueryBudgetLongerThanTheCycleBudget) {
  FakeClock clock;
  ManualScheduler scheduler;
  TestPublisher publisher;
  ExecutionProgressPublication progress(ExecutionProgressSourceKind::kBackendCommanded,
                                        ExecutionProgressAuthorityProfile::kCommandedSimulation,
                                        "isaac", 0);
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-timeout");
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  config.cycle_budget_ns = 49'000'000;
  config.query_budget_ns = 50'000'000;

  EXPECT_THROW(RuntimeCollisionLookaheadSession(
                   config, clock, scheduler, publisher, progress, {engine},
                   [](const RuntimeCollisionLookaheadSession*, RuntimeCollisionLookaheadResult) {},
                   accept_test_authority()),
               std::invalid_argument);
}

TEST(RuntimeCollisionLookaheadSessionTest, RejectsMissingAuthorityCallback) {
  FakeClock clock;
  ManualScheduler scheduler;
  TestPublisher publisher;
  publisher.bundle = make_bundle(10);
  ExecutionProgressPublication progress(
      ExecutionProgressSourceKind::kBackendCommanded,
      ExecutionProgressAuthorityProfile::kCommandedSimulation, "isaac", 0);
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-no-authority");
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;

  EXPECT_THROW(
      RuntimeCollisionLookaheadSession(
          config, clock, scheduler, publisher, progress, {engine},
          [](const RuntimeCollisionLookaheadSession*,
             RuntimeCollisionLookaheadResult) {},
          {}),
      std::invalid_argument);
}

TEST(RuntimeCollisionLookaheadSessionTest, StatusReportsGenerationMatchedFreshCursorAuthority) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  ExecutionProgressPublication progress(ExecutionProgressSourceKind::kBackendCommanded,
                                        ExecutionProgressAuthorityProfile::kCommandedSimulation,
                                        "isaac", 0);
  ASSERT_TRUE(progress.publish(9, 0, clock.now(), clock.now()).published);
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-status");
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [](const RuntimeCollisionLookaheadSession*, RuntimeCollisionLookaheadResult) {},
      accept_test_authority());
  session.arm(7, 9, std::make_shared<const TrajectoryDTO>(trajectory()));

  clock.advance(5'000'000);
  const auto status = session.status();
  EXPECT_TRUE(status.cursor_valid);
  EXPECT_EQ(status.cursor_source_kind, "backend_commanded");
  EXPECT_EQ(status.cursor_authority_profile, "isaac");
  EXPECT_EQ(status.cursor_age_ns, 5'000'000);

  progress.invalidate_generation(9);
  EXPECT_FALSE(session.status().cursor_valid);
}

TEST(RuntimeCollisionLookaheadSessionTest,
     RearmSuppressesInFlightResultAndBusyRequestIsOnlyCoalesced) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  publisher.bundle = make_bundle(10);
  ExecutionProgressPublication progress(ExecutionProgressSourceKind::kBackendCommanded,
                                        ExecutionProgressAuthorityProfile::kCommandedSimulation,
                                        "isaac", 0);
  ASSERT_TRUE(progress.publish(9, 0, clock.now(), clock.now()).published);

  std::mutex gate_mutex;
  std::condition_variable gate_cv;
  bool entered = false;
  bool release = false;
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-race");
  engine->on_check = [&]() {
    std::unique_lock<std::mutex> lock(gate_mutex);
    if (entered) {
      return;
    }
    entered = true;
    gate_cv.notify_all();
    gate_cv.wait(lock, [&]() { return release; });
  };

  std::atomic<std::uint64_t> callbacks{0};
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  config.cycle_budget_ns = 10'000'000;
  config.query_budget_ns = 5'000'000;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&callbacks](const RuntimeCollisionLookaheadSession*, RuntimeCollisionLookaheadResult) {
        callbacks.fetch_add(1, std::memory_order_relaxed);
      }, accept_test_authority());
  session.arm(7, 9, std::make_shared<const TrajectoryDTO>(trajectory()));
  ASSERT_TRUE(request_until_started(session, clock, publisher));

  {
    std::unique_lock<std::mutex> lock(gate_mutex);
    ASSERT_TRUE(gate_cv.wait_for(lock, std::chrono::seconds(2), [&]() { return entered; }));
  }
  const auto coalesced_before_busy_request = session.status().reruns_coalesced_total;
  clock.advance(config.cycle_budget_ns);
  session.request(clock.now(), publisher.bundle, {});
  EXPECT_EQ(session.status().jobs_started_total, 1u);
  EXPECT_EQ(session.status().reruns_coalesced_total, coalesced_before_busy_request + 1);

  ASSERT_TRUE(progress.publish(10, 0, clock.now(), clock.now()).published);
  session.arm(7, 10, std::make_shared<const TrajectoryDTO>(trajectory()));
  {
    std::lock_guard<std::mutex> lock(gate_mutex);
    release = true;
  }
  gate_cv.notify_all();

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  auto status = session.status();
  while (status.job_active && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    status = session.status();
  }
  EXPECT_FALSE(status.job_active);
  EXPECT_GT(status.stale_generation_results_total, 0u);
  EXPECT_EQ(callbacks.load(std::memory_order_relaxed), 0u);
}

TEST(RuntimeCollisionLookaheadSessionTest,
     WorkConservingCompletionImmediatelyConsumesTheNewestClearPermit) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  publisher.bundle = make_bundle(10);
  ExecutionProgressPublication progress(
      ExecutionProgressSourceKind::kBackendCommanded,
      ExecutionProgressAuthorityProfile::kCommandedSimulation, "isaac", 0);
  ASSERT_TRUE(progress.publish(9, 0, clock.now(), clock.now()).published);

  std::mutex gate_mutex;
  std::condition_variable gate_cv;
  bool entered = false;
  bool release = false;
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-latest-permit");
  engine->on_check = [&]() {
    std::unique_lock<std::mutex> lock(gate_mutex);
    if (entered) {
      return;
    }
    entered = true;
    gate_cv.notify_all();
    gate_cv.wait(lock, [&]() { return release; });
  };

  ResultHistory history;
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  config.max_samples = 2;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&history](const RuntimeCollisionLookaheadSession*,
                 RuntimeCollisionLookaheadResult result) {
        history.push(std::move(result));
      }, accept_test_authority());
  session.arm(7, 9, std::make_shared<const TrajectoryDTO>(trajectory()));
  ASSERT_TRUE(request_until_started(session, clock, publisher));
  {
    std::unique_lock<std::mutex> lock(gate_mutex);
    ASSERT_TRUE(gate_cv.wait_for(lock, std::chrono::seconds(2),
                                 [&]() { return entered; }));
  }

  {
    std::lock_guard<std::mutex> lock(publisher.mutex);
    publisher.bundle = make_bundle(11);
  }
  clock.advance(1'000'000);
  ASSERT_TRUE(
      progress.publish(9, 100'000'000, clock.now(), clock.now()).published);
  session.request(clock.now(), publisher.published_runtime_collision_query_bundle(), {});
  {
    std::lock_guard<std::mutex> lock(publisher.mutex);
    publisher.bundle = make_bundle(12);
  }
  clock.advance(1'000'000);
  ASSERT_TRUE(
      progress.publish(9, 200'000'000, clock.now(), clock.now()).published);
  session.request(clock.now(), publisher.published_runtime_collision_query_bundle(), {});
  clock.advance(1'000'000);
  ASSERT_TRUE(
      progress.publish(9, 300'000'000, clock.now(), clock.now()).published);
  {
    std::lock_guard<std::mutex> lock(gate_mutex);
    release = true;
  }
  gate_cv.notify_all();

  ASSERT_TRUE(history.wait_for_size(2));
  ASSERT_EQ(history.results.size(), 2u);
  EXPECT_EQ(history.results[0].status,
            RuntimeCollisionLookaheadResultStatus::kSupersededRevision);
  EXPECT_EQ(history.results[1].collision_world_revision.revision_id, 12u);
  EXPECT_EQ(history.results[1].status,
            RuntimeCollisionLookaheadResultStatus::kClear);
  EXPECT_EQ(history.results[1].cursor_time_ns, 200'000'000);
  EXPECT_EQ(session.status().jobs_started_total, 2u);
  EXPECT_GE(session.status().reruns_coalesced_total, 2u);
}

TEST(RuntimeCollisionLookaheadSessionTest,
     CompletionWaitsWhenNoNewClearPermitExists) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  publisher.bundle = make_bundle(10);
  ExecutionProgressPublication progress(
      ExecutionProgressSourceKind::kBackendCommanded,
      ExecutionProgressAuthorityProfile::kCommandedSimulation, "isaac", 0);
  ASSERT_TRUE(progress.publish(9, 0, clock.now(), clock.now()).published);
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-no-catch-up");
  ResultHistory history;
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  config.max_samples = 2;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&history](const RuntimeCollisionLookaheadSession*,
                 RuntimeCollisionLookaheadResult result) {
        history.push(std::move(result));
      }, accept_test_authority());
  session.arm(7, 9, std::make_shared<const TrajectoryDTO>(trajectory()));
  ASSERT_TRUE(request_until_started(session, clock, publisher));
  ASSERT_TRUE(history.wait_for_size(1));
  EXPECT_EQ(session.status().jobs_started_total, 1u);
  EXPECT_FALSE(session.status().permit_pending);
}

TEST(RuntimeCollisionLookaheadSessionTest,
     ImmediatePermitRevocationSuppressesInFlightAndPendingWork) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  publisher.bundle = make_bundle(10);
  ExecutionProgressPublication progress(
      ExecutionProgressSourceKind::kBackendCommanded,
      ExecutionProgressAuthorityProfile::kCommandedSimulation, "isaac", 0);
  ASSERT_TRUE(progress.publish(9, 0, clock.now(), clock.now()).published);

  std::mutex gate_mutex;
  std::condition_variable gate_cv;
  bool entered = false;
  bool release = false;
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-revoked");
  engine->on_check = [&]() {
    std::unique_lock<std::mutex> lock(gate_mutex);
    if (entered) {
      return;
    }
    entered = true;
    gate_cv.notify_all();
    gate_cv.wait(lock, [&]() { return release; });
  };
  std::atomic<std::uint64_t> callbacks{0};
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  config.max_samples = 2;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&callbacks](const RuntimeCollisionLookaheadSession*,
                   RuntimeCollisionLookaheadResult) {
        callbacks.fetch_add(1, std::memory_order_relaxed);
      }, accept_test_authority());
  session.arm(7, 9, std::make_shared<const TrajectoryDTO>(trajectory()));
  ASSERT_TRUE(request_until_started(session, clock, publisher));
  {
    std::unique_lock<std::mutex> lock(gate_mutex);
    ASSERT_TRUE(gate_cv.wait_for(lock, std::chrono::seconds(2),
                                 [&]() { return entered; }));
  }
  session.request(clock.now(), publisher.published_runtime_collision_query_bundle(), {});
  ASSERT_TRUE(session.status().permit_pending);
  session.revoke_clear_permits();
  session.revoke_clear_permits();
  std::atomic<bool> detach_started{false};
  std::atomic<bool> detach_finished{false};
  std::thread detacher([&] {
    detach_started.store(true, std::memory_order_release);
    session.detach();
    detach_finished.store(true, std::memory_order_release);
  });
  while (!detach_started.load(std::memory_order_acquire)) std::this_thread::yield();
  EXPECT_FALSE(detach_finished.load(std::memory_order_acquire));
  {
    std::lock_guard<std::mutex> lock(gate_mutex);
    release = true;
  }
  gate_cv.notify_all();
  detacher.join();
  EXPECT_TRUE(detach_finished.load(std::memory_order_acquire));

  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(2);
  while (session.status().job_active &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  EXPECT_FALSE(session.status().job_active);
  EXPECT_FALSE(session.status().permit_pending);
  EXPECT_FALSE(session.status().accepting_clear_permits);
  EXPECT_EQ(session.status().jobs_started_total, 1u);
  EXPECT_EQ(session.status().clear_permits_invalidated_total, 1u);
  EXPECT_EQ(callbacks.load(std::memory_order_relaxed), 0u);
  session.detach();
}

TEST(RuntimeCollisionLookaheadSessionTest, DetachClosesIdleSessionAndIsIdempotent) {
  FakeClock clock;
  ManualScheduler scheduler;
  TestPublisher publisher;
  ExecutionProgressPublication progress(
      ExecutionProgressSourceKind::kBackendCommanded,
      ExecutionProgressAuthorityProfile::kCommandedSimulation, "isaac", 0);
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  auto engine = std::make_shared<TestLookaheadEngine>("detach-idle");
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [](const RuntimeCollisionLookaheadSession*, RuntimeCollisionLookaheadResult) {},
      accept_test_authority());
  session.detach();
  session.detach();
  try {
    session.arm(7, 9, std::make_shared<const TrajectoryDTO>(trajectory()));
    FAIL() << "arm after detach must throw";
  } catch (const TypedError& error) {
    EXPECT_EQ(error.code(), kErrorInvariantViolation);
    EXPECT_TRUE(HasReason(error.error(), ErrorReason::runtime_collision_lookahead_detached));
  }
}

TEST(RuntimeCollisionLookaheadSessionTest,
     SlowerQueryIsAcceptedInsideItsSeparateLookaheadAndCycleBudgets) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  publisher.bundle = make_bundle(10);
  ExecutionProgressPublication progress(
      ExecutionProgressSourceKind::kBackendCommanded,
      ExecutionProgressAuthorityProfile::kCommandedSimulation, "isaac", 0);
  ASSERT_TRUE(progress.publish(9, 0, clock.now(), clock.now()).published);
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-61ms-clear");
  engine->clock_to_advance = &clock;
  engine->simulated_query_duration_ns = 61'000'000;
  ResultSink sink;
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  config.max_samples = 2;
  config.horizon_ns = 1;
  config.query_budget_ns = 75'000'000;
  config.cycle_budget_ns = 100'000'000;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&sink](const RuntimeCollisionLookaheadSession*,
              RuntimeCollisionLookaheadResult result) {
        sink.push(std::move(result));
      }, accept_test_authority());
  session.arm(7, 9, std::make_shared<const TrajectoryDTO>(trajectory()));
  ASSERT_TRUE(request_until_started(session, clock, publisher));

  const auto result = sink.wait();
  EXPECT_EQ(result.status, RuntimeCollisionLookaheadResultStatus::kClear);
  EXPECT_EQ(result.cycle_duration_ns, 61'000'000);
  EXPECT_EQ(result.worker_active_duration_ns, 61'000'000);

  const auto status = session.status();
  EXPECT_EQ(status.last_cycle_duration_ns, 61'000'000);
  EXPECT_EQ(status.last_worker_active_duration_ns, 61'000'000);
}

TEST(RuntimeCollisionLookaheadSessionTest,
     CompleteCycleDurationIncludesAdmissionToWorkerStartJitter) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  publisher.bundle = make_bundle(10);
  ExecutionProgressPublication progress(
      ExecutionProgressSourceKind::kBackendCommanded,
      ExecutionProgressAuthorityProfile::kCommandedSimulation, "isaac", 0);
  ASSERT_TRUE(progress.publish(9, 0, clock.now(), clock.now()).published);
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-cycle-latency");
  engine->clock_to_advance = &clock;
  engine->simulated_query_duration_ns = 10'000'000;
  ResultSink sink;
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  config.max_samples = 2;
  config.horizon_ns = 1;
  config.query_budget_ns = 25'000'000;
  config.cycle_budget_ns = 100'000'000;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&sink](const RuntimeCollisionLookaheadSession*,
              RuntimeCollisionLookaheadResult result) {
        sink.push(std::move(result));
      }, accept_test_authority());
  session.arm(7, 9, std::make_shared<const TrajectoryDTO>(trajectory()));

  const auto admitted_at_ns = clock.now();
  clock.advance(7'000'000);
  const auto request_bundle =
      publisher.published_runtime_collision_query_bundle();
  bool request_admitted = false;
  for (std::size_t attempt = 0; attempt < 100'000; ++attempt) {
    const auto status = session.status();
    if (status.jobs_started_total > 0) {
      request_admitted = true;
      break;
    }
    if (!status.permit_pending) {
      // request() is deliberately best-effort and may lose a try-lock race
      // while the worker parks. Preserve the original admission timestamp so
      // retries do not change the 7 ms start-jitter assertion below.
      session.request(admitted_at_ns, request_bundle, {});
    }
    std::this_thread::yield();
  }
  ASSERT_TRUE(request_admitted)
      << "best-effort lookahead request was never admitted";

  const auto result = sink.wait();
  EXPECT_EQ(result.status, RuntimeCollisionLookaheadResultStatus::kClear);
  EXPECT_EQ(result.start_jitter_ns, 7'000'000);
  EXPECT_EQ(result.cycle_duration_ns, 17'000'000);
  EXPECT_EQ(result.worker_active_duration_ns, 10'000'000);

  const auto status_deadline = std::chrono::steady_clock::now() +
                               std::chrono::seconds(2);
  while (session.status().jobs_clear_total != 1 &&
         std::chrono::steady_clock::now() < status_deadline) {
    std::this_thread::yield();
  }
  const auto status = session.status();
  ASSERT_EQ(status.jobs_clear_total, 1u);
  EXPECT_EQ(status.max_start_jitter_ns, 7'000'000);
  EXPECT_EQ(status.last_cycle_duration_ns, 17'000'000);
  EXPECT_EQ(status.last_worker_active_duration_ns, 10'000'000);
}

TEST(RuntimeCollisionLookaheadSessionTest,
     RequestedToAuthorityDurationExcludesOnlyObserverEvidence) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  publisher.bundle = make_bundle(10);
  ExecutionProgressPublication progress(
      ExecutionProgressSourceKind::kBackendCommanded,
      ExecutionProgressAuthorityProfile::kCommandedSimulation, "isaac", 0);
  ASSERT_TRUE(progress.publish(9, 0, clock.now(), clock.now()).published);
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-authority-latency");
  engine->clock_to_advance = &clock;
  engine->simulated_query_duration_ns = 10'000'000;
  engine->collision_local_waypoint = 0;
  std::atomic<bool> authority_applied{false};
  ResultSink sink;
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  config.max_samples = 2;
  config.horizon_ns = 1;
  config.query_budget_ns = 25'000'000;
  config.cycle_budget_ns = 100'000'000;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&sink, &authority_applied](const RuntimeCollisionLookaheadSession*,
                                  RuntimeCollisionLookaheadResult result) {
        EXPECT_TRUE(authority_applied.load(std::memory_order_acquire));
        sink.push(std::move(result));
      },
      [&clock, &authority_applied](const RuntimeCollisionLookaheadSession*,
                                   RuntimeCollisionLookaheadResult& result) {
        EXPECT_EQ(result.status,
                  RuntimeCollisionLookaheadResultStatus::kCollision);
        clock.advance(7'000'000);
        result.stop_authority_signalled = true;
        authority_applied.store(true, std::memory_order_release);
        return RuntimeCollisionLookaheadAuthorityDisposition::kAccepted;
      });
  session.arm(7, 9, std::make_shared<const TrajectoryDTO>(trajectory()));
  ASSERT_TRUE(request_until_started(session, clock, publisher));

  const auto result = sink.wait();
  EXPECT_EQ(result.status, RuntimeCollisionLookaheadResultStatus::kCollision);
  EXPECT_TRUE(result.stop_authority_signalled);
  EXPECT_EQ(result.cycle_duration_ns, 17'000'000);
  EXPECT_EQ(result.worker_active_duration_ns, 17'000'000);
  EXPECT_FALSE(result.cycle_deadline_exceeded);
  const auto status = session.status();
  EXPECT_EQ(status.last_cycle_duration_ns, 17'000'000);
  EXPECT_EQ(status.jobs_collision_total, 1u);
}

TEST(RuntimeCollisionLookaheadSessionTest,
     CollisionAuthorityOverrunPreservesCollisionAndCountsCycleDeadline) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  publisher.bundle = make_bundle(10);
  ExecutionProgressPublication progress(
      ExecutionProgressSourceKind::kBackendCommanded,
      ExecutionProgressAuthorityProfile::kCommandedSimulation, "isaac", 0);
  ASSERT_TRUE(progress.publish(9, 0, clock.now(), clock.now()).published);
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-authority-overrun");
  engine->clock_to_advance = &clock;
  engine->simulated_query_duration_ns = 10'000'000;
  engine->collision_local_waypoint = 0;
  ResultSink sink;
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  config.max_samples = 2;
  config.horizon_ns = 1;
  config.query_budget_ns = 25'000'000;
  config.cycle_budget_ns = 100'000'000;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&sink](const RuntimeCollisionLookaheadSession*,
              RuntimeCollisionLookaheadResult result) {
        sink.push(std::move(result));
      },
      [&clock](const RuntimeCollisionLookaheadSession*,
               RuntimeCollisionLookaheadResult& result) {
        clock.advance(95'000'000);
        result.stop_authority_signalled = true;
        return RuntimeCollisionLookaheadAuthorityDisposition::kAccepted;
      });
  session.arm(7, 9, std::make_shared<const TrajectoryDTO>(trajectory()));
  ASSERT_TRUE(request_until_started(session, clock, publisher));

  const auto result = sink.wait();
  EXPECT_EQ(result.status, RuntimeCollisionLookaheadResultStatus::kCollision);
  EXPECT_EQ(result.reason, ErrorReason::runtime_lookahead_collision);
  EXPECT_EQ(result.cycle_duration_ns, 105'000'000);
  EXPECT_TRUE(result.cycle_deadline_exceeded);
  const auto status = session.status();
  EXPECT_EQ(status.jobs_collision_total, 1u);
  EXPECT_EQ(status.jobs_cycle_timeout_total, 1u);
}

TEST(RuntimeCollisionLookaheadSessionTest,
     QueryAndWholeCycleBudgetOverrunsRemainDistinct) {
  struct CaseOutcome {
    RuntimeCollisionLookaheadResult result;
    RuntimeCollisionLookaheadStatus status;
  };
  auto run_case = [](std::int64_t query_duration_ns, std::size_t max_samples,
                     std::int64_t query_budget_ns,
                     std::int64_t cycle_budget_ns) {
    FakeClock clock;
    clock.set(1'000'000'000);
    ManualScheduler scheduler;
    TestPublisher publisher;
    publisher.bundle = make_bundle(10);
    ExecutionProgressPublication progress(
        ExecutionProgressSourceKind::kBackendCommanded,
        ExecutionProgressAuthorityProfile::kCommandedSimulation, "isaac", 0);
    EXPECT_TRUE(progress.publish(9, 0, clock.now(), clock.now()).published);
    auto engine = std::make_shared<TestLookaheadEngine>("lookahead-budget-case");
    engine->clock_to_advance = &clock;
    engine->simulated_query_duration_ns = query_duration_ns;
    ResultSink sink;
    RuntimeCollisionLookaheadSession::Config config;
    config.workers = 1;
    config.max_samples = std::max<std::size_t>(2, max_samples);
    config.horizon_ns = max_samples == 1 ? 1 : 200'000'000;
    config.query_budget_ns = query_budget_ns;
    config.cycle_budget_ns = cycle_budget_ns;
    RuntimeCollisionLookaheadSession session(
        config, clock, scheduler, publisher, progress, {engine},
        [&sink](const RuntimeCollisionLookaheadSession*,
                RuntimeCollisionLookaheadResult result) {
          sink.push(std::move(result));
        }, accept_test_authority());
    session.arm(7, 9, std::make_shared<const TrajectoryDTO>(trajectory()));
    EXPECT_TRUE(request_until_started(session, clock, publisher));
    auto result = sink.wait();
    return CaseOutcome{std::move(result), session.status()};
  };

  const auto query_overrun = run_case(61'000'000, 1, 50'000'000, 100'000'000);
  EXPECT_EQ(query_overrun.result.status,
            RuntimeCollisionLookaheadResultStatus::kInconclusive);
  EXPECT_EQ(query_overrun.result.reason, ErrorReason::runtime_lookahead_query_timeout);
  EXPECT_EQ(query_overrun.status.jobs_inconclusive_total, 1u);
  EXPECT_EQ(query_overrun.status.jobs_query_timeout_total, 1u);
  EXPECT_EQ(query_overrun.status.jobs_cycle_timeout_total, 0u);

  const auto cycle_overrun = run_case(60'000'000, 2, 75'000'000, 100'000'000);
  EXPECT_EQ(cycle_overrun.result.status,
            RuntimeCollisionLookaheadResultStatus::kInconclusive);
  EXPECT_EQ(cycle_overrun.result.reason, ErrorReason::runtime_lookahead_deadline_exceeded);
  EXPECT_EQ(cycle_overrun.status.jobs_inconclusive_total, 1u);
  EXPECT_EQ(cycle_overrun.status.jobs_query_timeout_total, 0u);
  EXPECT_EQ(cycle_overrun.status.jobs_cycle_timeout_total, 1u);
}

}  // namespace
TEST(RuntimeCollisionLookaheadSessionTest, EarlyFailureDiagnosticsDoNotInventWorldOrSelection) {
  for (const auto reason :
       {ErrorReason::runtime_lookahead_deadline_exceeded, ErrorReason::progress_cursor_invalid,
        ErrorReason::progress_generation_mismatch, ErrorReason::progress_cursor_stale}) {
    SCOPED_TRACE(link::EnumNameErrorReason(reason));
    FakeClock clock;
    clock.set(1'000'000'000);
    ManualScheduler scheduler;
    TestPublisher publisher;
    publisher.bundle = make_bundle(42);  // Present, but not read before these failures.
    ExecutionProgressPublication progress(ExecutionProgressSourceKind::kBackendCommanded,
                                          ExecutionProgressAuthorityProfile::kCommandedSimulation,
                                          "isaac", 100'000'000);
    const auto expected_reason = reason;
    if (expected_reason != ErrorReason::progress_cursor_invalid) {
      const auto generation =
          expected_reason == ErrorReason::progress_generation_mismatch ? 8U : 9U;
      const auto received =
          expected_reason == ErrorReason::progress_cursor_stale ? 700'000'000 : clock.now();
      ASSERT_TRUE(progress.publish(generation, 30'000'000, received, received).published);
    }
    auto engine = std::make_shared<TestLookaheadEngine>("early-diagnostics");
    ResultSink sink;
    RuntimeCollisionLookaheadSession::Config config;
    config.workers = 1;
    RuntimeCollisionLookaheadSession session(
        config, clock, scheduler, publisher, progress, {engine},
        [&sink](const RuntimeCollisionLookaheadSession*, RuntimeCollisionLookaheadResult result) {
          sink.push(std::move(result));
        }, accept_test_authority());
    session.arm(7, 9, std::make_shared<const TrajectoryDTO>(trajectory()));
    const auto requested_at = expected_reason == ErrorReason::runtime_lookahead_deadline_exceeded
                                  ? clock.now() - config.cycle_budget_ns
                                  : clock.now();
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (session.status().jobs_started_total == 0 && std::chrono::steady_clock::now() < limit) {
      session.request(requested_at, publisher.bundle, {});
      std::this_thread::yield();
    }
    ASSERT_GT(session.status().jobs_started_total, 0U);
    const auto result = sink.wait();
    EXPECT_EQ(result.reason, expected_reason);
    EXPECT_TRUE(result.job_context_observed);
    EXPECT_FALSE(result.selection_computed);
    EXPECT_FALSE(result.validation_completed);
    EXPECT_EQ(result.requested_at_ns, requested_at);
    EXPECT_EQ(result.cycle_deadline_ns, requested_at + config.cycle_budget_ns);
    ASSERT_NE(result.details.lookahead, nullptr);
    const auto& inputs = *result.details.lookahead;
    EXPECT_FALSE(inputs.collision_world_revision_id.has_value());
    EXPECT_FALSE(inputs.bundle_present.has_value());
    if (expected_reason == ErrorReason::runtime_lookahead_deadline_exceeded) {
      EXPECT_EQ(inputs.deadline_checked_at_ns, clock.now());
      EXPECT_FALSE(inputs.cursor_valid.has_value());
    } else {
      EXPECT_EQ(inputs.cursor_valid, expected_reason != ErrorReason::progress_cursor_invalid);
      if (expected_reason == ErrorReason::progress_cursor_stale) {
        EXPECT_EQ(inputs.cursor_received_timestamp_ns, 700'000'000);
        EXPECT_EQ(inputs.cursor_freshness_checked_at_ns, 1'000'000'000);
        EXPECT_EQ(inputs.cursor_freshness_budget_ns, 100'000'000);
      }
    }
    EXPECT_EQ(engine->check_calls.load(), 0U);
  }
}

TEST(RuntimeCollisionLookaheadSessionTest, BundleRefusalRetainsOnlyObservedBundleContext) {
  FakeClock clock;
  clock.set(1'000'000'000);
  ManualScheduler scheduler;
  TestPublisher publisher;
  auto invalid_bundle = std::make_shared<RuntimeCollisionQueryBundle>(*make_bundle(42));
  invalid_bundle->policy.reset();
  publisher.bundle = invalid_bundle;
  ExecutionProgressPublication progress(ExecutionProgressSourceKind::kBackendCommanded,
                                        ExecutionProgressAuthorityProfile::kCommandedSimulation,
                                        "isaac", 0);
  ASSERT_TRUE(progress.publish(9, 30'000'000, clock.now(), clock.now()).published);
  auto engine = std::make_shared<TestLookaheadEngine>("bundle-diagnostics");
  ResultSink sink;
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  RuntimeCollisionLookaheadSession session(
      config, clock, scheduler, publisher, progress, {engine},
      [&sink](const RuntimeCollisionLookaheadSession*, RuntimeCollisionLookaheadResult result) {
        sink.push(std::move(result));
      }, accept_test_authority());
  session.arm(7, 9, std::make_shared<const TrajectoryDTO>(trajectory()));
  ASSERT_TRUE(request_until_started(session, clock, publisher));
  const auto result = sink.wait();
  EXPECT_EQ(result.reason, ErrorReason::runtime_lookahead_bundle_invalid);
  ASSERT_NE(result.details.lookahead, nullptr);
  EXPECT_EQ(result.details.lookahead->collision_world_revision_id, 42U);
  EXPECT_EQ(result.details.lookahead->collision_world_content_hash, "world-42");
  EXPECT_EQ(result.details.lookahead->world_present, true);
  EXPECT_EQ(result.details.lookahead->policy_present, false);
  // CHANGED-BY: error-text slice (OD-516/518): the typed lookahead inputs have no
  // observed-projection member, so its absence needs no check.
  EXPECT_FALSE(result.selection_computed);
  EXPECT_FALSE(result.validation_completed);
  EXPECT_EQ(engine->check_calls.load(), 0U);
}

TEST(RuntimeCollisionLookaheadSessionTest,
     ThrowingAuthorityCallbackIsContainedInsteadOfTerminating) {
  FakeClock clock;
  clock.set(1'000'000'000);
  FaultRecordingScheduler scheduler;
  TestPublisher publisher;
  publisher.bundle = make_bundle(10);
  ExecutionProgressPublication progress(
      ExecutionProgressSourceKind::kBackendCommanded,
      ExecutionProgressAuthorityProfile::kCommandedSimulation, "isaac", 0);
  ASSERT_TRUE(progress.publish(9, 0, clock.now(), clock.now()).published);
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-authority-throws");
  engine->collision_local_waypoint = 0;
  std::atomic<int> observer_calls{0};
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  config.max_samples = 2;
  config.horizon_ns = 1;
  {
    RuntimeCollisionLookaheadSession session(
        config, clock, scheduler, publisher, progress, {engine},
        [&observer_calls](const RuntimeCollisionLookaheadSession*,
                          RuntimeCollisionLookaheadResult) {
          observer_calls.fetch_add(1, std::memory_order_relaxed);
        },
        [](const RuntimeCollisionLookaheadSession*,
           RuntimeCollisionLookaheadResult&) -> RuntimeCollisionLookaheadAuthorityDisposition {
          throw std::runtime_error("addressed Stop handoff failed");
        });
    session.arm(7, 9, std::make_shared<const TrajectoryDTO>(trajectory()));
    ASSERT_TRUE(request_until_started(session, clock, publisher));

    EXPECT_EQ(scheduler.wait_for_reasons(1U),
              std::vector<std::string>{"runtime_collision_lookahead_authority_exception"});
    EXPECT_FALSE(session.status().accepting_clear_permits);
  }  // Joins the worker, which survived the throw.
  EXPECT_EQ(observer_calls.load(std::memory_order_relaxed), 0);
}

TEST(RuntimeCollisionLookaheadSessionTest,
     ThrowingResultObserverAfterAuthorityIsContainedInsteadOfTerminating) {
  FakeClock clock;
  clock.set(1'000'000'000);
  FaultRecordingScheduler scheduler;
  TestPublisher publisher;
  publisher.bundle = make_bundle(10);
  ExecutionProgressPublication progress(
      ExecutionProgressSourceKind::kBackendCommanded,
      ExecutionProgressAuthorityProfile::kCommandedSimulation, "isaac", 0);
  ASSERT_TRUE(progress.publish(9, 0, clock.now(), clock.now()).published);
  auto engine = std::make_shared<TestLookaheadEngine>("lookahead-observer-throws");
  engine->collision_local_waypoint = 0;
  std::atomic<int> authority_calls{0};
  RuntimeCollisionLookaheadSession::Config config;
  config.workers = 1;
  config.max_samples = 2;
  config.horizon_ns = 1;
  {
    RuntimeCollisionLookaheadSession session(
        config, clock, scheduler, publisher, progress, {engine},
        [](const RuntimeCollisionLookaheadSession*, RuntimeCollisionLookaheadResult) {
          throw std::runtime_error("evidence emission failed");
        },
        [&authority_calls](const RuntimeCollisionLookaheadSession*,
                           RuntimeCollisionLookaheadResult&) {
          authority_calls.fetch_add(1, std::memory_order_relaxed);
          return RuntimeCollisionLookaheadAuthorityDisposition::kAccepted;
        });
    session.arm(7, 9, std::make_shared<const TrajectoryDTO>(trajectory()));
    ASSERT_TRUE(request_until_started(session, clock, publisher));

    EXPECT_EQ(scheduler.wait_for_reasons(1U),
              std::vector<std::string>{"runtime_collision_lookahead_result_observer_exception"});
  }  // Joins the worker, which survived the throw.
  EXPECT_EQ(authority_calls.load(std::memory_order_relaxed), 1);
}

// OD-649: the occupancy map is read per pass, never part of the world.
namespace {

class LookaheadMapSource final : public IOccupancyMapSource {
 public:
  [[nodiscard]] OccupancyMapPin Read() const noexcept override {
    return {revision.load(std::memory_order_acquire), nullptr};
  }
  std::atomic<std::uint64_t> revision{1};
};

RuntimeCollisionQueryBundlePtr make_mapped_bundle(std::uint64_t revision,
                                                  std::shared_ptr<const IOccupancyMapSource> map) {
  auto source = make_bundle(revision);
  auto bundle = std::make_shared<RuntimeCollisionQueryBundle>(*source);
  auto world = std::make_shared<CollisionWorldSnapshot>(*source->world);
  world->occupancy_map_source = std::move(map);
  bundle->world = std::move(world);
  return bundle;
}

struct MappedLookahead {
  FakeClock clock;
  ManualScheduler scheduler;
  TestPublisher publisher;
  std::shared_ptr<LookaheadMapSource> map = std::make_shared<LookaheadMapSource>();
  ExecutionProgressPublication progress{ExecutionProgressSourceKind::kBackendCommanded,
                                        ExecutionProgressAuthorityProfile::kCommandedSimulation,
                                        "isaac", 0};
  std::shared_ptr<TestLookaheadEngine> engine =
      std::make_shared<TestLookaheadEngine>("lookahead-map");
  std::mutex seen_mutex;
  std::vector<std::optional<std::uint64_t>> seen;

  MappedLookahead() {
    clock.set(1'000'000'000);
    publisher.bundle = make_mapped_bundle(10, map);
    engine->result_for_query = [this](const CollisionQuery& query) -> std::optional<CollisionResult> {
      std::lock_guard<std::mutex> lock(seen_mutex);
      seen.push_back(query.occupancy_map ? std::optional<std::uint64_t>(query.occupancy_map->revision)
                                         : std::nullopt);
      return std::nullopt;
    };
  }

  RuntimeCollisionLookaheadResult run() {
    if (!progress.publish(9, 0, clock.now(), clock.now()).published) {
      throw std::runtime_error("progress not published");
    }
    ResultSink sink;
    RuntimeCollisionLookaheadSession::Config config;
    config.workers = 1;
    RuntimeCollisionLookaheadSession session(
        config, clock, scheduler, publisher, progress, {engine},
        [&sink](const RuntimeCollisionLookaheadSession*, RuntimeCollisionLookaheadResult result) {
          sink.push(std::move(result));
        },
        accept_test_authority());
    session.arm(7, 9, std::make_shared<const TrajectoryDTO>(trajectory()));
    if (!request_until_started(session, clock, publisher)) {
      throw std::runtime_error("lookahead job not started");
    }
    return sink.wait();
  }
};

}  // namespace

TEST(RuntimeCollisionLookaheadSessionTest, AMapUpdateDuringAPassNeitherSupersedesItNorChangesItsMap) {
  MappedLookahead lookahead;
  // The map updates while the pass runs; the world does not.
  lookahead.engine->on_check = [&lookahead] {
    lookahead.map->revision.store(2, std::memory_order_release);
  };
  const auto result = lookahead.run();
  EXPECT_EQ(result.status, RuntimeCollisionLookaheadResultStatus::kClear);
  EXPECT_EQ(result.occupancy_map_revision, std::optional<std::uint64_t>(1U));
  ASSERT_FALSE(lookahead.seen.empty());
  for (const auto& revision : lookahead.seen) {
    EXPECT_EQ(revision, std::optional<std::uint64_t>(1U));
  }
}

TEST(RuntimeCollisionLookaheadSessionTest, AWorldReplacementDuringAMappedPassStillSupersedesIt) {
  MappedLookahead lookahead;
  std::atomic<bool> replaced{false};
  lookahead.engine->on_check = [&] {
    if (!replaced.exchange(true)) {
      std::lock_guard<std::mutex> lock(lookahead.publisher.mutex);
      lookahead.publisher.bundle = make_mapped_bundle(11, lookahead.map);
    }
  };
  const auto result = lookahead.run();
  EXPECT_EQ(result.status, RuntimeCollisionLookaheadResultStatus::kSupersededRevision);
  EXPECT_EQ(result.reason, ErrorReason::runtime_lookahead_revision_superseded);
  EXPECT_EQ(result.occupancy_map_revision, std::optional<std::uint64_t>(1U));
}

TEST(RuntimeCollisionLookaheadSessionTest, ARejectedPassRecordsTheMapRevisionItChecked) {
  MappedLookahead lookahead;
  lookahead.map->revision.store(4, std::memory_order_release);
  lookahead.engine->collision_local_waypoint = 0;
  const auto result = lookahead.run();
  EXPECT_EQ(result.status, RuntimeCollisionLookaheadResultStatus::kCollision);
  EXPECT_EQ(result.occupancy_map_revision, std::optional<std::uint64_t>(4U));

  // A world without a map records none.
  MappedLookahead plain;
  plain.publisher.bundle = make_bundle(10);
  plain.engine->collision_local_waypoint = 0;
  EXPECT_FALSE(plain.run().occupancy_map_revision.has_value());
}

}  // namespace manyforge::core
