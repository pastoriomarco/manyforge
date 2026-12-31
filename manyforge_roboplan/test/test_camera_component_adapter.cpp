// The camera component (adapter family `realsense`; spec 100 §6.9): settings,
// state and lifecycle on every lane, against a fake container starter (a
// launcher of fake driver containers) and a fake stream link.
#include <gtest/gtest.h>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_roboplan/camera_component_adapter.hpp>
#include <manyforge_roboplan/container_starter_client.hpp>

#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend {
namespace {

using Value = content_identity::CanonicalValue;
using Object = Value::Object;

constexpr std::int64_t kSecond = 1'000'000'000;
constexpr std::string_view kNamespace = "/manyforge/wrist_camera";

class FakeLink final : public ICameraStreamLink {
 public:
  CameraStreamObservation observed;
  CameraStreamObservation Observed() const override { return observed; }
};

/// What the fake starter saw and does.
struct StarterLog final {
  std::vector<CameraDriverStart> started;
  int stopped{};
  int released{};
  std::optional<std::string> exit;
  std::optional<std::string> exit_vendor_code;
  std::string output_tail;
  /// Thrown by the next start (a starter refusal or an unreachable starter).
  std::optional<ContainerStarterError> refuse;
  std::optional<core::ErrorDTO> stop_error;
  bool throw_on_stop{};
  std::function<bool(std::stop_token)> ready;
};

class FakeContainer final : public IComponentProcess, public IHandEyeProcess {
 public:
  explicit FakeContainer(std::shared_ptr<StarterLog> log) : log_(std::move(log)) {}
  ~FakeContainer() override { ++log_->released; }
  bool WaitReady(std::stop_token stop) override { return !log_->ready || log_->ready(stop); }
  HandEyeProgress Progress() const override { return {32198, "solving", 4}; }
  core::Result<void> stop() override {
    ++log_->stopped;
    if (log_->throw_on_stop) throw std::runtime_error("lost stop receipt");
    if (log_->stop_error) return core::Result<void>::Err(*log_->stop_error);
    return core::Result<void>::Ok();
  }
  std::optional<std::string> exited() override { return log_->exit; }
  core::ExternalText output_tail() const override {
    core::ExternalText output;
    output.text = log_->output_tail;
    return output;
  }
  std::optional<std::string> exit_vendor_code() const override { return log_->exit_vendor_code; }
  void watch_exit(std::weak_ptr<const std::function<void()>>) override {}

 private:
  std::shared_ptr<StarterLog> log_;
};

CameraDriverLauncher FakeStarter(const std::shared_ptr<StarterLog> &log) {
  return [log](const CameraDriverStart &start) -> std::unique_ptr<IComponentProcess> {
    if (log->refuse) {
      auto error = *log->refuse;
      log->refuse.reset();
      throw error;
    }
    log->started.push_back(start);
    return std::make_unique<FakeContainer>(log);
  };
}

Value Container() {
  return Value(Object{{"image", Value("manyforge-realsense:2.59.2")},
                      {"template", Value("realsense_driver")}});
}

Value LaneTopics() {
  return Value(Object{{"color_camera_info", Value("camera/color/camera_info")},
                      {"color_image", Value("camera/color/image_raw")},
                      {"depth_camera_info", Value("camera/aligned_depth_to_color/camera_info")},
                      {"depth_image", Value("camera/aligned_depth_to_color/image_raw")}});
}

/// The real lane's merged row: the model's lane row with the compiled
/// settings set over it (as the host merges a sensor row).
Value RealRow() {
  return Value(Object{{"adapter", Value("realsense")},
                      {"camera_model", Value("d405")},
                      {"container", Container()},
                      {"frame_prefix", Value("")},
                      {"lane", Value("real")},
                      {"optical_frame", Value("camera_color_optical_frame")},
                      {"serial", Value("230322270012")},
                      {"stream_budget_s", Value(1.0)},
                      {"topics", LaneTopics()}});
}

Value IsaacRow() {
  return Value(Object{{"adapter", Value("realsense")},
                      {"lane", Value("isaac")},
                      {"frame_prefix", Value("")},
                      {"optical_frame", Value("camera_color_optical_frame")},
                      {"stream_budget_s", Value(1.0)},
                      {"topics", Value(Object{{"color_camera_info", Value("/rgb/camera_info")},
                                              {"color_image", Value("/rgb/image_rect_color")},
                                              {"depth_camera_info", Value("/rgb/camera_info")},
                                              {"depth_image", Value("/depth_uint16")}})}});
}

Value MockRow() {
  return Value(Object{{"adapter", Value("realsense")},
                      {"lane", Value("mock")},
                      {"frame_prefix", Value("")},
                      {"optical_frame", Value("camera_color_optical_frame")}});
}

struct RealFixture {
  std::shared_ptr<StarterLog> log = std::make_shared<StarterLog>();
  std::shared_ptr<FakeLink> link = std::make_shared<FakeLink>();
  CameraComponentAdapter adapter{camera_settings(RealRow(), kNamespace), FakeStarter(log), link};
};

const core::ComponentStream &StreamOf(const core::ComponentState &state, std::string_view id) {
  for (const auto &stream : state.streams)
    if (stream.stream_id == id) return stream;
  throw std::logic_error("no stream " + std::string(id));
}

core::ActionResult RunAction(CameraComponentAdapter &adapter, core::ComponentAction action) {
  return adapter.Run(action, std::stop_token{});
}

TEST(CameraSettings, RealTopicsResolveInTheComponentNamespace) {
  const auto settings = camera_settings(RealRow(), kNamespace);
  EXPECT_EQ(settings.lane, "real");
  EXPECT_EQ(settings.topics.color_camera_info,
            "/manyforge/wrist_camera/camera/color/camera_info");
  EXPECT_EQ(settings.topics.depth_image,
            "/manyforge/wrist_camera/camera/aligned_depth_to_color/image_raw");
  ASSERT_TRUE(settings.driver.has_value());
  EXPECT_EQ(settings.driver->camera_serial, std::optional<std::string>("230322270012"));
  EXPECT_EQ(settings.driver->camera_model, "d405");
  EXPECT_EQ(settings.driver->ros_namespace, kNamespace);
  EXPECT_EQ(settings.driver->container, Container());
}

TEST(CameraSettings, IsaacKeepsTheSimulatorsTopicsAndMockHasNone) {
  const auto isaac = camera_settings(IsaacRow(), kNamespace);
  EXPECT_EQ(isaac.topics.color_image, "/rgb/image_rect_color");
  EXPECT_FALSE(isaac.driver.has_value());
  const auto mock = camera_settings(MockRow(), kNamespace);
  EXPECT_TRUE(mock.topics.color_camera_info.empty());
  EXPECT_FALSE(mock.driver.has_value());
}

TEST(CameraSettings, RefusesAMissingSetting) {
  auto row = RealRow().as_object();
  std::erase_if(row, [](const auto &member) { return member.first == "camera_model"; });
  EXPECT_THROW(static_cast<void>(camera_settings(Value(row), kNamespace)), std::invalid_argument);
  EXPECT_THROW(static_cast<void>(camera_settings(RealRow(), "relative")), std::invalid_argument);
}

// OD-653 (A): without a serial the starter uses the only supported camera.
TEST(CameraSettings, TheRealSerialIsOptional) {
  auto row = RealRow().as_object();
  std::erase_if(row, [](const auto &member) { return member.first == "serial"; });
  const auto settings = camera_settings(Value(row), kNamespace);
  ASSERT_TRUE(settings.driver.has_value());
  EXPECT_FALSE(settings.driver->camera_serial.has_value());
}

TEST(CameraComponentAdapter, RealPrepareStartsTheDriverThroughTheStarter) {
  RealFixture fixture;
  EXPECT_EQ(fixture.adapter.State(0).lifecycle, core::ComponentLifecycle::kNotPrepared);
  EXPECT_EQ(RunAction(fixture.adapter, core::ComponentAction::kPrepare).outcome,
            core::ActionOutcome::kSucceeded);
  ASSERT_EQ(fixture.log->started.size(), 1U);
  EXPECT_EQ(fixture.log->started.front().camera_serial, std::optional<std::string>("230322270012"));
  EXPECT_EQ(fixture.adapter.State(0).lifecycle, core::ComponentLifecycle::kPrepared);
  EXPECT_EQ(RunAction(fixture.adapter, core::ComponentAction::kEnable).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_EQ(fixture.adapter.State(0).lifecycle, core::ComponentLifecycle::kEnabled);
  // Disable keeps the driver running.
  EXPECT_EQ(RunAction(fixture.adapter, core::ComponentAction::kDisable).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_EQ(fixture.adapter.State(0).lifecycle, core::ComponentLifecycle::kPrepared);
  EXPECT_EQ(fixture.log->stopped, 0);
}

TEST(CameraComponentAdapter, DriverExitIsAFaultAndRecoverReplacesTheContainer) {
  RealFixture fixture;
  ASSERT_EQ(RunAction(fixture.adapter, core::ComponentAction::kPrepare).outcome,
            core::ActionOutcome::kSucceeded);
  fixture.log->exit = "exit code 1";
  fixture.log->output_tail = "No RealSense devices were found";
  const auto state = fixture.adapter.State(5);
  EXPECT_EQ(state.lifecycle, core::ComponentLifecycle::kFault);
  ASSERT_TRUE(static_cast<bool>(state.fault));
  EXPECT_EQ(state.fault->code, core::FaultCode::kProcessExited);
  EXPECT_EQ(state.fault->operator_action, core::FaultOperatorAction::kRecover);
  ASSERT_TRUE(state.fault->external_text.has_value());
  EXPECT_EQ(state.fault->external_text->text, "No RealSense devices were found");
  EXPECT_FALSE(state.fault->vendor_code.has_value());
  // OD-653 (C): the starter could not remove the exited container: typed in the fault.
  fixture.log->exit_vendor_code = "starter_container_remove_failed";
  EXPECT_EQ(fixture.adapter.State(5).fault->vendor_code,
            std::optional<std::string>("starter_container_remove_failed"));
  fixture.log->exit_vendor_code.reset();
  EXPECT_EQ(RunAction(fixture.adapter, core::ComponentAction::kEnable).outcome,
            core::ActionOutcome::kFailed);
  fixture.log->exit.reset();
  EXPECT_EQ(RunAction(fixture.adapter, core::ComponentAction::kRecover).outcome,
            core::ActionOutcome::kSucceeded);
  // The old container was stopped before the new one started.
  EXPECT_EQ(fixture.log->stopped, 1);
  EXPECT_EQ(fixture.log->started.size(), 2U);
  EXPECT_EQ(fixture.adapter.State(6).lifecycle, core::ComponentLifecycle::kPrepared);
}

TEST(CameraComponentAdapter, FailedRetirementRequiresRecoverAndSuccessfulRetirementIsIdempotent) {
  RealFixture fixture;
  auto &owner = static_cast<IComponentProcessOwner &>(fixture.adapter);
  ASSERT_EQ(RunAction(fixture.adapter, core::ComponentAction::kPrepare).outcome,
            core::ActionOutcome::kSucceeded);
  link::ErrorDetailsComponentFaultT details;
  details.vendor_code = "starter_connection_lost";
  fixture.log->stop_error = core::MakeError("component_process_stop_failed", std::move(details));
  const auto failed = owner.RetireProcess();
  ASSERT_FALSE(failed.ok());
  EXPECT_EQ(failed.error().code, "component_process_stop_failed");
  fixture.log->stop_error.reset();
  EXPECT_FALSE(owner.RetireProcess().ok());
  EXPECT_EQ(fixture.log->stopped, 1);
  EXPECT_EQ(fixture.log->released, 0);
  const auto state = fixture.adapter.State(1);
  ASSERT_TRUE(state.fault);
  EXPECT_EQ(state.fault->vendor_code, "starter_connection_lost");
  ASSERT_EQ(RunAction(fixture.adapter, core::ComponentAction::kRecover).outcome,
            core::ActionOutcome::kSucceeded);
  ASSERT_TRUE(owner.RetireProcess().ok());
  EXPECT_TRUE(owner.RetireProcess().ok());
  EXPECT_EQ(fixture.log->stopped, 3);
  EXPECT_EQ(fixture.log->released, 2);
  EXPECT_EQ(fixture.adapter.State(2).lifecycle, core::ComponentLifecycle::kNotPrepared);
}

TEST(CameraComponentAdapter, ThrownStopWithoutAReceiptAlsoRequiresRecover) {
  RealFixture fixture;
  ASSERT_EQ(RunAction(fixture.adapter, core::ComponentAction::kPrepare).outcome,
            core::ActionOutcome::kSucceeded);
  fixture.log->throw_on_stop = true;
  const auto failed = fixture.adapter.RetireProcess();
  ASSERT_FALSE(failed.ok());
  EXPECT_EQ(failed.error().code, "component_process_stop_failed");
  fixture.log->throw_on_stop = false;
  EXPECT_FALSE(fixture.adapter.RetireProcess().ok());
  EXPECT_EQ(fixture.log->stopped, 1);
  const auto state = fixture.adapter.State(1);
  ASSERT_TRUE(state.fault);
  EXPECT_EQ(state.fault->code, core::FaultCode::kProcessStopFailed);
}

TEST(CameraComponentAdapter, FailedStopRetainsTheDriverUntilAnExplicitRecover) {
  RealFixture fixture;
  ASSERT_EQ(RunAction(fixture.adapter, core::ComponentAction::kPrepare).outcome,
            core::ActionOutcome::kSucceeded);
  link::ErrorDetailsComponentFaultT details;
  details.vendor_code = "starter_connection_lost";
  fixture.log->stop_error = core::MakeError("component_process_stop_failed", std::move(details));
  core::SetExternalText(*fixture.log->stop_error, "connection closed before confirming Stop");
  const auto failed = RunAction(fixture.adapter, core::ComponentAction::kRecover);
  ASSERT_EQ(failed.outcome, core::ActionOutcome::kFailed);
  ASSERT_TRUE(failed.error);
  EXPECT_EQ(failed.error->code, "component_process_stop_failed");
  EXPECT_EQ(failed.error->vendor_code, "starter_connection_lost");
  const auto state = fixture.adapter.State(1);
  ASSERT_TRUE(state.fault);
  EXPECT_EQ(state.fault->code, core::FaultCode::kProcessStopFailed);
  EXPECT_EQ(state.fault->vendor_code, "starter_connection_lost");
  ASSERT_TRUE(failed.error->external_text);
  EXPECT_EQ(state.fault->external_text, failed.error->external_text);
  EXPECT_EQ(fixture.log->released, 0);
  EXPECT_EQ(fixture.log->started.size(), 1U);

  for (const auto action : {core::ComponentAction::kPrepare, core::ComponentAction::kEnable}) {
    const auto blocked = RunAction(fixture.adapter, action);
    ASSERT_TRUE(blocked.error);
    EXPECT_EQ(blocked.error->code, "component_process_stop_failed");
  }
  EXPECT_EQ(RunAction(fixture.adapter, core::ComponentAction::kDisable).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_EQ(fixture.log->stopped, 1);
  EXPECT_EQ(fixture.log->released, 0);

  fixture.log->stop_error.reset();
  EXPECT_EQ(RunAction(fixture.adapter, core::ComponentAction::kRecover).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_EQ(fixture.log->stopped, 2);
  EXPECT_EQ(fixture.log->released, 1);
  EXPECT_EQ(fixture.log->started.size(), 2U);
  EXPECT_FALSE(fixture.adapter.State(2).fault);
}

TEST(CameraComponentAdapter, StarterRefusalFailsTypedWithTheStartersCode) {
  RealFixture fixture;
  fixture.log->refuse = ContainerStarterError("starter_camera_not_found", "230322270012");
  const auto result = RunAction(fixture.adapter, core::ComponentAction::kPrepare);
  EXPECT_EQ(result.outcome, core::ActionOutcome::kFailed);
  ASSERT_TRUE(result.error.has_value());
  EXPECT_EQ(result.error->code, "component_process_start_failed");
  EXPECT_EQ(result.error->vendor_code, std::optional<std::string>("starter_camera_not_found"));
  ASSERT_TRUE(result.error->external_text.has_value());
  EXPECT_EQ(result.error->external_text->text, "230322270012");
  EXPECT_EQ(fixture.adapter.State(0).lifecycle, core::ComponentLifecycle::kNotPrepared);
}

TEST(CameraComponentAdapter, AStaleStreamIsFreshnessNeverAFault) {
  RealFixture fixture;
  // Not prepared: no freshness.
  EXPECT_EQ(StreamOf(fixture.adapter.State(0), kCameraColorStreamId).freshness,
            core::StreamFreshness::kNone);
  ASSERT_EQ(RunAction(fixture.adapter, core::ComponentAction::kPrepare).outcome,
            core::ActionOutcome::kSucceeded);
  ASSERT_EQ(RunAction(fixture.adapter, core::ComponentAction::kEnable).outcome,
            core::ActionOutcome::kSucceeded);
  // Prepared, nothing arrived yet: stale.
  EXPECT_EQ(StreamOf(fixture.adapter.State(kSecond), kCameraColorStreamId).freshness,
            core::StreamFreshness::kStale);
  fixture.link->observed = {10 * kSecond, 10 * kSecond};
  auto state = fixture.adapter.State(10 * kSecond + kSecond / 2);
  EXPECT_EQ(StreamOf(state, kCameraColorStreamId).freshness, core::StreamFreshness::kFresh);
  EXPECT_EQ(StreamOf(state, kCameraDepthStreamId).freshness, core::StreamFreshness::kFresh);
  // The depth stream stalls past the 1 s budget: stale, the camera stays enabled.
  fixture.link->observed.color_received_ns = 12 * kSecond;
  state = fixture.adapter.State(12 * kSecond);
  EXPECT_EQ(StreamOf(state, kCameraDepthStreamId).freshness, core::StreamFreshness::kStale);
  EXPECT_EQ(*StreamOf(state, kCameraDepthStreamId).age_ns, 2 * kSecond);
  EXPECT_EQ(StreamOf(state, kCameraColorStreamId).freshness, core::StreamFreshness::kFresh);
  EXPECT_EQ(state.lifecycle, core::ComponentLifecycle::kEnabled);
  EXPECT_FALSE(static_cast<bool>(state.fault));
}

TEST(CameraComponentAdapter, CameraInfoWakesOnFirstArrivalAndRecoveryAndExpiresEachStream) {
  struct Link final : ICameraStreamLink {
    CameraInfoArrival color;
    CameraInfoArrival depth;
    CameraStreamObservation Observed() const override { return {color.Last(), depth.Last()}; }
  };
  auto link = std::make_shared<Link>();
  const auto settings = camera_settings(IsaacRow(), kNamespace);
  const auto budget = settings.StreamBudgetNs();
  ASSERT_EQ(budget, kSecond);
  CameraComponentAdapter adapter{settings, {}, link};
  ASSERT_EQ(RunAction(adapter, core::ComponentAction::kPrepare).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_FALSE(adapter.NextStateChangeAt(0));
  auto &wake = core::reconcile_wake();
  const auto before = wake.Generation();
  link->color.Record(0, budget);
  const auto color = wake.Generation();
  EXPECT_NE(color, before);
  EXPECT_EQ(adapter.NextStateChangeAt(0), kSecond + 1);
  link->depth.Record(kSecond / 2, budget);
  const auto both = wake.Generation();
  EXPECT_NE(both, color);
  EXPECT_EQ(adapter.NextStateChangeAt(kSecond / 2), kSecond + 1);

  // The boundary is still fresh. Another report extends the deadline
  // without a host wake, even when it arrives at that boundary.
  EXPECT_EQ(StreamOf(adapter.State(kSecond), kCameraColorStreamId).freshness,
            core::StreamFreshness::kFresh);
  link->color.Record(kSecond, budget);
  EXPECT_EQ(wake.Generation(), both);
  const auto depth_expiry = kSecond + kSecond / 2 + 1;
  EXPECT_EQ(adapter.NextStateChangeAt(kSecond + 1), depth_expiry);
  EXPECT_EQ(StreamOf(adapter.State(depth_expiry), kCameraDepthStreamId).freshness,
            core::StreamFreshness::kStale);
  EXPECT_EQ(adapter.NextStateChangeAt(depth_expiry), 2 * kSecond + 1);
  EXPECT_FALSE(adapter.NextStateChangeAt(2 * kSecond + 1));

  ASSERT_EQ(RunAction(adapter, core::ComponentAction::kEnable).outcome,
            core::ActionOutcome::kSucceeded);
  const auto expired = wake.Generation();
  link->depth.Record(2 * kSecond + 1, budget);
  EXPECT_NE(wake.Generation(), expired);
  EXPECT_EQ(adapter.NextStateChangeAt(2 * kSecond + 1), 3 * kSecond + 2);
  const auto recovered = adapter.State(2 * kSecond + 1);
  EXPECT_EQ(StreamOf(recovered, kCameraDepthStreamId).freshness, core::StreamFreshness::kFresh);
  EXPECT_EQ(StreamOf(recovered, kCameraColorStreamId).freshness, core::StreamFreshness::kStale);
}

TEST(CameraComponentAdapter, RealSchedulesOnlyWhileTheDriverIsPreparedOrEnabled) {
  RealFixture fixture;
  fixture.link->observed = {0, 0};
  EXPECT_FALSE(fixture.adapter.NextStateChangeAt(0));
  ASSERT_EQ(RunAction(fixture.adapter, core::ComponentAction::kPrepare).outcome,
            core::ActionOutcome::kSucceeded);
  EXPECT_EQ(fixture.adapter.NextStateChangeAt(0), kSecond + 1);
  fixture.log->exit = "exit code 1";
  EXPECT_FALSE(fixture.adapter.NextStateChangeAt(0));
}

TEST(CameraComponentAdapter, IsaacWatchesAndStartsNothing) {
  auto link = std::make_shared<FakeLink>();
  CameraComponentAdapter adapter{camera_settings(IsaacRow(), kNamespace), {}, link};
  EXPECT_EQ(RunAction(adapter, core::ComponentAction::kEnable).outcome, core::ActionOutcome::kFailed);
  EXPECT_EQ(RunAction(adapter, core::ComponentAction::kPrepare).outcome, core::ActionOutcome::kSucceeded);
  EXPECT_EQ(RunAction(adapter, core::ComponentAction::kEnable).outcome, core::ActionOutcome::kSucceeded);
  link->observed = {kSecond, kSecond};
  const auto state = adapter.State(kSecond);
  EXPECT_EQ(state.lifecycle, core::ComponentLifecycle::kEnabled);
  EXPECT_EQ(state.streams.size(), 2U);
  EXPECT_EQ(StreamOf(state, kCameraColorStreamId).freshness, core::StreamFreshness::kFresh);
}

TEST(CameraComponentAdapter, MockIsPassiveWithoutStreams) {
  CameraComponentAdapter adapter{camera_settings(MockRow(), kNamespace), {}, nullptr};
  EXPECT_TRUE(adapter.capabilities().empty());
  EXPECT_FALSE(adapter.NextStateChangeAt(0));
  EXPECT_EQ(RunAction(adapter, core::ComponentAction::kStartHandEyeCalibration).outcome,
            core::ActionOutcome::kFailed);
  EXPECT_EQ(RunAction(adapter, core::ComponentAction::kPrepare).outcome, core::ActionOutcome::kSucceeded);
  EXPECT_EQ(RunAction(adapter, core::ComponentAction::kEnable).outcome, core::ActionOutcome::kSucceeded);
  const auto state = adapter.State(0);
  EXPECT_EQ(state.lifecycle, core::ComponentLifecycle::kEnabled);
  EXPECT_TRUE(state.streams.empty());
  EXPECT_EQ(RunAction(adapter, core::ComponentAction::kResetPosition).outcome,
            core::ActionOutcome::kFailed);
}

TEST(CameraComponentAdapter, HandEyeUsesTheBoundColourStreamOnEachStreamingLane) {
  for (const bool real : {false, true}) {
    const auto settings = camera_settings(real ? RealRow() : IsaacRow(), kNamespace);
    const auto request = handeye_container_request("wrist_camera", settings.topics);
    EXPECT_EQ(request.component_id, "wrist_camera");
    EXPECT_EQ(content_identity::canonical_json(request.container.row),
              R"({"image":"manyforge-handeye:)" MANYFORGE_RELEASE_VERSION R"(","template":"handeye"})");
    const std::string prefix = real ? "/manyforge/wrist_camera/camera/color" : "/rgb";
    const Value values(request.values);
    ASSERT_EQ(values.as_object().size(), 2U);
    ASSERT_NE(values.find_object_member("image_topic"), nullptr);
    ASSERT_NE(values.find_object_member("camera_info_topic"), nullptr);
    EXPECT_EQ(values.find_object_member("image_topic")->as_string(),
              prefix + (real ? "/image_raw" : "/image_rect_color"));
    EXPECT_EQ(values.find_object_member("camera_info_topic")->as_string(), prefix + "/camera_info");
  }
}

TEST(CameraComponentAdapter, StopBeforeReadinessRetiresOnlyTheSession) {
  auto session = std::make_shared<StarterLog>();
  std::stop_source interrupt;
  session->ready = [&](std::stop_token stop) {
    interrupt.request_stop();
    return !stop.stop_requested();
  };
  CameraComponentAdapter camera{camera_settings(IsaacRow(), kNamespace), {},
                                std::make_shared<FakeLink>(),
                                [session] { return std::make_unique<FakeContainer>(session); }};
  ASSERT_EQ(RunAction(camera, core::ComponentAction::kPrepare).outcome, core::ActionOutcome::kSucceeded);
  ASSERT_EQ(RunAction(camera, core::ComponentAction::kEnable).outcome, core::ActionOutcome::kSucceeded);
  const auto failed = camera.Run(core::ComponentAction::kStartHandEyeCalibration, interrupt.get_token());
  ASSERT_TRUE(failed.error);
  EXPECT_EQ(failed.error->code, "component_action_interrupted_by_stop");
  EXPECT_EQ(session->stopped, 1);
  EXPECT_EQ(session->released, 1);
  EXPECT_TRUE(camera.State(1).endpoints.empty());
}

TEST(CameraComponentAdapter, InterruptedReadinessKeepsAnUnconfirmedStopForRecover) {
  auto session = std::make_shared<StarterLog>();
  session->stop_error = core::MakeError("component_process_stop_failed");
  session->ready = [](std::stop_token) { return false; };
  CameraComponentAdapter camera{camera_settings(IsaacRow(), kNamespace), {},
                                std::make_shared<FakeLink>(),
                                [session] { return std::make_unique<FakeContainer>(session); }};
  ASSERT_EQ(RunAction(camera, core::ComponentAction::kPrepare).outcome, core::ActionOutcome::kSucceeded);
  ASSERT_EQ(RunAction(camera, core::ComponentAction::kEnable).outcome, core::ActionOutcome::kSucceeded);
  const auto failed = RunAction(camera, core::ComponentAction::kStartHandEyeCalibration);
  ASSERT_TRUE(failed.error);
  EXPECT_EQ(failed.error->code, "component_process_stop_failed");
  EXPECT_EQ(camera.State(1).lifecycle, core::ComponentLifecycle::kFault);
  session->stop_error.reset();
  EXPECT_EQ(RunAction(camera, core::ComponentAction::kEndHandEyeCalibration).outcome,
            core::ActionOutcome::kFailed);
  EXPECT_EQ(session->stopped, 1);
  EXPECT_EQ(session->released, 0);
  ASSERT_EQ(RunAction(camera, core::ComponentAction::kRecover).outcome, core::ActionOutcome::kSucceeded);
  EXPECT_EQ(session->released, 1);
}

TEST(CameraComponentAdapter, RetainingTheCameraKeepsOneSessionUntilExplicitEndOrRemoval) {
  auto driver = std::make_shared<StarterLog>();
  auto session = std::make_shared<StarterLog>();
  int starts = 0;
  const auto start = core::ComponentAction::kStartHandEyeCalibration;
  const auto end = core::ComponentAction::kEndHandEyeCalibration;
  {
    auto camera = std::make_shared<CameraComponentAdapter>(
        camera_settings(RealRow(), kNamespace), FakeStarter(driver), std::make_shared<FakeLink>(),
        [&] {
          ++starts;
          return std::make_unique<FakeContainer>(session);
        });
    EXPECT_EQ(camera->capabilities(),
              (std::vector{core::Capability::kStartHandEyeCalibration,
                           core::Capability::kEndHandEyeCalibration}));
    const auto unprepared = RunAction(*camera, start);
    ASSERT_TRUE(unprepared.error);
    EXPECT_EQ(unprepared.error->code, "component_not_prepared");
    EXPECT_EQ(starts, 0);
    ASSERT_EQ(RunAction(*camera, core::ComponentAction::kPrepare).outcome,
              core::ActionOutcome::kSucceeded);
    const auto disabled = RunAction(*camera, start);
    ASSERT_TRUE(disabled.error);
    EXPECT_EQ(disabled.error->code, "component_not_enabled");
    ASSERT_EQ(RunAction(*camera, core::ComponentAction::kEnable).outcome,
              core::ActionOutcome::kSucceeded);
    ASSERT_EQ(RunAction(*camera, start).outcome, core::ActionOutcome::kSucceeded);
    const auto running = camera->State(0);
    EXPECT_EQ(running.endpoints, (std::vector<core::ComponentEndpoint>{{"handeye", "http://127.0.0.1:32198"}}));
    EXPECT_EQ(running.details, (std::vector<core::ComponentDetail>{{"handeye_session", "running"},
        {"handeye_status", "solving"}, {"handeye_revision", "4"}}));
    ASSERT_EQ(RunAction(*camera, core::ComponentAction::kDisable).outcome, core::ActionOutcome::kSucceeded);
    EXPECT_TRUE(camera->State(0).endpoints.empty());
    ASSERT_EQ(RunAction(*camera, core::ComponentAction::kEnable).outcome, core::ActionOutcome::kSucceeded);
    auto retained = camera;
    camera.reset();
    ASSERT_EQ(RunAction(*retained, start).outcome, core::ActionOutcome::kSucceeded);
    EXPECT_EQ(starts, 1);
    EXPECT_EQ(session->released, 0);
    EXPECT_EQ(RunAction(*retained, end).outcome, core::ActionOutcome::kSucceeded);
    EXPECT_EQ(RunAction(*retained, end).outcome, core::ActionOutcome::kSucceeded);
    EXPECT_EQ(session->stopped, 1);
    EXPECT_EQ(session->released, 1);
    EXPECT_EQ(driver->stopped, 0);
    EXPECT_EQ(retained->State(0).lifecycle, core::ComponentLifecycle::kEnabled);
    EXPECT_TRUE(retained->State(0).endpoints.empty());
    ASSERT_EQ(RunAction(*retained, start).outcome, core::ActionOutcome::kSucceeded);
    EXPECT_EQ(starts, 2);
    session->exit = "exited";
    const auto exited = retained->State(1);
    EXPECT_EQ(exited.lifecycle, core::ComponentLifecycle::kEnabled);
    EXPECT_TRUE(exited.endpoints.empty());
    EXPECT_EQ(exited.details, (std::vector<core::ComponentDetail>{{"handeye_session", "exited"}}));
    ASSERT_EQ(RunAction(*retained, core::ComponentAction::kEnable).outcome,
              core::ActionOutcome::kSucceeded);
    EXPECT_EQ(RunAction(*retained, start).outcome, core::ActionOutcome::kSucceeded);
    EXPECT_EQ(starts, 3);
    EXPECT_EQ(session->stopped, 2);
    session->exit.reset();
    EXPECT_EQ(retained->State(2).lifecycle, core::ComponentLifecycle::kEnabled);
    ASSERT_TRUE(retained->RetireProcess().ok());
    EXPECT_EQ(session->stopped, 3);
    EXPECT_EQ(driver->stopped, 1);
    EXPECT_EQ(retained->State(3).lifecycle, core::ComponentLifecycle::kNotPrepared);
  }
  EXPECT_EQ(session->released, 3);
  EXPECT_EQ(driver->released, 1);
}

TEST(CameraComponentAdapter, IsaacSessionRetirementFailureRequiresExplicitRecover) {
  auto session = std::make_shared<StarterLog>();
  CameraComponentAdapter camera{camera_settings(IsaacRow(), kNamespace), {},
                                std::make_shared<FakeLink>(),
                                [session] { return std::make_unique<FakeContainer>(session); }};
  const auto start = core::ComponentAction::kStartHandEyeCalibration;
  const auto end = core::ComponentAction::kEndHandEyeCalibration;
  ASSERT_EQ(RunAction(camera, core::ComponentAction::kPrepare).outcome, core::ActionOutcome::kSucceeded);
  ASSERT_EQ(RunAction(camera, core::ComponentAction::kEnable).outcome, core::ActionOutcome::kSucceeded);
  ASSERT_EQ(RunAction(camera, start).outcome, core::ActionOutcome::kSucceeded);
  link::ErrorDetailsComponentFaultT details;
  details.vendor_code = "starter_connection_lost";
  session->stop_error = core::MakeError("component_process_stop_failed", std::move(details));
  const auto failed = camera.RetireProcess();
  ASSERT_FALSE(failed.ok());
  EXPECT_EQ(failed.error().code, "component_process_stop_failed");
  const auto state = camera.State(1);
  ASSERT_TRUE(state.fault);
  EXPECT_EQ(state.fault->code, core::FaultCode::kProcessStopFailed);
  session->stop_error.reset();
  for (const auto action : {start, end, core::ComponentAction::kPrepare, core::ComponentAction::kEnable}) {
    const auto blocked = RunAction(camera, action);
    ASSERT_TRUE(blocked.error);
    EXPECT_EQ(blocked.error->vendor_code, "starter_connection_lost");
  }
  EXPECT_FALSE(camera.RetireProcess().ok());
  EXPECT_EQ(session->stopped, 1);
  EXPECT_EQ(session->released, 0);
  ASSERT_EQ(RunAction(camera, core::ComponentAction::kRecover).outcome, core::ActionOutcome::kSucceeded);
  EXPECT_EQ(session->stopped, 2);
  EXPECT_EQ(session->released, 1);
  EXPECT_EQ(camera.State(2).lifecycle, core::ComponentLifecycle::kPrepared);
  ASSERT_EQ(RunAction(camera, core::ComponentAction::kEnable).outcome, core::ActionOutcome::kSucceeded);
  ASSERT_EQ(RunAction(camera, start).outcome, core::ActionOutcome::kSucceeded);
  ASSERT_TRUE(camera.RetireProcess().ok());
  EXPECT_TRUE(camera.RetireProcess().ok());
  EXPECT_EQ(session->stopped, 3);
  EXPECT_EQ(camera.State(3).lifecycle, core::ComponentLifecycle::kNotPrepared);
}

TEST(CameraComponentAdapter, FailedSessionEndOrReplacementRetainsBothExactProcesses) {
  for (const bool exited : {false, true}) {
    auto driver = std::make_shared<StarterLog>();
    auto session = std::make_shared<StarterLog>();
    int starts = 0;
    CameraComponentAdapter camera{camera_settings(RealRow(), kNamespace), FakeStarter(driver),
                                  std::make_shared<FakeLink>(), [&] {
      ++starts;
      return std::make_unique<FakeContainer>(session);
    }};
    const auto start = core::ComponentAction::kStartHandEyeCalibration;
    ASSERT_EQ(RunAction(camera, core::ComponentAction::kPrepare).outcome, core::ActionOutcome::kSucceeded);
    ASSERT_EQ(RunAction(camera, core::ComponentAction::kEnable).outcome, core::ActionOutcome::kSucceeded);
    ASSERT_EQ(RunAction(camera, start).outcome, core::ActionOutcome::kSucceeded);
    if (exited) session->exit = "exited";
    session->stop_error = core::MakeError("component_process_stop_failed");
    const auto failed = RunAction(camera, exited ? start : core::ComponentAction::kEndHandEyeCalibration);
    ASSERT_TRUE(failed.error);
    EXPECT_EQ(failed.error->code, "component_process_stop_failed");
    EXPECT_FALSE(camera.RetireProcess().ok());
    EXPECT_EQ(starts, 1);
    EXPECT_EQ(session->released, 0);
    EXPECT_EQ(session->stopped, 1);
    EXPECT_EQ(driver->stopped, 0);
    session->stop_error.reset();
    ASSERT_EQ(RunAction(camera, core::ComponentAction::kRecover).outcome, core::ActionOutcome::kSucceeded);
    EXPECT_EQ(session->released, 1);
    EXPECT_TRUE(camera.RetireProcess().ok());
  }
}

TEST(CameraComponentAdapter, CalibrationReadinessFailurePreservesBoundedStarterOutput) {
  CameraComponentAdapter camera{camera_settings(IsaacRow(), kNamespace), {},
                                std::make_shared<FakeLink>(), []() -> std::unique_ptr<IComponentProcess> {
    core::ExternalText tail;
    tail.text = "address already in use";
    tail.cut = true;
    throw ContainerStarterError("starter_docker_failed", "before readiness", tail);
  }};
  ASSERT_EQ(RunAction(camera, core::ComponentAction::kPrepare).outcome, core::ActionOutcome::kSucceeded);
  ASSERT_EQ(RunAction(camera, core::ComponentAction::kEnable).outcome, core::ActionOutcome::kSucceeded);
  const auto failed = RunAction(camera, core::ComponentAction::kStartHandEyeCalibration);
  ASSERT_TRUE(failed.error);
  EXPECT_EQ(failed.error->vendor_code, "starter_docker_failed");
  ASSERT_TRUE(failed.error->external_text);
  EXPECT_EQ(failed.error->external_text->text, "address already in use");
  EXPECT_TRUE(failed.error->external_text->cut);
  EXPECT_EQ(camera.State(1).lifecycle, core::ComponentLifecycle::kEnabled);
}

TEST(CameraComponentAdapter, CalibrationStarterRefusalLeavesTheCameraEnabled) {
  CameraComponentAdapter camera{camera_settings(IsaacRow(), kNamespace), {},
                                std::make_shared<FakeLink>(), []() -> std::unique_ptr<IComponentProcess> {
    throw ContainerStarterError("starter_image_absent", "calibration image");
  }};
  ASSERT_EQ(RunAction(camera, core::ComponentAction::kPrepare).outcome, core::ActionOutcome::kSucceeded);
  ASSERT_EQ(RunAction(camera, core::ComponentAction::kEnable).outcome, core::ActionOutcome::kSucceeded);
  const auto result = RunAction(camera, core::ComponentAction::kStartHandEyeCalibration);
  EXPECT_EQ(result.outcome, core::ActionOutcome::kFailed);
  ASSERT_TRUE(result.error);
  EXPECT_EQ(result.error->code, "component_process_start_failed");
  EXPECT_EQ(result.error->vendor_code, "starter_image_absent");
  EXPECT_EQ(camera.State(0).lifecycle, core::ComponentLifecycle::kEnabled);
}

TEST(CameraComponentAdapter, RefusesALaneMismatch) {
  EXPECT_THROW((CameraComponentAdapter{camera_settings(RealRow(), kNamespace), {},
                                       std::make_shared<FakeLink>()}),
               std::invalid_argument);
  EXPECT_THROW((CameraComponentAdapter{camera_settings(MockRow(), kNamespace), {},
                                       std::make_shared<FakeLink>()}),
               std::invalid_argument);
}

TEST(CameraComponentAdapter, DroppingTheAdapterReleasesItsDriver) {
  auto log = std::make_shared<StarterLog>();
  {
    CameraComponentAdapter adapter{camera_settings(RealRow(), kNamespace), FakeStarter(log),
                                   std::make_shared<FakeLink>()};
    ASSERT_EQ(RunAction(adapter, core::ComponentAction::kPrepare).outcome,
              core::ActionOutcome::kSucceeded);
  }
  // The starter's container process stops when it is destroyed unstopped
  // (IComponentProcess); the fake records the release.
  EXPECT_EQ(log->released, 1);
}

}  // namespace
}  // namespace manyforge::roboplan_backend
