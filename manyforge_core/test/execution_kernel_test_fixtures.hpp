#pragma once

// Fixtures shared by test_execution_kernel.cpp and the isolated timing build
// (test_execution_kernel_timing.cpp), which compiles them once each instead of
// including the whole Kernel test file (OD-470 (az), S9).
#include <gtest/gtest.h>

#include "collision_rule_test_helpers.hpp"
#include "resolved_stop_base_plan_fixture.hpp"

#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <iterator>
#include <limits>
#include <manyforge_core/cache/trajectory_cache_intent.hpp>
#include <manyforge_core/execution_interrupt_support.hpp>
#include <manyforge_core/execution_kernel.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_core/execution_port_participant.hpp>
#include <manyforge_core/execution_stop_support.hpp>
#include <manyforge_core/motion_interrupt/stop_profile_mapper.hpp>
#include <manyforge_core/gripper_participant_engine.hpp>
#include <manyforge_core/logical_scene_identity.hpp>
#include <manyforge_core/prepared_participant_stop_plan_codec.hpp>
#include <manyforge_core/resolved_stop_base_plan_codec.hpp>
#include <manyforge_core/runtime_participant_stop_readiness.hpp>
#include <manyforge_core/testing/addressed_request_fixtures.hpp>
#include <manyforge_core/testing/fake_execution_port.hpp>
#include <manyforge_core/testing/request_key_fixture.hpp>
#include <manyforge_core/trajectory/trajectory_splice.hpp>
#include <manyforge_core/trajectory/trajectory_sampler.hpp>
#include <manyforge_core/time/fake_clock.hpp>
#include <manyforge_core/time/manual_scheduler.hpp>
#include <manyforge_core/types/controller_lifecycle.hpp>
#include <manyforge_core/types/reason_codes.hpp>
#include <map>
#include <memory>

// Kernels in tests live on the heap: libstdc++'s std::mutex has no destructor
// TSan sees, so a stack slot reused by a later test would alias its mutexes
// and report false lock-order inversions.
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(__unix__)
#include <unistd.h>
#endif

namespace manyforge::core {
namespace {

// The error's reason token, or "" without one (assertion text only).
inline std::string reason_of(const ErrorDTO& error) {
  return error.reason ? std::string(link::EnumNameErrorReason(*error.reason)) : std::string{};
}

// Whether the error carries the Cartesian collision-disabled diagnostic mark
// (its only value is `failed`).
inline bool cartesian_diagnostic_failed(const ErrorDTO& error) {
  if (const auto* details = DetailsOf<link::ErrorDetailsCartesianPathT>(error)) {
    return details->cartesian_collision_disabled_diagnostic.has_value();
  }
  if (const auto* details = DetailsOf<link::ErrorDetailsTrajectoryLimitsT>(error)) {
    return details->cartesian_collision_disabled_diagnostic.has_value();
  }
  return false;
}

constexpr auto kTestDigestA =
    "sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
constexpr auto kTestDigestB =
    "sha256:bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
constexpr auto kTestDigestC =
    "sha256:cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc";
constexpr auto kTestDigestD =
    "sha256:dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd";

std::string test_digest(std::string_view label) {
  // Deterministic digest-shaped content identity for fixture revisions; the
  // prepared motion product admits only digest-shaped world/policy hashes.
  char hex[17];
  std::snprintf(hex, sizeof(hex), "%016llx",
                static_cast<unsigned long long>(std::hash<std::string_view>{}(label)));
  return "sha256:" + std::string(hex) + hex + hex + hex;
}

ProjectionRevisionDTO test_projection_revision() {
  return ProjectionRevisionDTO{
      RetainedBundleId{kTestDigestA}, GraphRevision{kTestDigestB},
      SceneRevision{SceneId{kTestDigestC}, 1U, ContentDigest{kTestDigestD}}};
}

// --- Mock backends ---

class MockPlanner : public IPlannerBackend {
 public:
  PlanResultDTO next_result;
  std::vector<PlanResultDTO> result_sequence;
  std::function<void(int)> on_plan;
  std::optional<IkResultDTO> next_ik_result;
  std::optional<IkRequestDTO> last_ik_request;
  int plan_count = 0;
  int cancel_count = 0;
  PlanRequestDTO last_request = testing::make_test_plan_request(
      "unplanned",
      ResolvedJointGoalDTO{
          {ResourceId("joint.1"), ResourceId("joint.2")}, {"j1", "j2"}, {0.0, 0.0}},
      {"j1", "j2"}, {0.0, 0.0});
  std::vector<std::uint32_t> planning_attempt_indices;

  PlanResultDTO plan(const PlanRequestDTO& request, std::stop_token stop) override {
    // Counts the stops this call receives, including one requested before it.
    std::stop_callback counted(stop, [this] { ++cancel_count; });
    ++plan_count;
    last_request = request;
    planning_attempt_indices.push_back(request.planning_attempt_index);
    if (on_plan) {
      on_plan(plan_count);
    }
    if (!result_sequence.empty()) {
      auto result = result_sequence.front();
      result_sequence.erase(result_sequence.begin());
      if (result.trajectory.has_value() && !result.projection_revision.valid()) {
        result.projection_revision = request.projection_binding.projection_revision;
      }
      if (result.trajectory.has_value() && result.trajectory->resources.empty()) {
        result.trajectory->resources = request.resources;
      }
      return result;
    }
    auto result = next_result;
    if (result.trajectory.has_value() && !result.projection_revision.valid()) {
      result.projection_revision = request.projection_binding.projection_revision;
    }
    if (result.trajectory.has_value() && result.trajectory->resources.empty()) {
      result.trajectory->resources = request.resources;
    }
    return result;
  }

  IkResultDTO solve_ik(const IkRequestDTO& request, std::stop_token) override {
    last_ik_request = request;
    return next_ik_result.value_or(IkResultDTO{});
  }
};

class SlowMockPlanner : public IPlannerBackend {
 public:
  PlanResultDTO next_result;
  int plan_count = 0;
  int cancel_count = 0;
  PlanRequestDTO last_request = testing::make_test_plan_request(
      "unplanned",
      ResolvedJointGoalDTO{
          {ResourceId("joint.1"), ResourceId("joint.2")}, {"j1", "j2"}, {0.0, 0.0}},
      {"j1", "j2"}, {0.0, 0.0});

  SlowMockPlanner() {
    next_result.trajectory = TrajectoryDTO{};
    next_result.trajectory->resources = {ResourceId("joint.1"), ResourceId("joint.2")};
    next_result.trajectory->joint_names = {"j1", "j2"};
    next_result.trajectory->waypoints.push_back(TrajectoryWaypointDTO{0.0, {0.0, 0.0}, {}, {}});
    next_result.trajectory->waypoints.push_back(TrajectoryWaypointDTO{1.0, {1.0, 1.0}, {}, {}});
  }

  PlanResultDTO plan(const PlanRequestDTO& request, std::stop_token stop) override {
    ++plan_count;
    last_request = request;

    {
      std::lock_guard<std::mutex> lock(mu_);
      cancel_requested_ = false;
    }
    // This call's stop, also one requested before the call.
    std::stop_callback on_stop(stop, [this] {
      {
        std::lock_guard<std::mutex> lock(mu_);
        ++cancel_count;
        cancel_requested_ = true;
      }
      release_cv_.notify_all();
    });

    // Signal that we're in the plan call; a stop from here on is counted at once.
    {
      std::lock_guard<std::mutex> lock(mu_);
      in_plan_ = true;
    }
    in_plan_cv_.notify_all();

    // Wait until released, cancelled, or for a timeout. This timeout is a
    // last-resort test fail-safe, not part of the behavior under test; keep it
    // comfortably above loaded stability-gate scheduling jitter so stop/reset
    // tests do not lose the race before they can issue the control command.
    {
      std::unique_lock<std::mutex> lock(mu_);
      release_cv_.wait_for(lock, std::chrono::seconds(5),
                           [this]() { return released_ || cancel_requested_; });
      if (cancel_requested_) {
        PlanResultDTO cancelled;
        cancelled.error = MakeError(kErrorPlanningFailed, ErrorReason::planning_cancelled_by_interrupt);
        return cancelled;
      }
    }

    auto result = next_result;
    if (result.trajectory.has_value() && !result.projection_revision.valid()) {
      result.projection_revision = request.projection_binding.projection_revision;
    }
    if (result.trajectory.has_value() && result.trajectory->resources.empty()) {
      result.trajectory->resources = request.resources;
    }
    return result;
  }

  // Bounded for the same reason as ControlledExecution's wait_until_*
  // helpers: an unbounded cv_.wait can park forever under contention
  // and hand the test up to the ctest-level 60 s ceiling with a less
  // specific failure than an in-test ASSERT_TRUE timeout.
  bool wait_until_in_plan(std::chrono::milliseconds timeout = std::chrono::milliseconds(2000)) {
    std::unique_lock<std::mutex> lock(mu_);
    return in_plan_cv_.wait_for(lock, timeout, [this]() { return in_plan_; });
  }

  void release() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      released_ = true;
    }
    release_cv_.notify_all();
  }

 private:
  std::mutex mu_;
  std::condition_variable in_plan_cv_;
  std::condition_variable release_cv_;
  bool in_plan_ = false;
  bool released_ = false;
  bool cancel_requested_ = false;
};

class MockFocusedPorts final : public IObservedRobotStateProvider,
                               public IRobotKinematics,
                               public IReferencePoseResolver,
                               public ITrajectoryValidator,
                               public ICollisionTrajectoryProjector,
                               public ICollisionDiagnosticComparator,
                               public IGripperCommandBackend {
 public:
  MockFocusedPorts() = default;

  MockFocusedPorts(const MockFocusedPorts& other) { *this = other; }

  MockFocusedPorts& operator=(const MockFocusedPorts& other) {
    if (this == &other) {
      return *this;
    }
    current_state_value = other.current_state_value;
    addressed_publication_value = other.addressed_publication_value;
    next_validation = other.next_validation;
    next_collision = other.next_collision;
    collision_sequence = other.collision_sequence;
    next_fk = other.next_fk;
    next_reference_pose = other.next_reference_pose;
    reference_pose_sequence = other.reference_pose_sequence;
    fk_sequence = other.fk_sequence;
    next_limits = other.next_limits;
    current_revision = other.current_revision;
    get_state_count = other.get_state_count;
    validate_count = other.validate_count;
    collision_count.store(other.collision_count.load());
    expand_count = other.expand_count;
    fk_count = other.fk_count;
    last_fk_request = other.last_fk_request;
    last_expand_trajectory = other.last_expand_trajectory;
    next_expand_result = other.next_expand_result;
    expand_extra_joint = other.expand_extra_joint;
    last_validation_options = other.last_validation_options;
    throw_get_state = other.throw_get_state;
    throw_fk = other.throw_fk;
    on_validate = other.on_validate;
    return *this;
  }

  RobotStateDTO current_state_value;
  std::optional<ObservedStatePublicationDTO> addressed_publication_value;
  ValidationResultDTO next_validation;
  CollisionCheckResultDTO next_collision;
  mutable std::vector<CollisionCheckResultDTO> collision_sequence;
  Pose3DTO next_fk;
  Result<Pose3DTO> next_reference_pose = Result<Pose3DTO>::Ok(Pose3DTO{});
  mutable std::vector<Result<Pose3DTO>> reference_pose_sequence;
  mutable std::vector<Pose3DTO> fk_sequence;
  JointLimitsDTO next_limits;
  CollisionWorldRevision current_revision{1, test_digest("mock-collision-world")};

  mutable int get_state_count = 0;
  mutable int validate_count = 0;
  // Written from kernel worker threads while tests poll it;
  // atomic so unsynchronized reads stay defined.
  mutable std::atomic<int> collision_count{0};
  mutable int expand_count = 0;
  mutable int fk_count = 0;
  mutable FkRequestDTO last_fk_request;
  mutable TrajectoryDTO last_expand_trajectory;
  std::optional<Result<TrajectoryDTO>> next_expand_result;
  /// Like the RoboPlan projector: append a non-group joint held at 0 to the
  /// positions only, leaving the group's V/A vectors unexpanded.
  std::optional<std::string> expand_extra_joint;
  mutable ValidationOptionsDTO last_validation_options;
  bool throw_get_state = false;
  bool throw_fk = false;
  std::function<void()> on_validate;
  mutable std::mutex gripper_mutex;
  GripperCommandStatusDTO gripper_status;
  GripperCommandRequestDTO last_gripper_request;
  std::atomic<int> gripper_command_count{0};
  std::atomic<int> gripper_mark_lost_count{0};
  std::atomic<int> gripper_invalidation_count{0};
  std::atomic<bool> gripper_admission_blocked{false};
  std::atomic<GripperInvalidationReason> last_gripper_invalidation_reason{
      GripperInvalidationReason::kReset};

  Result<RobotStateDTO> current_state(std::int64_t) const override {
    ++get_state_count;
    if (throw_get_state) {
      return Result<RobotStateDTO>::Err(MakeError(kErrorExecutionRejected, ErrorReason::observed_state_unavailable));
    }
    return Result<RobotStateDTO>::Ok(current_state_value);
  }

  const ObservedRobotStatePublication* publication() const noexcept override { return nullptr; }

  Result<ObservedStatePublicationDTO> addressed_publication(
      const ControlBindingId& control_binding_id,
      const ControlBindingRevision& control_binding_revision) const override {
    if (!addressed_publication_value.has_value() ||
        addressed_publication_value->control_binding_id != control_binding_id ||
        addressed_publication_value->control_binding_revision != control_binding_revision) {
      return Result<ObservedStatePublicationDTO>::Err(
          MakeError(kErrorStartStateMismatch, ErrorReason::addressed_observed_state_unavailable));
    }
    return Result<ObservedStatePublicationDTO>::Ok(*addressed_publication_value);
  }

  Result<ProgramFrameResolutionContextDTO> capture_program_frame_resolution_context(
      ProgramFrameResolutionCaptureDTO capture) const override {
    std::sort(capture.runtime_object_bindings.begin(), capture.runtime_object_bindings.end(),
              [](const auto& left, const auto& right) {
                return left.runtime_object_id < right.runtime_object_id;
              });
    ProgramFrameResolutionContextDTO context{std::move(capture.binding),
                                             std::move(capture.start_state),
                                             std::move(capture.observed_start_publication),
                                             capture.projection_binding,
                                             std::move(capture.logical_scene),
                                             std::move(capture.runtime_object_bindings),
                                             {},
                                             {},
                                             capture.captured_at_ns};
    if (!context.valid()) {
      return Result<ProgramFrameResolutionContextDTO>::Err(
          MakeError(kErrorMissingReference, ErrorReason::scene_frame_context_mismatch));
    }
    return Result<ProgramFrameResolutionContextDTO>::Ok(std::move(context));
  }

  ValidationResultDTO validate_non_collision(const TrajectoryDTO& trajectory,
                                             const ValidationOptionsDTO& options,
                                             const CollisionCancellationToken&) const override {
    ++validate_count;
    last_validation_options = options;
    if (on_validate) {
      on_validate();
    }
    auto result = next_validation;
    if (result.valid && !result.error.has_value() && !result.trajectory_metrics.has_value() &&
        !trajectory.waypoints.empty()) {
      result.trajectory_metrics = TrajectoryValidationMetricsDTO{
          trajectory.waypoints.back().time_from_start_s,
          std::vector<double>(trajectory.joint_names.size(), 0.0),
          std::vector<double>(trajectory.joint_names.size(), 0.0),
          options.max_tcp_linear_speed_mps > 0.0 ? std::optional<double>{0.0} : std::nullopt};
    }
    return result;
  }

  Result<TrajectoryDTO> expand_for_collision(const TrajectoryDTO& trajectory,
                                             const RobotStateDTO&) const override {
    ++expand_count;
    last_expand_trajectory = trajectory;
    if (next_expand_result.has_value()) {
      return *next_expand_result;
    }
    if (expand_extra_joint) {
      auto expanded = trajectory;
      expanded.joint_names.push_back(*expand_extra_joint);
      for (auto& waypoint : expanded.waypoints) waypoint.positions_rad.push_back(0.0);
      return Result<TrajectoryDTO>::Ok(std::move(expanded));
    }
    return Result<TrajectoryDTO>::Ok(trajectory);
  }

  CollisionCheckResultDTO collision_check(const CollisionCheckRequestDTO& /*request*/) const {
    ++collision_count;
    if (!collision_sequence.empty()) {
      auto result = collision_sequence.front();
      collision_sequence.erase(collision_sequence.begin());
      return result;
    }
    return next_collision;
  }

  Result<Pose3DTO> forward_kinematics(const FkRequestDTO& request) const override {
    ++fk_count;
    last_fk_request = request;
    if (throw_fk) {
      return Result<Pose3DTO>::Err(
          MakeError(kErrorInvalidRequest, ErrorReason::retained_fk_binding_mismatch));
    }
    if (!fk_sequence.empty()) {
      auto result = fk_sequence.front();
      fk_sequence.erase(fk_sequence.begin());
      return Result<Pose3DTO>::Ok(result);
    }
    return Result<Pose3DTO>::Ok(next_fk);
  }

  Result<std::map<std::string, Pose3DTO>> forward_kinematics_batch(
      const RobotStateDTO& robot_state, const std::vector<std::string>& target_frames,
      const std::string& base_frame) const override {
    std::map<std::string, Pose3DTO> poses;
    for (const auto& frame : target_frames) {
      auto pose = forward_kinematics(FkRequestDTO{robot_state, frame, base_frame});
      if (!pose.ok()) {
        return Result<std::map<std::string, Pose3DTO>>::Err(pose.error());
      }
      poses.emplace(frame, std::move(pose.value()));
    }
    return Result<std::map<std::string, Pose3DTO>>::Ok(std::move(poses));
  }

  Result<Pose3DTO> resolve_reference_pose(const ReferenceDTO& /*reference*/,
                                          const ProgramFrameResolutionContextDTO&) const override {
    if (!reference_pose_sequence.empty()) {
      auto result = reference_pose_sequence.front();
      reference_pose_sequence.erase(reference_pose_sequence.begin());
      return result;
    }
    return next_reference_pose;
  }

  Result<JointLimitsDTO> joint_limits(const std::string& /*robot_id*/,
                                      const std::string& /*group_id*/) const override {
    return Result<JointLimitsDTO>::Ok(next_limits);
  }

  Result<std::vector<std::string>> group_joint_names(const std::string&) const override {
    return Result<std::vector<std::string>>::Ok(current_state_value.joint_names);
  }

  CollisionWorldRevision current_collision_world_revision() { return current_revision; }

  CollisionResult compare(const CollisionQuery& query) const override {
    CollisionCheckRequestDTO request;
    request.robot_state = query.robot_state;
    const auto legacy = collision_check(request);
    CollisionResult result;
    result.query_id = query.query_id;
    result.surface = query.surface;
    result.collision_world_revision = current_revision;
    result.in_collision = legacy.in_collision;
    result.engine_status = CollisionEngineStatus::kDiagnosticIncomplete;
    result.decision = legacy.in_collision ? CollisionDecisionResult::kInconclusiveFail
                                          : CollisionDecisionResult::kPass;
    result.engine_id = "mock_collision_diagnostic_comparator";
    result.engine_version = "test";
    return result;
  }

  GripperCommandResultDTO command_gripper(const GripperCommandRequestDTO& request) override {
    std::lock_guard<std::mutex> lock(gripper_mutex);
    if (gripper_admission_blocked.load(std::memory_order_acquire)) {
      return {false, 0, 0,
              MakeError("gripper_command_not_authorized")};
    }
    ++gripper_command_count;
    last_gripper_request = request;
    gripper_status.state = GripperCommandState::kExecuting;
    gripper_status.gripper_id = request.gripper_id;
    gripper_status.command_id = 41;
    gripper_status.generation = 73;
    ++gripper_status.revision;
    gripper_status.target_position = request.target_position;
    return {true, 41, 73, std::nullopt};
  }

  GripperCommandStatusDTO get_gripper_status(const std::string& gripper_id) const override {
    std::lock_guard<std::mutex> lock(gripper_mutex);
    auto status = gripper_status;
    status.gripper_id = gripper_id;
    return status;
  }

  GripperCommandResultDTO mark_gripper_grasp_lost(const std::string& gripper_id,
                                                  std::uint64_t expected_command_id,
                                                  std::uint64_t expected_generation,
                                                  const std::string& evidence_label,
                                                  const std::string& /*message*/,
                                                  const std::string& reason_code) override {
    std::lock_guard<std::mutex> lock(gripper_mutex);
    if (gripper_status.command_id != expected_command_id ||
        gripper_status.generation != expected_generation) {
      return {false, gripper_status.command_id, gripper_status.generation,
              MakeError("stale_gripper_state")};
    }
    ++gripper_mark_lost_count;
    gripper_status.state = GripperCommandState::kFailed;
    gripper_status.gripper_id = gripper_id;
    gripper_status.evidence.push_back(evidence_label);
    gripper_status.error = MakeError(reason_code);
    ++gripper_status.revision;
    return {true, gripper_status.command_id, gripper_status.generation, std::nullopt};
  }

  // The targets the engine fenced and reopened, in call order.
  std::mutex targets_mutex;
  std::vector<std::string> fenced_targets;
  std::vector<std::string> reopened_targets;
  void invalidate_gripper_target_commands(const std::string &gripper_id,
                                        GripperInvalidationReason reason) noexcept override {
    {
      std::lock_guard target_lock(targets_mutex);
      fenced_targets.push_back(gripper_id);
    }
    std::lock_guard<std::mutex> lock(gripper_mutex);
    gripper_admission_blocked.store(true, std::memory_order_release);
    last_gripper_invalidation_reason.store(reason, std::memory_order_release);
    ++gripper_invalidation_count;
    gripper_status.state = GripperCommandState::kIdle;
    ++gripper_status.generation;
    ++gripper_status.revision;
  }
  Result<void> try_authorize_gripper_target_commands(
      const std::string &gripper_id) noexcept override {
    {
      std::lock_guard target_lock(targets_mutex);
      reopened_targets.push_back(gripper_id);
    }
    std::lock_guard<std::mutex> lock(gripper_mutex);
    gripper_admission_blocked.store(false, std::memory_order_release);
    return Result<void>::Ok();
  }

};

class MockPlanningSceneSynchronizer final : public IPlanningSceneSynchronizer {
 public:
  Result<ProjectionRevisionDTO> SynchronizeBeforePlanning(
      const std::span<const SceneResourceId> resources = {}) override {
    ++call_count;
    scoped_resources.assign(resources.begin(), resources.end());
    return next_result;
  }

  int call_count{};
  std::vector<SceneResourceId> scoped_resources;
  Result<ProjectionRevisionDTO> next_result =
      Result<ProjectionRevisionDTO>::Ok(test_projection_revision());
};

class MockCollisionWorldPublisher final : public ICollisionWorldSnapshotPublisher {
 public:
  CollisionWorldSnapshotPtr current_snapshot = std::make_shared<const CollisionWorldSnapshot>();
  std::optional<CollisionPolicySnapshot> current_policy;
  bool throw_on_snapshot = false;
  mutable std::atomic<int> bundle_call_count{0};
  mutable std::atomic<int> published_runtime_bundle_call_count{0};
  std::optional<int> throw_on_bundle_call_number;
  std::vector<int> throw_on_bundle_call_numbers;
  std::optional<int> throw_on_published_runtime_bundle_call_number;
  std::vector<int> throw_on_published_runtime_bundle_call_numbers;
  bool lease_inventory_enabled = true;
  std::int64_t lease_inventory_captured_at_ns = 0;
  ProjectionRevisionDTO lease_projection_revision = test_projection_revision();
  std::shared_ptr<const LogicalSceneSnapshotDTO> current_logical_scene;
  mutable std::atomic<int> lease_inventory_call_count{0};
  mutable std::atomic<int> lease_retain_call_count{0};
  std::function<void()> on_lease_retain;
  mutable std::atomic<int> lease_release_call_count{0};

  CollisionWorldSnapshotPtr snapshot() const override {
    if (throw_on_snapshot) {
      throw std::runtime_error("snapshot unavailable");
    }
    return current_snapshot;
  }

  CollisionWorldRevision published_collision_world_revision() const override {
    if (throw_on_snapshot) {
      throw std::runtime_error("snapshot unavailable");
    }
    return current_snapshot ? current_snapshot->revision : CollisionWorldRevision{};
  }

  std::optional<CollisionPolicySnapshot> collision_policy_snapshot() const override {
    return current_policy;
  }

  CollisionWorldPolicySnapshotBundle collision_world_policy_snapshot_bundle() const override {
    const int call = bundle_call_count.fetch_add(1) + 1;
    if ((throw_on_bundle_call_number.has_value() && call == *throw_on_bundle_call_number) ||
        std::find(throw_on_bundle_call_numbers.begin(), throw_on_bundle_call_numbers.end(), call) !=
            throw_on_bundle_call_numbers.end()) {
      throw std::runtime_error("snapshot bundle unavailable");
    }
    return {snapshot(), current_policy};
  }

  std::optional<CollisionWorldLeaseInventory> current_scene_snapshot_lease_inventory()
      const override {
    lease_inventory_call_count.fetch_add(1);
    if (!lease_inventory_enabled) {
      return std::nullopt;
    }
    return make_lease_inventory(ProjectionLeaseId{"mock_current_lease"});
  }

  std::optional<CollisionWorldLeaseInventory> retain_scene_snapshot_lease_inventory(
      ProjectionLeaseId projection_lease_id = ProjectionLeaseId{std::string{}}) override {
    lease_retain_call_count.fetch_add(1);
    if (on_lease_retain) on_lease_retain();
    if (!lease_inventory_enabled) {
      return std::nullopt;
    }
    if (projection_lease_id.empty()) {
      projection_lease_id =
          ProjectionLeaseId{"mock_lease_" + std::to_string(lease_retain_call_count.load())};
    }
    return make_lease_inventory(std::move(projection_lease_id));
  }

  void release_scene_snapshot_lease_inventory(
      const ProjectionLeaseId& /*projection_lease_id*/) override {
    lease_release_call_count.fetch_add(1);
  }

  RuntimeCollisionQueryBundlePtr published_runtime_collision_query_bundle() const override {
    const int call = published_runtime_bundle_call_count.fetch_add(1) + 1;
    if ((throw_on_published_runtime_bundle_call_number.has_value() &&
         call == *throw_on_published_runtime_bundle_call_number) ||
        std::find(throw_on_published_runtime_bundle_call_numbers.begin(),
                  throw_on_published_runtime_bundle_call_numbers.end(),
                  call) != throw_on_published_runtime_bundle_call_numbers.end()) {
      throw std::runtime_error("published runtime snapshot bundle unavailable");
    }
    // Test cases replace these fields directly. Treat the next getter as the
    // test writer's publication, then return the same base until another edit.
    const std::lock_guard lock(runtime_bundle_mutex_);
    const auto world = snapshot();
    const bool same_policy = runtime_bundle_ &&
        (current_policy ? runtime_bundle_->policy && *runtime_bundle_->policy == *current_policy
                        : !runtime_bundle_->policy);
    if (!same_policy || runtime_bundle_->world != world ||
        runtime_bundle_->projection_revision != lease_projection_revision) {
      runtime_bundle_ = build_runtime_collision_query_bundle(
          CollisionWorldPolicySnapshotBundle{world, current_policy}, lease_projection_revision);
      publish_runtime_collision_policies(runtime_bundle_);
    }
    return runtime_bundle_;
  }

 private:
  mutable std::mutex runtime_bundle_mutex_;
  mutable RuntimeCollisionQueryBundlePtr runtime_bundle_;

  CollisionWorldLeaseInventory make_lease_inventory(ProjectionLeaseId projection_lease_id) const {
    CollisionWorldLeaseInventory inventory;
    inventory.projection_binding =
        ProjectionLeaseBindingDTO{lease_projection_revision, std::move(projection_lease_id)};
    inventory.logical_scene = current_logical_scene
                                  ? current_logical_scene
                                  : testing::make_test_logical_scene(inventory.projection_binding);
    inventory.captured_at_ns = lease_inventory_captured_at_ns;
    inventory.bundle = {snapshot(), current_policy};
    return inventory;
  }
};

class FakeCollisionApplyFenceAdmissionGate final : public IResourceOperationAdmissionGate {
 public:
  FakeCollisionApplyFenceAdmissionGate()
      : admission_mutex_(std::make_shared<std::recursive_mutex>()) {}

  [[nodiscard]] std::shared_ptr<std::recursive_mutex> shared_admission_mutex() const override {
    return admission_mutex_;
  }

  [[nodiscard]] Result<void> reserve(ResourceSlotTable&, const ResourceSlotOwnerDTO&,
                                     const std::vector<ResourceId>&) override {
    return Result<void>::Err(MakeError(ErrorCode::kInvalidRequest));
  }

  [[nodiscard]] Result<void> reserve_batch(
      ResourceSlotTable&,
      const std::vector<ResourceSlotReservationOwnerDTO>&) override {
    return Result<void>::Err(MakeError(ErrorCode::kInvalidRequest));
  }

  [[nodiscard]] std::vector<ResourceId> current_fenced_resources(
      const std::vector<ResourceId>& resources) const override {
    return held ? resources : std::vector<ResourceId>{};
  }

  [[nodiscard]] bool exact_fence_covers(
      const ConfigurationFenceId& fence_id,
      const std::vector<ResourceId>& resources) const override {
    return held && held_fence_id.has_value() && *held_fence_id == fence_id &&
           std::all_of(resources.begin(), resources.end(), [&](const auto& resource) {
             return std::find(held_scope.resources.begin(), held_scope.resources.end(), resource) !=
                    held_scope.resources.end();
           });
  }

  [[nodiscard]] bool exact_fence_is_held(
      const ConfigurationFenceId& fence_id,
      const ConfigurationFenceScopeDTO& scope) const override {
    return held && held_fence_id.has_value() && *held_fence_id == fence_id &&
           held_scope == scope;
  }

  bool held{true};
  std::optional<ConfigurationFenceId> held_fence_id;
  ConfigurationFenceScopeDTO held_scope;

 private:
  std::shared_ptr<std::recursive_mutex> admission_mutex_;
};

class BlockingCollisionApplyFenceAdmissionGate final : public IResourceOperationAdmissionGate {
 public:
  BlockingCollisionApplyFenceAdmissionGate(ConfigurationFenceId fence_id,
                                           ConfigurationFenceScopeDTO scope)
      : fence_id_(std::move(fence_id)),
        scope_(std::move(scope)),
        verification_entered_future_(verification_entered_.get_future()),
        release_verification_future_(release_verification_.get_future().share()) {}

  std::shared_ptr<std::recursive_mutex> shared_admission_mutex() const override {
    return admission_mutex_;
  }

  Result<void> reserve(ResourceSlotTable&, const ResourceSlotOwnerDTO&,
                       const std::vector<ResourceId>&) override {
    return Result<void>::Err(MakeError(ErrorCode::kInvalidRequest));
  }

  Result<void> reserve_batch(ResourceSlotTable&,
                             const std::vector<ResourceSlotReservationOwnerDTO>&) override {
    return Result<void>::Err(MakeError(ErrorCode::kInvalidRequest));
  }

  std::vector<ResourceId> current_fenced_resources(const std::vector<ResourceId>&) const override {
    return {};
  }

  bool exact_fence_covers(const ConfigurationFenceId&,
                          const std::vector<ResourceId>&) const override {
    return false;
  }

  bool exact_fence_is_held(const ConfigurationFenceId& fence_id,
                           const ConfigurationFenceScopeDTO& scope) const override {
    verification_entered_.set_value();
    release_verification_future_.wait();
    return fence_id == fence_id_ && scope == scope_;
  }

  bool wait_until_verification_entered(std::chrono::milliseconds timeout) {
    return verification_entered_future_.wait_for(timeout) == std::future_status::ready;
  }

  void release_verification() { release_verification_.set_value(); }

 private:
  ConfigurationFenceId fence_id_;
  ConfigurationFenceScopeDTO scope_;
  std::shared_ptr<std::recursive_mutex> admission_mutex_ = std::make_shared<std::recursive_mutex>();
  mutable std::promise<void> verification_entered_;
  std::future<void> verification_entered_future_;
  std::promise<void> release_verification_;
  std::shared_future<void> release_verification_future_;
};

ConfigurationFenceScopeDTO make_collision_apply_fence_scope(
    std::string resource_id = "resource:collision-apply") {
  ConfigurationFenceScopeDTO scope;
  scope.controllable_component_ids = {ControllableComponentId{"component:collision-apply"}};
  scope.domains = {ConfigurationFenceDomainScopeDTO{ControlDomainId{"domain:collision-apply"},
                                                    std::nullopt,
                                                    ControlDomainRevision{"revision:candidate"}}};
  scope.bindings = {
      ConfigurationFenceBindingScopeDTO{ControlBindingId{"binding:collision-apply"}, std::nullopt,
                                        ControlBindingRevision{"revision:candidate"}}};
  scope.resources = {ResourceId{std::move(resource_id)}};
  return scope;
}

class MockCollisionEngine final : public ICollisionQueryEngine {
 public:
  void set_diagnostic_enumeration_complete(bool value) {
    capability_.diagnostic_reports_all_collision_pairs = value;
  }
  CollisionResult default_result;
  std::map<std::int64_t, CollisionResult> result_by_waypoint;
  std::vector<CollisionResult> result_sequence;
  std::function<std::optional<CollisionResult>(const CollisionQuery&)> result_for_query;
  std::function<void(const CollisionQuery&)> on_check;
  std::atomic<int> check_count{0};
  bool block_until_cancel_requested = false;
  std::mutex block_mutex;
  std::condition_variable block_cv;
  bool release_blocked_checks = false;
  std::atomic<int> blocked_check_count{0};
  std::atomic<int> cancel_observed_count{0};
  std::atomic<int> runtime_checks_in_flight{0};
  std::atomic<int> runtime_query_prepare_count{0};
  std::atomic<RuntimeCollisionQueryPrepareStatus> runtime_query_prepare_status{
      RuntimeCollisionQueryPrepareStatus::kReady};
  std::atomic<int> runtime_snapshot_prepare_count{0};
  std::atomic<bool> runtime_prepare_overlapped_check{false};
  std::mutex cancel_reason_mutex;
  std::string last_cancel_reason;

  MockCollisionEngine() {
    default_result.in_collision = false;
    default_result.engine_status = CollisionEngineStatus::kOk;
    default_result.decision = CollisionDecisionResult::kPass;
    capability_.engine_id = "mock_authoritative_engine";
    capability_.engine_version = "test";
    capability_.library_lineage = "unit_test";
    capability_.supported_geometry_kinds = {"box"};
    capability_.supports_distance_query = true;
    capability_.supported_distance_request_modes = {
        CollisionDistanceRequestMode::kNone, CollisionDistanceRequestMode::kSelectedCollidingPairs,
        CollisionDistanceRequestMode::kAllCollidingPairs,
        CollisionDistanceRequestMode::kAllActivePairs};
    capability_.supports_penetration_depth = true;
    capability_.diagnostic_reports_all_collision_pairs = true;
    capability_.thread_safety = CollisionEngineThreadSafetyClass::kSingleContextExclusive;
    capability_.mutable_context_id =
        "mock_collision_engine:" + std::to_string(reinterpret_cast<std::uintptr_t>(this));
    capability_.deterministic_ordering = true;
    capability_.runtime_query_memory_model = RuntimeCollisionQueryMemoryModel::kMeasuredBounded;
    capability_.runtime_query_max_joints = 256;
    capability_.runtime_query_max_world_bodies = 4096;
    capability_.runtime_query_max_collision_pairs = 4096;
    capability_.runtime_query_clean_allocation_upper_bound = 16;
    capability_.runtime_query_snapshot_change_may_allocate = true;
    capability_.runtime_query_snapshot_change_allocation_upper_bound = 256;
    capability_.runtime_query_qualified_wcet_ns = 10'000'000;
    capability_.runtime_query_snapshot_change_qualified_wcet_ns = 10'000'000;
  }

  const CollisionEngineCapabilityDescriptor& capability() const override { return capability_; }

  CollisionResult check(const CollisionWorldSnapshot& snapshot, const CollisionQuery& query,
                        const CollisionPolicySnapshot& policy,
                        const CollisionCancellationToken& cancel) override {
    check_count.fetch_add(1);
    last_collision_world_revision = snapshot.revision;
    last_policy_id = policy.policy_id;
    last_policy_revision_id = policy.revision.revision_id;
    last_timeout_budget_ns = query.timeout_budget_ns;
    if (on_check) {
      on_check(query);
    }
    if (block_until_cancel_requested) {
      blocked_check_count.fetch_add(1);
      block_cv.notify_all();
      std::unique_lock<std::mutex> lock(block_mutex);
      while (!release_blocked_checks && !cancel.is_cancel_requested()) {
        block_cv.wait_for(lock, std::chrono::milliseconds(1));
      }
    }
    CollisionResult result = default_result;
    if (result_for_query) {
      if (auto custom = result_for_query(query)) {
        result = *custom;
      }
    } else if (!result_sequence.empty()) {
      result = result_sequence.front();
      result_sequence.erase(result_sequence.begin());
    } else if (query.waypoint_index) {
      auto it = result_by_waypoint.find(*query.waypoint_index);
      if (it != result_by_waypoint.end()) {
        result = it->second;
      }
    }
    result.query_id = query.query_id;
    result.surface = query.surface;
    result.state_time_ns = query.state_time_ns;
    result.collision_world_revision = snapshot.revision;
    result.engine_id = capability_.engine_id;
    result.engine_version = capability_.engine_version;
    if (cancel.is_cancel_requested()) {
      cancel_observed_count.fetch_add(1);
      {
        std::lock_guard<std::mutex> lock(cancel_reason_mutex);
        last_cancel_reason = cancel.reason();
      }
      result.in_collision = false;
      result.normalized_pairs.clear();
      result.engine_status = CollisionEngineStatus::kCancelled;
      result.decision = CollisionDecisionResult::kInconclusiveFail;
      result.raw_diagnostics["cancel_reason"] = cancel.reason();
    }
    return result;
  }

  RuntimeCollisionQueryPrepareStatus prepare_runtime_query(
      std::span<const std::string> canonical_joint_names) noexcept override {
    runtime_query_prepare_count.fetch_add(1, std::memory_order_relaxed);
    if (runtime_checks_in_flight.load(std::memory_order_acquire) > 0) {
      runtime_prepare_overlapped_check.store(true, std::memory_order_release);
    }
    try {
      runtime_joint_names.assign(canonical_joint_names.begin(), canonical_joint_names.end());
      return runtime_query_prepare_status.load(std::memory_order_acquire);
    } catch (...) {
      return RuntimeCollisionQueryPrepareStatus::kEngineError;
    }
  }

  RuntimeCollisionQueryPrepareStatus prepare_runtime_snapshot(
      const CollisionWorldSnapshot& /*snapshot*/) noexcept override {
    runtime_snapshot_prepare_count.fetch_add(1, std::memory_order_relaxed);
    if (runtime_checks_in_flight.load(std::memory_order_acquire) > 0) {
      runtime_prepare_overlapped_check.store(true, std::memory_order_release);
    }
    return RuntimeCollisionQueryPrepareStatus::kReady;
  }

  RuntimeCollisionQueryResultView check_runtime(
      const CollisionWorldSnapshot& snapshot,
      const RuntimeCollisionQueryRequest& request) noexcept override {
    struct InFlightGuard {
      std::atomic<int>& count;
      explicit InFlightGuard(std::atomic<int>& in_flight) : count(in_flight) {
        count.fetch_add(1, std::memory_order_acq_rel);
      }
      ~InFlightGuard() { count.fetch_sub(1, std::memory_order_acq_rel); }
    } in_flight_guard{runtime_checks_in_flight};
    runtime_observations.clear();
    runtime_clearance_observations.clear();
    try {
      CollisionQuery query;
      query.query_id = "runtime_test_query";
      query.surface = CollisionSurface::kObservedRuntimeMonitor;
      query.collision_world_revision = snapshot.revision;
      query.robot_state.joint_names = runtime_joint_names;
      query.robot_state.positions_rad.assign(request.positions_rad.begin(),
                                             request.positions_rad.end());
      query.waypoint_index = 0;
      query.state_time_ns = request.state_time_ns;
      query.timeout_budget_ns = request.timeout_budget_ns;
      query.distance_request_mode = request.distance_request_mode;
      query.selected_distance_pairs.assign(request.selected_distance_pairs.begin(),
                                           request.selected_distance_pairs.end());
      if (request.distance_request_mode != CollisionDistanceRequestMode::kNone) {
        query.required_capabilities = {"distance", "penetration_depth"};
      }
      CollisionCancellationToken cancel;
      runtime_result = check(snapshot, query, CollisionPolicySnapshot{}, cancel);
      for (auto& pair : runtime_result.normalized_pairs) {
        if (pair.body_b < pair.body_a) {
          std::swap(pair.body_a, pair.body_b);
        }
      }
      for (auto& clearance : runtime_result.pair_clearances) {
        if (clearance.pair.body_b < clearance.pair.body_a) {
          std::swap(clearance.pair.body_a, clearance.pair.body_b);
        }
      }
      runtime_result.pair_clearances.erase(
          std::remove_if(
              runtime_result.pair_clearances.begin(), runtime_result.pair_clearances.end(),
              [&](const auto& clearance) {
                const bool colliding =
                    std::find(runtime_result.normalized_pairs.begin(),
                              runtime_result.normalized_pairs.end(),
                              clearance.pair) != runtime_result.normalized_pairs.end();
                switch (request.distance_request_mode) {
                  case CollisionDistanceRequestMode::kNone:
                    return true;
                  case CollisionDistanceRequestMode::kSelectedCollidingPairs:
                    return !colliding ||
                           std::find(request.selected_distance_pairs.begin(),
                                     request.selected_distance_pairs.end(),
                                     clearance.pair) == request.selected_distance_pairs.end();
                  case CollisionDistanceRequestMode::kAllCollidingPairs:
                    return !colliding;
                  case CollisionDistanceRequestMode::kAllActivePairs:
                    return false;
                }
                return true;
              }),
          runtime_result.pair_clearances.end());
      for (const auto& clearance : runtime_result.pair_clearances) {
        runtime_clearance_observations.push_back(
            {&clearance.pair, clearance.signed_clearance_m, std::nullopt});
      }
      for (const auto& pair : runtime_result.normalized_pairs) {
        std::optional<double> clearance;
        const auto it = std::find_if(runtime_result.pair_clearances.begin(),
                                     runtime_result.pair_clearances.end(),
                                     [&](const auto& candidate) { return candidate.pair == pair; });
        if (it != runtime_result.pair_clearances.end()) {
          clearance = it->signed_clearance_m;
        }
        runtime_observations.push_back({&pair, clearance, std::nullopt});
      }
      RuntimeCollisionQueryResultView view;
      view.engine_status = runtime_result.engine_status;
      view.query_duration_ns = runtime_result.query_duration_ns.value_or(0);
      view.collision_pairs = runtime_observations;
      view.clearance_pairs = runtime_clearance_observations;
      if (runtime_result.engine_status != CollisionEngineStatus::kOk ||
          runtime_result.decision == CollisionDecisionResult::kInconclusiveFail) {
        view.status = RuntimeCollisionQueryStatus::kInconclusive;
        view.failure_reason = runtime_failure_reason;
      } else if (runtime_result.in_collision) {
        view.status = RuntimeCollisionQueryStatus::kCollision;
        view.failure_reason = RuntimeCollisionQueryFailureReason::kNone;
      } else {
        view.status = RuntimeCollisionQueryStatus::kClear;
        view.failure_reason = RuntimeCollisionQueryFailureReason::kNone;
      }
      return view;
    } catch (...) {
      RuntimeCollisionQueryResultView view;
      view.failure_reason = RuntimeCollisionQueryFailureReason::kEngineException;
      view.engine_status = CollisionEngineStatus::kEngineError;
      return view;
    }
  }

  std::string engine_id() const override { return capability_.engine_id; }
  std::string engine_version() const override { return capability_.engine_version; }

  std::vector<std::string> runtime_joint_names;
  CollisionResult runtime_result;
  std::vector<RuntimeCollisionPairObservation> runtime_observations;
  std::vector<RuntimeCollisionPairObservation> runtime_clearance_observations;
  RuntimeCollisionQueryFailureReason runtime_failure_reason =
      RuntimeCollisionQueryFailureReason::kEngineException;

  bool wait_until_check_blocked(
      std::chrono::milliseconds timeout = std::chrono::milliseconds(2000)) {
    std::unique_lock<std::mutex> lock(block_mutex);
    return block_cv.wait_for(lock, timeout, [this]() { return blocked_check_count.load() > 0; });
  }

  void release_blocked() {
    {
      std::lock_guard<std::mutex> lock(block_mutex);
      release_blocked_checks = true;
    }
    block_cv.notify_all();
  }

  std::string observed_cancel_reason() {
    std::lock_guard<std::mutex> lock(cancel_reason_mutex);
    return last_cancel_reason;
  }

  std::string last_policy_id;
  std::uint64_t last_policy_revision_id = 0;
  std::optional<std::int64_t> last_timeout_budget_ns;
  CollisionWorldRevision last_collision_world_revision;

 private:
  CollisionEngineCapabilityDescriptor capability_;
};

ExecutionKernelPorts test_execution_kernel_ports(
    const std::shared_ptr<MockFocusedPorts>& ports,
    std::shared_ptr<IPlanningSceneSynchronizer> scene_synchronizer = {}) {
  return {ports, ports, ports, ports, ports, ports, std::move(scene_synchronizer)};
}

ParticipantStopStageResultDTO unsupported_stop_stage(const ResolvedParticipantStopStageDTO& stage) {
  // The historical test backend has no prepared Stop-stage membership.
  const ErrorDTO error = MakeError(kErrorMotionInterruptBackendStopFailed);
  ParticipantStopStageResultDTO result{stage,
                                       StopStageAttemptDispositionDTO::kNotDispatched,
                                       ParticipantStopStageOutcomeDTO::kFailed,
                                       std::nullopt,
                                       std::nullopt,
                                       std::nullopt,
                                       std::nullopt,
                                       std::nullopt,
                                       0,
                                       {},
                                       error};
  if (stage.stage_index < stage.participant_stop_plan->stage_commands.size()) {
    const auto& requirements = stage.participant_stop_plan->stage_commands[stage.stage_index]
                                   .resolved_stage.evidence_requirements;
    result.evidence_items.reserve(requirements.size());
    for (const auto& requirement : requirements) {
      result.evidence_items.push_back(StopEvidenceItemDTO{
          requirement.requirement.evidence_item_id, requirement.requirement.evidence_kind,
          StopEvidenceItemStateDTO::kMissing, requirement.resolved_source, std::nullopt,
          std::nullopt, std::nullopt, std::nullopt, error});
    }
  }
  return result;
}

class MockExecution : public IExecutionBackend {
 public:
  MockExecution()
      : observed_publication_(
            {"j1", "j2"}, {ObservedRobotStateSourceConfig{
                              ObservedRobotStateSourceKind::kJointState, "fixture_measured_state",
                              ObservedRobotStateAuthorityProfile::kMeasured, 1'000'000'000}}) {
    publish_observed_state(0, {0.0, 0.0}, {});
  }

  int execute_count = 0;
  int stop_count = 0;
  int reset_count = 0;
  int sync_count = 0;
  TrajectoryDTO last_trajectory;
  ExecutionSnapshot snapshot;
  Result<void> next_sync_result = Result<void>::Ok();
  std::function<void()> on_execute;
  std::function<void()> on_sync;
  std::function<void()> on_reset;
  /// Optional override for the terminal state reported back to the kernel
  /// at the end of `execute_trajectory`. When unset, behave as before
  /// (`kCompleted`). Used by tests that need to drive the kernel into a
  /// non-default terminal state (e.g. `kInterventionRequired`) to exercise
  /// the explicit acknowledgement paths.
  std::optional<ExecutionState> next_terminal_state;
  // Zero preserves the existing generation-less fixture. A test modelling an
  // effectful accepted dispatch supplies its positive backend generation.
  std::uint64_t execution_generation{0U};
  std::function<std::optional<double>(std::uint64_t)> read_stopped_cursor;
  std::optional<double> stopped_trajectory_time_s(std::uint64_t generation) const override {
    return read_stopped_cursor ? read_stopped_cursor(generation) : std::nullopt;
  }

  std::atomic<int> retire_count{0};
  Result<void> RetirePreparedExecution(std::uint64_t) override {
    ++retire_count;
    return Result<void>::Ok();
  }
  void WaitUntilQuiescent(std::stop_token) override {}
  void WakeWaiters() noexcept override {}
  WakeGeneration ReadWakeGeneration() const noexcept override { return {}; }
  PrepareParticipantResultDTO Prepare(const PreparedOperationParticipantDTO& participant,
                                      std::uint64_t) override {
    const auto result = MakePrepareParticipantResult(
        participant,
        std::holds_alternative<PreparedMotionExecutionDTO>(participant.payload)
            ? PrepareParticipantResultStateDTO::kPrepared
            : PrepareParticipantResultStateDTO::kRejected,
        std::holds_alternative<PreparedMotionExecutionDTO>(participant.payload)
            ? std::nullopt
            : std::optional(MakeError(kErrorInvalidRequest, ErrorReason::motion_payload_invalid)));
    return result.value();
  }

  ExecutionHandle Dispatch(const PreparedOperationParticipantDTO& participant,
                           const ControllerGoalId& controller_goal_id) override {
    auto handle =
        execute_trajectory(std::get<PreparedMotionExecutionDTO>(participant.payload).trajectory);
    handle.controller_goal_id = controller_goal_id;
    handle.prepared_contract_digest = participant.prepared_contract_digest;
    return handle;
  }

  ExecutionHandle execute_trajectory(const TrajectoryDTO& trajectory) override {
    ++execute_count;
    last_trajectory = trajectory;
    snapshot.state = next_terminal_state.value_or(ExecutionState::kCompleted);
    snapshot.progress = 1.0;
    if (!trajectory.waypoints.empty()) {
      snapshot.joint_positions_rad = trajectory.waypoints.back().positions_rad;
    }
    if (on_execute) {
      on_execute();
    }
    return ExecutionHandle{[](const ExecutionWait&) { return true; },
                           [this]() { return snapshot; }, execution_generation};
  }

  Result<void> sync_observed_state_before_planning() override {
    ++sync_count;
    if (on_sync) {
      on_sync();
    }
    return next_sync_result;
  }

  StopResultDTO stop() override {
    ++stop_count;
    return StopResultDTO{true, std::nullopt};
  }

  ResetResultDTO reset() override {
    ++reset_count;
    if (on_reset) {
      on_reset();
    }
    return ResetResultDTO{true, std::nullopt};
  }

  ExecutionSnapshot get_execution_snapshot() const override { return snapshot; }

  const ObservedRobotStatePublication* observed_robot_state_publication() const noexcept override {
    return &observed_publication_;
  }

  void retire_execution_progress_generation(
      std::uint64_t /*execution_generation*/) noexcept override {}

  ExecutionProgressHazardClaimResult claim_execution_progress_hazard(
      std::uint64_t /*execution_generation*/) noexcept override {
    return ExecutionProgressHazardClaimResult::kGenerationMismatch;
  }

  bool close_execution_progress_hazard(std::uint64_t /*execution_generation*/) noexcept override {
    return false;
  }

  void publish_observed_state(std::int64_t timestamp_ns, const std::vector<double>& positions,
                              const std::vector<double>& velocities) {
    static const std::vector<std::string> joints{"j1", "j2"};
    (void)observed_publication_.publish(ObservedRobotStateSourceKind::kJointState, joints,
                                        positions, velocities, timestamp_ns, timestamp_ns);
  }

  /// Test backend declares spring_back_hold + hard_deceleration as
  /// supported. Individual tests may further customize via the
  /// `motion_interrupt_stop_capability` field.
  MotionInterruptStopCapabilityDTO motion_interrupt_stop_capability = [] {
    MotionInterruptStopCapabilityDTO cap;
    cap.supported_stop_modes = {MotionInterruptStopMode::kSpringBackHold,
                                MotionInterruptStopMode::kHardDeceleration};
    cap.capability_profile_id = "mock_backend_capability";
    cap.hard_stop_level = "mock_hard_stop";
    cap.derivative_proof_level = "mock_derivative_proof";
    cap.scaling_source_visibility = "mock_scaling_visibility";
    cap.scaling_source_probe_status = "mock_scaling_probe";
    return cap;
  }();

  MotionInterruptStopCapabilityDTO get_motion_interrupt_stop_capability() const override {
    return motion_interrupt_stop_capability;
  }

  ParticipantStopStageResultDTO TranslateStopStage(const ResolvedParticipantStopStageDTO& stage,
                                                   const RemainingStopBudgetDTO&,
                                                   std::stop_token) override {
    return unsupported_stop_stage(stage);
  }

  // Controlled-stop result surface. Default returns a successful
  // native-simulated stop so trip tests using MockExecution
  // produce signal_trip outcomes; individual tests can override
  // `next_controlled_stop_result` to exercise failure / fallback paths.
  std::optional<ControlledStopResultDTO> next_controlled_stop_result;
  int controlled_stop_count = 0;
  MotionInterruptStopProfileDTO last_controlled_stop_profile;

  ControlledStopResultDTO execute_controlled_stop(
      const MotionInterruptStopProfileDTO& profile) override {
    ++controlled_stop_count;
    last_controlled_stop_profile = profile;
    if (next_controlled_stop_result) {
      return *next_controlled_stop_result;
    }
    ControlledStopResultDTO r;
    r.accepted = true;
    r.executed_stop_mode = profile.stop_mode;
    r.stop_command_source = MotionInterruptStopCommandSource::kFjtPreemptHold;
    r.backend_stop_confirmed = true;
    r.confirmation_latency_ns = 1'000'000;  // 1 ms
    return r;
  }

 private:
  ObservedRobotStatePublication observed_publication_;
};

class ControlledExecution : public IExecutionBackend {
 public:
  ControlledExecution()
      : observed_publication_({"j1", "j2"},
                              {ObservedRobotStateSourceConfig{
                                  ObservedRobotStateSourceKind::kJointState, "test_measured_state",
                                  ObservedRobotStateAuthorityProfile::kMeasured, 1'000'000'000}}) {
    publish_observed_state(0, {0.0, 0.0}, {});
  }

  int execute_count = 0;
  int stop_count = 0;
  // Counts EVERY legacy stop() call, including no-ops issued while the backend
  // has already flipped to not-running (e.g. the emergency hard-stop floor
  // after a confirmed/cancelled controlled stop). `stop_count` only counts
  // stops that found a running execution, so this proves the floor was actually
  // invoked.
  int stop_attempt_count = 0;
  int reset_count = 0;
  TrajectoryDTO last_execute_trajectory;
  ExecutionSnapshot snapshot;
  std::function<void()> on_execute;
  std::function<void()> on_get_snapshot;
  int sync_observed_state_count = 0;
  bool block_sync_observed_state = false;
  bool release_blocked_sync_observed_state = false;

  std::atomic<int> replacement_hold_begins{0};
  std::atomic<int> replacement_hold_ends{0};
  std::atomic<std::uint64_t> replacement_hold_candidate{0};
  std::atomic<std::uint64_t> replacement_hold_ended_candidate{0};
  std::atomic<std::int64_t> replacement_hold_deadline_ns{0};
  Result<void> BeginReplacementPreparationScaleHold(
      const PreparedMotionReplacementSourceDTO&, std::uint64_t candidate_id,
      std::int64_t preparation_deadline_ns, std::stop_token) override {
    replacement_hold_candidate.store(candidate_id);
    replacement_hold_deadline_ns.store(preparation_deadline_ns);
    ++replacement_hold_begins;
    return Result<void>::Ok();
  }
  Result<void> EndReplacementPreparationScaleHold(std::uint64_t candidate_id) override {
    replacement_hold_ended_candidate.store(candidate_id);
    ++replacement_hold_ends;
    return Result<void>::Ok();
  }

  std::atomic<int> retire_count{0};
  // While set, retirement is refused as still winding down and
  // `WaitUntilQuiescent` blocks until `end_winding_down()`.
  void begin_winding_down() {
    std::lock_guard<std::mutex> lock(mu_);
    winding_down_ = true;
  }
  void end_winding_down() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      winding_down_ = false;
    }
    cv_.notify_all();
  }
  Result<void> RetirePreparedExecution(std::uint64_t) override {
    ++retire_count;
    std::lock_guard<std::mutex> lock(mu_);
    if (winding_down_) {
      return Result<void>::Err(MakeError(kErrorExecutionRejected, ErrorReason::prepared_execution_not_quiescent));
    }
    return Result<void>::Ok();
  }
  std::atomic<int> quiescence_waits{0};
  void WaitUntilQuiescent(std::stop_token stop) override {
    std::unique_lock<std::mutex> lock(mu_);
    ++quiescence_waits;
    cv_.notify_all();
    // Quiescent once the execution ended and the wind-down (if any) ended
    // by `end_winding_down()`; or on `stop`.
    static_cast<void>(cv_.wait(lock, stop, [this] { return !running_ && !winding_down_; }));
  }
  // OD-524 (1): ends the handle's current wait (it re-checks its end).
  void WakeWaiters() noexcept override {
    {
      std::lock_guard<std::mutex> lock(mu_);
      wakes_.fetch_add(1U);
    }
    cv_.notify_all();
  }
  WakeGeneration ReadWakeGeneration() const noexcept override { return wakes_.load(); }
  [[nodiscard]] std::size_t parked_count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return parked_;
  }
  // True once a handle wait without limit parked after `count` earlier ones:
  // the waiter released `mu_` inside its wait, so it is parked there.
  bool wait_until_parked(const std::size_t count,
                         std::chrono::milliseconds limit = std::chrono::seconds(5)) {
    std::unique_lock<std::mutex> lock(mu_);
    return parked_cv_.wait_for(lock, limit, [this, count] { return parked_ > count; });
  }
  // Runs at each handle wait's entry, before the handle reads anything: the
  // window between the caller's own checks and its wait (OD-524 (1)).
  std::function<void(const ExecutionWait&)> on_wait_entry;
  bool wait_until_quiescence_waited(std::chrono::milliseconds limit = std::chrono::seconds(5)) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, limit, [this] { return quiescence_waits.load() > 0; });
  }
  PrepareParticipantResultDTO Prepare(const PreparedOperationParticipantDTO& participant,
                                      std::uint64_t) override {
    const auto result = MakePrepareParticipantResult(
        participant,
        std::holds_alternative<PreparedMotionExecutionDTO>(participant.payload)
            ? PrepareParticipantResultStateDTO::kPrepared
            : PrepareParticipantResultStateDTO::kRejected,
        std::holds_alternative<PreparedMotionExecutionDTO>(participant.payload)
            ? std::nullopt
            : std::optional(MakeError(kErrorInvalidRequest, ErrorReason::motion_payload_invalid)));
    return result.value();
  }

  ExecutionHandle Dispatch(const PreparedOperationParticipantDTO& participant,
                           const ControllerGoalId& controller_goal_id) override {
    auto handle =
        execute_trajectory(std::get<PreparedMotionExecutionDTO>(participant.payload).trajectory);
    handle.controller_goal_id = controller_goal_id;
    handle.prepared_contract_digest = participant.prepared_contract_digest;
    return handle;
  }

  ExecutionHandle execute_trajectory(const TrajectoryDTO& trajectory) override {
    if (on_execute) {
      on_execute();
    }
    std::uint64_t execution_generation = 0;
    {
      std::lock_guard<std::mutex> lock(mu_);
      ++execute_count;
      last_execute_trajectory = trajectory;
      running_ = true;
      snapshot.state = ExecutionState::kExecuting;
      snapshot.progress = 0.0;
      if (!trajectory.waypoints.empty()) {
        snapshot.joint_positions_rad = trajectory.waypoints.front().positions_rad;
      }
      if (execution_progress_publication_) {
        execution_generation = ++execution_generation_;
      }
    }
    if (execution_progress_publication_ && publish_progress_at_dispatch) {
      (void)execution_progress_publication_->publish(execution_generation, 0, 0, 0);
    }
    cv_.notify_all();
    return make_handle(execution_generation);
  }

  Result<void> sync_observed_state_before_planning() override {
    std::unique_lock<std::mutex> lock(mu_);
    ++sync_observed_state_count;
    cv_.notify_all();
    if (block_sync_observed_state) {
      cv_.wait_for(lock, std::chrono::seconds(2),
                   [this]() { return release_blocked_sync_observed_state; });
    }
    return Result<void>::Ok();
  }

  // Failure-injection knob: when true, the next legacy
  // `stop()` call counts the attempt but returns not-accepted so
  // tests can exercise the "both controlled-stop and emergency-
  // fallback failed" path without leaving the backend in an
  // inconsistent state.
  bool fail_next_legacy_stop = false;

  StopResultDTO stop() override {
    {
      std::lock_guard<std::mutex> lock(mu_);
      ++stop_attempt_count;
      cv_.notify_all();
      if (fail_next_legacy_stop) {
        fail_next_legacy_stop = false;
        ++stop_count;  // record the attempt
        return StopResultDTO{false, MakeError(kErrorStopFailed)};
      }
      if (!running_) {
        return StopResultDTO{false, MakeError(ErrorCode::kExecutionNotInFlight)};
      }
      ++stop_count;
      running_ = false;
      snapshot.state = ExecutionState::kStopped;
    }
    cv_.notify_all();
    return StopResultDTO{true, std::nullopt};
  }

  ResetResultDTO reset() override {
    {
      std::lock_guard<std::mutex> lock(mu_);
      ++reset_count;
      running_ = false;
      snapshot.state = ExecutionState::kIdle;
      snapshot.progress = 0.0;
      snapshot.joint_positions_rad.clear();
    }
    cv_.notify_all();
    return ResetResultDTO{true, std::nullopt};
  }

  ExecutionSnapshot get_execution_snapshot() const override {
    if (on_get_snapshot) {
      on_get_snapshot();
    }
    std::lock_guard<std::mutex> lock(mu_);
    return snapshot;
  }

  const ObservedRobotStatePublication* observed_robot_state_publication() const noexcept override {
    return &observed_publication_;
  }

  /// False models a source adopted at a blend: no cursor of its generation
  /// until its first report (`publish_execution_progress`).
  bool publish_progress_at_dispatch = true;
  void publish_execution_progress(std::int64_t trajectory_time_ns) {
    std::uint64_t generation;
    {
      std::lock_guard<std::mutex> lock(mu_);
      generation = execution_generation_;
    }
    (void)execution_progress_publication_->publish(generation, trajectory_time_ns, 1, 1);
  }

  void enable_execution_progress_publication() {
    execution_progress_publication_ = std::make_unique<ExecutionProgressPublication>(
        ExecutionProgressSourceKind::kBackendCommanded,
        ExecutionProgressAuthorityProfile::kPredictedNative, "test_predicted_native",
        1'000'000'000);
  }

  const ExecutionProgressPublication* execution_progress_publication() const noexcept override {
    return execution_progress_publication_.get();
  }

  void retire_execution_progress_generation(std::uint64_t execution_generation) noexcept override {
    if (execution_progress_publication_) {
      (void)execution_progress_publication_->invalidate_generation(execution_generation);
    }
  }

  ExecutionProgressHazardClaimResult claim_execution_progress_hazard(
      std::uint64_t execution_generation) noexcept override {
    return execution_progress_publication_
               ? execution_progress_publication_->claim_hazard_authority(execution_generation)
               : ExecutionProgressHazardClaimResult::kGenerationMismatch;
  }

  bool close_execution_progress_hazard(std::uint64_t execution_generation) noexcept override {
    return execution_progress_publication_ &&
           execution_progress_publication_->close_hazard_authority(execution_generation);
  }

  void publish_observed_state(std::int64_t timestamp_ns, const std::vector<double>& positions,
                              const std::vector<double>& velocities) {
    static const std::vector<std::string> joints{"j1", "j2"};
    (void)observed_publication_.publish(ObservedRobotStateSourceKind::kJointState, joints,
                                        positions, velocities, timestamp_ns, timestamp_ns);
  }

  /// Controlled-stop capability for trip tests using
  /// ControlledExecution. Mirrors MockExecution; individual tests
  /// may shrink the set to exercise capability-gate rejection.
  MotionInterruptStopCapabilityDTO motion_interrupt_stop_capability = [] {
    MotionInterruptStopCapabilityDTO cap;
    cap.supported_stop_modes = {MotionInterruptStopMode::kSpringBackHold,
                                MotionInterruptStopMode::kHardDeceleration};
    cap.capability_profile_id = "controlled_backend_capability";
    cap.hard_stop_level = "mock_hard_stop";
    cap.derivative_proof_level = "mock_derivative_proof";
    cap.scaling_source_visibility = "mock_scaling_visibility";
    cap.scaling_source_probe_status = "mock_scaling_probe";
    return cap;
  }();

  MotionInterruptStopCapabilityDTO get_motion_interrupt_stop_capability() const override {
    return motion_interrupt_stop_capability;
  }

  ParticipantStopStageResultDTO TranslateStopStage(const ResolvedParticipantStopStageDTO& stage,
                                                   const RemainingStopBudgetDTO&,
                                                   std::stop_token) override {
    return unsupported_stop_stage(stage);
  }

  // Controlled-stop result surface. Default returns a successful
  // native-simulated stop; trip tests override
  // `next_controlled_stop_result` for failure / fallback variants.
  std::optional<ControlledStopResultDTO> next_controlled_stop_result;
  // Tests targeting the post-stop snapshot capture path can override
  // the joint vector the backend reports after controlled stop. When
  // unset, the controlled-stop path leaves the snapshot's joint
  // vector unchanged (the trajectory waypoints from execute_trajectory).
  std::optional<std::vector<double>> next_post_stop_joint_positions_rad;
  // Measured post-stop velocities the backend reports in its execution
  // snapshot (settle signal). When unset the snapshot carries no velocities
  // (settle UNKNOWN).
  std::optional<std::vector<double>> next_post_stop_joint_velocities_rad_s;
  std::optional<std::string> next_post_stop_state_source;
  int controlled_stop_count = 0;
  int controlled_stop_cancel_count = 0;
  int runtime_velocity_scale_set_count = 0;
  double last_runtime_velocity_scale = 1.0;
  MotionInterruptStopProfileDTO last_controlled_stop_profile;
  bool block_controlled_stop = false;
  // Test-only wedged-backend mode: keep the controlled-stop call blocked after
  // its stop token fires so kernel admission can be exercised while a
  // definitive watchdog result and an active stop owner coexist.
  bool ignore_controlled_stop_token_while_blocked = false;
  bool release_blocked_controlled_stop = false;

  ControlledStopResultDTO execute_controlled_stop(
      const MotionInterruptStopProfileDTO& profile) override {
    return execute_controlled_stop(profile, std::stop_token{});
  }

  ControlledStopResultDTO execute_controlled_stop(const MotionInterruptStopProfileDTO& profile,
                                                  std::stop_token stop_token) override {
    ControlledStopResultDTO r;
    bool publish_stop_observation = false;
    std::vector<double> stop_positions;
    std::vector<double> stop_velocities;
    std::int64_t stop_timestamp_ns = 0;
    if (next_controlled_stop_result) {
      r = *next_controlled_stop_result;
    } else {
      r.accepted = true;
      r.executed_stop_mode = profile.stop_mode;
      r.stop_command_source = MotionInterruptStopCommandSource::kFjtPreemptHold;
      r.backend_stop_confirmed = true;
      r.confirmation_latency_ns = 1'000'000;
    }
    {
      std::unique_lock<std::mutex> lock(mu_);
      ++controlled_stop_count;
      last_controlled_stop_profile = profile;
      cv_.notify_all();
      if (block_controlled_stop) {
        const bool released =
            ignore_controlled_stop_token_while_blocked
                ? cv_.wait_for(lock, std::chrono::seconds(2),
                               [this]() { return release_blocked_controlled_stop; })
                : cv_.wait_for(lock, stop_token, std::chrono::seconds(2),
                               [this]() { return release_blocked_controlled_stop; });
        if (!released || stop_token.stop_requested()) {
          ++controlled_stop_cancel_count;
          running_ = false;
          snapshot.state = ExecutionState::kStopped;
          r.accepted = true;
          r.backend_stop_confirmed = false;
          // Cancelled by the test (stop token) or the test's two-second timeout.
          r.error = MakeError(kErrorMotionInterruptBackendStopFailed);
          cv_.notify_all();
          return r;
        }
      }
      // Only flip the backend's internal state to Stopped when the
      // controlled-stop actually succeeded. A refused / unconfirmed /
      // errored result means the controller did NOT actually stop,
      // so the legacy emergency-fallback `stop()`
      // must still find a running execution to stop. Mirror what
      // a production backend does: a refused execute_controlled_stop
      // leaves the running goal in flight.
      const bool stop_succeeded = r.accepted && r.backend_stop_confirmed && !r.error.has_value();
      if (stop_succeeded) {
        running_ = false;
        snapshot.state = ExecutionState::kStopped;
        if (next_post_stop_joint_positions_rad) {
          snapshot.joint_positions_rad = *next_post_stop_joint_positions_rad;
        }
        if (next_post_stop_joint_velocities_rad_s) {
          snapshot.joint_velocities_rad_s = *next_post_stop_joint_velocities_rad_s;
        }
        if (next_post_stop_state_source) {
          snapshot.state_source = *next_post_stop_state_source;
        }
        publish_stop_observation = true;
        stop_positions = snapshot.joint_positions_rad;
        stop_velocities = snapshot.joint_velocities_rad_s;
        stop_timestamp_ns = snapshot.timestamp_ns;
      }
    }
    if (publish_stop_observation && stop_positions.size() == 2u) {
      publish_observed_state(stop_timestamp_ns, stop_positions, stop_velocities);
    }
    cv_.notify_all();
    return r;
  }

  void set_runtime_velocity_scale(double scale) override {
    {
      std::lock_guard<std::mutex> lock(mu_);
      ++runtime_velocity_scale_set_count;
      last_runtime_velocity_scale = scale;
    }
    cv_.notify_all();
  }

  void set_progress(double progress, std::vector<double> joint_positions,
                    std::optional<std::int64_t> timestamp_ns = std::nullopt) {
    std::vector<double> observed_positions = joint_positions;
    std::int64_t observed_timestamp_ns = timestamp_ns.value_or(0);
    {
      std::lock_guard<std::mutex> lock(mu_);
      snapshot.progress = progress;
      snapshot.joint_positions_rad = std::move(joint_positions);
      snapshot.state = ExecutionState::kExecuting;
      if (timestamp_ns) {
        snapshot.timestamp_ns = *timestamp_ns;
      } else {
        observed_timestamp_ns = snapshot.timestamp_ns;
      }
    }
    publish_observed_state(observed_timestamp_ns, observed_positions, {});
    cv_.notify_all();
  }

  void set_snapshot_velocities(std::vector<double> joint_velocities_rad_s) {
    std::vector<double> positions;
    std::vector<double> velocities = joint_velocities_rad_s;
    std::int64_t timestamp_ns = 0;
    {
      std::lock_guard<std::mutex> lock(mu_);
      snapshot.joint_velocities_rad_s = std::move(joint_velocities_rad_s);
      positions = snapshot.joint_positions_rad;
      timestamp_ns = snapshot.timestamp_ns;
    }
    if (positions.size() == 2u) {
      publish_observed_state(timestamp_ns, positions, velocities);
    }
    cv_.notify_all();
  }

  void complete() {
    std::uint64_t execution_generation = 0;
    std::int64_t terminal_time_ns = 0;
    {
      std::lock_guard<std::mutex> lock(mu_);
      running_ = false;
      snapshot.state = ExecutionState::kCompleted;
      snapshot.progress = 1.0;
      const auto* source = &last_execute_trajectory;
      if (!source->waypoints.empty()) {
        snapshot.joint_positions_rad = source->waypoints.back().positions_rad;
        terminal_time_ns =
            static_cast<std::int64_t>(source->waypoints.back().time_from_start_s * 1e9);
      }
      execution_generation = execution_generation_;
    }
    if (execution_progress_publication_ && execution_generation != 0) {
      (void)execution_progress_publication_->publish_terminal(
          execution_generation, terminal_time_ns, terminal_time_ns, terminal_time_ns);
    }
    cv_.notify_all();
  }

  void release() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      running_ = false;
    }
    cv_.notify_all();
  }

  // The backend ends the execution on its own with `state` and no error.
  void end_without_completion(ExecutionState state) {
    {
      std::lock_guard<std::mutex> lock(mu_);
      running_ = false;
      snapshot.state = state;
      snapshot.error.reset();
    }
    cv_.notify_all();
  }

  // All four helpers are bounded so the same contention class that
  // motivated wait_until_execute_count's timeout can't slip through
  // a sibling unbounded wait. Default 2 s is generous on a quiet
  // host; callers ASSERT_TRUE on the return so a timeout fails the
  // test fast with a specific diagnostic instead of hanging up to
  // the ctest-level 60 s ceiling.
  bool wait_until_execute_called(
      std::chrono::milliseconds timeout = std::chrono::milliseconds(2000)) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, timeout, [this]() { return execute_count > 0; });
  }

  bool wait_until_sync_observed_state_count(
      int count, std::chrono::milliseconds timeout = std::chrono::milliseconds(2000)) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, timeout,
                        [this, count]() { return sync_observed_state_count >= count; });
  }

  bool wait_until_execute_count(
      int count, std::chrono::milliseconds timeout = std::chrono::milliseconds(2000)) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, timeout, [this, count]() { return execute_count >= count; });
  }

  bool wait_until_stop_count(int count,
                             std::chrono::milliseconds timeout = std::chrono::milliseconds(2000)) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, timeout, [this, count]() { return stop_count >= count; });
  }

  bool wait_until_stop_attempt_count(
      int count, std::chrono::milliseconds timeout = std::chrono::milliseconds(2000)) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, timeout, [this, count]() { return stop_attempt_count >= count; });
  }

  bool wait_until_controlled_stop_count(
      int count, std::chrono::milliseconds timeout = std::chrono::milliseconds(2000)) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, timeout, [this, count]() { return controlled_stop_count >= count; });
  }

  bool wait_until_controlled_stop_cancel_count(
      int count, std::chrono::milliseconds timeout = std::chrono::milliseconds(2000)) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, timeout,
                        [this, count]() { return controlled_stop_cancel_count >= count; });
  }

  int stop_count_value() const {
    std::lock_guard<std::mutex> lock(mu_);
    return stop_count;
  }

  int stop_attempt_count_value() const {
    std::lock_guard<std::mutex> lock(mu_);
    return stop_attempt_count;
  }

  int controlled_stop_count_value() const {
    std::lock_guard<std::mutex> lock(mu_);
    return controlled_stop_count;
  }

  int controlled_stop_cancel_count_value() const {
    std::lock_guard<std::mutex> lock(mu_);
    return controlled_stop_cancel_count;
  }

  bool wait_until_runtime_velocity_scale_set_count(
      int count, std::chrono::milliseconds timeout = std::chrono::milliseconds(2000)) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, timeout,
                        [this, count]() { return runtime_velocity_scale_set_count >= count; });
  }

  int runtime_velocity_scale_set_count_value() const {
    std::lock_guard<std::mutex> lock(mu_);
    return runtime_velocity_scale_set_count;
  }

  double last_runtime_velocity_scale_value() const {
    std::lock_guard<std::mutex> lock(mu_);
    return last_runtime_velocity_scale;
  }

  void release_controlled_stop() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      release_blocked_controlled_stop = true;
    }
    cv_.notify_all();
  }

  void release_sync_observed_state() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      release_blocked_sync_observed_state = true;
    }
    cv_.notify_all();
  }

 private:
  ExecutionHandle make_handle(std::uint64_t execution_generation = 0) {
    return ExecutionHandle{[this](const ExecutionWait& wait) {
                             if (on_wait_entry) on_wait_entry(wait);
                             std::unique_lock<std::mutex> lock(mu_);
                             const auto seen = wait.seen.value_or(wakes_.load());
                             const auto ended_or_woken = [this, seen]() {
                               return !running_ || wakes_.load() != seen;
                             };
                             if (wait.timeout_ns == kWaitWithoutLimit) {
                               if (!ended_or_woken() && !wait.stop.stop_requested()) {
                                 // Parked: `mu_` is released only inside the
                                 // wait below (`wait_until_parked`).
                                 ++parked_;
                                 parked_cv_.notify_all();
                               }
                               static_cast<void>(cv_.wait(lock, wait.stop, ended_or_woken));
                               return !running_;
                             }
                             if (wait.timeout_ns > 0) {
                               static_cast<void>(
                                   cv_.wait_for(lock, wait.stop,
                                                std::chrono::nanoseconds(wait.timeout_ns),
                                                ended_or_woken));
                               return !running_;
                             }
                             // Zero (or less): the check alone, as the participant's
                             // handle (a past deadline waits no time).
                             return !running_;
                           },
                           [this]() {
                             std::lock_guard<std::mutex> lock(mu_);
                             return snapshot;
                           },
                           execution_generation};
  }

  mutable std::mutex mu_;
  // condition_variable_any: the blocked controlled-stop wait must observe the
  // cancel token atomically with the predicate. A plain condition_variable
  // notified from a stop_callback (which runs without holding mu_) can lose
  // the wakeup and sleep out the full fallback timeout, making the backend
  // appear to ignore its cancel token.
  std::condition_variable_any cv_;
  bool running_ = false;
  bool winding_down_ = false;
  std::atomic<WakeGeneration> wakes_{0U};
  std::size_t parked_ = 0U;
  std::condition_variable_any parked_cv_;
  ObservedRobotStatePublication observed_publication_;
  std::unique_ptr<ExecutionProgressPublication> execution_progress_publication_;
  std::uint64_t execution_generation_ = 0;
};

class ThreadSafeManualScheduler final : public IScheduler {
 public:
  ScheduleHandle schedule(TimePoint deadline, std::function<void()> callback,
                          SchedulerPriority /*priority*/ = SchedulerPriority::Lifecycle) override {
    ScheduleHandle handle = 0;
    {
      std::lock_guard<std::mutex> lock(mu_);
      ++schedule_calls_;
      handle = next_handle_++;
      pending_.emplace(deadline, std::make_pair(handle, std::move(callback)));
    }
    pending_changed_.notify_all();
    return handle;
  }

  void cancel(ScheduleHandle handle) override {
    std::lock_guard<std::mutex> lock(mu_);
    if (fail_next_cancel_) {
      fail_next_cancel_ = false;
      failed_cancel_handle_ = handle;
      throw std::runtime_error("injected scheduler cancel failure");
    }
    last_cancelled_handle_ = handle;
    for (auto it = pending_.begin(); it != pending_.end(); ++it) {
      if (it->second.first == handle) {
        pending_.erase(it);
        return;
      }
    }
  }

  void advance_to(TimePoint t) {
    std::vector<std::function<void()>> to_fire;
    {
      std::lock_guard<std::mutex> lock(mu_);
      for (auto it = pending_.begin(); it != pending_.end();) {
        if (it->first <= t) {
          to_fire.push_back(std::move(it->second.second));
          it = pending_.erase(it);
        } else {
          ++it;
        }
      }
    }

    for (auto& callback : to_fire) {
      callback();
    }
  }

  void fail_next_cancel() {
    std::lock_guard<std::mutex> lock(mu_);
    fail_next_cancel_ = true;
  }
  std::pair<ScheduleHandle, ScheduleHandle> cancel_test_handles() const {
    std::lock_guard<std::mutex> lock(mu_);
    return {failed_cancel_handle_, last_cancelled_handle_};
  }

  size_t pending_count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return pending_.size();
  }

  size_t schedule_call_count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return schedule_calls_;
  }

  bool wait_for_pending_deadline(TimePoint deadline,
                                 std::chrono::milliseconds timeout = std::chrono::seconds(2)) {
    std::unique_lock<std::mutex> lock(mu_);
    return pending_changed_.wait_for(lock, timeout, [&]() { return pending_.contains(deadline); });
  }

  // Test hook: models other work (another robot's check, an I/O rule pass)
  // held on the shared RuntimeSafety lane. A drain of that lane waits, within
  // its bound, until the lane is released; unheld it returns at once, as the
  // default does for this synchronous scheduler.
  bool drain_for(SchedulerPriority priority, std::chrono::nanoseconds timeout) override {
    if (priority != SchedulerPriority::RuntimeSafety) return true;
    std::unique_lock<std::mutex> lock(mu_);
    ++runtime_safety_drains_;
    return lane_changed_.wait_for(lock, timeout, [this]() { return !runtime_safety_lane_held_; });
  }
  void set_runtime_safety_lane_held(bool held) {
    {
      std::lock_guard<std::mutex> lock(mu_);
      runtime_safety_lane_held_ = held;
    }
    lane_changed_.notify_all();
  }
  std::size_t runtime_safety_drains() const {
    std::lock_guard<std::mutex> lock(mu_);
    return runtime_safety_drains_;
  }

 private:
  mutable std::mutex mu_;
  std::condition_variable pending_changed_;
  std::condition_variable lane_changed_;
  std::multimap<TimePoint, std::pair<ScheduleHandle, std::function<void()>>> pending_;
  uint64_t next_handle_ = 1;
  std::size_t schedule_calls_ = 0;
  bool fail_next_cancel_{false};
  ScheduleHandle failed_cancel_handle_{0U};
  ScheduleHandle last_cancelled_handle_{0U};
  bool runtime_safety_lane_held_{false};
  std::size_t runtime_safety_drains_{0};
};

class ThreadSafeFakeClock final : public IClock {
 public:
  TimePoint now() const override {
    std::lock_guard<std::mutex> lock(mu_);
    return current_time_;
  }

  void advance(Duration duration) {
    std::lock_guard<std::mutex> lock(mu_);
    current_time_ += duration;
  }

 private:
  mutable std::mutex mu_;
  TimePoint current_time_ = 0;
};

// --- Helper ---

TrajectoryDTO make_test_trajectory() {
  TrajectoryDTO t;
  t.resources = {ResourceId("joint.1"), ResourceId("joint.2")};
  t.joint_names = {"j1", "j2"};
  TrajectoryWaypointDTO wp0;
  wp0.time_from_start_s = 0.0;
  wp0.positions_rad = {0.0, 0.0};
  TrajectoryWaypointDTO wp1;
  wp1.time_from_start_s = 1.0;
  wp1.positions_rad = {1.0, 1.0};
  t.waypoints = {wp0, wp1};
  return t;
}

TrajectoryDTO make_test_trajectory_from(std::vector<double> start, std::vector<double> goal) {
  TrajectoryDTO t;
  t.resources = {ResourceId("joint.1"), ResourceId("joint.2")};
  t.joint_names = {"j1", "j2"};
  TrajectoryWaypointDTO wp0;
  wp0.time_from_start_s = 0.0;
  wp0.positions_rad = std::move(start);
  TrajectoryWaypointDTO wp1;
  wp1.time_from_start_s = 1.0;
  wp1.positions_rad = std::move(goal);
  t.waypoints = {wp0, wp1};
  return t;
}

Pose3DTO make_pose(double x, double y, double z, QuaternionDTO orientation = {0.0, 0.0, 0.0, 1.0}) {
  Pose3DTO pose;
  pose.position_m = {x, y, z};
  pose.orientation = orientation;
  return pose;
}

ExecuteRequestDTO make_test_request(const std::string& move_id = "move_1") {
  auto req = testing::make_test_execute_request({"j1", "j2"}, ProgramRunNumber(148U));
  req.binding.resources = {ResourceId("joint.1"), ResourceId("joint.2")};
  req.binding.retained_bundle_id = test_projection_revision().retained_bundle_id;
  req.binding.graph_revision = test_projection_revision().graph_revision;
  req.binding.controllable_component_id = ControllableComponentId("robot1");
  req.move_id = move_id;
  std::get<ResolvedComponentModelFrameDTO>(req.binding.base_frame).compiled_frame_name = "world";
  std::get<ResolvedComponentModelFrameDTO>(req.binding.tcp_frame).compiled_frame_name = "tool0";
  req.tolerances.joint_position_tol_rad = 0.1;
  req.tolerances.translation_tol_m = 0.01;
  req.tolerances.rotation_tol_rad = 0.01;
  req.speed_profile.velocity_scale = 1.0;
  req.timeouts.planning_timeout_s = 10.0;
  req.cache_mode = CacheMode::kDefault;
  req.motion = ResolvedJointGoalDTO{req.binding.resources, {"j1", "j2"}, {1.0, 1.0}};
  return req;
}

GripperCommandRequestDTO make_test_gripper_request() {
  GripperCommandRequestDTO request;
  request.gripper_id = "primary";
  request.group_id = "gripper";
  request.joint_name = "finger_joint";
  request.target_position = 0.7;
  request.duration_s = 0.1;
  return request;
}

ActionSpanDTO make_test_action_span() {
  ActionSpanDTO span;
  span.action_source = ActionSource::kProgramNode;
  span.action_span_id = "span-move-001";
  span.program_run_id = ProgramRunNumber(150U);
  span.node_instance_id = "root/sequence/move_to_pick";
  span.node_attempt_id = "attempt-move-001";
  span.parent_node_attempt_id = "attempt-plan-001";
  return span;
}

void expect_detail(const std::map<std::string, std::string>& details, const std::string& key,
                   const std::string& expected_value) {
  auto it = details.find(key);
  ASSERT_NE(it, details.end()) << "missing detail key " << key;
  EXPECT_EQ(it->second, expected_value) << "detail key " << key;
}

void expect_action_span_details(const std::map<std::string, std::string>& details,
                                const ActionSpanDTO& span) {
  expect_detail(details, "program_run_id", std::to_string(span.program_run_id->value()));
  expect_detail(details, "action_source", to_string(span.action_source));
  expect_detail(details, "action_span_id", span.action_span_id);
  expect_detail(details, "action_span_program_run_id",
                std::to_string(span.program_run_id->value()));
  expect_detail(details, "node_instance_id", span.node_instance_id);
  expect_detail(details, "node_attempt_id", span.node_attempt_id);
  expect_detail(details, "parent_node_attempt_id", span.parent_node_attempt_id);
}

void expect_collision_world_revision(const CollisionWorldRevision& actual,
                                     const CollisionWorldRevision& expected) {
  EXPECT_EQ(actual.revision_id, expected.revision_id);
  EXPECT_EQ(actual.content_hash, expected.content_hash);
}

CollisionWorldSnapshot make_test_collision_world_snapshot() {
  CollisionWorldSnapshot snapshot;
  snapshot.publisher_id = "mock_kernel_collision_world";
  snapshot.revision = CollisionWorldRevision{1, test_digest("mock-collision-world")};
  snapshot.snapshot_format_version = 1;
  snapshot.body_count = 0;
  snapshot.geometry_count = 0;
  snapshot.all_bodies_have_geometry = true;
  return snapshot;
}

Pose3DTO make_test_pose(double x_m = 0.0, double y_m = 0.0, double z_m = 0.0) {
  Pose3DTO pose;
  pose.position_m.x_m = x_m;
  pose.position_m.y_m = y_m;
  pose.position_m.z_m = z_m;
  pose.orientation.w = 1.0;
  return pose;
}

CollisionWorldBody make_observed_box_body(const std::string& object_id, const Pose3DTO& pose,
                                          std::string body_hash) {
  CollisionWorldBody body;
  body.body_id = "scene/" + object_id + "/shape/0";
  body.owner_kind = CollisionOwnerKind::kSceneResource;
  body.frame_id = "universe";
  body.pose = pose;
  CollisionGeometryDescriptor geom;
  geom.body_id = body.body_id;
  geom.owner_kind = body.owner_kind;
  geom.geometry_kind = CollisionGeometryKind::kBox;
  geom.box_dimensions_m = Vector3DTO{0.1, 0.1, 0.1};
  body.geometries.push_back(std::move(geom));
  body.body_content_hash = std::move(body_hash);
  return body;
}

CollisionWorldSnapshot make_test_collision_world_snapshot_with_object(
    const std::string& object_id, const Pose3DTO& pose, CollisionWorldRevision revision,
    std::string body_hash) {
  auto snapshot = make_test_collision_world_snapshot();
  snapshot.revision = std::move(revision);
  snapshot.bodies.push_back(make_observed_box_body(object_id, pose, std::move(body_hash)));
  snapshot.body_count = static_cast<std::int64_t>(snapshot.bodies.size());
  snapshot.geometry_count = 1;
  snapshot.scene_resource_count = 1;
  return snapshot;
}

void install_mock_retained_object(MockCollisionWorldPublisher& publisher,
                                  const std::string& object_id) {
  const auto pose = make_test_pose();
  const auto revision = publisher.current_snapshot
                            ? publisher.current_snapshot->revision
                            : CollisionWorldRevision{1, test_digest("mock-collision-world")};
  publisher.current_snapshot =
      std::make_shared<const CollisionWorldSnapshot>(make_test_collision_world_snapshot_with_object(
          object_id, pose, revision, object_id + "-body-hash"));
}

CollisionWorldBody make_test_robot_link_body(const std::string& link_name) {
  CollisionWorldBody body;
  body.body_id = "component/arm/model/arm_model/body/" + link_name + "/collision/0";
  body.owner_kind = CollisionOwnerKind::kComponentModelBody;
  body.frame_id = "universe";
  body.pose.orientation.w = 1.0;
  CollisionGeometryDescriptor geom;
  geom.body_id = body.body_id;
  geom.owner_kind = body.owner_kind;
  geom.geometry_kind = CollisionGeometryKind::kBox;
  geom.box_dimensions_m = Vector3DTO{0.01, 0.01, 0.01};
  body.geometries.push_back(std::move(geom));
  body.body_content_hash = link_name + "-body-hash";
  return body;
}

void install_mock_contact_rule_world(MockCollisionWorldPublisher& publisher,
                                      const std::string& object_id,
                                      const std::vector<std::string>& allowed_links) {
  install_mock_retained_object(publisher, object_id);
  auto snapshot = *publisher.current_snapshot;
  for (const auto& link_name : allowed_links) {
    snapshot.bodies.push_back(make_test_robot_link_body(link_name));
  }
  std::sort(snapshot.bodies.begin(), snapshot.bodies.end(),
            [](const auto& lhs, const auto& rhs) { return lhs.body_id < rhs.body_id; });
  snapshot.body_count = static_cast<std::int64_t>(snapshot.bodies.size());
  snapshot.geometry_count = snapshot.body_count;
  snapshot.component_model_body_count = static_cast<std::int64_t>(allowed_links.size());
  publisher.current_snapshot = std::make_shared<const CollisionWorldSnapshot>(std::move(snapshot));
}

void install_mock_detached_logical_object(MockCollisionWorldPublisher& publisher,
                                          const std::string& object_id) {
  const ProjectionLeaseBindingDTO binding{publisher.lease_projection_revision,
                                          ProjectionLeaseId("mock_contact_rule_lease")};
  auto scene = *testing::make_test_logical_scene(binding);
  scene.objects = {
      SceneObjectSnapshotDTO{SceneResourceId(object_id),
                             {BoxShapeDTO{Vector3DTO{0.1, 0.1, 0.1}}},
                             CellFixedSceneObjectPlacementDTO{scene.cell_id, make_test_pose()},
                             std::nullopt}};
  scene.revision.content_hash = logical_scene_identity::ComputeLogicalSceneContentHash(scene);
  publisher.lease_projection_revision.scene_revision = scene.revision;
  publisher.current_logical_scene =
      std::make_shared<const LogicalSceneSnapshotDTO>(std::move(scene));
}

// Gives the request one admitted contact rule, as the addressed owner does:
// `allowed_links` may touch `object_id` in the last quarter of the move, at
// most `max_penetration_m` deep. The rule's id is `rule_id`.
void add_admitted_contact_rule(ExecuteRequestDTO& request, MockCollisionWorldPublisher& publisher,
                                 const std::string& rule_id, const std::string& object_id,
                                 const std::vector<std::string>& allowed_links,
                                 double max_penetration_m) {
  install_mock_detached_logical_object(publisher, object_id);
  std::vector<CollisionBodyId> allowed_bodies;
  for (const auto& link : allowed_links) {
    allowed_bodies.emplace_back("component/arm/model/arm_model/body/" + link + "/collision/0");
  }
  std::sort(allowed_bodies.begin(), allowed_bodies.end());
  request.collision_rules.push_back(
      CollisionRule{rule_id,
                    {CollisionRuleResolvedBodiesSelection{std::move(allowed_bodies)}},
                    {CollisionRuleSceneObjectSelection{SceneResourceId(object_id)}},
                    CollisionContactRule{max_penetration_m, 0.75, std::nullopt}});
}

/// The move's row without selections: its own clearance.
CollisionRule move_clearance_rule(const double clearance_m) {
  return CollisionRule{"this_move", {}, {}, CollisionClearanceRule{clearance_m}};
}

/// Cell rules holding only the first rule.
std::vector<CollisionRule> cell_clearance_rules(const double clearance_m) {
  return {CollisionRule{std::string(kEverythingCollisionRuleId), {}, {},
                        CollisionClearanceRule{clearance_m}}};
}

CollisionWorldBody make_dynamic_test_body() {
  CollisionWorldBody body;
  body.body_id = "scene/dynamic_box/shape/0";
  body.owner_kind = CollisionOwnerKind::kSceneResource;
  body.frame_id = "universe";
  body.pose.orientation.w = 1.0;
  CollisionGeometryDescriptor geom;
  geom.body_id = body.body_id;
  geom.owner_kind = body.owner_kind;
  geom.geometry_kind = CollisionGeometryKind::kBox;
  geom.box_dimensions_m = Vector3DTO{0.1, 0.1, 0.1};
  body.geometries.push_back(std::move(geom));
  return body;
}

CollisionPolicySnapshot make_test_collision_policy_snapshot() {
  CollisionPolicySnapshot snapshot;
  snapshot.policy_id = "free_space";
  snapshot.revision.revision_id = 1;
  snapshot.revision.content_hash = test_digest("mock-policy");
  snapshot.require_full_diagnostics = false;
  return snapshot;
}

// A collision policy with one contact rule on an unrelated pair (whole move,
// 5 mm deep at most). The planner switches that pair off, so a fresh plan
// under this policy is collision-validated before dispatch.
CollisionPolicySnapshot make_contact_rule_test_policy() {
  auto policy = make_test_collision_policy_snapshot();
  policy.policy_id = "contact_rule_test_policy";
  testing::add_contact_rule(
      policy, testing::contact_rule(
                  CollisionPairId{"scene/fixture/shape/0", "scene/insert/shape/0"}, 0.005));
  return policy;
}

CollisionResult make_authoritative_collision_result() {
  CollisionResult result;
  result.in_collision = true;
  result.normalized_pairs = {
      CollisionPairId{"component/arm/model/arm_model/body/link1/collision/0", "scene/box/shape/0"}};
  result.engine_status = CollisionEngineStatus::kOk;
  result.decision = CollisionDecisionResult::kFail;
  return result;
}

// Clearance fixtures: one robot link plus scene obstacles, and a mock
// engine answer for one pair at a signed distance that honours the query's
// clearance margin like ManyForgeCollisionEngine.
const CollisionBodyId kClearanceTestLink = "component/arm/model/arm_model/body/link1/collision/0";

CollisionWorldSnapshot make_clearance_test_world(CollisionWorldSnapshot world,
                                                 const std::vector<std::string>& obstacles) {
  world.bodies.push_back(make_test_robot_link_body("link1"));
  for (const auto& obstacle : obstacles) {
    world.bodies.push_back(make_observed_box_body(obstacle, make_test_pose(), obstacle + "-hash"));
  }
  std::sort(world.bodies.begin(), world.bodies.end(),
            [](const auto& left, const auto& right) { return left.body_id < right.body_id; });
  world.body_count = static_cast<std::int64_t>(world.bodies.size());
  world.geometry_count = world.body_count;
  world.component_model_body_count = 1;
  world.scene_resource_count = world.body_count - 1;
  return world;
}

CollisionPairId clearance_test_pair(const std::string& obstacle) {
  return CollisionPairId{kClearanceTestLink, "scene/" + obstacle + "/shape/0"};
}

std::optional<CollisionResult> clearance_test_result(const CollisionQuery& query,
                                                     const CollisionPairId& pair,
                                                     double signed_distance_m) {
  const double margin =
      query.clearance_margins ? query.clearance_margins->margin_for(pair) : 0.0;
  if (signed_distance_m > 0.0 && signed_distance_m >= margin) {
    return std::nullopt;
  }
  auto result = make_authoritative_collision_result();
  result.normalized_pairs = {pair};
  if (signed_distance_m > 0.0) {
    result.clearance_violations = {CollisionPairClearance{pair, signed_distance_m}};
  }
  return result;
}

double clearance_test_joint(const CollisionQuery& query, const std::string& joint) {
  const auto& names = query.robot_state.joint_names;
  const auto found = std::find(names.begin(), names.end(), joint);
  return found == names.end()
             ? 0.0
             : query.robot_state.positions_rad.at(
                   static_cast<std::size_t>(std::distance(names.begin(), found)));
}

CollisionResult make_pair_collision_result(const CollisionPairId& pair,
                                                      double signed_clearance_m) {
  CollisionResult result;
  result.in_collision = signed_clearance_m < 0.0;
  if (result.in_collision) {
    result.normalized_pairs = {pair};
    result.decision = CollisionDecisionResult::kFail;
  } else {
    result.decision = CollisionDecisionResult::kPass;
  }
  result.engine_status = CollisionEngineStatus::kOk;
  result.pair_clearances = {CollisionPairClearance{pair, signed_clearance_m}};
  return result;
}

// Audit 6G: 2 s bound (2000 x 1 ms), matching the cv-based fake-backend
// helpers. The previous 200 ms bound flaked under first-run parallel ctest
// load (observed once on Stop_OperatorProfileRefused_EmergencyLegacyFallback,
// whose stop path crosses several thread handoffs). Passing tests return
// early; only genuine failures pay the longer bound.
bool wait_for_state(ExecutionKernel& kernel, ExecutionState target_state, int max_attempts = 2000) {
  for (int attempt = 0; attempt < max_attempts; ++attempt) {
    if (kernel.get_status().state == target_state && !kernel.get_status().fact.has_value()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return false;
}

/// The participant's reported ending of its current execution, named for
/// assertions. The participant reports facts; it never holds an outcome.
std::string ended_as(const ExecutionStatus& status) {
  if (!status.fact.has_value()) return std::string("working:") + to_string(status.state);
  switch (status.fact->kind) {
    case ParticipantExecutionFactKind::kComputedCompletion:
      return "completed";
    case ParticipantExecutionFactKind::kLocalFailure:
      return status.fact->effect == ParticipantEffectKnowledge::kEffectUncertain
                 ? "failed_effect_uncertain"
                 : "failed";
    case ParticipantExecutionFactKind::kCancelledBeforeDispatch:
      return "cancelled_before_dispatch";
    case ParticipantExecutionFactKind::kPreemptedByAddressedStop:
      return "preempted_by_addressed_stop";
    case ParticipantExecutionFactKind::kPreemptedByReplacement:
      return "preempted_by_replacement";
  }
  return "unknown";
}

std::string ended_as(const ExecutionKernel& kernel) { return ended_as(kernel.get_status()); }

bool wait_for_ended(ExecutionKernel& kernel, const std::string& expected, int max_attempts = 2000) {
  for (int attempt = 0; attempt < max_attempts; ++attempt) {
    if (ended_as(kernel) == expected) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return false;
}

bool wait_for_pending_scheduler_work(ThreadSafeManualScheduler& scheduler,
                                     int max_attempts = 2000) {
  for (int attempt = 0; attempt < max_attempts; ++attempt) {
    if (scheduler.pending_count() > 0) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return false;
}

struct LookaheadPermitDriveResult {
  bool admitted = false;
  MetricsSnapshot metrics;
};

LookaheadPermitDriveResult drive_until_lookahead_permit_admitted(
    ExecutionKernel& kernel, ThreadSafeFakeClock& clock, ThreadSafeManualScheduler& scheduler,
    std::int64_t monitor_period_ns, int max_attempts = 100) {
  LookaheadPermitDriveResult result;
  result.metrics = kernel.get_metrics();
  const auto jobs_started_before = result.metrics.runtime_collision_lookahead_jobs_started;
  // The worker arms the session after its dispatch: that wait is not one of
  // the permit attempts. An ended motion never arms.
  for (int attempt = 0; attempt < 5000 && !result.metrics.runtime_collision_lookahead_armed &&
                        !kernel.get_status().fact.has_value();
       ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    result.metrics = kernel.get_metrics();
  }
  for (int attempt = 0; attempt < max_attempts; ++attempt) {
    result.metrics = kernel.get_metrics();
    if (result.metrics.runtime_collision_lookahead_permit_pending ||
        result.metrics.runtime_collision_lookahead_job_active ||
        result.metrics.runtime_collision_lookahead_jobs_started > jobs_started_before) {
      result.admitted = true;
      return result;
    }
    if (!result.metrics.runtime_collision_lookahead_armed) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      continue;
    }

    // RuntimeSafety deliberately never waits for the lower-priority lookahead
    // session mutex. A legal try-lock miss consumes no permit; production
    // retries on the next clear monitor tick. Stop advancing fake time as soon
    // as one request is accepted so its absolute query budget remains stable.
    clock.advance(monitor_period_ns);
    scheduler.advance_to(clock.now());
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  result.metrics = kernel.get_metrics();
  result.admitted = result.metrics.runtime_collision_lookahead_permit_pending ||
                    result.metrics.runtime_collision_lookahead_job_active ||
                    result.metrics.runtime_collision_lookahead_jobs_started > jobs_started_before;
  return result;
}

// Both addressed Stop fence calls in the addressed owner's order: call (1)
// (the linearising gate close, under the owner's lock), then call (2) (the
// session/pending writes, cancels and wake-ups, after the owner's unlock).
AddressedParticipantStopFenceResult fence_addressed_stop(
    IResolvedParticipantExecutionEngine& engine, const std::uint64_t execution_id) {
  const auto fenced = engine.fence_addressed_participant_stop(execution_id);
  engine.complete_addressed_participant_stop_fence(execution_id, fenced.closed_gates);
  return fenced;
}

KernelRecoveryActionRequestDTO bound_recovery_request(
    const KernelRecoveryAssessmentDTO& assessment, RecoveryAction action,
    std::string principal_id = "operator_test", std::string reason = "test recovery action",
    std::string request_id = "test-recovery-action") {
  KernelRecoveryActionRequestDTO request;
  request.request_key = TestRequestKey(request_id);
  request.action = action;
  request.principal_id = std::move(principal_id);
  request.reason = std::move(reason);
  request.expected_assessment_revision = assessment.assessment_revision;
  request.expected_control_command_epoch = assessment.control_command_epoch;
  request.expected_execution_id = assessment.execution_id;
  return request;
}

KernelRecoveryActionResultDTO apply_recovery_action_after_projection(
    ExecutionKernel& kernel, RecoveryAction action, std::string principal_id = "operator_test",
    std::string reason = "test recovery action") {
  constexpr int kMaxAssessmentRebinds = 8;
  auto assessment = kernel.get_recovery_assessment();
  for (int attempt = 0; attempt <= kMaxAssessmentRebinds; ++attempt) {
    auto request =
        bound_recovery_request(assessment, action, principal_id, reason,
                               "test-recovery-action-after-projection-" + std::to_string(attempt));
    auto result = kernel.apply_recovery_action(request);
    if (result.accepted || !result.error.has_value() || !result.error->reason.has_value() ||
        reason_of(*result.error) != reason_codes::kRecoveryStaleAssessment ||
        attempt == kMaxAssessmentRebinds) {
      return result;
    }
    assessment = result.resulting_assessment;
  }
  std::terminate();
}

/// An ordinary close: it names the execution, not the assessment.
inline KernelCloseRequestDTO close_request(const KernelRecoveryAssessmentDTO& assessment) {
  KernelCloseRequestDTO request;
  request.request_key = TestRequestKey("test-close");
  request.principal_id = "program_runner";
  request.expected_control_command_epoch = assessment.control_command_epoch;
  request.expected_execution_id = assessment.execution_id;
  request.reason = "test close";
  return request;
}

CollisionPipelineResourceOwners make_owned_collision_pipeline_resources() {
  auto publisher = std::make_shared<MockCollisionWorldPublisher>();
  publisher->current_snapshot =
      std::make_shared<const CollisionWorldSnapshot>(make_test_collision_world_snapshot());
  publisher->current_policy = make_test_collision_policy_snapshot();
  return CollisionPipelineResourceOwners{publisher, std::make_shared<MockCollisionEngine>(),
                                         {std::make_shared<MockCollisionEngine>()}, {}};
}

// --- Test fixture ---

// Records the error of the latest runtime collision fault; it is the
// metadata of the participant's runtime-collision latch.
class CollisionDetailsRecorder {
 public:
  explicit CollisionDetailsRecorder(ExecutionKernel& kernel)
      : kernel_(kernel), handle_(kernel.subscribe_events([this](const KernelEvent& event) {
          if (event.type != KernelEventType::kCollisionDetected) return;
          std::lock_guard<std::mutex> lock(mutex_);
          latest_ = event.error;
        })) {}
  CollisionDetailsRecorder(const CollisionDetailsRecorder&) = delete;
  CollisionDetailsRecorder& operator=(const CollisionDetailsRecorder&) = delete;
  ~CollisionDetailsRecorder() { kernel_.unsubscribe_events(handle_); }

  [[nodiscard]] std::optional<ErrorDTO> latest() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return latest_;
  }

 private:
  ExecutionKernel& kernel_;
  mutable std::mutex mutex_;
  std::optional<ErrorDTO> latest_;
  SubscriptionHandle handle_;
};

// Records the pre-dispatch validation outcome: the error that refused a
// cached trajectory (the kernel then re-plans it) and the
// `collision_evidence` and collision wall time of the last pass.
class ValidationOutcomeRecorder {
 public:
  explicit ValidationOutcomeRecorder(ExecutionKernel& kernel)
      : kernel_(kernel), handle_(kernel.subscribe_events([this](const KernelEvent& event) {
          std::lock_guard<std::mutex> lock(mutex_);
          if (event.type == KernelEventType::kCacheRevalidationFailed) {
            cache_refusal_ = event.error;
          } else if (event.type == KernelEventType::kValidationPassed &&
                     event.details.contains("collision_evidence")) {
            collision_evidence_ = event.details.at("collision_evidence");
            collision_validation_wall_ns_ = event.details.at("collision_validation_wall_ns");
          }
        })) {}
  ValidationOutcomeRecorder(const ValidationOutcomeRecorder&) = delete;
  ValidationOutcomeRecorder& operator=(const ValidationOutcomeRecorder&) = delete;
  ~ValidationOutcomeRecorder() { kernel_.unsubscribe_events(handle_); }

  [[nodiscard]] std::optional<ErrorDTO> cache_refusal() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cache_refusal_;
  }
  [[nodiscard]] std::string collision_evidence() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return collision_evidence_;
  }
  [[nodiscard]] std::string collision_validation_wall_ns() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return collision_validation_wall_ns_;
  }

 private:
  ExecutionKernel& kernel_;
  mutable std::mutex mutex_;
  std::optional<ErrorDTO> cache_refusal_;
  std::string collision_evidence_;
  std::string collision_validation_wall_ns_;
  SubscriptionHandle handle_;
};

// Drives the production prepared path (spec: PrepareMotion then the exact
// DispatchPreparedMotion) for one resolved motion. Defined after the prepared
// authority fixtures below.
[[nodiscard]] ResolvedPreparedMotionExecutionRequestDTO prepared_motion_request(
    ExecuteRequestDTO request);
[[nodiscard]] Result<std::uint64_t> prepare_and_dispatch(
    ExecutionKernel& kernel, ResolvedPreparedMotionExecutionRequestDTO request);
[[nodiscard]] Result<std::uint64_t> prepare_and_dispatch(ExecutionKernel& kernel,
                                                         ExecuteRequestDTO request);


class ExecutionKernelTest : public ::testing::Test {
 protected:
  void CheckAddressedStopCleanup(bool reset_while_waiting);
  std::shared_ptr<FakeClock> clock_owner = std::make_shared<FakeClock>();
  FakeClock& clock = *clock_owner;
  ManualScheduler scheduler;
  std::shared_ptr<MockPlanner> planner_owner = std::make_shared<MockPlanner>();
  MockPlanner& planner = *planner_owner;
  std::shared_ptr<MockFocusedPorts> context_owner = std::make_shared<MockFocusedPorts>();
  MockFocusedPorts& context = *context_owner;
  std::shared_ptr<MockExecution> execution_owner = std::make_shared<MockExecution>();
  MockExecution& execution = *execution_owner;
  std::shared_ptr<TrajectoryCache> cache_owner =
      std::make_shared<TrajectoryCache>(CacheConfig{10});
  TrajectoryCache& cache = *cache_owner;
  std::shared_ptr<MockCollisionWorldPublisher> collision_world_publisher_owner =
      std::make_shared<MockCollisionWorldPublisher>();
  MockCollisionWorldPublisher& collision_world_publisher = *collision_world_publisher_owner;
  std::shared_ptr<MockCollisionEngine> collision_runtime_engine =
      std::make_shared<MockCollisionEngine>();
  std::shared_ptr<MockCollisionEngine> collision_engine = std::make_shared<MockCollisionEngine>();
  ExecutionKernel kernel{planner_owner,   test_execution_kernel_ports(context_owner),
                         execution_owner, clock_owner,
                         scheduler,       cache_owner};

  void SetUp() override {
    PlanResultDTO plan_ok;
    plan_ok.trajectory = make_test_trajectory();
    planner.next_result = plan_ok;

    context.next_validation = ValidationResultDTO{true, std::nullopt};
    context.next_collision = CollisionCheckResultDTO{false, std::nullopt, std::nullopt};

    RobotStateDTO state;
    state.joint_names = {"j1", "j2"};
    state.positions_rad = {0.0, 0.0};
    context.current_state_value = state;
    collision_world_publisher.current_snapshot =
        std::make_shared<const CollisionWorldSnapshot>(make_test_collision_world_snapshot());
    collision_world_publisher.current_policy = make_test_collision_policy_snapshot();
    collision_runtime_engine = std::make_shared<MockCollisionEngine>();
    collision_engine = std::make_shared<MockCollisionEngine>();
    kernel.set_collision_validation_policy_snapshot(make_test_collision_policy_snapshot());
    kernel.set_collision_resources(collision_world_publisher_owner, collision_runtime_engine,
                                   {collision_engine});
  }

  void install_at_rest_recovery_observation() {
    execution.publish_observed_state(clock.now(), {1.0, 1.0}, {0.0, 0.0});
    clock.advance(20'000'000);
    scheduler.advance_to(clock.now());
    clock.advance(200'000'000);
    execution.publish_observed_state(clock.now(), {1.0, 1.0}, {0.0, 0.0});
    scheduler.advance_to(clock.now());
  }

  /// Helper: prepare, dispatch and wait for async completion.
  Result<uint64_t> execute_sync(const ExecuteRequestDTO& req) { return execute_sync(kernel, req); }

  Result<uint64_t> execute_sync(ExecutionKernel& target, const ExecuteRequestDTO& req) {
    auto prepared = prepared_motion_request(req);
    if (req.target_mode == MotionTargetModeDTO::kRelative || req.goal_frame_reference.has_value()) {
      auto controlled = testing::make_test_controlled_state(
          prepared.execution_request.binding, context.current_state_value.positions_rad,
          context.current_state_value.velocities_rad_s.empty()
              ? std::nullopt
              : std::optional<std::vector<double>>{context.current_state_value.velocities_rad_s});
      context.addressed_publication_value = testing::make_test_observed_state_publication(
          prepared.execution_request.binding, controlled, clock.now());
    }
    auto result = prepare_and_dispatch(target, std::move(prepared));
    if (result.ok()) {
      const bool completed = target.wait_for_completion(2'000'000'000);
      const bool already_terminal = target.get_status().fact.has_value();
      EXPECT_TRUE(completed || already_terminal)
          << "execute_sync timed out waiting for " << req.move_id;
    }
    return result;
  }

  void store_cache(const std::string& move_id, TrajectoryDTO trajectory) {
    store_cache(make_test_request(move_id), std::move(trajectory));
  }

  void store_cache(const ExecuteRequestDTO& request, TrajectoryDTO trajectory,
                   std::uint32_t planning_attempt_index = 0U) {
    store_cache(cache, request, std::move(trajectory), planning_attempt_index);
  }

  static void store_cache(TrajectoryCache& target, const ExecuteRequestDTO& request,
                          TrajectoryDTO trajectory, std::uint32_t planning_attempt_index = 0U) {
    const auto resolved_request = prepared_motion_request(request).execution_request;
    target.store(trajectory_cache_key(resolved_request), std::move(trajectory),
                 trajectory_cache_intent_identity(resolved_request), planning_attempt_index);
  }

  TrajectoryCacheKey cache_key(const std::string& move_id) const {
    return trajectory_cache_key(
        prepared_motion_request(make_test_request(move_id)).execution_request);
  }

  std::optional<TrajectoryDTO> peek_cache(const std::string& move_id) const {
    return cache.peek_unvalidated(cache_key(move_id));
  }

  ExecuteRequestDTO make_relative_object_request(const std::string& move_id,
                                                 const std::string& object_id) {
    auto request = make_test_request(move_id);
    request.target_mode = MotionTargetModeDTO::kRelative;
    request.target_reference = ReferenceDTO(ReferenceDTO::Type::kSceneResource, object_id);
    PoseGoalDTO offset;
    offset.goal.orientation.w = 1.0;
    request.motion = offset;
    return request;
  }

  void publish_observed_box_for_lease(
      const std::string& object_id, double x_m, CollisionWorldRevision revision,
      std::string body_hash) {
    const auto pose = make_test_pose(x_m, 0.0, 0.0);
    collision_world_publisher.current_snapshot = std::make_shared<const CollisionWorldSnapshot>(
        make_test_collision_world_snapshot_with_object(object_id, pose, std::move(revision),
                                                       std::move(body_hash)));
  }

  void enable_observed_box_lease(const std::string& object_id) {
    collision_world_publisher.lease_inventory_enabled = true;
    collision_world_publisher.current_policy = make_test_collision_policy_snapshot();
    publish_observed_box_for_lease(object_id, 0.0,
                                   CollisionWorldRevision{1, test_digest("box-world-1")},
                                   "box-body-hash-1");
  }

  void configure_authoritative_collision_validation(
      ExecutionKernel& target_kernel, const std::shared_ptr<MockCollisionWorldPublisher>& publisher,
      const std::shared_ptr<MockCollisionEngine>& engine) {
    publisher->current_snapshot =
        std::make_shared<const CollisionWorldSnapshot>(make_test_collision_world_snapshot());
    publisher->current_policy = make_test_collision_policy_snapshot();
    target_kernel.set_collision_validation_policy_snapshot(make_test_collision_policy_snapshot());
    target_kernel.set_collision_resources(publisher, std::make_shared<MockCollisionEngine>(),
                                          {engine});
  }

  void configure_runtime_collision_monitoring(
      ExecutionKernel& target_kernel, const std::shared_ptr<MockCollisionWorldPublisher>& publisher,
      const std::shared_ptr<MockCollisionEngine>& validation_engine,
      const std::shared_ptr<MockCollisionEngine>& runtime_engine,
      std::vector<std::shared_ptr<ICollisionQueryEngine>> lookahead_engines = {}) {
    publisher->current_snapshot =
        std::make_shared<const CollisionWorldSnapshot>(make_test_collision_world_snapshot());
    publisher->current_policy = make_test_collision_policy_snapshot();
    target_kernel.set_collision_validation_policy_snapshot(make_test_collision_policy_snapshot());
    target_kernel.set_collision_resources(publisher, runtime_engine, {validation_engine},
                                          std::move(lookahead_engines));
  }
};

// Sealed prepared-motion authority for the fixture request. Only identity
// and the ordinary Stop plan are checked before planning; these failures stop
// at planning, before any prepared product exists.

[[nodiscard]] ResolvedStopBasePlanDTO prepared_motion_stop_base_plan() {
  auto base = stop_base_plan_fixture::GoldenResolvedStopBasePlan();
  base.retained_bundle_id = test_projection_revision().retained_bundle_id;
  base.graph_revision = test_projection_revision().graph_revision;
  auto& nominal = base.escalation_stages.front();
  const ProviderContractRefDTO contract{
      ProviderContractRoleId("stop.command"),
      SchemaId(std::string(kMotionControlledStopContractSchemaId)),
      SchemaRevision(std::string(kMotionControlledStopContractSchemaRevision))};
  nominal.containment_command.provider_contract_ref = contract;
  nominal.command_qualification.controlled_substitution_contract->provider_contract_ref = contract;
  JsonValueDTO::Array limits;
  for (const auto& resource : {std::string("joint.1"), std::string("joint.2")}) {
    limits.emplace_back(JsonObjectDTO{
        {"resource_id", JsonValueDTO{resource}},
        {"max_deceleration", JsonValueDTO{JsonObjectDTO{
                                 {"coordinate_kind", JsonValueDTO{std::string("angular_rad_s2")}},
                                 {"value_rad_s2", JsonValueDTO{2.0}}}}},
        {"settle_velocity_threshold",
         JsonValueDTO{JsonObjectDTO{{"coordinate_kind", JsonValueDTO{std::string("angular_rad_s")}},
                                    {"value_rad_s", JsonValueDTO{0.02}}}}}});
  }
  nominal.default_contract_parameters =
      JsonObjectDTO{{"stop_mode", JsonValueDTO{std::string("soft_on_path")}},
                    {"jerk_limits_enabled", JsonValueDTO{false}},
                    {"deceleration_time_s", JsonValueDTO{1.0}},
                    {"allow_natural_completion_on_short_path", JsonValueDTO{true}},
                    {"per_resource_limits", JsonValueDTO{std::move(limits)}}};
  auto current = MakeResolvedStopBasePlan(std::move(base));
  if (!current.ok()) throw std::logic_error(ErrorJson(current.error()));
  return std::move(current.value());
}

[[nodiscard]] RuntimeParticipantBinding prepared_motion_binding(
    const ResolvedStopBasePlanDTO& base) {
  const auto& target = base.escalation_stages.front().command_target;
  std::vector<RuntimeCapabilityProviderPathDTO> supporting_providers{
      RuntimeCapabilityProviderPathDTO{
          CapabilityId("planning.motion.joint_goal"), CapabilityDefinitionRevision(kTestDigestC),
          CapabilityProviderBindingId(kTestDigestD), CapabilityProviderBindingRevision(kTestDigestA),
          ProviderInstanceId("planner.1"), ProviderManifestId(kTestDigestB),
          ProviderManifestRevision(kTestDigestC), RuntimeUnitId("planner.runtime"),
          RuntimeEpoch("planner.epoch")}};
  std::vector<RuntimeUnitEpochBindingDTO> runtime_unit_epochs{
      {RuntimeUnitId("planner.runtime"), RuntimeEpoch("planner.epoch")},
      {base.source_runtime_unit_id, base.source_runtime_epoch},
      {target.runtime_unit_id, target.runtime_unit_epoch}};
  std::sort(
      runtime_unit_epochs.begin(), runtime_unit_epochs.end(),
      [](const auto& lhs, const auto& rhs) { return lhs.runtime_unit_id < rhs.runtime_unit_id; });
  RuntimeParticipantBindingDTO value{
      ProgramRevision(kTestDigestA),
      ProgramBindingId(kTestDigestB),
      base.retained_bundle_id,
      base.graph_revision,
      ControllableComponentId("robot1"),
      ComponentTypeId("robot.type"),
      ComponentTypeRevision("robot.type.revision"),
      CommandTargetId("arm"),
      CapabilityId("execution.trajectory.execute"),
      CapabilityDefinitionRevision(kTestDigestC),
      std::nullopt,
      {ProgramModelRoleBindingDTO{ModelRoleId("body"), ModelInstanceId("robot.model"),
                                  ModelRevision("model.revision")}},
      {RuntimeModelGroupBindingDTO{ModelGroupRoleId("arm.group"),
                                   ModelInstanceId("robot.model"),
                                   "arm_group",
                                   {"joint_1", "joint_2"}}},
      {ProgramFrameBindingDTO{{ControllableComponentId("robot1"), FrameRoleId("base")}, ModelInstanceId("robot.model"),
                                  ModelRevision("model.revision"), "robot_base"},
       ProgramFrameBindingDTO{{ControllableComponentId("robot1"), FrameRoleId("tcp")}, ModelInstanceId("robot.model"),
                                  ModelRevision("model.revision"), "robot_tcp"}},
      {RuntimeResourceBindingDTO{ResourceRoleId("joint.1"), ResourceId("joint.1"),
                                 std::string("joint_1"), "joint_1", CoordinateKind::kAngular},
       RuntimeResourceBindingDTO{ResourceRoleId("joint.2"), ResourceId("joint.2"),
                                 std::string("joint_2"), "joint_2", CoordinateKind::kAngular}},
      {},
      RuntimeControlPathDTO{base.control_domain_id,
                            base.control_domain_revision,
                            base.control_binding_id,
                            base.control_binding_revision,
                            ControlInterfaceContractId("control.interface"),
                            ControlInterfaceRevision("control.interface.revision"),
                            base.controller_topology_id,
                            base.topology_revision,
                            base.control_route_id,
                            base.activation_set_id,
                            base.active_control_configuration_id,
                            base.active_control_configuration_generation,
                            target.provider_instance_id,
                            target.provider_manifest_id,
                            target.provider_manifest_revision,
                            target.runtime_unit_id,
                            target.provider_runtime_epoch,
                            StateAuthorityId("state.measured"),
                            StateAuthorityClass::kMeasured,
                            base.stop_evidence_policy_id,
                            base.stop_evidence_policy_revision,
                            ContainmentGranularity::kResource,
                            std::nullopt},
      std::nullopt,
      std::move(supporting_providers),
      std::move(runtime_unit_epochs),
      {}};
  auto verified = verify_runtime_participant_binding(std::move(value));
  if (!verified.ok()) throw std::logic_error(ErrorJson(verified.error()));
  return std::move(verified.value());
}

[[nodiscard]] ControllerLifecycleExpectedDomain prepared_motion_expected_domain(
    const ResolvedStopBasePlanDTO& base, const RuntimeParticipantBinding& binding) {
  const auto& path = *binding.value().control_path;
  const std::vector<ControllerInterfaceInstanceDTO> interfaces{{ResourceId("joint.1"), "position"},
                                                               {ResourceId("joint.2"), "position"}};
  const ControllerRoleId controller("hardware");
  ControllerLifecycleExpectedDomainDTO value{
      base.control_domain_id,
      base.control_domain_revision,
      base.controller_topology_id,
      base.topology_revision,
      ProductId("product.control.arm"),
      ProductContractId("manyforge.control-domain-control.v2"),
      ProductContractRevision(kTestDigestD),
      ContentDigest(kTestDigestA),
      ContentDigest(kTestDigestB),
      base.source_runtime_unit_id,
      base.source_runtime_epoch,
      {base.controller_topology_id,
       base.topology_revision,
       {{controller,
         {{path.control_interface_contract_id,
           path.control_interface_revision,
           {ControllerClaimDirection::kCommand, ControllerClaimDirection::kState}}},
         {},
         {}}},
       {},
       {{base.activation_set_id, {controller}, {}}},
       {{base.control_route_id,
         path.control_interface_contract_id,
         path.control_interface_revision,
         {controller},
         {base.activation_set_id}}}},
      {base.control_domain_id,
       base.control_domain_revision,
       base.controller_topology_id,
       base.topology_revision,
       base.activation_set_id,
       {{path.control_binding_id, path.control_binding_revision, path.control_route_id}}},
      {{path.control_binding_id, path.control_binding_revision, path.control_interface_contract_id,
        path.control_interface_revision, interfaces, interfaces}},
      {{controller,
        ControllerImplementationId("implementation.hardware"),
        ControllerImplementationRevision(kTestDigestC),
        "controller_interface.ControllerInterface",
        ContentDigest(kTestDigestD),
        interfaces,
        interfaces,
        {},
        {}}},
      {{path.control_binding_id, path.control_binding_revision, path.control_route_id,
        EndpointRoleId("endpoint.command"), "controller.command", true, false}}};
  auto verified = verify_controller_lifecycle_expected_domain(std::move(value));
  if (!verified.ok()) throw std::logic_error(ErrorJson(verified.error()));
  return std::move(verified.value());
}

[[nodiscard]] ResolvedPreparedMotionExecutionRequestDTO prepared_motion_request(
    ExecuteRequestDTO request) {
  const auto base = prepared_motion_stop_base_plan();
  auto binding = prepared_motion_binding(base);
  const auto domain = prepared_motion_expected_domain(base, binding);
  auto readiness = verify_runtime_participant_stop_readiness(
      {binding.value().controllable_component_id, ComponentLifecycleGeneration(1U),
       domain.value(), base},
      binding, domain);
  if (!readiness.ok()) throw std::logic_error(ErrorJson(readiness.error()));
  const auto& sealed = binding.value();
  auto& resolved = request.binding;
  resolved.operation_id = OperationNumber(1001U);
  resolved.participant_id = OperationParticipantId{OperationNumber(957U), 1U};
  if (!resolved.program_run_id) resolved.program_run_id = ProgramRunNumber(117U);
  resolved.program_revision = sealed.program_revision;
  resolved.program_binding_id = sealed.program_binding_id;
  resolved.controllable_component_id = sealed.controllable_component_id;
  resolved.command_target_id = sealed.command_target_id;
  resolved.capability_id = sealed.capability_id;
  // The motion product joins the resolved request to the sealed binding: bind
  // the same component, planner, control path, runtime units and resources.
  resolved.component_type_id = sealed.component_type_id;
  resolved.component_type_revision = sealed.component_type_revision;
  resolved.capability_definition_revision = sealed.capability_definition_revision;
  const auto& planner_path = sealed.supporting_capability_provider_paths.front();
  resolved.planner_capability_binding =
      PlannerCapabilityBindingDTO{planner_path.capability_id,
                                  planner_path.capability_definition_revision,
                                  planner_path.capability_provider_binding_id,
                                  planner_path.capability_provider_binding_revision,
                                  planner_path.provider_instance_id,
                                  planner_path.provider_manifest_id,
                                  planner_path.provider_manifest_revision,
                                  planner_path.provider_runtime_unit_id,
                                  planner_path.provider_runtime_epoch};
  const auto& path = *sealed.control_path;
  resolved.control_domain_id = path.control_domain_id;
  resolved.control_domain_revision = path.control_domain_revision;
  resolved.control_binding_id = path.control_binding_id;
  resolved.control_binding_revision = path.control_binding_revision;
  resolved.control_interface_contract_id = path.control_interface_contract_id;
  resolved.control_interface_revision = path.control_interface_revision;
  resolved.controller_topology_id = path.controller_topology_id;
  resolved.topology_revision = path.topology_revision;
  resolved.control_route_id = path.control_route_id;
  resolved.activation_set_id = path.activation_set_id;
  resolved.active_control_configuration_id = path.active_control_configuration_id;
  resolved.active_control_configuration_generation = path.active_control_configuration_generation;
  resolved.provider_instance_id = path.provider_instance_id;
  resolved.provider_manifest_id = path.provider_manifest_id;
  resolved.provider_manifest_revision = path.provider_manifest_revision;
  resolved.provider_runtime_epoch = path.provider_runtime_epoch;
  resolved.runtime_unit_bindings.clear();
  for (const auto& unit : sealed.runtime_unit_epochs) {
    resolved.runtime_unit_bindings.push_back({unit.runtime_unit_id, unit.runtime_epoch});
  }
  resolved.resources.clear();
  for (const auto& resource : sealed.resources) resolved.resources.push_back(resource.resource_id);
  constexpr double kDeploymentMaximumTcpLinearSpeedMps = 1.0;
  request.speed_profile.max_tcp_linear_speed_mps = kDeploymentMaximumTcpLinearSpeedMps;
  const OperationRevision revision(1U);
  const std::vector<HardStopResourceLimitDTO> limits{
      {ResourceId("joint.1"), AngularVelocityDTO{0.02}},
      {ResourceId("joint.2"), AngularVelocityDTO{0.02}}};
  auto stop = MakePreparedParticipantStopPlan(
      readiness.value().value().resolved_stop_base_plan,
      PreparedParticipantStopPlanContextDTO{
          resolved.operation_id, revision, resolved.participant_id,
          sealed.program_revision, sealed.program_binding_id, resolved.program_run_id,
          std::nullopt, ParticipantStopProfilePurposeDTO::kOrdinary, std::nullopt,
          MotionInterruptNodeCategory::kGeneric},
      sealed.resources, limits);
  if (!stop.ok()) throw std::logic_error(ErrorJson(stop.error()));
  return ResolvedPreparedMotionExecutionRequestDTO{
      std::move(request),
      revision,
      std::move(binding),
      std::move(readiness.value()),
      std::nullopt,
      kDeploymentMaximumTcpLinearSpeedMps,
      limits,
      MotionInterruptNodeCategory::kGeneric,
      std::move(stop.value()),
      std::nullopt};
}

Result<std::uint64_t> dispatch_when_prepared(ExecutionKernel& kernel, std::uint64_t execution_id) {
  // Dispatch the exact ready contract once preparation settles. A failed or
  // cancelled preparation is observed by the caller through the kernel.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline) {
    const auto observed = kernel.ObservePreparedMotion(execution_id);
    if (!observed.ok()) break;
    const auto state = observed.value().state;
    if (state == ResolvedPreparedMotionExecutionStateDTO::kPrepared) {
      const auto dispatched = kernel.DispatchPreparedMotion(
          execution_id, observed.value().participant->prepared_contract_digest);
      if (!dispatched.ok()) return Result<std::uint64_t>::Err(dispatched.error());
      break;
    }
    if (state != ResolvedPreparedMotionExecutionStateDTO::kPreparing) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return Result<std::uint64_t>::Ok(execution_id);
}

Result<std::uint64_t> prepare_and_dispatch(ExecutionKernel& kernel,
                                           ResolvedPreparedMotionExecutionRequestDTO request) {
  auto prepared = kernel.PrepareMotion(std::move(request));
  if (!prepared.ok()) return prepared;
  return dispatch_when_prepared(kernel, prepared.value());
}

Result<std::uint64_t> prepare_and_dispatch(ExecutionKernel& kernel, ExecuteRequestDTO request) {
  return prepare_and_dispatch(kernel, prepared_motion_request(std::move(request)));
}


// Kernel. The fake port scripts every
// controller fact; the participant's waiter is the tick that advances fake
// time, so the Kernel worker's own timing runs deterministically.
// =============================================================================

class PortParticipantKernelTest : public ExecutionKernelTest {
 protected:
  void SetUp() override {
    ExecutionKernelTest::SetUp();
    ExecutionLaneFactsDTO facts;
    facts.joint_names = {"joint_1", "joint_2"};
    facts.supports_scale = true;
    facts.has_measured_velocity = true;
    facts.state_rate_hz = 100.0;
    facts.feedback_rate_hz = 10.0;
    facts.controller_update_rate_hz = 100.0;
    port->SetLaneFacts(facts);
    // As the real port, a prepared send reads its deadline on the clock.
    port->SetPreparedSendClock(&pclock);
    // The observed start state on the binding's compiled joint names.
    context.current_state_value.joint_names = {"joint_1", "joint_2"};
  }

  void TearDown() override {
    if (pkernel) {
      {
        std::lock_guard lock(hook_mutex);
        tick = nullptr;
      }
      // Let a motion still on the fake controller end so the worker exits.
      for (const auto& command : port->commands()) {
        if (const auto* submit = std::get_if<testing::FakeExecutionPort::SubmitCall>(&command)) {
          const auto goal = port->ReadGoal(submit->key);
          if (goal && goal->phase != ExecutionGoalPhase::kTerminal) {
            port->FinishGoal(submit->key, ExecutionGoalResult::kCanceled, std::nullopt,
                             pclock.now());
          }
        }
      }
      (void)pkernel->wait_for_completion(2'000'000'000);
    }
    pkernel.reset();
    participant.reset();
  }

  /// A fresh controller (fake port) and participant for the next case.
  void Reset() {
    TearDown();
    auto facts = port->ReadLaneFacts();
    port = std::make_shared<testing::FakeExecutionPort>();
    port->SetLaneFacts(facts);
    port->SetPreparedSendClock(&pclock);
    receipts = 0U;
    ticks = 0;
  }

  /// The fixture request on the binding's compiled joint names (the port's
  /// lane joint order), as a production planner returns them.
  static ExecuteRequestDTO PortRequest(const std::string& move_id) {
    auto request = make_test_request(move_id);
    request.binding.model_group_binding.compiled_joint_names = {"joint_1", "joint_2"};
    return request;
  }

  ExecutionPortParticipantConfig Config(StateAuthorityClass authority) {
    ExecutionPortParticipantConfig config;
    config.stop.trip_authority = authority;
    config.stop.stop_traj_delta_s = 0.05;
    config.stop.sample_period_s = 0.01;
    config.stop.replacement_start_allowance_s = 0.02;
    config.stop.max_deceleration_on_cancel_rad_s2 = {{"joint_1", 4.0}, {"joint_2", 4.0}};
    config.stop.hard_stop_completion_timeout_ns = 1'000'000'000;
    if (authority == StateAuthorityClass::kMeasured) {
      config.progress_freshness_budget_ns = 100'000'000;
      config.final_tolerance_rad = 0.01;
      config.start_tolerance_rad = 0.01;
      config.completion_state_timeout_ns = 500'000'000;
    }
    config.late_cycle_margin_s = 0.015;
    config.initial_speed_factor = 1.0;
    return config;
  }

  void Build(ExecutionPortParticipantConfig config) {
    participant = std::make_shared<ExecutionPortParticipant>(
        prepared_motion_binding(prepared_motion_stop_base_plan()), port, pclock, pscheduler,
        StopStageWaiter{[] { return WakeGeneration{}; },
        [this](WakeGeneration, TimePoint deadline, const std::stop_token &) {
          {
            std::lock_guard lock(hook_mutex);
            ++ticks;
            if (tick) {
              tick();
            } else if (hold_passes && deadline != kNoWaitDeadline && deadline > pclock.now()) {
              pclock.advance(deadline - pclock.now());  // a release hold runs out
            }
          }
          std::this_thread::sleep_for(std::chrono::microseconds(50));
        }, {}},
        ExecutionPortParticipantStateAuthority{&publication,
                                               [this] {
                                                 ++syncs;
                                                 return sync_hook ? sync_hook()
                                                                  : Result<void>::Ok();
                                               }},
        std::move(config));
    pkernel =
        std::make_unique<ExecutionKernel>(planner_owner, test_execution_kernel_ports(context_owner),
                                          participant, pclock_owner, pscheduler, pcache_owner);
    configure_authoritative_collision_validation(*pkernel, collision_world_publisher_owner,
                                                 collision_engine);
    planner.next_result.trajectory = PortTrajectory();
  }

  /// Both joints 0 -> 2 rad over 4 path seconds, complete P/V/A, at rest at
  /// both ends (a prepared trajectory with runtime-scale bounds).
  static TrajectoryDTO PortTrajectory() {
    TrajectoryDTO trajectory;
    trajectory.resources = {ResourceId("joint.1"), ResourceId("joint.2")};
    trajectory.joint_names = {"joint_1", "joint_2"};
    for (int index = 0; index <= 16; ++index) {
      const double t = 0.25 * index;
      const double v = index == 0 || index == 16 ? 0.0 : 0.5;
      trajectory.waypoints.push_back({t, {0.5 * t, 0.5 * t}, {v, v}, {0.0, 0.0}});
    }
    trajectory.runtime_scale_bounds = TrajectoryRuntimeScaleBoundsDTO{4.0, 16.0};
    return trajectory;
  }

  std::optional<ControllerGoalId> SubmittedKey() const {
    for (const auto& command : port->commands()) {
      if (const auto* submit = std::get_if<testing::FakeExecutionPort::SubmitCall>(&command)) {
        return submit->key;
      }
    }
    return std::nullopt;
  }

  template <typename Call>
  std::vector<Call> Calls() const {
    std::vector<Call> calls;
    for (const auto& command : port->commands()) {
      if (const auto* call = std::get_if<Call>(&command)) calls.push_back(*call);
    }
    return calls;
  }

  void Executing(const ControllerGoalId& key) {
    ExecutionGoalObservationDTO goal;
    goal.key = key;
    goal.binding_epoch = port->ReadReadiness().binding_epoch;
    goal.phase = ExecutionGoalPhase::kExecuting;
    goal.mechanism_goal_id =
        manyforge::core::testing::TestMechanismGoalId(key.generation);
    ExecutionGoalFeedbackDTO feedback;
    feedback.source_stamp_ns = pclock.now() - 1;
    feedback.local_receipt_stamp_ns = pclock.now() - 1;
    goal.latest_feedback = feedback;
    port->SetGoal(goal);
  }

  /// The newest replacement's final position (the level-3 brake's end).
  double BrakeEnd() const {
    const auto replaces = Calls<testing::FakeExecutionPort::ReplaceCall>();
    return replaces.back().trajectory.waypoints.back().positions_rad.front();
  }

  void Sample(double cursor, double position, double velocity, std::optional<double> factor = 1.0,
              double error = 0.0, std::optional<double> measured = std::nullopt) {
    ExecutionControllerSampleDTO sample;
    sample.source_stamp_ns = pclock.now();
    sample.local_receipt_stamp_ns = pclock.now();
    sample.local_receipt_count = ExecutionReceiptCount(++receipts);
    sample.binding_epoch = port->ReadReadiness().binding_epoch;
    sample.cursor_s = cursor;
    sample.applied_factor = factor;
    sample.reference_positions_rad = {position, position};
    sample.reference_velocities_rad_s = {velocity, velocity};
    sample.reference_accelerations_rad_s2 = {0.0, 0.0};
    sample.command_positions_rad = {position, position};
    sample.measured_positions_rad = {measured.value_or(position), measured.value_or(position)};
    sample.measured_velocities_rad_s = std::vector<double>{velocity, velocity};
    sample.error_positions_rad = {error, 0.0};
    port->SetSample(sample);
  }

  ResolvedParticipantStopStageDTO StageFor(std::uint64_t execution_id, std::size_t index) const {
    const auto observed = pkernel->ObservePreparedMotion(execution_id);
    if (!observed.ok() || !observed.value().last_dispatched_participant) {
      throw std::logic_error("no dispatched participant");
    }
    return StageForProduct(*observed.value().last_dispatched_participant, SubmittedKey().value(),
                           index);
  }

  static ResolvedParticipantStopStageDTO StageForProduct(
      const PreparedOperationParticipantDTO& participant, const ControllerGoalId& key,
      std::size_t index) {
    return ResolvedParticipantStopStageDTO{StopEventId(1004U),
                                           participant.operation_id,
                                           participant.operation_revision,
                                           participant.participant_id,
                                           key,
                                           participant.controllable_component_id,
                                           participant.command_target_id,
                                           participant.capability_id,
                                           participant.binding_identity.control_domain_id,
                                           participant.binding_identity.control_domain_revision,
                                           participant.binding_identity.controller.control_binding_id,
                                           participant.binding_identity.controller.control_binding_revision,
                                           participant.controller().active_control_configuration_id,
                                           participant.controller().active_control_configuration_generation,
                                           participant.controller().controller_topology_id,
                                           participant.controller().topology_revision,
                                           participant.controller().control_route_id,
                                           std::nullopt,
                                           std::nullopt,
                                           participant.controller().control_provider.runtime_epoch,
                                           participant.resources,
                                           ContainmentGranularity::kResource,
                                           participant.controller().stop_evidence_policy_id,
                                           participant.controller().stop_evidence_policy_revision,
                                           participant.controller().ordinary_stop_plan.shared(),
                                           index};
  }

  /// The stage's own Stop-time values at the Stop request: a controlled
  /// command carries its own profile deadline, nothing else is shared.
  static RemainingStopBudgetDTO BudgetFor(const ResolvedParticipantStopStageDTO& stage) {
    RemainingStopBudgetDTO budget{stage.stop_event_id, 0, std::nullopt};
    const auto& command = stage.participant_stop_plan->stage_commands.at(stage.stage_index);
    if (command.resolved_stage.containment_command.command_kind ==
            StopContainmentCommandKind::kMotionControlledStop &&
        command.validated_contract_parameters.has_value()) {
      budget.remaining_controlled_deadline_ns =
          controlled_stop_deadline_from_contract_parameters(*command.validated_contract_parameters);
    }
    return budget;
  }

  /// Dispatch one motion and wait until the Kernel recorded the send, or the
  /// motion ended without one. A recorded Submit is too early: the worker is
  /// then still inside `Dispatch`.
  Result<std::uint64_t> Start(ExecuteRequestDTO request) {
    auto accepted = prepare_and_dispatch(*pkernel, std::move(request));
    if (accepted.ok()) {
      for (int attempt = 0; attempt < 5000; ++attempt) {
        const auto observed = pkernel->ObservePreparedMotion(accepted.value());
        if (observed.ok() && observed.value().last_dispatched_participant) break;
        const auto status = pkernel->get_status();
        if (status.execution_id == accepted.value() && status.fact.has_value()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
    return accepted;
  }

  // Obtain an ordinary sealed fixture product through the real Kernel, then
  // use a fresh backend without a Kernel worker to script physical callbacks
  // deterministically. These tests exercise only the private backend contract.
  /// Prepares the fixture product on a scratch Kernel, then builds the fresh
  /// participant under test with `config` (default: commanded authority).
  PreparedOperationParticipantDTO DirectBackendProduct(
      bool spring_return = false,
      std::optional<ExecutionPortParticipantConfig> config = std::nullopt) {
    Build(Config(StateAuthorityClass::kCommanded));
    auto authority = prepared_motion_request(PortRequest("direct_backend_handover"));
    if (spring_return) {
      const auto& binding = authority.execution_request.binding;
      MotionInterruptStopProfileDTO profile;
      profile.profile_id = "direct.spring.return";
      profile.stop_mode = MotionInterruptStopMode::kSpringBackHold;
      profile.deceleration_time_s = 1.0;
      profile.jerk_limits_enabled = false;
      profile.allow_natural_completion_on_short_path = true;
      // The spring_back_hold return covers the forward braking distance in
      // the same half-time, so it needs more acceleration than the forward
      // braking (return peak 2.09 rad/s^2 here); 3.0 keeps it feasible.
      for (const auto& resource : authority.binding.value().resources)
        profile.per_joint_max_deceleration.emplace(*resource.source_joint_name,
                                                   AngularAccelerationDTO{3.0});
      auto plan = MakePreparedParticipantStopPlan(
          authority.stop_readiness.value().resolved_stop_base_plan,
          {binding.operation_id, authority.operation_revision, binding.participant_id,
           binding.program_revision, binding.program_binding_id,
           binding.program_run_id, profile, ParticipantStopProfilePurposeDTO::kOperator,
           std::nullopt, authority.stop_node_category},
          authority.binding.value().resources, authority.retained_default_stop_limits);
      if (!plan.ok()) throw std::logic_error(ErrorJson(plan.error()));
      authority.ordinary_stop_plan = std::move(plan.value());
    }
    const auto preparing = pkernel->PrepareMotion(std::move(authority));
    if (!preparing.ok()) throw std::logic_error(ErrorJson(preparing.error()));
    std::shared_ptr<const PreparedOperationParticipantDTO> product;
    for (int attempt = 0; attempt < 2000 && !product; ++attempt) {
      const auto observed = pkernel->ObservePreparedMotion(preparing.value());
      if (observed.ok() &&
          observed.value().state == ResolvedPreparedMotionExecutionStateDTO::kPrepared)
        product = observed.value().participant;
      if (!product) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!product) throw std::logic_error("fixture preparation did not settle");
    auto copied = *product;
    pkernel.reset();
    participant.reset();
    Build(config ? std::move(*config) : Config(StateAuthorityClass::kCommanded));
    if (participant->Prepare(copied, 1U).state != PrepareParticipantResultStateDTO::kPrepared)
      throw std::logic_error("fresh backend rejected fixture product");
    return copied;
  }

  static VerifiedParticipantStopPlan DirectStopPlanFor(
      const PreparedOperationParticipantDTO& participant,
      const PreparedParticipantStopPlanDTO& previous,
      MotionInterruptNodeCategory category = MotionInterruptNodeCategory::kGeneric) {
    const auto authority = prepared_motion_request(PortRequest("direct_backend_stop_authority"));
    auto plan = MakePreparedParticipantStopPlan(
        authority.stop_readiness.value().resolved_stop_base_plan,
        {participant.operation_id, participant.operation_revision, participant.participant_id,
         participant.program_revision, participant.program_binding_id,
         participant.program_run_id, previous.participant_stop_profile,
         previous.participant_stop_profile_purpose, previous.motion_interrupt_scope_id, category},
        authority.binding.value().resources, authority.retained_default_stop_limits);
    if (!plan.ok()) throw std::logic_error(ErrorJson(plan.error()));
    return std::move(plan.value());
  }

  static PreparedOperationParticipantDTO DirectSuccessor(
      const PreparedOperationParticipantDTO& original,
      const PreparedMotionReplacementSourceDTO& source) {
    auto successor = original;
    successor.operation_id = OperationNumber(1002U);
    successor.prepared_contract_digest = ContentDigest(kTestDigestB);
    auto& motion = std::get<PreparedMotionExecutionDTO>(successor.payload);
    motion.plan_request.operation_id = successor.operation_id;
    successor.controller().ordinary_stop_plan =
        DirectStopPlanFor(successor, *original.controller().ordinary_stop_plan);
    if (original.controller().fault_stop_plan)
      successor.controller().fault_stop_plan =
          DirectStopPlanFor(successor, **original.controller().fault_stop_plan);
    for (auto& scope : motion.interrupt_scopes)
      scope.stop_plan = DirectStopPlanFor(successor, *scope.stop_plan, scope.node_category);
    const auto old = motion.trajectory;
    const double cursor = static_cast<double>(source.progress.trajectory_time_ns) / 1e9;
    auto future = slice_future_trajectory(old, cursor);
    if (!future.ok()) throw std::logic_error(ErrorJson(future.error()));
    motion.trajectory = std::move(future.value());
    motion.trajectory.runtime_scale_bounds = old.runtime_scale_bounds;
    const auto& request = motion.plan_request;
    motion.plan_request.moving_replacement =
        MovingReplacementInputDTO{source.goal,
                                  source.binding_epoch,
                                  cursor,
                                  old,
                                  cursor + 1.0,
                                  request.start_state,
                                  request.base_frame,
                                  request.tcp_frame,
                                  request.speed_profile,
                                  request.per_resource_dynamics_limits,
                                  1.0};
    return successor;
  }

  std::string Reason() const {
    auto error = pkernel->get_execution_snapshot().error;
    if (!error.has_value() && pkernel->get_status().fact.has_value()) {
      error = pkernel->get_status().fact->error;
    }
    if (!error.has_value()) return "none";
    return error->reason ? reason_of(*error) : error->code;
  }

  std::shared_ptr<testing::FakeExecutionPort> port = std::make_shared<testing::FakeExecutionPort>();
  std::shared_ptr<FakeClock> pclock_owner = std::make_shared<FakeClock>();
  FakeClock& pclock = *pclock_owner;
  ThreadSafeManualScheduler pscheduler;
  std::shared_ptr<TrajectoryCache> pcache_owner =
      std::make_shared<TrajectoryCache>(CacheConfig{10});
  TrajectoryCache& pcache = *pcache_owner;
  ObservedRobotStatePublication publication{
      {"joint_1", "joint_2"},
      {ObservedRobotStateSourceConfig{
          ObservedRobotStateSourceKind::kJointState, "fixture_port_state",
          ObservedRobotStateAuthorityProfile::kMeasured, 1'000'000'000}}};
  std::mutex hook_mutex;
  std::function<void()> tick;
  /// With no `tick`: a wait with a deadline returns at it (off for tests whose
  /// time only `tick` drives).
  std::atomic<bool> hold_passes{true};
  std::atomic<int> ticks{0};
  std::atomic<std::uint64_t> receipts{0U};
  // The lane's pre-planning sync (its re-engage), when set.
  std::function<Result<void>()> sync_hook;
  std::atomic<int> syncs{0};
  std::shared_ptr<ExecutionPortParticipant> participant;
  std::unique_ptr<ExecutionKernel> pkernel;
};

// This fixture adds source capture only. It deliberately retains the ordinary
// backend's unsupported replacement dispatch, so no test can accidentally
// qualify a second physical presenter through the ordinary idle path.
class ReplacementObservationExecution : public ControlledExecution {
 public:
  mutable std::mutex observations_mutex;
  mutable std::condition_variable observations_changed;
  int polls{};
  double replacement_factor{1.0};
  std::int64_t replacement_controller_period_ns{0};

  ExecutionHandle Dispatch(const PreparedOperationParticipantDTO& product,
                           const ControllerGoalId& goal) override {
    auto handle = ControlledExecution::Dispatch(product, goal);
    auto wait = std::move(handle.wait_for_completion);
    handle.wait_for_completion = [this, wait = std::move(wait)](const ExecutionWait& timeout) {
      {
        std::lock_guard lock(observations_mutex);
        ++polls;
      }
      observations_changed.notify_all();
      return wait(timeout);
    };
    return handle;
  }

  Result<PreparedMotionReplacementSourceDTO> CaptureReplacementSource(
      std::uint64_t id, std::uint64_t generation, const ControllerGoalId& key,
      const ContentDigest& digest) const override {
    auto progress = execution_progress_publication()->acquire();
    ExecutionControllerSampleDTO sample;
    sample.binding_epoch = ExecutionBindingEpoch(1U);
    sample.applied_factor = replacement_factor;
    sample.cursor_s = static_cast<double>(progress.trajectory_time_ns) / 1e9;
    sample.source_stamp_ns = progress.source_timestamp_ns;
    sample.local_receipt_stamp_ns = progress.received_timestamp_ns;
    return Result<PreparedMotionReplacementSourceDTO>::Ok(
        {id, generation, key, sample.binding_epoch, digest, std::move(sample), progress,
         replacement_controller_period_ns});
  }
};

// One stable operation number per fixture name (name-keyed fixtures below).
OperationNumber named_operation(const std::string& name) {
  static std::map<std::string, std::uint64_t> numbers;
  const auto next = numbers.size() + 1U;
  return OperationNumber(numbers.try_emplace(name, next).first->second);
}


ResolvedPreparedMotionExecutionRequestDTO kernel_spring_authority(
    const std::string& name, std::optional<ProgramRunNumber> run_id = std::nullopt) {
  auto request = make_test_request(name);
  request.action_span = make_test_action_span();
  if (run_id) {
    request.binding.program_run_id = *run_id;
    request.action_span->program_run_id = *run_id;
  }
  auto authority = prepared_motion_request(std::move(request));
  auto& binding = authority.execution_request.binding;
  binding.operation_id = named_operation(name);
  binding.controller_goal_id = ControllerGoalId{binding.operation_id, 1U, 1U};
  MotionInterruptStopProfileDTO profile;
  profile.profile_id = "kernel.spring.return";
  profile.stop_mode = MotionInterruptStopMode::kSpringBackHold;
  profile.deceleration_time_s = 1.0;
  profile.jerk_limits_enabled = false;
  for (const auto& resource : authority.binding.value().resources)
    profile.per_joint_max_deceleration.emplace(*resource.source_joint_name,
                                               AngularAccelerationDTO{2.0});
  auto plan = MakePreparedParticipantStopPlan(
      authority.stop_readiness.value().resolved_stop_base_plan,
      {binding.operation_id, authority.operation_revision, binding.participant_id,
       binding.program_revision, binding.program_binding_id,
       binding.program_run_id, profile, ParticipantStopProfilePurposeDTO::kOperator, std::nullopt,
       authority.stop_node_category},
      authority.binding.value().resources, authority.retained_default_stop_limits);
  if (!plan.ok()) throw std::logic_error(ErrorJson(plan.error()));
  authority.ordinary_stop_plan = std::move(plan.value());
  return authority;
}

ResolvedParticipantStopStageDTO kernel_spring_stage(
    const PreparedOperationParticipantDTO& product, const ControllerGoalId& goal,
    const ResolvedPreparedMotionExecutionRequestDTO& authority,
    StopEventId stop_event_id = StopEventId(1002U)) {
  auto stage = ResolvedParticipantStopStageDTO{
      stop_event_id,
      product.operation_id,
      product.operation_revision,
      product.participant_id,
      goal,
      product.controllable_component_id,
      product.command_target_id,
      product.capability_id,
      product.binding_identity.control_domain_id,
      product.binding_identity.control_domain_revision,
      product.binding_identity.controller.control_binding_id,
      product.binding_identity.controller.control_binding_revision,
      product.controller().active_control_configuration_id,
      product.controller().active_control_configuration_generation,
      product.controller().controller_topology_id,
      product.controller().topology_revision,
      product.controller().control_route_id,
      std::nullopt,
      std::nullopt,
      product.controller().control_provider.runtime_epoch,
      product.resources,
      product.controller()
          .ordinary_stop_plan->stage_commands.front()
          .resolved_stage.containment_granularity,
      product.controller().stop_evidence_policy_id,
      product.controller().stop_evidence_policy_revision,
      product.controller().ordinary_stop_plan.shared(),
      0U};
  auto sealed = MakeResolvedParticipantStopStage(
      std::move(stage), {stop_event_id, 0, 1'500'000'000}, authority.stop_readiness,
      authority.binding, product.resources);
  if (!sealed.ok()) throw std::logic_error(ErrorJson(sealed.error()));
  return std::move(sealed.value());
}

ParticipantStopStageResultDTO kernel_spring_result(const ResolvedParticipantStopStageDTO& stage) {
  ParticipantStopStageResultDTO result{stage,
                                       StopStageAttemptDispositionDTO::kDispatched,
                                       ParticipantStopStageOutcomeDTO::kSucceeded,
                                       MotionControlledStopMode::kSpringBackHold,
                                       std::nullopt,
                                       1U,
                                       stage.provider_runtime_epoch,
                                       1U,
                                       300'000'000,
                                       {},
                                       std::nullopt};
  for (const auto& requirement :
       stage.participant_stop_plan->stage_commands.front().resolved_stage.evidence_requirements) {
    result.evidence_items.push_back(
        {requirement.requirement.evidence_item_id, requirement.requirement.evidence_kind,
         StopEvidenceItemStateDTO::kSatisfied, requirement.resolved_source,
         requirement.resolved_source.runtime_target.provider_runtime_epoch, 1U, 0,
         JsonValueDTO{true}, std::nullopt});
  }
  return result;
}


}  // namespace
}  // namespace manyforge::core
