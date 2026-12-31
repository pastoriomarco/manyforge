// The execution host's perception element (engine-receiver contract §5.11;
// spec 100 §6.8; OD-351, OD-459, OD-461, OD-464, OD-465, OD-466): the part
// list (order, claims, failed marks carried by position, close_run),
// `observe` all or nothing against a fake provider and a fake scene owner,
// and the component's request path (enable flag, observe time limit and its
// fault), and the pose at capture time (OD-469 P2-1). ROS-free; the ROS half
// is the action link.

#include "execution_host_perception.hpp"

#include <manyforge_roboplan/perception_component_adapter.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend::host_detail::engine_elements {
namespace {

using namespace std::chrono_literals;

PerceptionSettings Settings(PerceptionOrderPolicy policy = PerceptionOrderPolicy::kHighestFirst) {
  PerceptionSettings settings;
  settings.component_id = "cam";
  settings.lane = "mock";
  settings.model_id = "bracket";
  settings.model_revision = "r1";
  settings.class_names = {"bracket", "plate"};
  settings.class_mesh = {0U, 1U};  // one mesh per class (OD-469 P2-5)
  settings.order_policy = policy;
  settings.max_instances = 4U;
  settings.failed_mark_match_tolerance_m = 0.01;
  settings.observe_time_limit = 50ms;
  settings.cell_id = "cell";
  settings.cell_frame_id = "world";
  settings.camera_optical_frame = "camera_color_optical_frame";
  settings.manager_run_root = "/run/manager";
  return settings;
}

PerceivedInstance Instance(std::uint32_t index, double z, double score = 0.9,
                           std::uint32_t class_id = 0U) {
  PerceivedInstance instance;
  instance.index = index;
  instance.class_id = class_id;
  instance.score = score;
  instance.position_m = {0.1 * index, 0.0, z};
  instance.orientation_xyzw = {0.0, 0.0, 0.0, 1.0};
  return instance;
}

class FakeRequests final : public IPerceptionRequests {
 public:
  explicit FakeRequests(PerceptionSettings settings) : settings_(std::move(settings)) {}
  const PerceptionSettings &Settings() const noexcept override { return settings_; }
  PerceptionAvailability Availability() const noexcept override { return {enabled, camera_unavailable}; }
  std::uint64_t PreparedGeneration() const noexcept override { return generation; }
  PerceptionAnswer Observe(const PerceptionGoal &goal, std::stop_token) override {
    goals.push_back(goal);
    return answer;
  }
  bool enabled{true};
  bool camera_unavailable{};
  std::uint64_t generation{1U};
  PerceptionAnswer answer;
  std::vector<PerceptionGoal> goals;

 private:
  PerceptionSettings settings_;
};

class FakeScene final : public PerceptionScene {
 public:
  std::variant<std::uint64_t, core::ErrorDTO> HighestObservation(const std::string &) noexcept override {
    ++reads;
    return highest;
  }
  std::variant<ObservedSetCommitted, core::ErrorDTO> ReplaceObservedSet(
      const ObservedSetCommit &commit) noexcept override {
    commits.push_back(commit);
    if (refuse)
      return core::MakeError("object_already_exists");
    return ObservedSetCommitted{41U + commits.size()};
  }
  std::uint64_t highest{6U};
  int reads{};
  bool refuse{};
  std::vector<ObservedSetCommit> commits;
};

/// The typed refusal's code and reason.
std::pair<std::string, std::string> Failure(const auto &answer) {
  if (!std::holds_alternative<core::ErrorDTO>(answer)) {
    ADD_FAILURE() << "not a refusal";
    return {};
  }
  const auto &error = std::get<core::ErrorDTO>(answer);
  return {error.code, error.reason ? link::EnumNameErrorReason(*error.reason) : ""};
}

struct Rig {
  explicit Rig(PerceptionSettings settings = Settings())
      : requests(std::make_shared<FakeRequests>(std::move(settings))), element(requests) {}
  ObservationAnswer Observe(std::optional<double> members = {}, std::stop_token cancel = {}) {
    accepted = false;
    return ServeObserve(&element, scene, members, [this] { accepted = true; }, cancel);
  }
  std::shared_ptr<FakeRequests> requests;
  PerceptionElement element;
  FakeScene scene;
  bool accepted{};
};

// ---------------------------------------------------------------------------

TEST(PerceptionElement, OrderIsByPolicyWithTiesByObjectId) {
  std::vector<ObservedPart> parts{{"cam.part.1.0", {0, 0, 0.1}, {}, "a", 0U, 0.5},
                                  {"cam.part.1.2", {0, 0, 0.3}, {}, "a", 0U, 0.9},
                                  {"cam.part.1.1", {0, 0, 0.3}, {}, "a", 0U, 0.7}};
  const auto highest = OrderedParts(parts, PerceptionOrderPolicy::kHighestFirst, {}, 0.01);
  EXPECT_EQ(highest[0].object_id, "cam.part.1.1");
  EXPECT_EQ(highest[1].object_id, "cam.part.1.2");
  EXPECT_EQ(highest[2].object_id, "cam.part.1.0");
  const auto best = OrderedParts(parts, PerceptionOrderPolicy::kBestScore, {}, 0.01);
  EXPECT_EQ(best[0].object_id, "cam.part.1.2");
  EXPECT_EQ(best[2].object_id, "cam.part.1.0");
}

TEST(PerceptionElement, FailedMarksCarryOneToOneNearestFirstWithinTheTolerance) {
  std::vector<ObservedPart> parts{{"cam.part.2.0", {0.0, 0, 0}, {}, "a", 0U, 1},
                                  {"cam.part.2.1", {0.004, 0, 0}, {}, "a", 0U, 1},
                                  {"cam.part.2.2", {0.5, 0, 0}, {}, "a", 0U, 1}};
  // Two old failures near part 1; only one carries to it, the other to
  // part 0 (also within the tolerance); none reaches part 2.
  const auto ordered = OrderedParts(parts, PerceptionOrderPolicy::kBestScore,
                                    {{0.005, 0, 0}, {0.003, 0, 0}}, 0.01);
  int failed = 0;
  for (const auto &part : ordered) {
    if (part.object_id == "cam.part.2.2") {
      EXPECT_FALSE(part.failed);
    }
    failed += part.failed ? 1 : 0;
  }
  EXPECT_EQ(failed, 2);
  const auto far = OrderedParts(parts, PerceptionOrderPolicy::kBestScore, {{0.2, 0, 0}}, 0.01);
  for (const auto &part : far) {
    EXPECT_FALSE(part.failed);
  }
}

TEST(PerceptionElement, ObserveCommitsTheSetThenReplacesTheList) {
  Rig rig;
  EXPECT_EQ(Failure(ServeSelectPart(&rig.element)).second, "not_observed");
  rig.requests->answer.outcome = PerceptionOutcome::kComplete;
  rig.requests->answer.detections_total = 3U;
  rig.requests->answer.posed = {Instance(0U, 0.1), Instance(2U, 0.3, 0.5, 1U)};
  const auto answer = rig.Observe();
  ASSERT_TRUE(std::holds_alternative<ObservationEnd>(answer));
  EXPECT_TRUE(rig.accepted);
  const auto &value = std::get<ObservationEnd>(answer);
  EXPECT_EQ(value.outcome, link::ObserveOutcome::observed);
  EXPECT_EQ(value.parts_observed, 2U);
  EXPECT_EQ(value.scene_revision_id, 42U);
  // OD-465 (7): the number continues from the scene's highest; `<i>` is the
  // row among the posed instances (spec 210 §3.9.3).
  ASSERT_EQ(rig.requests->goals.size(), 1U);
  EXPECT_EQ(rig.requests->goals[0].observation, 7U);
  EXPECT_EQ(rig.requests->goals[0].max_instances, 4U);
  EXPECT_FALSE(rig.requests->goals[0].work_budget.has_value());
  ASSERT_EQ(rig.scene.commits.size(), 1U);
  ASSERT_EQ(rig.scene.commits[0].objects.size(), 2U);
  EXPECT_EQ(rig.scene.commits[0].objects[0].object_id, "cam.part.7.0");
  EXPECT_EQ(rig.scene.commits[0].objects[1].object_id, "cam.part.7.1");
  // OD-469 P2-5: each object carries the mesh of its class.
  EXPECT_EQ(rig.scene.commits[0].objects[0].mesh_index, 0U);
  EXPECT_EQ(rig.scene.commits[0].objects[1].mesh_index, 1U);
  // OD-472 X1: the component's reuse policy rides on the goal.
  EXPECT_EQ(rig.requests->goals[0].reuse_policy, PerceptionReusePolicy::kNone);
  // Highest first: row 1 (z 0.3), its class from the class list.
  const auto first = ServeSelectPart(&rig.element);
  const auto &selected = std::get<ObservedPart>(first);
  EXPECT_EQ(selected.object_id, "cam.part.7.1");
  EXPECT_EQ(selected.class_name, "plate");
  EXPECT_EQ(selected.score, 0.5);
  EXPECT_EQ(selected.position_m[2], 0.3);
  // Mark it failed, take the other, then nothing is left.
  EXPECT_TRUE(std::holds_alternative<std::monostate>(
      ServeMarkPart(&rig.element, "cam.part.7.1")));
  EXPECT_EQ(std::get<ObservedPart>(ServeSelectPart(&rig.element)).object_id, "cam.part.7.0");
  EXPECT_EQ(Failure(ServeSelectPart(&rig.element)).second, "all_parts_tried");
  EXPECT_EQ(Failure(ServeMarkPart(&rig.element, "cam.part.6.0")).first,
            "part_not_listed");
  // The next observation numbers on without reading the scene again, and
  // the failed mark moves to the part at the same place.
  rig.requests->answer.posed = {Instance(0U, 0.1), Instance(1U, 0.3)};
  rig.requests->answer.posed[1].position_m = {0.2, 0.0, 0.3};  // where 7.1 was
  ASSERT_TRUE(std::holds_alternative<ObservationEnd>(rig.Observe()));
  EXPECT_EQ(rig.scene.reads, 1);
  EXPECT_EQ(rig.requests->goals[1].observation, 8U);
  EXPECT_EQ(std::get<ObservedPart>(ServeSelectPart(&rig.element)).object_id, "cam.part.8.0");
  EXPECT_EQ(Failure(ServeSelectPart(&rig.element)).second, "all_parts_tried");
}

TEST(PerceptionElement, EmptyAndNothingRecognisedAreObservationsNeverFailures) {
  Rig rig;
  rig.requests->answer.outcome = PerceptionOutcome::kValidEmpty;
  EXPECT_EQ(std::get<ObservationEnd>(rig.Observe()).outcome, link::ObserveOutcome::empty);
  EXPECT_EQ(rig.scene.commits.size(), 1U);  // the set is replaced by nothing
  EXPECT_EQ(Failure(ServeSelectPart(&rig.element)).second, "empty");
  rig.requests->answer.outcome = PerceptionOutcome::kComplete;
  rig.requests->answer.detections_total = 2U;
  EXPECT_EQ(std::get<ObservationEnd>(rig.Observe()).outcome, link::ObserveOutcome::nothing_recognised);
  EXPECT_EQ(Failure(ServeSelectPart(&rig.element)).second, "nothing_recognised");
}

TEST(PerceptionElement, ProviderFailureKeepsTheClosedActionReason) {
  Rig rig;
  rig.requests->answer.outcome = PerceptionOutcome::kFailed;
  rig.requests->answer.reason = 10U;  // EstimateInstances REASON_SCENE_READ_FAILED.
  const auto answer = rig.Observe();
  ASSERT_TRUE(std::holds_alternative<core::ErrorDTO>(answer));
  const auto &error = std::get<core::ErrorDTO>(answer);
  EXPECT_EQ(error.code, "observation_failed");
  const auto *details = error.details.Asobservation_failure();
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(details->provider_reason, 10U);
}

TEST(PerceptionElement, AFailedObservationChangesNeitherListNorScene) {
  Rig rig;
  rig.requests->answer.outcome = PerceptionOutcome::kComplete;
  rig.requests->answer.detections_total = 1U;
  rig.requests->answer.posed = {Instance(0U, 0.1)};
  ASSERT_TRUE(std::holds_alternative<ObservationEnd>(rig.Observe()));
  const auto failed_with = [&rig](PerceptionOutcome outcome, std::vector<PerceivedInstance> posed,
                                  std::optional<double> members = {}) {
    rig.requests->answer.outcome = outcome;
    rig.requests->answer.posed = std::move(posed);
    return Failure(rig.Observe(std::move(members)));
  };
  EXPECT_EQ(failed_with(PerceptionOutcome::kRejected, {}),
            (std::pair<std::string, std::string>{"observation_failed", "rejected"}));
  EXPECT_EQ(failed_with(PerceptionOutcome::kFailed, {}).second, "failed");
  EXPECT_EQ(failed_with(PerceptionOutcome::kCancelled, {}).second, "cancelled");
  EXPECT_EQ(failed_with(PerceptionOutcome::kNotAnswering, {}).second, "provider_not_answering");
  // OD-478 (Q6): the provider's exit ends the observation at once.
  EXPECT_EQ(failed_with(PerceptionOutcome::kProviderExited, {}).second, "provider_exited");
  // OD-469 P2-1: no transform into the cell frame at the capture stamp.
  EXPECT_EQ(failed_with(PerceptionOutcome::kPoseNotInCellFrame, {}).second,
            "pose_not_in_cell_frame");
  EXPECT_EQ(failed_with(PerceptionOutcome::kComplete, {Instance(0U, 0.1, 0.9, 5U)}).second, "failed");
  // OD-466 (2): without the opt-in a partial answer fails the observation.
  EXPECT_EQ(failed_with(PerceptionOutcome::kPartial, {Instance(0U, 0.1)}).second, "failed");
  EXPECT_EQ(rig.scene.commits.size(), 1U);
  rig.scene.refuse = true;
  rig.requests->answer.outcome = PerceptionOutcome::kComplete;
  rig.requests->answer.posed = {Instance(0U, 0.1)};
  const auto refusal = rig.Observe();
  EXPECT_EQ(Failure(refusal).second, "observed_set_commit_refused");
  const auto &error = std::get<core::ErrorDTO>(refusal);
  ASSERT_NE(error.cause, nullptr);
  EXPECT_EQ(error.cause->code, "object_already_exists");
  // The first observation's part is still the list.
  EXPECT_EQ(std::get<ObservedPart>(ServeSelectPart(&rig.element)).object_id, "cam.part.7.0");
}

TEST(PerceptionElement, BestEffortIsTheNodesOptIn) {
  Rig rig;
  rig.requests->answer.outcome = PerceptionOutcome::kPartial;
  rig.requests->answer.detections_total = 3U;
  rig.requests->answer.posed = {Instance(1U, 0.2)};
  double members = 1.5;
  EXPECT_EQ(std::get<ObservationEnd>(rig.Observe(members)).outcome, link::ObserveOutcome::observed);
  ASSERT_TRUE(rig.requests->goals[0].work_budget.has_value());
  EXPECT_EQ(*rig.requests->goals[0].work_budget, 1500ms);
  members = 0.0;  // the codec requires > 0
  EXPECT_TRUE(std::holds_alternative<core::ErrorDTO>(rig.Observe(members)));
}

TEST(PerceptionElement, MaxPosedIsSentWithEveryGoal) {
  auto settings = Settings();
  settings.max_posed_per_observation = 2U;
  Rig rig(settings);
  rig.requests->answer.outcome = PerceptionOutcome::kValidEmpty;
  ASSERT_TRUE(std::holds_alternative<ObservationEnd>(rig.Observe()));
  EXPECT_EQ(rig.requests->goals[0].max_posed, 2U);
}

TEST(PerceptionElement, RefusalsBeforeAcceptance) {
  Rig rig;
  rig.requests->camera_unavailable = true;
  rig.requests->enabled = false;
  const auto disabled = rig.Observe();
  ASSERT_TRUE(std::holds_alternative<core::ErrorDTO>(disabled));
  EXPECT_EQ(std::get<core::ErrorDTO>(disabled).code, "component_not_enabled");
  EXPECT_FALSE(rig.accepted);
  rig.requests->enabled = true;
  const auto waiting = rig.Observe();
  ASSERT_TRUE(std::holds_alternative<core::ErrorDTO>(waiting));
  const auto &error = std::get<core::ErrorDTO>(waiting);
  EXPECT_EQ(error.code, "perception_camera_unavailable");
  ASSERT_NE(error.details.Ascomponent_action(), nullptr);
  EXPECT_EQ(error.details.Ascomponent_action()->component_id, "cam");
  EXPECT_FALSE(rig.accepted);
  EXPECT_EQ(rig.scene.reads, 0);
  EXPECT_TRUE(rig.scene.commits.empty());
  rig.requests->camera_unavailable = false;
  EXPECT_TRUE(std::holds_alternative<core::ErrorDTO>(
      rig.Observe(-1.0)));
  EXPECT_EQ(Failure(ServeMarkPart(&rig.element, "")).first, "invalid_request");
  EXPECT_TRUE(rig.requests->goals.empty());
  FakeScene scene;
  EXPECT_EQ(std::get<core::ErrorDTO>(ServeObserve(nullptr, scene, {}, [] {}, {})).code,
            "program_runtime_owner_unavailable");
  EXPECT_EQ(std::get<core::ErrorDTO>(ServeSelectPart(nullptr)).code, "program_runtime_owner_unavailable");
}

TEST(PerceptionElement, ACancelBeforeTheCommitInterruptsAndChangesNothing) {
  Rig rig;
  std::stop_source cancel;
  cancel.request_stop();
  rig.requests->answer.outcome = PerceptionOutcome::kCancelled;
  EXPECT_EQ(std::get<ObservationEnd>(rig.Observe({}, cancel.get_token())).outcome, link::ObserveOutcome::interrupted);
  EXPECT_TRUE(rig.scene.commits.empty());
}

TEST(PerceptionElement, CloseRunReleasesClaimsAndRequiresANewObservation) {
  Rig rig;
  rig.requests->answer.outcome = PerceptionOutcome::kComplete;
  rig.requests->answer.detections_total = 2U;
  rig.requests->answer.posed = {Instance(0U, 0.1), Instance(1U, 0.2)};
  ASSERT_TRUE(std::holds_alternative<ObservationEnd>(rig.Observe()));
  EXPECT_EQ(std::get<ObservedPart>(ServeSelectPart(&rig.element)).object_id, "cam.part.7.1");
  static_cast<void>(ServeMarkPart(&rig.element, "cam.part.7.0"));
  rig.element.parts.CloseRun();
  EXPECT_EQ(Failure(ServeSelectPart(&rig.element)).second, "not_observed");
  // The failed mark stays for the next observation's match (OD-465 (3)).
  EXPECT_EQ(rig.element.parts.FailedPositions().size(), 1U);
}

TEST(PerceptionElement, OnlyReloadingTheSceneForgetsAFailedPosition) {
  Rig rig;
  rig.requests->answer.outcome = PerceptionOutcome::kComplete;
  rig.requests->answer.detections_total = 1U;
  rig.requests->answer.posed = {Instance(0U, 0.1)};
  ASSERT_TRUE(std::holds_alternative<ObservationEnd>(rig.Observe()));
  ASSERT_TRUE(std::holds_alternative<std::monostate>(ServeMarkPart(&rig.element, "cam.part.7.0")));
  rig.element.parts.CloseRun();
  ASSERT_TRUE(std::holds_alternative<ObservationEnd>(rig.Observe()));
  EXPECT_EQ(Failure(ServeSelectPart(&rig.element)).second, "all_parts_tried");
  rig.element.parts.CloseRun();
  rig.element.parts.CloseRun(true);
  EXPECT_TRUE(rig.element.parts.FailedPositions().empty());
  EXPECT_EQ(Failure(ServeSelectPart(&rig.element)).second, "not_observed");
  EXPECT_EQ(Failure(ServeMarkPart(&rig.element, "cam.part.8.0")).first, "part_not_listed");
  ASSERT_TRUE(std::holds_alternative<ObservationEnd>(rig.Observe()));
  EXPECT_EQ(std::get<ObservedPart>(ServeSelectPart(&rig.element)).object_id, "cam.part.9.0");
  EXPECT_EQ(rig.scene.reads, 1);
}

// OD-465 (7): a failed observation reuses its number; a Prepare or Recover
// reads the start from the scene again.
TEST(PerceptionElement, NumbersCountAcceptedObservationsAndReseedAfterPrepare) {
  Rig rig;
  rig.requests->answer.outcome = PerceptionOutcome::kFailed;
  static_cast<void>(rig.Observe());
  rig.requests->answer.outcome = PerceptionOutcome::kValidEmpty;
  ASSERT_TRUE(std::holds_alternative<ObservationEnd>(rig.Observe()));
  EXPECT_EQ(rig.requests->goals[0].observation, 7U);
  EXPECT_EQ(rig.requests->goals[1].observation, 7U);
  EXPECT_EQ(rig.scene.reads, 1);
  rig.requests->generation = 2U;
  rig.scene.highest = 20U;
  ASSERT_TRUE(std::holds_alternative<ObservationEnd>(rig.Observe()));
  EXPECT_EQ(rig.scene.reads, 2);
  EXPECT_EQ(rig.requests->goals[2].observation, 21U);
}

// ---------------------------------------------------------------------------
// The component's request path (OD-466 (2), (8))

class FakeLink final : public IPerceptionActionLink {
 public:
  class Handle final : public IPerceptionGoalHandle {
   public:
    explicit Handle(FakeLink &link) : link_(link) {}
    void Cancel() noexcept override {
      ++link_.cancels;
      if (link_.answer_cancel && link_.done) {
        PerceptionAnswer cancelled;
        cancelled.outcome = PerceptionOutcome::kCancelled;
        link_.done(std::move(cancelled));
      }
    }

   private:
    FakeLink &link_;
  };
  std::unique_ptr<IPerceptionGoalHandle> Send(const PerceptionGoal &,
                                              std::function<void(PerceptionAnswer)> on_done, OnCapture on_capture) override {
    if (early) on_capture(*early);
    done = std::move(on_done);
    if (answer) done(*answer);
    return std::make_unique<Handle>(*this);
  }
  void SetEnabled(bool value) override {
    enabled.push_back(value);
    accepting = value;  // the provider echoes at once here
  }
  bool Accepting() const override { return accepting; }
  std::optional<std::string> ConfigurationInvalid() const override { return std::nullopt; }
  bool Reported() const override { return true; }
  bool AwaitingCamera() const override { return false; }
  bool ServerReady() const override { return true; }
  void ForgetReport() noexcept override { accepting = false; }
  void WatchReport(std::weak_ptr<const std::function<void()>>) override {}
  bool accepting{};
  std::optional<PerceptionAnswer> answer;
  std::optional<PerceptionCapture> early;
  bool answer_cancel{};
  std::function<void(PerceptionAnswer)> done;
  std::atomic<int> cancels{};
  std::vector<bool> enabled;
};

/// The host's transforms: answers at once (`immediate`) or holds the wait
/// for a late delivery from another thread.
class FakeTransforms final : public IPerceptionTransforms {
 public:
  using Done = std::function<void(std::optional<PerceptionTransform>)>;
  class Wait final : public IPerceptionTransformWait {
   public:
    explicit Wait(FakeTransforms &owner) : owner_(owner) {}
    void Cancel() noexcept override {
      const std::lock_guard lock(owner_.mutex);
      ++owner_.cancels;
      owner_.done = nullptr;
    }

   private:
    FakeTransforms &owner_;
  };
  struct Request {
    std::string target, source;
    std::int64_t stamp_ns{};
  };
  std::unique_ptr<IPerceptionTransformWait> AwaitTransform(const std::string &target,
                                                           const std::string &source,
                                                           std::int64_t stamp_ns,
                                                           Done on_done) override {
    {
      const std::lock_guard lock(mutex);
      requests.push_back({target, source, stamp_ns});
    }
    if (immediate) {
      on_done(*immediate);
      if (after_lookup) after_lookup();
      return nullptr;
    }
    const std::lock_guard lock(mutex);
    done = std::move(on_done);
    return std::make_unique<Wait>(*this);
  }
  /// A late transform; false when the wait was cancelled first.
  bool Deliver(std::optional<PerceptionTransform> transform) {
    Done deliver;
    {
      const std::lock_guard lock(mutex);
      deliver = std::move(done);
      done = nullptr;
    }
    if (!deliver) return false;
    deliver(transform);
    return true;
  }
  std::mutex mutex;
  std::optional<std::optional<PerceptionTransform>> immediate;
  std::function<void()> after_lookup;
  Done done;
  std::vector<Request> requests;
  int cancels{};
};

class FakeProcess final : public IComponentProcess {
 public:
  core::Result<void> stop() override { return core::Result<void>::Ok(); }
  std::optional<std::string> exited() override { return std::nullopt; }
  core::ExternalText output_tail() const override { return {}; }
  void watch_exit(std::weak_ptr<const std::function<void()>>) override {}
};

TEST(PerceptionRequests, TheDeadlineIsTheTimeLimitPlusTheBestEffortBudget) {
  PerceptionGoal goal;
  EXPECT_EQ(ObserveDeadline(Settings(), goal), 50ms);
  goal.work_budget = 2s;
  EXPECT_EQ(ObserveDeadline(Settings(), goal), 2050ms);
}

TEST(PerceptionRequests, OnlyStaleCameraColorOrDepthAtExpiryAvoidsTheProviderFault) {
  for (const std::string stale : {"color", "depth", "unrelated", ""}) {
    auto link = std::make_shared<FakeLink>();
    auto settings = Settings();
    settings.camera_component_id = "wrist_camera";
    settings.observe_time_limit = 1ms;
    int samples = 0;
    PerceptionRequests requests(settings, link, std::make_shared<FakeTransforms>(),
        [&](const std::string &camera) {
          EXPECT_EQ(camera, "wrist_camera");
          EXPECT_EQ(link->cancels.load(), 0);
          ++samples;
          std::vector<core::ComponentStream> streams;
          for (const std::string id : {"color", "depth", "unrelated"})
            streams.push_back({id, id == stale ? core::StreamFreshness::kStale
                                               : core::StreamFreshness::kFresh, {}});
          return streams;
        });
    const auto answer = requests.Observe({}, {});
    EXPECT_EQ(samples, 1);
    EXPECT_EQ(link->cancels.load(), 1);
    const bool freshness = stale == "color" || stale == "depth";
    EXPECT_EQ(requests.NotAnswering(), !freshness);
    EXPECT_EQ(answer.outcome, freshness ? PerceptionOutcome::kFailed : PerceptionOutcome::kNotAnswering);
    EXPECT_EQ(answer.reason, freshness ? PerceptionRequests::kNoFreshCapture : 0U);
  }
}

TEST(PerceptionRequests, AProviderThatDoesNotAnswerFaultsTheComponent) {
  auto link = std::make_shared<FakeLink>();
  auto settings = Settings();
  settings.configuration_file =
      (std::filesystem::temp_directory_path() / "mf_perception_test" / "configuration.json").string();
  settings.configuration_json = "{}";
  auto requests =
      std::make_shared<PerceptionRequests>(settings, link, std::make_shared<FakeTransforms>());
  std::vector<ComponentProcessCommand> launched;
  PerceptionComponentAdapter adapter("/cam", [&](const ComponentProcessCommand &command) {
    launched.push_back(command);
    return std::make_unique<FakeProcess>();
  }, requests);
  EXPECT_EQ(adapter.State(1).lifecycle, core::ComponentLifecycle::kNotPrepared);
  EXPECT_EQ(adapter.Run(core::ComponentAction::kEnable, {}).outcome, core::ActionOutcome::kFailed);
  EXPECT_EQ(adapter.Run(core::ComponentAction::kPrepare, {}).outcome, core::ActionOutcome::kSucceeded);
  ASSERT_EQ(launched.size(), 1U);
  EXPECT_EQ(launched[0].arguments[0], "namespace:=/cam");
  EXPECT_TRUE(std::filesystem::exists(settings.configuration_file));
  const auto generation = requests->PreparedGeneration();
  EXPECT_EQ(adapter.State(1).lifecycle, core::ComponentLifecycle::kPrepared);
  EXPECT_FALSE(requests->Availability().enabled);
  EXPECT_EQ(adapter.Run(core::ComponentAction::kEnable, {}).outcome, core::ActionOutcome::kSucceeded);
  EXPECT_EQ(adapter.State(1).lifecycle, core::ComponentLifecycle::kEnabled);
  EXPECT_TRUE(requests->Availability().enabled);
  // No answer within the time limit: cancelled, typed, the component faults.
  const auto answer = requests->Observe(PerceptionGoal{}, {});
  EXPECT_EQ(answer.outcome, PerceptionOutcome::kNotAnswering);
  EXPECT_EQ(link->cancels.load(), 1);
  const auto state = adapter.State(2);
  EXPECT_EQ(state.lifecycle, core::ComponentLifecycle::kFault);
  ASSERT_TRUE(state.fault != nullptr);
  EXPECT_EQ(state.fault->code, core::FaultCode::kProviderNotAnswering);
  // Recover restarts the provider (disabled) and clears the fault.
  EXPECT_EQ(adapter.Run(core::ComponentAction::kRecover, {}).outcome, core::ActionOutcome::kSucceeded);
  EXPECT_EQ(launched.size(), 2U);
  EXPECT_EQ(requests->PreparedGeneration(), generation + 1U);
  EXPECT_EQ(adapter.State(3).lifecycle, core::ComponentLifecycle::kPrepared);
}

TEST(PerceptionRequests, ACancelGoesToTheProviderAndItsAnswerEndsTheWait) {
  auto link = std::make_shared<FakeLink>();
  link->answer_cancel = true;
  auto settings = Settings();
  settings.observe_time_limit = 5s;  // bounds a failing test only
  PerceptionRequests requests(settings, link, std::make_shared<FakeTransforms>());
  std::stop_source cancel;
  cancel.request_stop();
  EXPECT_EQ(requests.Observe(PerceptionGoal{}, cancel.get_token()).outcome,
            PerceptionOutcome::kCancelled);
  EXPECT_FALSE(requests.NotAnswering());
  link->answer_cancel = false;
  PerceptionAnswer complete;
  complete.outcome = PerceptionOutcome::kComplete;
  link->answer = complete;
  EXPECT_EQ(requests.Observe(PerceptionGoal{}, {}).outcome, PerceptionOutcome::kComplete);
}

// ---------------------------------------------------------------------------
// Pose at capture time (OD-469 P2-1): `cell ← capture frame` at the capture
// stamp, awaited within the observe deadline, never the latest transform.

constexpr std::int64_t kStampNs = 1'700'000'000'123'000'000;

/// The camera 1 m, 2 m, 3 m from the cell origin, turned 90 degrees about z.
PerceptionTransform CameraInCell() {
  const double half = std::sqrt(0.5);
  return {{1.0, 2.0, 3.0}, {0.0, 0.0, half, half}};
}

PerceptionAnswer PosedInCamera() {
  PerceptionAnswer answer;
  answer.outcome = PerceptionOutcome::kComplete;
  answer.detections_total = 1U;
  answer.capture.frame_id = "camera_color_optical_frame";
  answer.capture.stamp_ns = kStampNs;
  auto instance = Instance(0U, 0.5);
  instance.position_m = {0.1, 0.0, 0.5};
  answer.posed = {instance};
  return answer;
}

struct TransformRig {
  explicit TransformRig(std::chrono::nanoseconds limit = 5s) {
    auto settings = Settings();
    settings.observe_time_limit = limit;
    link->answer = PosedInCamera();
    requests = std::make_unique<PerceptionRequests>(settings, link, transforms);
  }
  std::shared_ptr<FakeLink> link = std::make_shared<FakeLink>();
  std::shared_ptr<FakeTransforms> transforms = std::make_shared<FakeTransforms>();
  std::unique_ptr<PerceptionRequests> requests;
};

void ExpectInCell(const PerceptionAnswer &answer) {
  ASSERT_EQ(answer.outcome, PerceptionOutcome::kComplete);
  ASSERT_EQ(answer.posed.size(), 1U);
  // R(z, 90 deg) (0.1, 0, 0.5) = (0, 0.1, 0.5), plus the translation.
  EXPECT_NEAR(answer.posed[0].position_m[0], 1.0, 1e-12);
  EXPECT_NEAR(answer.posed[0].position_m[1], 2.1, 1e-12);
  EXPECT_NEAR(answer.posed[0].position_m[2], 3.5, 1e-12);
  const auto expected = CameraInCell().rotation_xyzw;
  for (std::size_t i = 0U; i < 4U; ++i)
    EXPECT_NEAR(answer.posed[0].orientation_xyzw[i], expected[i], 1e-12);
}

TEST(PerceptionTransforms, InstancesAreTransformedInPlace) {
  std::vector<PerceivedInstance> instances{Instance(0U, 0.5)};
  instances[0].position_m = {0.1, 0.0, 0.5};
  const double half = std::sqrt(0.5);
  instances[0].orientation_xyzw = {half, 0.0, 0.0, half};  // 90 deg about x
  const auto *storage = instances.data();
  TransformInstances(CameraInCell(), instances);
  EXPECT_EQ(instances.data(), storage);  // C2: no new storage
  EXPECT_NEAR(instances[0].position_m[0], 1.0, 1e-12);
  EXPECT_NEAR(instances[0].position_m[1], 2.1, 1e-12);
  EXPECT_NEAR(instances[0].position_m[2], 3.5, 1e-12);
  // q_z(90) * q_x(90) = (0.5, 0.5, 0.5, 0.5).
  for (const double component : instances[0].orientation_xyzw) EXPECT_NEAR(component, 0.5, 1e-12);
  TransformInstances(PerceptionTransform{}, instances);  // identity
  EXPECT_NEAR(instances[0].position_m[1], 2.1, 1e-12);
}

TEST(PerceptionTransforms, CaptureTransformSurvivesHistoryEvictionBeforeTheAnswer) {
  TransformRig rig;
  auto result = PosedInCamera();
  result.capture.request_id = "1";
  result.capture.provider_session = "provider";
  result.capture.attempt = 1U;
  result.capture.epoch = 7U;
  result.capture.calibration_id = "calibration";
  rig.link->early = result.capture;
  rig.link->answer.reset();
  rig.transforms->immediate.emplace(CameraInCell());
  // Release the provider result only after the capture-time lookup. The
  // dynamic edge has left the buffer by then: a second lookup would fail.
  rig.transforms->after_lookup = [&] {
    rig.transforms->immediate.emplace(std::nullopt);
    rig.link->done(result);
  };
  ExpectInCell(rig.requests->Observe({}, {}));
  ASSERT_EQ(rig.transforms->requests.size(), 1U);
  EXPECT_EQ(rig.transforms->requests.front().stamp_ns, kStampNs);
}

TEST(PerceptionTransforms, CaptureTransformNeverCrossesAResultIdentityChange) {
  for (int field = 0; field < 7; ++field) {
    TransformRig rig;
    auto result = PosedInCamera();
    rig.link->early = result.capture;
    rig.link->answer.reset();
    switch (field) {
      case 0: ++result.capture.stamp_ns; break;
      case 1: ++result.capture.epoch; break;
      case 2: result.capture.frame_id = "removed"; break;
      case 3: result.capture.calibration_id = "changed"; break;
      case 4: result.capture.provider_session = "other"; break;
      case 5: ++result.capture.attempt; break;
      case 6: result.capture.request_id = "other"; break;
    }
    rig.transforms->immediate.emplace(CameraInCell());
    rig.transforms->after_lookup = [&] { rig.link->done(result); };
    const auto answer = rig.requests->Observe({}, {});
    EXPECT_EQ(answer.outcome, PerceptionOutcome::kPoseNotInCellFrame);
    EXPECT_TRUE(answer.posed.empty());
    EXPECT_EQ(rig.transforms->requests.size(), 1U);
  }
}

TEST(PerceptionTransforms, UnansweredGoalCancelsItsCaptureTransformRequest) {
  TransformRig rig(20ms);
  rig.link->early = rig.link->answer->capture;
  rig.link->answer.reset();
  EXPECT_EQ(rig.requests->Observe({}, {}).outcome, PerceptionOutcome::kNotAnswering);
  EXPECT_EQ(rig.transforms->cancels, 1);
  EXPECT_FALSE(rig.transforms->Deliver(CameraInCell()));
}

TEST(PerceptionTransforms, TheAnswerIsConvertedAtTheCaptureStamp) {
  TransformRig rig;
  rig.transforms->immediate.emplace(CameraInCell());
  ExpectInCell(rig.requests->Observe(PerceptionGoal{}, {}));
  ASSERT_EQ(rig.transforms->requests.size(), 1U);
  EXPECT_EQ(rig.transforms->requests[0].target, "world");
  EXPECT_EQ(rig.transforms->requests[0].source, "camera_color_optical_frame");
  EXPECT_EQ(rig.transforms->requests[0].stamp_ns, kStampNs);
}

TEST(PerceptionTransforms, ARemovedCamerasCachedTransformCannotSupplyAPose) {
  for (const auto outcome : {PerceptionOutcome::kComplete, PerceptionOutcome::kPartial}) {
    TransformRig rig;
    rig.transforms->immediate.emplace(CameraInCell());
    auto old = PosedInCamera();
    old.outcome = outcome;
    old.capture.frame_id = "removed/camera_color_optical_frame";
    rig.link->answer = old;
    const auto answer = rig.requests->Observe(PerceptionGoal{}, {});
    EXPECT_EQ(answer.outcome, PerceptionOutcome::kPoseNotInCellFrame);
    EXPECT_TRUE(answer.posed.empty());
    EXPECT_TRUE(rig.transforms->requests.empty());
    EXPECT_FALSE(rig.requests->NotAnswering());
  }
}

TEST(PerceptionTransforms, ATransformArrivingWithinTheDeadlineIsAwaited) {
  TransformRig rig;
  std::thread late([&rig] {
    while (!rig.transforms->Deliver(CameraInCell())) std::this_thread::sleep_for(5ms);
  });
  const auto answer = rig.requests->Observe(PerceptionGoal{}, {});
  late.join();
  ExpectInCell(answer);
  EXPECT_EQ(rig.transforms->cancels, 0);
}

TEST(PerceptionTransforms, NoTransformByTheDeadlineIsPoseNotInCellFrame) {
  TransformRig rig(50ms);
  const auto started = std::chrono::steady_clock::now();
  const auto answer = rig.requests->Observe(PerceptionGoal{}, {});
  EXPECT_GE(std::chrono::steady_clock::now() - started, 50ms);
  EXPECT_EQ(answer.outcome, PerceptionOutcome::kPoseNotInCellFrame);
  EXPECT_TRUE(answer.posed.empty());
  // The wait was cancelled; the provider did answer, so nothing faults.
  EXPECT_EQ(rig.transforms->cancels, 1);
  EXPECT_FALSE(rig.transforms->Deliver(CameraInCell()));
  EXPECT_FALSE(rig.requests->NotAnswering());
  EXPECT_EQ(rig.link->cancels.load(), 0);
}

TEST(PerceptionTransforms, AStampOutsideTheCacheFailsAtOnce) {
  TransformRig rig;
  rig.transforms->immediate.emplace(std::nullopt);
  const auto started = std::chrono::steady_clock::now();
  EXPECT_EQ(rig.requests->Observe(PerceptionGoal{}, {}).outcome,
            PerceptionOutcome::kPoseNotInCellFrame);
  EXPECT_LT(std::chrono::steady_clock::now() - started, 1s);
}

TEST(PerceptionTransforms, ACancelDuringTheTransformWaitAnswersCancelled) {
  TransformRig rig;
  std::stop_source cancel;
  std::thread stopper([&cancel] {
    std::this_thread::sleep_for(30ms);
    cancel.request_stop();
  });
  const auto answer = rig.requests->Observe(PerceptionGoal{}, cancel.get_token());
  stopper.join();
  EXPECT_EQ(answer.outcome, PerceptionOutcome::kCancelled);
  EXPECT_EQ(rig.transforms->cancels, 1);
}

TEST(PerceptionTransforms, AnAnswerWithoutPosesNeedsNoTransform) {
  TransformRig rig;
  PerceptionAnswer empty;
  empty.outcome = PerceptionOutcome::kValidEmpty;
  rig.link->answer = empty;
  EXPECT_EQ(rig.requests->Observe(PerceptionGoal{}, {}).outcome, PerceptionOutcome::kValidEmpty);
  PerceptionAnswer failed = PosedInCamera();
  failed.outcome = PerceptionOutcome::kFailed;
  rig.link->answer = failed;
  EXPECT_EQ(rig.requests->Observe(PerceptionGoal{}, {}).outcome, PerceptionOutcome::kFailed);
  EXPECT_TRUE(rig.transforms->requests.empty());
}

/// Answers every goal from its own thread (as a ROS callback would), at
/// 0 to 2 ms: around a 1 ms observe deadline.
class RacingLink final : public IPerceptionActionLink {
 public:
  class Handle final : public IPerceptionGoalHandle {
   public:
    void Cancel() noexcept override {}
  };
  ~RacingLink() override {
    for (auto &thread : threads) thread.join();
  }
  std::unique_ptr<IPerceptionGoalHandle> Send(const PerceptionGoal &,
                                              std::function<void(PerceptionAnswer)> done, OnCapture) override {
    const auto delay = std::chrono::microseconds(500 * (sent++ % 5U));
    threads.emplace_back([done = std::move(done), delay, answer = answer] {
      std::this_thread::sleep_for(delay);
      done(answer);
    });
    return std::make_unique<Handle>();
  }
  void SetEnabled(bool) override {}
  bool Accepting() const override { return true; }
  std::optional<std::string> ConfigurationInvalid() const override { return std::nullopt; }
  bool Reported() const override { return true; }
  bool AwaitingCamera() const override { return false; }
  bool ServerReady() const override { return true; }
  void ForgetReport() noexcept override {}
  void WatchReport(std::weak_ptr<const std::function<void()>>) override {}
  PerceptionAnswer answer;
  std::uint32_t sent{};
  std::vector<std::thread> threads;
};

/// Delivers every transform from its own thread (as tf2's `/tf` callback
/// would), at 0 to 2 ms.
class RacingTransforms final : public IPerceptionTransforms {
 public:
  class Wait final : public IPerceptionTransformWait {
   public:
    void Cancel() noexcept override {}
  };
  ~RacingTransforms() override {
    for (auto &thread : threads) thread.join();
  }
  std::unique_ptr<IPerceptionTransformWait> AwaitTransform(
      const std::string &, const std::string &, std::int64_t,
      std::function<void(std::optional<PerceptionTransform>)> done) override {
    const auto delay = std::chrono::microseconds(500 * (asked++ % 5U));
    threads.emplace_back([done = std::move(done), delay] {
      std::this_thread::sleep_for(delay);
      done(CameraInCell());
    });
    return std::make_unique<Wait>();
  }
  std::uint32_t asked{};
  std::vector<std::thread> threads;
};

// The hand-offs take no lock in the callbacks (OD-111): an answer and a
// transform racing the deadline, many times, are either handed over whole or
// end as `kNotAnswering` / `kPoseNotInCellFrame`, never torn (run under TSan
// as well).
TEST(PerceptionTransforms, CallbacksRacingTheDeadlineAreHandedOverWhole) {
  auto settings = Settings();
  settings.observe_time_limit = 1ms;
  int converted = 0;
  {
    auto link = std::make_shared<RacingLink>();
    link->answer = PosedInCamera();
    auto transforms = std::make_shared<RacingTransforms>();
    PerceptionRequests requests(settings, link, transforms);
    for (int i = 0; i < 200; ++i) {
      const auto answer = requests.Observe(PerceptionGoal{}, {});
      if (answer.outcome == PerceptionOutcome::kComplete) {
        ExpectInCell(answer);
        ++converted;
      } else {
        EXPECT_TRUE(answer.outcome == PerceptionOutcome::kNotAnswering ||
                    answer.outcome == PerceptionOutcome::kPoseNotInCellFrame);
      }
    }
  }
  EXPECT_GT(converted, 0);
}

TEST(PerceptionSettings, TheMergedRowIsReadWithTheProviderLaunch) {
  const auto row = content_identity::parse_canonical_json(
      R"({"adapter":"perception","failed_mark_match_tolerance_m":0.01,"max_instances":8,)"
      R"("max_posed_per_observation":3,"observe_time_limit_s":120,"order_policy":"best_score",)"
      R"("provider_launch":{"launch_file":"mock_perception_provider.launch.py",)"
      R"("package":"manyforge_perception_provider"},"reuse_policy":"reuse_and_refine",)"
      R"("workpiece_model":{"class_names":["bracket","cap","plate"],"meshes":[)"
      R"({"class_names":["plate","bracket"],"mesh_id":"bracket","mesh_resource_uri":"meshes/b.stl",)"
      R"("symmetry":{"continuous_axes":[],"discrete_rotations_xyzw":[[0,0,0,1]]}},)"
      R"({"class_names":["cap"],"mesh_id":"cap","mesh_resource_uri":"meshes/c.stl",)"
      R"("symmetry":{"continuous_axes":[],"discrete_rotations_xyzw":[[0,0,0,1]]}}],)"
      R"("model_id":"bracket","model_revision":"r1"}})");
  const auto settings =
      perception_settings(row, "cam", "mock", "cell", "world", "/run/m", "/run/a/configuration.json");
  EXPECT_EQ(settings.order_policy, PerceptionOrderPolicy::kBestScore);
  EXPECT_EQ(settings.max_instances, 8U);
  EXPECT_EQ(settings.max_posed_per_observation, std::optional<std::uint32_t>(3U));
  EXPECT_EQ(settings.observe_time_limit, 120s);
  // OD-469 P2-5: each class maps to the mesh that lists it (not its position).
  EXPECT_EQ(settings.class_mesh, (std::vector<std::uint32_t>{0U, 1U, 0U}));
  // OD-472 X1: the reuse policy every goal carries.
  EXPECT_EQ(settings.reuse_policy, PerceptionReusePolicy::kReuseAndRefine);
  EXPECT_EQ(settings.configuration_json.find("provider_launch"), std::string::npos);
  const auto command = perception_provider_command(settings, "/cam");
  EXPECT_EQ(command.package, "manyforge_perception_provider");
  EXPECT_EQ(command.arguments.back(), "configuration_file:=/run/a/configuration.json");
  EXPECT_THROW(static_cast<void>(perception_settings(row, "cam", "mock", "cell", "", "/run/m",
                                                     "/run/a/configuration.json")),
               std::invalid_argument);
}

// OD-471 F5: the provider's configuration names the camera's topics
// absolute: a real-lane driver topic (relative) in the camera component's
// namespace, an Isaac topic (absolute) as it is.
TEST(PerceptionSettings, TheProviderConfigurationNamesTheCameraTopicsAbsolute) {
  const auto row = content_identity::parse_canonical_json(
      R"({"adapter":"perception","camera":{"component_id":"wrist_camera",)"
      R"("optical_frame":"camera_color_optical_frame","topics":{)"
      R"("color_camera_info":"camera/color/camera_info","color_image":"camera/color/image_raw",)"
      R"("depth_camera_info":"/sim/depth/camera_info","depth_image":"/sim/depth/image"}},)"
      R"("failed_mark_match_tolerance_m":0.01,"max_instances":8,"observe_time_limit_s":120,)"
      R"("order_policy":"best_score","provider_launch":{"launch_file":"p.launch.py",)"
      R"("package":"manyforge_perception_provider"},"reuse_policy":"none",)"
      R"("workpiece_model":{"class_names":["bracket"],)"
      R"("meshes":[{"class_names":["bracket"],"mesh_id":"bracket","mesh_resource_uri":"meshes/b.stl",)"
      R"("symmetry":{"continuous_axes":[],"discrete_rotations_xyzw":[[0,0,0,1]]}}],)"
      R"("model_id":"bracket","model_revision":"r1"}})");
  const auto settings = perception_settings(row, "bin_camera", "real", "cell", "world", "/run/m",
                                            "/run/a/configuration.json");
  const auto written = content_identity::parse_canonical_json(settings.configuration_json);
  EXPECT_EQ(settings.camera_component_id, "wrist_camera");
  EXPECT_EQ(settings.camera_optical_frame, "camera_color_optical_frame");
  const auto &topics = *written.find_object_member("camera")->find_object_member("topics");
  EXPECT_EQ(topics.find_object_member("color_image")->as_string(),
            "/manyforge/wrist_camera/camera/color/image_raw");
  EXPECT_EQ(topics.find_object_member("color_camera_info")->as_string(),
            "/manyforge/wrist_camera/camera/color/camera_info");
  EXPECT_EQ(topics.find_object_member("depth_image")->as_string(), "/sim/depth/image");
  EXPECT_EQ(topics.find_object_member("depth_camera_info")->as_string(),
            "/sim/depth/camera_info");
  EXPECT_EQ(written.find_object_member("camera")->find_object_member("optical_frame")->as_string(),
            "camera_color_optical_frame");
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail::engine_elements
