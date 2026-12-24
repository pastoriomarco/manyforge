#include "host_io_signal_runtime.hpp"
#include "bound_io_changed_outside.hpp"
#include "fake_host_error_history.hpp"
#include "io_provider_lifecycle_product.hpp"
#include "host_rule_capacities.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <condition_variable>
#include <future>
#include <gtest/gtest.h>
#include <limits>
#include <manyforge_core/execution_event_change_signal.hpp>
#include <manyforge_core/io_condition_evaluator.hpp>
#include <manyforge_core/io_signal_descriptor.hpp>
#include <manyforge_core/io_signal_subsystem.hpp>
#include <manyforge_core/runtime_participant_binding.hpp>
#include <manyforge_core/time/fake_clock.hpp>
#include <manyforge_core/time/manual_scheduler.hpp>
#include <manyforge_roboplan/execution_host_support.hpp>
#include <manyforge_ros2_control_execution/ros2_transport_resources.hpp>
#include <rclcpp/executors/single_threaded_executor.hpp>
#include <set>
#include <std_msgs/msg/bool.hpp>
#include <stdexcept>
#include <thread>

namespace manyforge::roboplan_backend::host_detail {
namespace {
const core::InterruptSourceId kSource("mock.inputs");
constexpr core::Duration kDelay = 250'000'000;

// Gates only a named test thread's next clock read. This makes the real
// echo-delivery interleaving deterministic without a production test hook.
class GatedClock final : public core::IClock {
public:
  core::TimePoint now() const override {
    {
      std::unique_lock lock(mutex_);
      if (armed_ && std::this_thread::get_id() == selected_thread_ &&
          skipped_reads_-- == 0U) {
        armed_ = false;
        entered_ = true;
        condition_.notify_all();
        condition_.wait(lock, [&] { return released_; });
      }
    }
    return clock_.now();
  }
  void set(core::TimePoint value) { clock_.set(value); }
  // Gates the read after `skipped_reads` further reads on this thread.
  void GateNextReadOnThisThread(std::size_t skipped_reads = 0U) {
    std::lock_guard lock(mutex_);
    selected_thread_ = std::this_thread::get_id();
    skipped_reads_ = skipped_reads;
    armed_ = true;
    entered_ = false;
    released_ = false;
  }
  bool WaitUntilGated() {
    std::unique_lock lock(mutex_);
    return condition_.wait_for(lock, std::chrono::seconds(2), [&] { return entered_; });
  }
  void Release() {
    std::lock_guard lock(mutex_);
    released_ = true;
    condition_.notify_all();
  }
private:
  core::FakeClock clock_;
  mutable std::mutex mutex_;
  mutable std::condition_variable condition_;
  mutable std::thread::id selected_thread_;
  mutable std::size_t skipped_reads_{};
  mutable bool armed_{};
  mutable bool entered_{};
  mutable bool released_{};
};

core::IoSignalId signal() {
  return {core::ControllableComponentId("io"), "ready"};
}
core::IoSignalDescriptorDTO descriptor() {
  return {signal(),
          kSource,
          core::IoSignalValueType::kBoolean,
          core::IoSignalDirection::kInput,
          core::IoSignalUpdateMode::kChangeOnly,
          core::IoTransitionCapability::kSampledOnly,
          {core::IoFreshnessMode::kProviderValidity, std::nullopt},
          {},
          core::IoSignalLivenessMode::kInProcess};
}

TEST(HostBoundChangedOutsideTest, ReadsEligibleAndRefusesIneligibleOutputs) {
  core::FakeClock clock;
  auto output = descriptor();
  output.signal_id.name = "clamp";
  output.direction = core::IoSignalDirection::kOutput;
  output.output_resource = core::ResourceId("output.clamp");
  output.liveness.reset();
  output.readback = true;
  auto no_readback = output;
  no_readback.signal_id.name = "no_readback";
  no_readback.output_resource = core::ResourceId("output.no_readback");
  no_readback.readback = false;
  auto owned = output;
  owned.signal_id.name = "owned";
  owned.output_resource = core::ResourceId("output.owned");
  owned.controller_owned = true;
  auto made = core::IoSignalSubsystem::Create(
      {7U, {output, no_readback, owned}}, {3U, 4U, 4U, 8U, 512U}, clock);
  ASSERT_TRUE(made.ok()) << made.error().code;
  auto &service = *made.value();
  const auto base = service.ReadSignal(output.signal_id);
  ASSERT_TRUE(base.ok()) << base.error().code;
  const auto derived = ReadBoundChangedOutside(service, base.value(), 7U);
  ASSERT_TRUE(derived.ok()) << derived.error().code;
  ASSERT_TRUE(derived.value().latest_sample);
  EXPECT_EQ(derived.value().latest_sample->publication.value, std::optional(false));
  for (const auto &id : {no_readback.signal_id, owned.signal_id}) {
    const auto ineligible = service.ReadSignal(id);
    ASSERT_TRUE(ineligible.ok()) << ineligible.error().code;
    const auto result = ReadBoundChangedOutside(service, ineligible.value(), 7U);
    ASSERT_FALSE(result.ok());
    EXPECT_EQ(result.error().code, "invalid_request");
    EXPECT_TRUE(core::HasReason(result.error(),
                              core::ErrorReason::io_signal_changed_outside_unavailable));
  }
  const auto stale = ReadBoundChangedOutside(service, base.value(), 8U);
  ASSERT_FALSE(stale.ok());
  EXPECT_EQ(stale.error().code, "io_signal_catalog_stale");
}
core::IoLevelWatchRequestDTO watch(std::string node, bool expected = true,
                                   std::uint64_t run = 107U) {
  return {{core::ProgramRunNumber(run),
           {core::ProgramNodeInstanceId(std::move(node)), core::NodeAttemptNumber(1U)}},
          signal(),
          expected};
}
class HostIoSignalRuntimeTest : public ::testing::Test {
protected:
  void Build(bool initial = false, std::string occurrence = "installation.1",
             std::shared_ptr<core::IScheduler> runtime_scheduler = {},
             bool with_echo = false,
             std::shared_ptr<ros2_control_execution::Ros2TransportResources>
                 mixed_owner = {}) {
    initialized_simulation_runs.clear();
    deployment::IoSignalProviderConfiguration provider_config;
    provider_config.profile = "mock";
    provider_config.initial_value = initial;
    provider_config.ingress_depth = 64U;
    deployment::RetainedIoSignalConfiguration row{
        core::RuntimeUnitId("runtime.io"), core::CommandTargetId("inputs"),
        core::ResourceRoleId("ready"), descriptor(),
        std::move(provider_config)};
    // Further Mock inputs of the same source and driver.
    std::vector<deployment::RetainedIoSignalConfiguration> rows{row};
    std::vector<std::string> extra_names;
    for (const auto &name : extra_mock_signals) {
      auto extra = row;
      extra.resource_role_id = core::ResourceRoleId(name);
      extra.descriptor.signal_id.name = name;
      rows.push_back(std::move(extra));
      extra_names.push_back(name);
    }
    driver = MakeDriver(row, std::move(occurrence), bool(mixed_owner),
                        "io.provider", extra_names);
    std::map<core::InterruptSourceId, HostIoSignalRuntime::SourceInput> sources;
    sources.emplace(
        kSource,
        HostIoSignalRuntime::SourceInput{
            rows, {}, driver->runtime_unit_epoch(), std::nullopt, driver});
    for (const auto &[source, input] : extra_sources)
      sources.emplace(source, input);
    if (mixed_owner) {
      auto ros_descriptor = descriptor();
      ros_descriptor.signal_id.name = "ros";
      ros_descriptor.source_id = core::InterruptSourceId("ros.inputs");
      ros_descriptor.liveness = core::IoSignalLivenessMode::kChangeOnly;
      deployment::IoSignalProviderConfiguration ros_provider;
      ros_provider.profile = "ros_bool";
      ros_provider.topic = "/test/mixed_recovery_input";
      ros_provider.ingress_depth = 8U;
      deployment::RetainedIoSignalConfiguration ros_row{
          row.runtime_unit_id, row.command_target_id,
          core::ResourceRoleId("ros"), ros_descriptor, std::move(ros_provider)};
      sources.emplace(
          ros_descriptor.source_id,
          HostIoSignalRuntime::SourceInput{{ros_row},
                                           mixed_owner->node(),
                                           driver->runtime_unit_epoch(),
                                           std::nullopt,
                                           driver});
    }
    runtime = HostIoSignalRuntime::Create(
        1, std::move(sources), clock,
        runtime_scheduler ? std::move(runtime_scheduler) : scheduler, 0U, {}, {}, signal_recorder);
    if (with_echo) {
      auto made = MockBooleanOutputProvider::Create(
          *clock, {core::ResourceId("output.valve"),
                   "valve",
                   {{{core::ControllableComponentId("io"), "valve"},
                     driver->occurrence(),
                     1U,
                     driver}},
                   core::ActiveBundlePublicationGeneration(1U)});
      if (!made.ok())
        throw std::runtime_error(made.error().code);
      echo_output =
          std::shared_ptr<MockBooleanOutputProvider>(std::move(made.value()));
      runtime->AddMockEcho(echo_output, signal(), kDelay);
    }
    for (const auto &[actual, inputs] : runtime->driver_input_installations()) {
      auto delivery = actual->AcquireDelivery();
      const auto installed = actual->InstallResourcesLocked(
          delivery, inputs, {}, runtime->cancellation_hook(actual), {}, {}, mixed_owner);
      if (!installed.ok())
        throw std::runtime_error(installed.error().code);
    }
    runtime->Start();
    // Creation/Start are not lifecycle activation. These tests exercise the
    // actual driver and acquire the first value at Enable.
    const auto before_enable = Observe();
    if (before_enable.availability != core::IoSignalAvailability::kMissing ||
        before_enable.latest_sample)
      throw std::runtime_error(
          "unenabled fixture must have no reported sample");
    Step(core::ComponentAction::kPrepare);
    Step(core::ComponentAction::kEnable);
    if (echo_output &&
        !echo_output->Resume(driver->occurrence(), 2U, driver).ok())
      throw std::runtime_error("echo output did not enable");
    const auto drained = runtime->DrainPending();
    if (!drained.ok())
      throw std::runtime_error(drained.error().code);
    scheduler->advance_to(clock->now(), core::SchedulerPriority::RuntimeSafety);
    const auto enabled = Observe();
    if (enabled.availability != core::IoSignalAvailability::kFresh ||
        !enabled.latest_sample ||
        enabled.latest_sample->publication.value != initial ||
        enabled.latest_sample->publication.source_sequence != 1U)
      throw std::runtime_error(
          "actual Mock Enable did not publish its initial sample");
  }
  void TearDown() override {
    if (runtime)
      runtime->Shutdown();
    if (driver)
      driver->Shutdown();
  }
  SetOutputResult Write(bool value) {
    return echo_output->WriteOutput({core::ControllableComponentId("io"), "valve"}, value);
  }
  std::shared_ptr<IoProviderDriverRecord>
  MakeDriver(const deployment::RetainedIoSignalConfiguration &row,
             std::string epoch, bool mixed = false,
             std::string provider_id = "io.provider",
             std::vector<std::string> extra_names = {}) {
    const core::ContentDigest digest("sha256:" + std::string(64U, 'a'));
    const core::ProviderManifestId id{std::string(kIoProviderManifestId)};
    const core::ProviderManifestDTO manifest{
        id,
        core::ProviderManifestRevision(digest.value()),
        {},
        {},
        std::nullopt};
    const core::ControlDomainId domain("io.domain");
    const core::ControlDomainRevision revision(digest.value());
    const core::ProviderInstanceId instance(std::move(provider_id));
    const core::RuntimeEpoch runtime_epoch(std::move(epoch));
    auto names = mixed ? std::vector<std::string>{row.descriptor.signal_id.name,
                                                  "ros"}
                       : std::vector<std::string>{row.descriptor.signal_id.name};
    names.insert(names.end(), extra_names.begin(), extra_names.end());
    std::sort(names.begin(), names.end());
    core::ResolvedLifecycleControlDomainScopeDTO scope{
        domain, revision,
        core::ResolvedProviderDomainScopeDTO{
            {row.descriptor.signal_id.controllable_component_id,
             row.runtime_unit_id, instance, id,
             manifest.provider_manifest_revision, digest, digest,
             std::move(names),
             30'000'000'000LL},
            runtime_epoch,
            {}}};
    core::ResolvedLifecycleProviderOccurrenceDTO actual{
        domain,
        revision,
        instance,
        id,
        manifest.provider_manifest_revision,
        row.runtime_unit_id,
        runtime_epoch,
        digest};
    auto made = IoProviderDriverRecord::Create(scope, actual, manifest, clock);
    if (!made.ok())
      throw std::runtime_error(made.error().code);
    return std::move(made.value());
  }
  // Runs one lifecycle action on the I/O provider component's adapter, as
  // the host's component runtime does.
  void Step(core::ComponentAction action) {
    const auto result = driver->Run(action, {});
    if (result.outcome != core::ActionOutcome::kSucceeded)
      throw std::runtime_error(result.error ? result.error->code
                                            : "fixture lifecycle failed");
  }
  void Advance(core::TimePoint now) {
    clock->set(now);
    scheduler->advance_to(now, core::SchedulerPriority::RuntimeSafety);
  }
  // A timed change is handed over at its deadline, like a device sample, and
  // recorded by the I/O lane's next step: its drain, queued by the hand-over.
  void AdvanceAndRecord(core::TimePoint now) {
    Advance(now);
    scheduler->advance_to(now, core::SchedulerPriority::RuntimeSafety);
  }
  core::IoSignalObservationDTO Observe() {
    return runtime->ReadSignal(signal()).value();
  }
  core::Result<MockIoInputSetResult> Set(bool value) {
    return runtime->SetMockInput(signal(), *Observe().installed_incarnation,
                                 value);
  }
  core::ProgramNodeMockSimulationRequestDTO
  Simulation(std::string node = "node", std::uint64_t index = 1U,
             core::NodeAttemptNumber attempt = core::NodeAttemptNumber(1U),
             bool start = false,
             std::optional<core::ProgramMockSimulationChangeDTO> change =
                 core::ProgramMockSimulationChangeDTO{250U, true},
             std::uint64_t run = 107U) {
    return {{core::ProgramBindingId("binding"),
             core::CellAdmissionClaimGeneration(1U),
             core::ProgramRunNumber(run),
             {core::ProgramNodeInstanceId(std::move(node)), attempt},
             index},
            {{{core::ControllableComponentId("inputs"), "ready"},
              start, change}}};
  }
  core::Result<void>
  SetRunPaused(const core::ProgramNodeMockSimulationScopeDTO &scope,
               std::uint64_t revision, bool paused,
               std::vector<core::ProgramNodeInstanceId> held = {}) {
    return runtime->SetProgramRunMockSimulationPaused(
        {{scope.program_binding_id, scope.claim_generation,
          scope.program_run_id},
         revision,
         paused,
         std::move(held)});
  }
  core::Result<void> InitializeSimulationRun(
      const core::ProgramNodeMockSimulationScopeDTO &scope) {
    const auto key = scope.program_run_id.value();
    if (initialized_simulation_runs.contains(key))
      return core::Result<void>::Ok();
    const auto initialized = SetRunPaused(scope, 1U, false);
    if (initialized.ok())
      initialized_simulation_runs.insert(key);
    return initialized;
  }
  std::set<std::uint64_t> initialized_simulation_runs;
  core::Result<core::ProgramNodeMockSimulationAcknowledgementDTO>
  StartSimulation(const core::ProgramNodeMockSimulationRequestDTO &request,
                  std::size_t maximum_nodes = core::kMaxProgramTreeNodes,
                  bool initialize_clock = true) {
    if (initialize_clock) {
      const auto initialized = InitializeSimulationRun(request.scope);
      if (!initialized.ok())
        return core::Result<core::ProgramNodeMockSimulationAcknowledgementDTO>::
            Err(initialized.error());
    }
    const auto observed = Observe();
    const auto digest =
        core::ComputeIoSignalDescriptorDigest(observed.descriptor);
    if (!digest.ok())
      throw std::runtime_error(digest.error().code);
    std::vector<core::ResolvedProgramMockSimulationSignalDTO> proof;
    for (std::size_t index = 0U; index < request.signals.size(); ++index)
      proof.push_back({signal(), digest.value(),
                       observed.cursor.catalog_generation,
                       observed.installed_incarnation});
    // Plain service unit fixture: proof comes from actual installed catalog
    // observations. Kernel captured-Run authority is tested at its own
    // boundary.
    return runtime->StartProgramNodeMockSimulation(request, proof,
                                                   maximum_nodes);
  }
  core::IoRuleArmRequestDTO Rule(core::MotionInterruptActivationMode mode,
                                 bool search = false) {
    core::IoConditionDefinitionDTO definition;
    definition.inputs.push_back(
        {signal(), core::IoConditionValueKind::kBoolean});
    definition.nodes.emplace_back(
        core::IoConditionCompareDTO{core::IoConditionComparison::kEqual,
                                    core::IoConditionInputReferenceDTO{0},
                                    core::IoConditionValueDTO{true}});
    auto checked =
        core::CheckIoCondition(std::move(definition), {1, 1, 1, 1, 128, 128});
    if (!checked.ok())
      throw std::runtime_error("fixture condition invalid");
    core::IoRuleArmRequestDTO request{
        core::InterruptPolicyId("rule"),
        core::IoActivationRuleScopeDTO{core::RetainedBundleId("bundle"),
                                       core::GraphRevision("graph")},
        std::make_shared<const core::CheckedIoCondition>(
            std::move(checked.value())),
        mode,
        {kSource},
        {}};
    if (search) {
      request.scope = core::IoOperationRuleScopeDTO{
          core::OperationNumber(1001U),
          core::OperationRevision(1U),
          core::OperationParticipantId{core::OperationNumber(902U), 1U},
          core::ControllableComponentId("io"),
          core::CommandTargetId("inputs"),
          core::ControllerGoalId{core::OperationNumber(901U), 1U, 1U},
          1U,
          core::ContentDigest(std::string(64U, 'a')),
          core::MotionInterruptScopeId("search")};
      request.search_expectation =
          core::IoBooleanLevelExpectationDTO{signal(), true};
    }
    return request;
  }
  std::shared_ptr<GatedClock> clock = std::make_shared<GatedClock>();
  std::shared_ptr<core::ManualScheduler> scheduler =
      std::make_shared<core::ManualScheduler>();
  std::shared_ptr<HostIoSignalRuntime> runtime;
  std::shared_ptr<IoProviderDriverRecord> driver;
  std::shared_ptr<MockBooleanOutputProvider> echo_output;
  // Read by Build: further Mock inputs on the fixture's driver, and further
  // sources with their own drivers.
  std::shared_ptr<ros2_control_execution::SignalRecorder> signal_recorder;
  std::vector<std::string> extra_mock_signals;
  std::vector<std::pair<core::InterruptSourceId, HostIoSignalRuntime::SourceInput>>
      extra_sources;
};

deployment::RetainedIoSignalConfiguration GpioReadBackRow(const core::IoSignalId &lamp) {
  core::IoSignalDescriptorDTO descriptor{lamp,
                                          core::InterruptSourceId("source.lamp"),
                                          core::IoSignalValueType::kBoolean,
                                          core::IoSignalDirection::kOutput,
                                          core::IoSignalUpdateMode::kChangeOnly,
                                          core::IoTransitionCapability::kSampledOnly,
                                          {core::IoFreshnessMode::kProviderValidity, std::nullopt},
                                          {},
                                          std::nullopt};
  descriptor.output_resource = core::ResourceId("output.lamp");
  descriptor.readback = true;
  deployment::IoSignalProviderConfiguration provider;
  provider.profile = "ros2_control_gpio";
  provider.topic = "/io_device/commands";
  provider.group = "digital_outputs";
  provider.interface_name = "lamp";
  provider.state =
      deployment::IoGpioOutputState{"/io_device/states", "digital_outputs", "lamp", 50.0};
  return deployment::RetainedIoSignalConfiguration{
      core::RuntimeUnitId("runtime.io"), core::CommandTargetId("outputs"),
      core::ResourceRoleId("lamp"), std::move(descriptor), std::move(provider)};
}

// OD-497 (32) B7: a `ros2_control_gpio` output linked to its state interface
// is an in-process source; the read-back its device publishes through the
// adapter update sink is that output's sample.
TEST(HostIoSignalRuntimeGpioReadBackTest, GpioOutputWithStateInstallsAndPublishesItsReadBack) {
  auto clock = std::make_shared<core::FakeClock>();
  auto scheduler = std::make_shared<core::ManualScheduler>();
  const core::IoSignalId lamp{core::ControllableComponentId("io"), "lamp"};
  const auto row = GpioReadBackRow(lamp);
  auto runtime = HostIoSignalRuntime::Create(1, {}, clock, scheduler, 0U, {}, {row});
  ASSERT_NE(runtime, nullptr);
  runtime->Start();
  runtime->PublishAdapterUpdates("io",
                                 {{lamp, core::IoSampleValidity::kValid, true, std::nullopt,
                                   core::IoSignalSampleSource::kDevice}},
                                 clock->now());
  ASSERT_TRUE(runtime->DrainPending().ok());
  const auto observed = runtime->service()->ReadSignal(lamp);
  ASSERT_TRUE(observed.ok()) << observed.error().code;
  const auto sample = core::ToSignalSample(observed.value());
  EXPECT_EQ(sample.value, (std::optional<std::variant<bool, double>>(true)));
  EXPECT_EQ(sample.source, core::IoSignalSampleSource::kDevice);
  runtime->Shutdown();
}

// A sample the subsystem refuses blocks the queue behind it: History gets the
// condition with the refusal, and its end; every drain meanwhile is a repeat of
// the same condition, not another one.
TEST(HostIoSignalRuntimeConditionTest, ABlockedIngressIsOneConditionUntilItDrains) {
  using Kind = HostErrorReport::Kind;
  testing_support::ScopedHostErrorHistory history;
  auto clock = std::make_shared<core::FakeClock>();
  auto scheduler = std::make_shared<core::ManualScheduler>();
  const core::IoSignalId lamp{core::ControllableComponentId("io"), "lamp"};
  auto runtime = HostIoSignalRuntime::Create(1, {}, clock, scheduler, 0U, {},
                                             {GpioReadBackRow(lamp)});
  ASSERT_NE(runtime, nullptr);
  runtime->Start();
  const auto publish = [&] {
    runtime->PublishAdapterUpdates("io",
                                   {{lamp, core::IoSampleValidity::kValid, true, std::nullopt,
                                     core::IoSignalSampleSource::kDevice}},
                                   clock->now());
  };
  const auto drain = [&] { scheduler->advance_to(100, core::SchedulerPriority::RuntimeSafety); };
  drain();
  EXPECT_TRUE(history->reports().empty());
  clock->set(10);
  publish();
  clock->set(0);  // received later than the subsystem's now: refused at the drain
  drain();
  publish();
  drain();
  auto reports = history->reports();
  ASSERT_EQ(reports.size(), 2U);
  for (const auto &report : reports) {
    EXPECT_EQ(report.kind, Kind::kRaised);
    EXPECT_TRUE(report.key.starts_with("io_ingress#"));
    EXPECT_EQ(report.key, reports.front().key);
    EXPECT_EQ(report.error.code, "io_ingress_blocked");
    ASSERT_TRUE(report.source.has_value());
    ASSERT_NE(report.error.cause, nullptr);
    EXPECT_EQ(report.error.cause->code, report.source->code);
  }
  clock->set(10);
  publish();
  drain();
  publish();
  drain();
  EXPECT_EQ(history->count(Kind::kRaised), 2U);
  EXPECT_EQ(history->count(Kind::kCleared), 1U);
  runtime->Shutdown();
  EXPECT_EQ(history->count(Kind::kCleared), 1U);
}

// A replaced runtime's conditions are its own: its end does not clear what its
// successor raised, and after its end it raises nothing.
TEST(HostIoSignalRuntimeConditionTest, AReplacedRuntimeEndsOnlyItsOwnCondition) {
  using Kind = HostErrorReport::Kind;
  testing_support::ScopedHostErrorHistory history;
  auto clock = std::make_shared<core::FakeClock>();
  auto scheduler = std::make_shared<core::ManualScheduler>();
  const core::IoSignalId lamp{core::ControllableComponentId("io"), "lamp"};
  const auto blocked = [&](const std::uint64_t generation) {
    auto runtime = HostIoSignalRuntime::Create(generation, {}, clock, scheduler, 0U, {},
                                               {GpioReadBackRow(lamp)});
    runtime->Start();
    clock->set(10);
    runtime->PublishAdapterUpdates("io",
                                   {{lamp, core::IoSampleValidity::kValid, true, std::nullopt,
                                     core::IoSignalSampleSource::kDevice}},
                                   clock->now());
    clock->set(0);
    scheduler->advance_to(100, core::SchedulerPriority::RuntimeSafety);
    return runtime;
  };
  const auto predecessor = blocked(1);
  const auto successor = blocked(2);
  ASSERT_EQ(history->count(Kind::kRaised), 2U);
  const auto raised = history->reports();
  EXPECT_NE(raised[0].key, raised[1].key);
  predecessor->Shutdown();
  auto reports = history->reports();
  ASSERT_EQ(reports.size(), 3U);
  EXPECT_EQ(reports.back().kind, Kind::kCleared);
  EXPECT_EQ(reports.back().key, raised[0].key);
  successor->Shutdown();
  reports = history->reports();
  ASSERT_EQ(reports.size(), 4U);
  EXPECT_EQ(reports.back().key, raised[1].key);
}

TEST(HostCondition, ARaiseAfterTheOwnersEndIsDropped) {
  testing_support::ScopedHostErrorHistory history;
  HostCondition condition("io_rules");
  condition.Clear();  // Nothing raised: no report.
  EXPECT_TRUE(history->reports().empty());
  condition.Raise(core::MakeError("internal_error"));
  condition.End();
  condition.Raise(core::MakeError("internal_error"));
  condition.End();
  EXPECT_EQ(history->count(HostErrorReport::Kind::kRaised), 1U);
  EXPECT_EQ(history->count(HostErrorReport::Kind::kCleared), 1U);
}

TEST_F(HostIoSignalRuntimeTest, ManualInputsReserveOneChangePerSignalPerIngressSlot) {
  signal_recorder = std::make_shared<ros2_control_execution::SignalRecorder>();
  const auto fixed_bytes = signal_recorder->RingBytes();
  extra_mock_signals = {"second"};
  Build();
  EXPECT_EQ(signal_recorder->RingBytes() - fixed_bytes, 2U * 64U * 4U * sizeof(std::uint64_t));
}

TEST_F(HostIoSignalRuntimeTest, MockOutputEchoIsDelayedAndNewerWriteReplacesIt) {
  Build(false, "installation.1", {}, true);
  ASSERT_EQ(Write(true).outcome, core::ActionOutcome::kSucceeded);
  clock->set(100'000'000);
  ASSERT_EQ(Write(false).outcome, core::ActionOutcome::kSucceeded);
  clock->set(kDelay);
  scheduler->advance_to(clock->now(), core::SchedulerPriority::Monitoring);
  EXPECT_EQ(Observe().latest_sample->publication.value, false);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 1U);
  clock->set(100'000'000 + kDelay);
  scheduler->advance_to(clock->now(), core::SchedulerPriority::Monitoring);
  Advance(clock->now()); // the I/O lane records the handed-over echo
  EXPECT_EQ(Observe().latest_sample->publication.value, false);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 2U);
}

TEST_F(HostIoSignalRuntimeTest, MockOutputEchoStopsWithItsRuntime) {
  Build(false, "installation.1", {}, true);
  ASSERT_EQ(Write(true).outcome, core::ActionOutcome::kSucceeded);
  runtime->Shutdown();
  clock->set(kDelay);
  scheduler->advance_to(clock->now(), core::SchedulerPriority::Monitoring);
  Advance(clock->now());
  EXPECT_EQ(Observe().latest_sample->publication.value, false);
}

TEST_F(HostIoSignalRuntimeTest,
       MockOutputEchoCannotPublishAfterANewerWriteIsAccepted) {
  using namespace std::chrono_literals;
  Build(false, "installation.1", {}, true);
  ASSERT_EQ(Write(true).outcome, core::ActionOutcome::kSucceeded);
  clock->set(kDelay);
  auto first_delivery = std::async(std::launch::async, [&] {
    clock->GateNextReadOnThisThread();
    scheduler->advance_to(kDelay, core::SchedulerPriority::Monitoring);
  });
  const bool gated = clock->WaitUntilGated();
  if (!gated) {
    clock->Release();
    first_delivery.wait();
    FAIL() << "echo did not reach the gated publication";
  }

  std::promise<void> writer_started;
  auto started = writer_started.get_future();
  auto newer_write = std::async(std::launch::async, [&] {
    writer_started.set_value();
    return Write(false);
  });
  started.wait();
  const auto during_echo = newer_write.wait_for(100ms);
  clock->Release();
  ASSERT_EQ(first_delivery.wait_for(2s), std::future_status::ready);
  first_delivery.get();
  ASSERT_EQ(newer_write.wait_for(2s), std::future_status::ready);
  const auto accepted = newer_write.get();
  EXPECT_EQ(during_echo, std::future_status::timeout);
  EXPECT_EQ(accepted.outcome, core::ActionOutcome::kSucceeded);
  Advance(clock->now()); // the I/O lane records the handed-over echo
  EXPECT_EQ(Observe().latest_sample->publication.value, true);

  // A manual input write after that actual echo remains the latest change.
  ASSERT_TRUE(Set(false).ok());
  EXPECT_EQ(Observe().latest_sample->publication.value, false);
  clock->set(2 * kDelay);
  scheduler->advance_to(clock->now(), core::SchedulerPriority::Monitoring);
  Advance(clock->now());
  EXPECT_EQ(Observe().latest_sample->publication.value, false);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 4U);
}

TEST_F(HostIoSignalRuntimeTest, DeliveryLockOrderUsesProviderThenExactRecord) {
  deployment::IoSignalProviderConfiguration config;
  config.profile = "mock";
  config.initial_value = false;
  config.ingress_depth = 64U;
  deployment::RetainedIoSignalConfiguration row{
      core::RuntimeUnitId("runtime.io"), core::CommandTargetId("inputs"),
      core::ResourceRoleId("ready"), descriptor(), std::move(config)};
  const auto a = MakeDriver(row, "a", false, "provider.a");
  const auto b = MakeDriver(row, "b", false, "provider.b");
  const auto another_a = MakeDriver(row, "c", false, "provider.a");
  EXPECT_TRUE(DeliveryLockOrder(a, b));
  EXPECT_FALSE(DeliveryLockOrder(b, a));
  EXPECT_FALSE(DeliveryLockOrder(a, a));
  EXPECT_EQ(DeliveryLockOrder(a, another_a),
            std::less<const IoProviderDriverRecord *>{}(a.get(), another_a.get()));
  EXPECT_NE(DeliveryLockOrder(a, another_a), DeliveryLockOrder(another_a, a));
}

TEST_F(HostIoSignalRuntimeTest,
       RunningRuleEvidenceCallbackPinsRetiredRuntimeUntilReturn) {
  Build();
  std::promise<void> entered;
  auto entered_future = entered.get_future();
  std::promise<void> release;
  auto release_future = release.get_future().share();
  runtime->SetRuleEvidenceProcessor([&] {
    entered.set_value();
    release_future.wait();
    return core::Result<bool>::Ok(false);
  });
  runtime->RequestRuleEvidenceProcessing();
  std::weak_ptr<HostIoSignalRuntime> weak = runtime;
  std::jthread worker([&] {
    scheduler->advance_to(clock->now(), core::SchedulerPriority::RuntimeSafety);
  });
  const auto ready = entered_future.wait_for(std::chrono::seconds(5));
  EXPECT_EQ(ready, std::future_status::ready);
  runtime.reset();
  if (ready == std::future_status::ready) {
    EXPECT_FALSE(weak.expired());
  }
  release.set_value();
  worker.join();
  EXPECT_TRUE(weak.expired());
}

TEST_F(HostIoSignalRuntimeTest,
       ActualDriverAcquisitionAndDisableDrainWakeProcessorOutsideDeliveryLock) {
  Build();
  std::vector<core::IoSignalAvailability> availability;
  std::vector<std::optional<bool>> values;
  runtime->SetRuleEvidenceProcessor([&] {
    // This is the same actual record barrier held during source delivery.
    // A scheduled processor must run after that barrier and ingress drain.
    auto delivery = driver->AcquireDelivery();
    const auto observed = Observe();
    availability.push_back(observed.availability);
    values.push_back(observed.latest_sample
                         ? observed.latest_sample->publication.value
                         : std::nullopt);
    return core::Result<bool>::Ok(true);
  });
  const auto changed = Set(true);
  ASSERT_TRUE(changed.ok()) << changed.error().code;
  EXPECT_TRUE(availability.empty()); // processor never runs inline in ingress
  Advance(clock->now());
  ASSERT_EQ(availability.size(), 1U);
  EXPECT_EQ(availability.back(), core::IoSignalAvailability::kFresh);
  EXPECT_EQ(values.back(), std::optional<bool>(true));
  Step(core::ComponentAction::kDisable);
  ASSERT_TRUE(runtime->DrainPending().ok());
  Advance(clock->now());
  ASSERT_EQ(availability.size(), 2U);
  EXPECT_EQ(availability.back(), core::IoSignalAvailability::kUnavailable);
  runtime->DetachRuleEvidenceProcessor();
}

TEST_F(HostIoSignalRuntimeTest, AdapterInputAcknowledgesSimulationWithoutPublishingASample) {
  auto adapter_input = descriptor();
  adapter_input.source_id = core::InterruptSourceId("io.ready");
  adapter_input.update_mode = core::IoSignalUpdateMode::kSampled;
  adapter_input.freshness = {core::IoFreshnessMode::kSampleAge, 100'000'000};
  adapter_input.liveness = core::IoSignalLivenessMode::kPeriodic;
  deployment::IoSignalProviderConfiguration provider;
  provider.profile = deployment::kComponentAdapterIoProfile;
  provider.ingress_depth = 8U;
  deployment::RetainedIoSignalConfiguration row{
      core::RuntimeUnitId("runtime.io"), core::CommandTargetId("inputs"),
      core::ResourceRoleId("ready"), std::move(adapter_input), std::move(provider)};
  runtime = HostIoSignalRuntime::Create(1U, {}, clock, scheduler, 0U, {}, {row});
  runtime->Start();
  const auto request = Simulation();
  const auto started = StartSimulation(request);
  ASSERT_TRUE(started.ok()) << started.error().code;
  ASSERT_EQ(started.value().signals.size(), 1U);
  EXPECT_EQ(started.value().signals.front().disposition,
            core::ProgramMockSimulationSignalDisposition::kInactive);
  EXPECT_FALSE(Observe().latest_sample);
  EXPECT_TRUE(runtime->EndProgramNodeMockSimulation(request.scope, 1U).ok());
}

TEST_F(HostIoSignalRuntimeTest,
       RealPeriodicRosReceiptSchedulesExpiryAndWakesWithoutAnotherAcquisition) {
  constexpr core::Duration maximum_age = 1'000;
  constexpr core::TimePoint received_at = 42;
  clock->set(received_at);
  auto context = std::make_shared<rclcpp::Context>();
  context->init(0, nullptr);
  rclcpp::NodeOptions options;
  options.context(context);
  options.use_global_arguments(false);
  auto node = std::make_shared<rclcpp::Node>("runtime_periodic_input", options);
  auto publisher = node->create_publisher<std_msgs::msg::Bool>(
      "/test/runtime_periodic_input", rclcpp::QoS(1));
  auto periodic = descriptor();
  periodic.update_mode = core::IoSignalUpdateMode::kSampled;
  periodic.freshness = {core::IoFreshnessMode::kSampleAge, maximum_age};
  periodic.liveness = core::IoSignalLivenessMode::kPeriodic;
  deployment::IoSignalProviderConfiguration periodic_config;
  periodic_config.profile = "ros_bool";
  periodic_config.topic = "/test/runtime_periodic_input";
  periodic_config.ingress_depth = 64U;
  deployment::RetainedIoSignalConfiguration row{
      core::RuntimeUnitId("runtime.io"), core::CommandTargetId("inputs"),
      core::ResourceRoleId("ready"), periodic, std::move(periodic_config)};
  driver = MakeDriver(row, "periodic.installation.1");
  runtime = HostIoSignalRuntime::Create(
      1U,
      {{kSource,
        HostIoSignalRuntime::SourceInput{
            {row}, node, driver->runtime_unit_epoch(), std::nullopt, driver}}},
      clock, scheduler);
  for (const auto &[actual, inputs] : runtime->driver_input_installations()) {
    auto delivery = actual->AcquireDelivery();
    ASSERT_TRUE(actual
                    ->InstallResourcesLocked(delivery, inputs, {},
                                             runtime->cancellation_hook(actual))
                    .ok());
  }
  runtime->Start();
  EXPECT_FALSE(Observe().latest_sample);
  const auto inactive = StartSimulation(Simulation());
  ASSERT_TRUE(inactive.ok()) << inactive.error().code;
  ASSERT_EQ(inactive.value().signals.size(), 1U);
  EXPECT_EQ(inactive.value().signals.front().disposition,
            core::ProgramMockSimulationSignalDisposition::kInactive);
  EXPECT_FALSE(Observe().latest_sample); // real ROS input is never fabricated
  Step(core::ComponentAction::kPrepare);
  Step(core::ComponentAction::kEnable);
  EXPECT_FALSE(
      Observe().latest_sample); // Enable does not fabricate a ROS value
  rclcpp::ExecutorOptions executor_options;
  executor_options.context = context;
  rclcpp::executors::SingleThreadedExecutor executor(executor_options);
  executor.add_node(node);
  const auto spin_until = [&](const auto &condition) {
    const auto limit =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!condition() && std::chrono::steady_clock::now() < limit) {
      executor.spin_once(std::chrono::milliseconds(5));
      const auto drained = runtime->DrainPending();
      if (!drained.ok())
        throw std::runtime_error(drained.error().code);
    }
    return condition();
  };
  ASSERT_TRUE(
      spin_until([&] { return publisher->get_subscription_count() == 1U; }));
  std_msgs::msg::Bool sample;
  sample.data = false; // The real rule baseline is inactive.
  publisher->publish(sample);
  ASSERT_TRUE(spin_until([&] { return Observe().latest_sample.has_value(); }));
  Advance(clock->now()); // consume the actual ingress drain wake
  const auto baseline = Observe();
  ASSERT_EQ(baseline.availability, core::IoSignalAvailability::kFresh);
  ASSERT_TRUE(baseline.latest_sample);
  EXPECT_EQ(baseline.latest_sample->received_at_ns, received_at);
  EXPECT_EQ(baseline.latest_sample->publication.value,
            std::optional<bool>(false));
  const auto armed = runtime->ArmRule(
      Rule(core::MotionInterruptActivationMode::kRequireInactiveAtArm));
  ASSERT_TRUE(armed.ok()) << armed.error().code;
  const auto expiry = runtime->NextRuleExpiry();
  ASSERT_TRUE(expiry.ok());
  ASSERT_TRUE(expiry.value());
  EXPECT_EQ(*expiry.value(), received_at + maximum_age + 1);
  unsigned calls{};
  std::vector<core::IoSignalAvailability> observed;
  runtime->SetRuleEvidenceProcessor([&] {
    // Evaluate the actual Core registration, then let the runtime query that
    // same service's NextRuleExpiry. No Kernel/installed-global grant is faked.
    const auto evaluated = runtime->EvaluateRules();
    if (!evaluated.ok())
      return core::Result<bool>::Err(evaluated.error());
    auto delivery = driver->AcquireDelivery();
    ++calls;
    observed.push_back(Observe().availability);
    return core::Result<bool>::Ok(true);
  });
  runtime->RequestRuleEvidenceProcessing();
  EXPECT_EQ(calls, 0U);
  Advance(received_at);
  ASSERT_EQ(calls, 1U);
  EXPECT_EQ(observed.back(), core::IoSignalAvailability::kFresh);
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::RuntimeSafety),
            1U);
  Advance(*expiry.value() - 1);
  EXPECT_EQ(calls, 1U);
  EXPECT_EQ(Observe().availability, core::IoSignalAvailability::kFresh);
  Advance(*expiry.value());
  ASSERT_EQ(calls, 2U);
  EXPECT_EQ(observed.back(), core::IoSignalAvailability::kStale);
  EXPECT_EQ(Observe().latest_sample, baseline.latest_sample);
  // The same expiry turns the published sample stale: one refresh at that
  // moment (no periodic re-read) raises the event-stream change signal, so
  // the stream sends the new `state`.
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::Monitoring), 1U);
  const auto generation = core::execution_event_change_signal().Generation();
  scheduler->advance_to(*expiry.value(), core::SchedulerPriority::Monitoring);
  EXPECT_NE(core::execution_event_change_signal().Generation(), generation);
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::Monitoring), 0U);
  const auto evidence = runtime->ReadRuleEvidence(armed.value());
  ASSERT_TRUE(evidence.ok());
  EXPECT_FALSE(evidence.value().trip);
  ASSERT_EQ(evidence.value().source_losses.size(), 1U);
  const auto &loss = evidence.value().source_losses.front();
  EXPECT_EQ(loss.kind, core::IoRuleSourceFailureKind::kStale);
  EXPECT_EQ(loss.evaluated_at_ns, *expiry.value());
  EXPECT_EQ(loss.sample, baseline.latest_sample);
  EXPECT_FALSE(
      loss.source_loss); // derived expiry, not an invented ingress event
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::RuntimeSafety),
            0U);
  // Obtain a genuinely fresh inactive reading while the old token retains
  // its first loss. Processing that receipt alone cannot schedule its expiry.
  publisher->publish(sample);
  ASSERT_TRUE(spin_until([&] {
    return Observe().latest_sample->publication.source_sequence >
           baseline.latest_sample->publication.source_sequence;
  }));
  Advance(clock->now());
  ASSERT_EQ(calls, 3U);
  const auto renewed = Observe();
  ASSERT_EQ(renewed.availability, core::IoSignalAvailability::kFresh);
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::RuntimeSafety),
            0U);
  const auto retired = runtime->RetireRule(armed.value());
  ASSERT_TRUE(retired.ok());
  EXPECT_EQ(retired.value().source_losses, evidence.value().source_losses);
  const auto rearmed = runtime->ArmRule(
      Rule(core::MotionInterruptActivationMode::kRequireInactiveAtArm));
  ASSERT_TRUE(rearmed.ok());
  // These activation-token calls are deliberately pure service operations.
  // Actual operator/journal/latch recovery is covered by Core79/86 tests.
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::RuntimeSafety),
            0U);
  const auto rearmed_expiry =
      renewed.latest_sample->received_at_ns + maximum_age + 1;
  runtime->RequestRuleEvidenceProcessing(); // same host wake after recovery
                                            // succeeds
  Advance(clock->now());
  ASSERT_EQ(calls, 4U);
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::RuntimeSafety),
            1U);
  Advance(rearmed_expiry - 1);
  EXPECT_EQ(calls, 4U);
  Advance(rearmed_expiry);
  ASSERT_EQ(calls, 5U);
  EXPECT_EQ(observed.back(), core::IoSignalAvailability::kStale);
  EXPECT_EQ(Observe().latest_sample, renewed.latest_sample);
  const auto successor_loss = runtime->ReadRuleEvidence(rearmed.value());
  ASSERT_TRUE(successor_loss.ok());
  ASSERT_EQ(successor_loss.value().source_losses.size(), 1U);
  EXPECT_EQ(successor_loss.value().source_losses.front().kind,
            core::IoRuleSourceFailureKind::kStale);
  EXPECT_EQ(successor_loss.value().source_losses.front().evaluated_at_ns,
            rearmed_expiry);
  EXPECT_EQ(successor_loss.value().source_losses.front().sample,
            renewed.latest_sample);
  EXPECT_FALSE(successor_loss.value().trip);
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::RuntimeSafety),
            0U);

  // An ordinary operation rule uses the same real source/timer, but its
  // retirement must request recomputation rather than leave an obsolete due
  // task. It carries no search expectation and performs no Mock auto-answer.
  publisher->publish(sample);
  ASSERT_TRUE(spin_until([&] {
    return Observe().latest_sample->publication.source_sequence >
           renewed.latest_sample->publication.source_sequence;
  }));
  Advance(clock->now());
  ASSERT_EQ(calls, 6U);
  const auto third = Observe();
  ASSERT_EQ(third.availability, core::IoSignalAvailability::kFresh);
  ASSERT_TRUE(runtime->RetireRule(rearmed.value()).ok());
  auto ordinary_request =
      Rule(core::MotionInterruptActivationMode::kRequireInactiveAtArm, true);
  ordinary_request.search_expectation.reset();
  const auto ordinary = runtime->ArmRule(ordinary_request);
  ASSERT_TRUE(ordinary.ok());
  Advance(clock->now());
  ASSERT_EQ(calls, 7U);
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::RuntimeSafety),
            1U);
  const auto ordinary_expiry =
      third.latest_sample->received_at_ns + maximum_age + 1;
  const auto ordinary_retired = runtime->RetireRule(ordinary.value());
  ASSERT_TRUE(ordinary_retired.ok());
  EXPECT_TRUE(ordinary_retired.value().source_losses.empty());
  EXPECT_EQ(calls, 7U); // never invoke the processor inline in a retire
  Advance(clock->now());
  ASSERT_EQ(calls, 8U);
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::RuntimeSafety),
            0U);
  Advance(ordinary_expiry);
  EXPECT_EQ(calls, 8U);
  EXPECT_EQ(Observe().latest_sample, third.latest_sample);
  EXPECT_EQ(runtime->ReadRuleEvidence(ordinary.value()).value().state,
            core::IoRuleRegistrationState::kRetired);
  runtime->DetachRuleEvidenceProcessor();
  runtime->Shutdown();
  driver->Shutdown();
  executor.remove_node(node);
  context->shutdown("periodic input expiry fixture complete");
}

TEST_F(HostIoSignalRuntimeTest,
       InitialSnapshotDoesNotAgeOrSchedulePeriodicAcquisitions) {
  Build();
  EXPECT_EQ(runtime->service().get(), runtime.get());
  EXPECT_EQ(Observe().latest_sample->publication.value, false);
  Advance(1'000'000'000'000);
  EXPECT_EQ(Observe().availability, core::IoSignalAvailability::kFresh);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 1U);
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::RuntimeSafety),
            0U);
}

TEST_F(HostIoSignalRuntimeTest,
       RosOwnerRecoveryCancelsMixedDriverScheduledMockChange) {
  auto context = std::make_shared<rclcpp::Context>();
  context->init(0, nullptr);
  auto old = ros2_control_execution::Ros2TransportResources::create(
      "mixed_recovery_old", "", 1U, [context] { return context; });
  auto replacement =
      ros2_control_execution::Ros2TransportResources::create(
          "mixed_recovery_new", "", 1U, [context] { return context; });
  Build(false, "installation.1", {}, false, old);
  const auto started = StartSimulation(Simulation());
  ASSERT_TRUE(started.ok());
  ASSERT_GT(scheduler->pending_count(core::SchedulerPriority::RuntimeSafety),
            0U);
  auto closed = driver->CloseAndCaptureRosOwnerRecovery(old);
  ASSERT_TRUE(closed.ok());
  auto staged = IoProviderDriverRecord::StageRosOwnerRecovery(closed.value(),
                                                              replacement);
  ASSERT_TRUE(staged.ok());
  {
    auto lock = driver->AcquireDelivery();
    ASSERT_TRUE(driver->MatchesRosOwnerRecoveryLocked(*closed.value()));
    driver->CommitRosOwnerRecoveryLocked(*staged.value());
  }
  IoProviderDriverRecord::ActivateRosOwnerRecovery(*staged.value());
  Step(core::ComponentAction::kEnable);
  ASSERT_TRUE(runtime->DrainPending().ok());
  const auto before = Observe().latest_sample;
  ASSERT_TRUE(before);
  ASSERT_EQ(before->publication.value, false);
  AdvanceAndRecord(kDelay);
  EXPECT_EQ(Observe().latest_sample, before);
  runtime->Shutdown();
  driver->Shutdown();
  staged.value().reset();
  closed.value().reset();
  runtime.reset();
  driver.reset();
  replacement.reset();
  old.reset();
  context->shutdown("mixed recovery test complete");
}

TEST_F(HostIoSignalRuntimeTest,
       NodeScriptPublishesInitialAndDelayedEvidenceOnRuntimeSafetyLane) {
  Build();
  const auto token = runtime->RegisterLevelWatch(watch("wait"));
  ASSERT_TRUE(token.ok());
  Advance(kDelay);
  EXPECT_EQ(runtime->ReadWatch(token.value()).value().state,
            core::IoWatchState::kPending);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 1U);
  const auto started = StartSimulation(Simulation());
  ASSERT_TRUE(started.ok()) << started.error().code;
  EXPECT_EQ(started.value().started_at_ns, kDelay);
  EXPECT_EQ(started.value().signals.front().disposition,
            core::ProgramMockSimulationSignalDisposition::kApplied);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 2U);
  EXPECT_EQ(Observe().latest_sample->publication.value, false);
  EXPECT_EQ(scheduler->last_priority(), core::SchedulerPriority::RuntimeSafety);
  Advance(2 * kDelay - 1);
  EXPECT_EQ(runtime->ReadWatch(token.value()).value().state,
            core::IoWatchState::kPending);
  AdvanceAndRecord(2 * kDelay);
  const auto result = runtime->ReadWatch(token.value()).value();
  ASSERT_EQ(result.state, core::IoWatchState::kMatched);
  ASSERT_TRUE(result.matched_sample);
  EXPECT_EQ(result.matched_sample->publication.source_sequence, 3U);
  EXPECT_EQ(result.matched_sample->publication.value, true);
  EXPECT_EQ(result.matched_sample->received_at_ns, 2 * kDelay);
  EXPECT_EQ(Observe().latest_sample, result.matched_sample);
}

TEST_F(HostIoSignalRuntimeTest,
       ExactReplayDoesNotRepublishOrRestartCompletedTimers) {
  Build();
  const auto request = Simulation();
  const auto first = StartSimulation(request);
  ASSERT_TRUE(first.ok());
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 2U);
  Advance(kDelay / 2);
  const auto replay = StartSimulation(request);
  ASSERT_TRUE(replay.ok());
  EXPECT_EQ(replay.value(), first.value());
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 2U);
  AdvanceAndRecord(kDelay);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 3U);
  EXPECT_EQ(Observe().latest_sample->publication.value, true);
  const auto completed = StartSimulation(request);
  ASSERT_TRUE(completed.ok());
  EXPECT_EQ(completed.value(), first.value());
  AdvanceAndRecord(3 * kDelay);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 3U);
}

TEST_F(HostIoSignalRuntimeTest,
       NewerNodeStartReplacesOnlyItsOwnTimersAndRejectsStalePackets) {
  Build();
  const auto original = Simulation("one");
  ASSERT_TRUE(StartSimulation(original).ok());
  ASSERT_TRUE(StartSimulation(Simulation("two", 1U, core::NodeAttemptNumber(2U))).ok());
  Advance(kDelay / 2);
  const auto replacement =
      Simulation("one", 2U, core::NodeAttemptNumber(3U), true,
                 core::ProgramMockSimulationChangeDTO{250U, false});
  const auto replaced = StartSimulation(replacement);
  ASSERT_TRUE(replaced.ok());
  const auto cursor = Observe().cursor;
  auto conflict = replacement;
  conflict.signals.front().start_value = false;
  EXPECT_FALSE(StartSimulation(conflict).ok());
  EXPECT_FALSE(StartSimulation(original).ok());
  auto reused_attempt = replacement;
  ++reused_attempt.scope.node_start_index;
  EXPECT_FALSE(StartSimulation(reused_attempt).ok());
  EXPECT_EQ(Observe().cursor, cursor);
  AdvanceAndRecord(kDelay); // node two's original timeline remains independent
  EXPECT_EQ(Observe().latest_sample->publication.value, true);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 5U);
  AdvanceAndRecord(kDelay + kDelay / 2);
  EXPECT_EQ(Observe().latest_sample->publication.value, false);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 6U);
}

TEST_F(HostIoSignalRuntimeTest, ManualToggleNeverCancelsTheLaterNodeChange) {
  Build();
  ASSERT_TRUE(StartSimulation(Simulation()).ok());
  const auto first = runtime->RegisterLevelWatch(watch("first"));
  const auto second = runtime->RegisterLevelWatch(watch("second"));
  ASSERT_TRUE(first.ok());
  ASSERT_TRUE(second.ok());
  ASSERT_TRUE(runtime->ReleaseWatch(first.value()).ok());
  ASSERT_TRUE(Set(false).ok());
  const auto sequence = Observe().latest_sample->publication.source_sequence;
  AdvanceAndRecord(kDelay);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence,
            sequence + 1U);
  EXPECT_EQ(Observe().latest_sample->publication.value, true);
  EXPECT_EQ(runtime->ReadWatch(first.value()).value().state,
            core::IoWatchState::kReleased);
  EXPECT_EQ(runtime->ReadWatch(second.value()).value().state,
            core::IoWatchState::kMatched);
}

TEST_F(HostIoSignalRuntimeTest, RunTeardownCancelsOnlyItsOwnTimers) {
  Build();
  ASSERT_TRUE(StartSimulation(
                  Simulation("one", 1U, core::NodeAttemptNumber(4U), false,
                             core::ProgramMockSimulationChangeDTO{250U, false},
                             120U))
                  .ok());
  ASSERT_TRUE(StartSimulation(
                  Simulation("two", 1U, core::NodeAttemptNumber(2U), false,
                             core::ProgramMockSimulationChangeDTO{250U, true},
                             153U))
                  .ok());
  const auto other =
      runtime->RegisterLevelWatch(watch("wait", true, 153U));
  ASSERT_TRUE(other.ok());
  ASSERT_TRUE(runtime
                  ->ReleaseRunWatches(core::ProgramRunNumber(120U))
                  .ok());
  AdvanceAndRecord(kDelay);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 4U);
  EXPECT_EQ(runtime->ReadWatch(other.value()).value().state,
            core::IoWatchState::kMatched);
}

TEST_F(HostIoSignalRuntimeTest,
       ExactScopeReleaseRetainsOtherAttemptWatchesWithoutAutoAnswer) {
  Build();
  const auto request = watch("same_node");
  const auto first = runtime->RegisterLevelWatch(request);
  auto next_request = request;
  next_request.scope.node.node_attempt_id = core::NodeAttemptNumber(2U);
  const auto second = runtime->RegisterLevelWatch(next_request);
  ASSERT_TRUE(first.ok());
  ASSERT_TRUE(second.ok());
  ASSERT_TRUE(runtime->ReleaseNodeWatches(request.scope).ok());
  ASSERT_TRUE(runtime->ReleaseNodeWatches(request.scope).ok());
  Advance(kDelay);
  EXPECT_EQ(runtime->ReadWatch(first.value()).value().state,
            core::IoWatchState::kReleased);
  EXPECT_EQ(runtime->ReadWatch(second.value()).value().state,
            core::IoWatchState::kPending);
  ASSERT_TRUE(Set(true).ok());
  EXPECT_EQ(runtime->ReadWatch(second.value()).value().state,
            core::IoWatchState::kMatched);
}

TEST_F(HostIoSignalRuntimeTest,
       InitialValuesAndUnscriptedWatchesNeverCreateAnswers) {
  Build(true);
  const auto already = runtime->RegisterLevelWatch(watch("already"));
  ASSERT_TRUE(already.ok());
  EXPECT_EQ(runtime->ReadWatch(already.value()).value().state,
            core::IoWatchState::kMatched);
  const auto opposite = runtime->RegisterLevelWatch(watch("opposite", false));
  ASSERT_TRUE(opposite.ok());
  Advance(2 * kDelay);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 1U);
  EXPECT_EQ(runtime->ReadWatch(opposite.value()).value().state,
            core::IoWatchState::kPending);
}

TEST_F(HostIoSignalRuntimeTest, GuardAndSearchUseOnlyActualExplicitChanges) {
  Build();
  const auto guard = runtime->ArmRule(
      Rule(core::MotionInterruptActivationMode::kRequireInactiveAtArm));
  const auto search = runtime->ArmRule(
      Rule(core::MotionInterruptActivationMode::kFreshEdgeAfterArm, true));
  ASSERT_TRUE(guard.ok());
  ASSERT_TRUE(search.ok());
  Advance(kDelay);
  EXPECT_FALSE(runtime->ReadRuleEvidence(guard.value()).value().trip);
  EXPECT_FALSE(runtime->ReadRuleEvidence(search.value()).value().trip);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 1U);
  ASSERT_TRUE(StartSimulation(Simulation()).ok());
  AdvanceAndRecord(2 * kDelay);
  ASSERT_TRUE(runtime->ReadRuleEvidence(search.value()).value().trip);
  const auto seq = Observe().latest_sample->publication.source_sequence;
  const auto fresh = runtime->ArmRule(
      Rule(core::MotionInterruptActivationMode::kFreshEdgeAfterArm, true));
  ASSERT_TRUE(fresh.ok());
  EXPECT_FALSE(
      runtime
          ->ArmRule(Rule(
              core::MotionInterruptActivationMode::kRequireInactiveAtArm, true))
          .ok());
  AdvanceAndRecord(3 * kDelay);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, seq);
  EXPECT_FALSE(runtime->ReadRuleEvidence(fresh.value()).value().trip);
}

TEST_F(HostIoSignalRuntimeTest,
       GlobalGuardRefusesSearchWithoutSchedulingOrMutation) {
  Build();
  auto request = Rule(core::MotionInterruptActivationMode::kFreshEdgeAfterArm);
  request.search_expectation =
      core::IoBooleanLevelExpectationDTO{signal(), true};
  const auto before = Observe().latest_sample;
  const auto rejected = runtime->ArmRule(request);
  ASSERT_FALSE(rejected.ok());
  EXPECT_TRUE(core::HasReason(rejected.error(), core::ErrorReason::io_global_rule_search_expectation_invalid));
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::RuntimeSafety),
            0U);
  Advance(2 * kDelay);
  EXPECT_EQ(Observe().latest_sample, before);
  request.search_expectation.reset();
  const auto guard = runtime->ArmRule(request);
  ASSERT_TRUE(guard.ok());
  EXPECT_TRUE(runtime->RetireRule(guard.value()).ok());
}

// A motion's rule is registered and removed under the I/O service's own lock
// only: a driver's delivery lock held elsewhere (a Mock step, an Apply's
// installation) never holds them, so the Kernel's lock a Stop needs is not
// held behind a delivery.
TEST_F(HostIoSignalRuntimeTest,
       MotionRuleRegistrationAndRemovalDoNotWaitForADeliveryLock) {
  Build();
  auto request =
      Rule(core::MotionInterruptActivationMode::kRequireInactiveAtArm, true);
  request.search_expectation.reset();
  auto delivery = driver->AcquireDelivery();
  auto registered_and_removed = std::async(std::launch::async, [&] {
    const auto armed = runtime->ArmRule(request);
    if (!armed.ok())
      return std::make_pair(
          armed, core::Result<core::IoRuleEvidenceDTO>::Err(armed.error()));
    return std::make_pair(armed, runtime->RetireRule(armed.value()));
  });
  // Only a regression bound: neither call takes a delivery lock.
  const bool finished_during_hold =
      registered_and_removed.wait_for(std::chrono::seconds(10)) ==
      std::future_status::ready;
  EXPECT_TRUE(finished_during_hold);
  delivery.unlock();
  const auto [armed, retired] = registered_and_removed.get();
  ASSERT_TRUE(armed.ok()) << armed.error().code;
  ASSERT_TRUE(retired.ok()) << retired.error().code;
  EXPECT_EQ(retired.value().state, core::IoRuleRegistrationState::kRetired);
  EXPECT_EQ(runtime->ReadRuleEvidence(armed.value()).value().state,
            core::IoRuleRegistrationState::kRetired);
}

// A timed change is handed over at its deadline, as a device callback hands
// over a sample, and recorded by the I/O lane's next drain step on the same
// lane. Its time stamp is the moment of the hand-over.
TEST_F(HostIoSignalRuntimeTest,
       TimedChangeIsHandedOverAtItsDeadlineAndRecordedByTheLaneDrain) {
  Build();
  ASSERT_TRUE(StartSimulation(Simulation()).ok());
  const auto started = Observe();
  ASSERT_EQ(started.latest_sample->publication.source_sequence, 2U);
  Advance(kDelay);
  EXPECT_EQ(Observe().cursor, started.cursor); // handed over, not recorded
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::RuntimeSafety),
            1U); // the drain the hand-over queued
  Advance(kDelay + 1'000);
  const auto recorded = Observe();
  ASSERT_TRUE(recorded.latest_sample);
  EXPECT_EQ(recorded.latest_sample->publication.value, true);
  EXPECT_EQ(recorded.latest_sample->publication.source_sequence, 3U);
  EXPECT_EQ(recorded.latest_sample->received_at_ns, kDelay);
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::RuntimeSafety),
            0U);
}

// The output echo is handed over on the monitoring lane and recorded by the
// I/O lane's drain, stamped at the hand-over.
TEST_F(HostIoSignalRuntimeTest,
       EchoIsHandedOverOnTheMonitoringLaneAndRecordedByTheIoLane) {
  Build(false, "installation.1", {}, true);
  ASSERT_EQ(Write(true).outcome, core::ActionOutcome::kSucceeded);
  const auto written = Observe();
  clock->set(kDelay);
  scheduler->advance_to(kDelay, core::SchedulerPriority::Monitoring);
  EXPECT_EQ(Observe().cursor, written.cursor); // handed over, not recorded
  EXPECT_EQ(scheduler->pending_count(core::SchedulerPriority::RuntimeSafety),
            1U);
  Advance(kDelay + 1'000);
  const auto recorded = Observe();
  ASSERT_TRUE(recorded.latest_sample);
  EXPECT_EQ(recorded.latest_sample->publication.value, true);
  EXPECT_EQ(recorded.latest_sample->publication.source_sequence, 2U);
  EXPECT_EQ(recorded.latest_sample->received_at_ns, kDelay);
}

// A due change already picked when the node's End arrives is set before the
// End returns; nothing of that node lands afterwards.
TEST_F(HostIoSignalRuntimeTest, NoTimedChangeOfANodeLandsAfterItsEndReturned) {
  using namespace std::chrono_literals;
  Build();
  const auto request = Simulation(); // false now, true after kDelay
  ASSERT_TRUE(StartSimulation(request).ok());
  Advance(0); // the start's own queued drain, so only the timer is due
  const auto started = Observe();
  clock->set(kDelay);
  auto lane = std::async(std::launch::async, [&] {
    // Hold the lane inside the hand-over, under the change's driver lock:
    // its first two clock reads are the look for a due change and the pick.
    clock->GateNextReadOnThisThread(2U);
    scheduler->advance_to(kDelay, core::SchedulerPriority::RuntimeSafety);
  });
  if (!clock->WaitUntilGated()) {
    clock->Release();
    lane.wait();
    FAIL() << "the timed change did not reach its hand-over";
  }
  auto ended = std::async(std::launch::async, [&] {
    return runtime->EndProgramNodeMockSimulation(request.scope, 1U);
  });
  const auto during_hand_over = ended.wait_for(100ms);
  clock->Release();
  ASSERT_EQ(lane.wait_for(2s), std::future_status::ready);
  lane.get();
  ASSERT_EQ(ended.wait_for(2s), std::future_status::ready);
  const auto end = ended.get();
  ASSERT_TRUE(end.ok()) << end.error().code;
  EXPECT_EQ(during_hand_over, std::future_status::timeout);
  ASSERT_TRUE(runtime->DrainPending().ok());
  const auto at_end = Observe();
  EXPECT_EQ(at_end.latest_sample->publication.value, true);
  EXPECT_EQ(at_end.latest_sample->publication.source_sequence,
            started.latest_sample->publication.source_sequence + 1U);
  AdvanceAndRecord(3 * kDelay);
  EXPECT_EQ(Observe().cursor, at_end.cursor);
}

class HookedScheduler final : public core::IScheduler {
public:
  explicit HookedScheduler(std::shared_ptr<core::ManualScheduler> actual)
      : actual_(std::move(actual)) {}
  core::ScheduleHandle schedule(core::TimePoint at,
                                std::function<void()> callback,
                                core::SchedulerPriority priority) override {
    if (on_schedule)
      on_schedule();
    return actual_->schedule(at, std::move(callback), priority);
  }
  void cancel(core::ScheduleHandle handle) override { actual_->cancel(handle); }
  std::function<void()> on_schedule;

private:
  std::shared_ptr<core::ManualScheduler> actual_;
};

// A node starting several simulated signals sets them one after the other,
// as separate device samples: a wait on them that begins in that instant may
// see some set and others not yet. The node's own read, after its start
// acknowledgement, sees all of them.
TEST_F(HostIoSignalRuntimeTest,
       WatchBeginningDuringAMultiSignalStartMaySeeItPartlyAppliedNodeReadsAll) {
  using namespace std::chrono_literals;
  auto hooked = std::make_shared<HookedScheduler>(scheduler);
  extra_mock_signals = {"second"};
  Build(false, "installation.1", hooked);
  runtime->SetRuleEvidenceProcessor([] { return core::Result<bool>::Ok(true); });
  const core::IoSignalId second{core::ControllableComponentId("io"), "second"};
  const auto value_of = [&](const core::IoSignalId &id) -> std::optional<bool> {
    const auto observed = runtime->ReadSignal(id);
    if (!observed.ok() || !observed.value().latest_sample)
      return std::nullopt;
    return observed.value().latest_sample->publication.value;
  };
  auto request = Simulation("node", 1U, core::NodeAttemptNumber(32U), true,
                            std::nullopt);
  request.signals.push_back(
      {{core::ControllableComponentId("inputs"), "second"}, true, std::nullopt});
  ASSERT_TRUE(InitializeSimulationRun(request.scope).ok());
  std::vector<core::ResolvedProgramMockSimulationSignalDTO> proof;
  for (const auto &id : {signal(), second}) {
    const auto observed = runtime->ReadSignal(id);
    ASSERT_TRUE(observed.ok());
    const auto digest =
        core::ComputeIoSignalDescriptorDigest(observed.value().descriptor);
    ASSERT_TRUE(digest.ok());
    proof.push_back({id, digest.value(),
                     observed.value().cursor.catalog_generation,
                     observed.value().installed_incarnation});
  }
  // Once `ready` is recorded (its rule-evidence wake), a wait on `second`
  // begins on another thread. The start holds no delivery lock there.
  bool fired = false;
  bool registered_in_time = false;
  std::optional<core::Result<core::IoWatchRegistrationDTO>> token;
  std::optional<core::IoWatchState> state_at_registration;
  std::optional<bool> ready_then;
  std::optional<bool> second_then;
  hooked->on_schedule = [&] {
    if (fired || value_of(signal()) != std::optional<bool>(true))
      return;
    fired = true;
    auto concurrent = std::async(std::launch::async, [&] {
      token.emplace(runtime->RegisterLevelWatch(
          {{core::ProgramRunNumber(107U),
            {core::ProgramNodeInstanceId("wait"), core::NodeAttemptNumber(1U)}},
           second,
           true}));
      if (token->ok())
        state_at_registration =
            runtime->ReadWatch(token->value()).value().state;
      ready_then = value_of(signal());
      second_then = value_of(second);
    });
    // Only a regression bound: the wait needs no lock the start holds.
    registered_in_time =
        concurrent.wait_for(10s) == std::future_status::ready;
  };
  const auto started =
      runtime->StartProgramNodeMockSimulation(request, proof, 1U);
  hooked->on_schedule = {};
  ASSERT_TRUE(started.ok()) << started.error().code;
  ASSERT_TRUE(fired);
  EXPECT_TRUE(registered_in_time);
  ASSERT_TRUE(token && token->ok());
  EXPECT_EQ(ready_then, std::optional<bool>(true));
  EXPECT_EQ(second_then, std::optional<bool>(false));
  EXPECT_EQ(state_at_registration, core::IoWatchState::kPending);
  // The node's own read after its acknowledgement is complete.
  EXPECT_EQ(value_of(signal()), std::optional<bool>(true));
  EXPECT_EQ(value_of(second), std::optional<bool>(true));
  EXPECT_EQ(runtime->ReadWatch(token->value()).value().state,
            core::IoWatchState::kMatched);
}

// In a cell with a ROS I/O device, Mock steps take only their own driver's
// delivery lock: the Set button, a node start, a timed change, the echo and
// their recording never wait for the ROS driver.
TEST_F(HostIoSignalRuntimeTest,
       MockStepsDoNotWaitForAnotherDriversDeliveryLockInAMixedCell) {
  using namespace std::chrono_literals;
  auto context = std::make_shared<rclcpp::Context>();
  context->init(0, nullptr);
  rclcpp::NodeOptions options;
  options.context(context);
  options.use_global_arguments(false);
  auto node = std::make_shared<rclcpp::Node>("mixed_cell_ros_input", options);
  auto ros_descriptor = descriptor();
  ros_descriptor.signal_id = {core::ControllableComponentId("plc"), "ros"};
  ros_descriptor.source_id = core::InterruptSourceId("ros.inputs");
  ros_descriptor.liveness = core::IoSignalLivenessMode::kChangeOnly;
  deployment::IoSignalProviderConfiguration ros_provider;
  ros_provider.profile = "ros_bool";
  ros_provider.topic = "/test/mixed_cell_ros_input";
  ros_provider.ingress_depth = 8U;
  deployment::RetainedIoSignalConfiguration ros_row{
      core::RuntimeUnitId("runtime.plc"), core::CommandTargetId("inputs"),
      core::ResourceRoleId("ros"), ros_descriptor, std::move(ros_provider)};
  const auto ros_driver =
      MakeDriver(ros_row, "ros.installation.1", false, "plc.provider");
  extra_sources.push_back(
      {ros_descriptor.source_id,
       HostIoSignalRuntime::SourceInput{{ros_row},
                                        node,
                                        ros_driver->runtime_unit_epoch(),
                                        std::nullopt,
                                        ros_driver}});
  Build(false, "installation.1", {}, true);
  const auto request =
      Simulation("node", 1U, core::NodeAttemptNumber(33U), true,
                 core::ProgramMockSimulationChangeDTO{250U, false});
  ASSERT_TRUE(InitializeSimulationRun(request.scope).ok());
  auto ros_delivery = ros_driver->AcquireDelivery();
  auto steps = std::async(std::launch::async, [&] {
    const bool set = Set(false).ok();
    const bool started = StartSimulation(request).ok();
    const bool written =
        Write(true).outcome == core::ActionOutcome::kSucceeded;
    clock->set(kDelay);
    scheduler->advance_to(kDelay, core::SchedulerPriority::Monitoring); // echo
    AdvanceAndRecord(kDelay); // timed change, then both recorded
    return set && started && written;
  });
  // Only a regression bound: no Mock step takes the ROS driver's lock.
  const bool finished_during_hold =
      steps.wait_for(10s) == std::future_status::ready;
  EXPECT_TRUE(finished_during_hold);
  ros_delivery.unlock();
  EXPECT_TRUE(steps.get());
  // Initial 1, Set 2, start value 3, echo 4, timed change 5.
  const auto observed = Observe();
  ASSERT_TRUE(observed.latest_sample);
  EXPECT_EQ(observed.latest_sample->publication.value, false);
  EXPECT_EQ(observed.latest_sample->publication.source_sequence, 5U);
  EXPECT_EQ(observed.latest_sample->received_at_ns, kDelay);
  runtime->Shutdown();
  ros_driver->Shutdown();
  context->shutdown("mixed cell test complete");
}

TEST_F(HostIoSignalRuntimeTest, RetiredInstallationCannotApplyItsLateScript) {
  Build();
  const auto request = Simulation();
  ASSERT_TRUE(StartSimulation(request).ok());
  const auto search = runtime->ArmRule(
      Rule(core::MotionInterruptActivationMode::kFreshEdgeAfterArm, true));
  ASSERT_TRUE(search.ok());
  const auto retired = runtime->RetireRule(search.value());
  ASSERT_TRUE(retired.ok());
  EXPECT_EQ(retired.value().state, core::IoRuleRegistrationState::kRetired);
  const auto old_epoch = *Observe().installed_incarnation;
  const auto before_retirement = Observe();
  auto old = runtime;
  old->Shutdown();
  Build(false, "installation.2");
  EXPECT_NE(Observe().installed_incarnation, old_epoch);
  EXPECT_FALSE(runtime->SetMockInput(signal(), old_epoch, true).ok());
  AdvanceAndRecord(2 * kDelay);
  EXPECT_EQ(Observe().latest_sample->publication.value, false);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 1U);
  const auto after_retirement = old->ReadSignal(signal());
  ASSERT_TRUE(after_retirement.ok());
  EXPECT_EQ(after_retirement.value().availability, before_retirement.availability);
  EXPECT_EQ(after_retirement.value().latest_sample, before_retirement.latest_sample);
  EXPECT_EQ(after_retirement.value().installed_incarnation,
            before_retirement.installed_incarnation);
  EXPECT_EQ(after_retirement.value().cursor, before_retirement.cursor);
  EXPECT_EQ(after_retirement.value().continuity_loss_generation,
            before_retirement.continuity_loss_generation);
  std::vector<core::ResolvedProgramMockSimulationSignalDTO> no_proof;
  EXPECT_FALSE(old->StartProgramNodeMockSimulation(request, no_proof, 1U).ok());
}

TEST_F(HostIoSignalRuntimeTest,
       ManualSetReturnsModelAndExactAdmittedAcquisitionCursor) {
  Build();
  const auto before = Observe();
  const auto changed = Set(true);
  ASSERT_TRUE(changed.ok()) << changed.error().code;
  EXPECT_TRUE(changed.value().model_value);
  EXPECT_FALSE(changed.value().publication_error);
  ASSERT_TRUE(changed.value().published_cursor);
  const auto &cursor = *changed.value().published_cursor;
  EXPECT_EQ(cursor.catalog_generation, before.cursor.catalog_generation);
  EXPECT_EQ(cursor.source_id, kSource);
  EXPECT_GT(cursor.record_sequence, before.cursor.record_sequence);
  ASSERT_TRUE(changed.value().observation.latest_sample);
  EXPECT_EQ(changed.value().observation.latest_sample->publication.value, true);
  EXPECT_EQ(changed.value().observation.latest_sample->publication.incarnation,
            before.installed_incarnation);
  EXPECT_EQ(changed.value().observation.cursor, cursor);
}

class FailingNodeScriptScheduler final : public core::IScheduler {
public:
  explicit FailingNodeScriptScheduler(
      std::shared_ptr<core::ManualScheduler> actual)
      : actual_(std::move(actual)) {}
  core::ScheduleHandle schedule(core::TimePoint at,
                                std::function<void()> callback,
                                core::SchedulerPriority priority) override {
    if (fail_next && (!fail_at || *fail_at == at)) {
      fail_next = false;
      throw std::runtime_error("injected schedule allocation failure");
    }
    return actual_->schedule(at, std::move(callback), priority);
  }
  void cancel(core::ScheduleHandle handle) override { actual_->cancel(handle); }
  bool fail_next{};
  // Only the schedule for this deadline fails (a timer, not the drain).
  std::optional<core::TimePoint> fail_at;

private:
  std::shared_ptr<core::ManualScheduler> actual_;
};

class DequeuedFailureNodeScriptScheduler final : public core::IScheduler {
public:
  struct Completion final {
    std::promise<void> entered;
    std::promise<void> completed;
  };
  explicit DequeuedFailureNodeScriptScheduler(
      std::shared_ptr<core::ManualScheduler> manual)
      : manual_(std::move(manual)),
        actual_(std::make_shared<SimpleScheduler>()),
        completion(std::make_shared<Completion>()),
        entered(completion->entered.get_future()),
        completed(completion->completed.get_future()) {}
  core::ScheduleHandle schedule(core::TimePoint at,
                                std::function<void()> callback,
                                core::SchedulerPriority priority) override {
    if (!fail_dequeued || (fail_at && *fail_at != at))
      return manual_->schedule(at, std::move(callback), priority);
    fail_dequeued = false;
    const auto gate = completion;
    const auto handle = actual_->schedule(
        at,
        [gate, callback = std::move(callback)] {
          gate->entered.set_value();
          try {
            callback();
            gate->completed.set_value();
          } catch (...) {
            gate->completed.set_exception(std::current_exception());
          }
        },
        priority);
    // Deterministic synchronization, not a timing/performance assertion. The
    // real worker has dequeued and starts the callback before setup returns.
    const auto ready = entered.wait_for(std::chrono::seconds(2));
    actual_->cancel(handle); // cannot revoke a callback already dequeued
    if (ready != std::future_status::ready)
      throw std::runtime_error("actual scheduler callback did not enter");
    throw std::runtime_error("injected setup failure after callback dequeue");
  }
  void cancel(core::ScheduleHandle handle) override { manual_->cancel(handle); }
  bool fail_dequeued{};
  // Only the schedule for this deadline is intercepted (a timer, not the
  // drain a hand-over queues).
  std::optional<core::TimePoint> fail_at;

private:
  std::shared_ptr<core::ManualScheduler> manual_;
  std::shared_ptr<SimpleScheduler> actual_;

public:
  std::shared_ptr<Completion> completion;
  std::future<void> entered;
  std::future<void> completed;
};

// The timers are scheduled at the start's commit, after its start values: a
// failure there comes after those values were applied (they are not rolled
// back), and a timer callback already dequeued finds the failed entry.
TEST_F(HostIoSignalRuntimeTest,
       DequeuedRealWorkerChecksFailedEntryBeforeAnyTimedPublication) {
  auto injected =
      std::make_shared<DequeuedFailureNodeScriptScheduler>(scheduler);
  Build(false, "installation.1", injected);
  const auto before = Observe();
  injected->fail_dequeued = true;
  injected->fail_at = 1'000'000; // the timed change's deadline
  // Fake host time starts at zero; the real monotonic scheduler sees this
  // positive deadline already due, with no wall-clock sleeps or tight cap.
  const auto request =
      Simulation("node", 1U, core::NodeAttemptNumber(5U), true,
                 core::ProgramMockSimulationChangeDTO{1U, false});
  const auto failed = StartSimulation(request);
  ASSERT_FALSE(failed.ok());
  EXPECT_EQ(failed.error().code, "mock_simulation_start_failed");
  ASSERT_EQ(injected->completed.wait_for(std::chrono::seconds(2)),
            std::future_status::ready);
  EXPECT_NO_THROW(injected->completed.get());
  const auto started = Observe();
  ASSERT_TRUE(started.latest_sample);
  EXPECT_EQ(started.latest_sample->publication.value, true);
  EXPECT_EQ(started.latest_sample->publication.source_sequence,
            before.latest_sample->publication.source_sequence + 1U);
  AdvanceAndRecord(2 * kDelay);
  EXPECT_EQ(Observe().cursor, started.cursor); // the change never landed
  const auto replay = StartSimulation(request);
  ASSERT_FALSE(replay.ok());
  EXPECT_EQ(replay.error().code, failed.error().code);
  EXPECT_EQ(Observe().cursor, started.cursor);
}

TEST_F(HostIoSignalRuntimeTest,
       SchedulingFailureKeepsAppliedStartValueAndItsReplayRemainsFailed) {
  auto failing = std::make_shared<FailingNodeScriptScheduler>(scheduler);
  Build(false, "installation.1", failing);
  const auto before = Observe();
  const auto request = Simulation("node", 1U, core::NodeAttemptNumber(6U), true);
  failing->fail_next = true;
  failing->fail_at = kDelay; // the timed change's deadline
  const auto failed = StartSimulation(request);
  ASSERT_FALSE(failed.ok());
  EXPECT_EQ(failed.error().code, "mock_simulation_start_failed");
  // The timer is scheduled at the commit, after the start value was applied;
  // that value is not rolled back.
  const auto started = Observe();
  ASSERT_TRUE(started.latest_sample);
  EXPECT_EQ(started.latest_sample->publication.value, true);
  EXPECT_EQ(started.latest_sample->publication.source_sequence,
            before.latest_sample->publication.source_sequence + 1U);
  ASSERT_TRUE(runtime->EndProgramNodeMockSimulation(request.scope, 1U).ok());
  const auto replay = StartSimulation(request);
  ASSERT_FALSE(replay.ok());
  EXPECT_EQ(replay.error().code, failed.error().code);
  EXPECT_EQ(replay.error().code, failed.error().code);
  AdvanceAndRecord(2 * kDelay);
  EXPECT_EQ(Observe().latest_sample, started.latest_sample);
  const auto fresh = StartSimulation(Simulation("node", 2U, core::NodeAttemptNumber(7U), true));
  ASSERT_TRUE(fresh.ok()) << fresh.error().code;
  EXPECT_EQ(Observe().latest_sample->publication.value, true);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence,
            started.latest_sample->publication.source_sequence + 1U);
}

TEST_F(HostIoSignalRuntimeTest,
       ActualIngressOverflowRetainsFailedStartWithoutModelRollbackOrReplay) {
  Build();
  {
    auto delivery = driver->AcquireDelivery();
    // The actual bounded ingress fills without its queued drain running.
    // The subsequent start's model write can precede an actual publish error.
    for (std::size_t i = 0U; i < 65U; ++i)
      ASSERT_TRUE(driver->SetMockValueLocked(signal(), true).ok());
  }
  const auto request = Simulation("node", 1U, core::NodeAttemptNumber(8U), false);
  const auto failed = StartSimulation(request);
  ASSERT_FALSE(failed.ok());
  const auto manual = Set(true);
  ASSERT_TRUE(manual.ok());
  EXPECT_TRUE(manual.value().model_value);
  const auto after_manual = Observe();
  const auto replay = StartSimulation(request);
  ASSERT_FALSE(replay.ok());
  EXPECT_EQ(replay.error().code, failed.error().code);
  EXPECT_EQ(replay.error().code, failed.error().code);
  EXPECT_EQ(replay.error().details, failed.error().details);
  AdvanceAndRecord(2 * kDelay);
  EXPECT_EQ(Observe().cursor, after_manual.cursor);
  EXPECT_EQ(Observe().latest_sample, after_manual.latest_sample);
}

TEST_F(HostIoSignalRuntimeTest,
       MoreThanSixteenAliasesCoalesceOneInputAndConflictsAreEffectFree) {
  Build();
  auto request = Simulation();
  request.signals.clear();
  for (std::size_t i = 0U; i < 17U; ++i)
    request.signals.push_back(
        {{core::ControllableComponentId("alias." + std::to_string(100U + i)),
          "ready"}, false,
         core::ProgramMockSimulationChangeDTO{250U, true}});
  const auto started = StartSimulation(request, 1U);
  ASSERT_TRUE(started.ok()) << started.error().code;
  ASSERT_EQ(started.value().signals.size(), 17U);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 2U);
  AdvanceAndRecord(kDelay);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 3U);
  EXPECT_EQ(Observe().latest_sample->publication.value, true);
  auto conflicting = request;
  conflicting.scope.node.node_attempt_id = core::NodeAttemptNumber(2U);
  conflicting.scope.node_start_index = 2U;
  conflicting.signals.back().start_value = true;
  const auto before = Observe();
  const auto rejected = StartSimulation(conflicting, 1U);
  ASSERT_FALSE(rejected.ok());
  EXPECT_EQ(rejected.error().code, "mock_simulation_invalid");
  EXPECT_EQ(Observe().cursor, before.cursor);
  EXPECT_EQ(Observe().latest_sample, before.latest_sample);
}

TEST_F(HostIoSignalRuntimeTest,
       ZeroOffsetPublishesInitialThenChangeAndFullWidthIndexDoesNotWrap) {
  Build();
  const auto request =
      Simulation("node", std::numeric_limits<std::uint64_t>::max(), core::NodeAttemptNumber(9U),
                 false, core::ProgramMockSimulationChangeDTO{0U, true});
  const auto started = StartSimulation(request, 1U);
  ASSERT_TRUE(started.ok());
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 3U);
  EXPECT_EQ(Observe().latest_sample->publication.value, true);
  const auto replay = StartSimulation(request, 1U);
  ASSERT_TRUE(replay.ok());
  EXPECT_EQ(replay.value(), started.value());
  auto wrapped = request;
  wrapped.scope.node_start_index = 0U;
  wrapped.scope.node.node_attempt_id = core::NodeAttemptNumber(2U);
  EXPECT_FALSE(StartSimulation(wrapped, 1U).ok());
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 3U);
}

TEST_F(HostIoSignalRuntimeTest,
       BadProofAndClockOverflowRejectAllRowsBeforeAnyEffect) {
  Build();
  const auto request = Simulation("node", 1U, core::NodeAttemptNumber(10U), true);
  ASSERT_TRUE(InitializeSimulationRun(request.scope).ok());
  const auto observed = Observe();
  std::vector<core::ResolvedProgramMockSimulationSignalDTO> wrong{
      {signal(), core::ContentDigest("sha256:" + std::string(64U, 'f')),
       observed.cursor.catalog_generation, observed.installed_incarnation}};
  EXPECT_FALSE(
      runtime->StartProgramNodeMockSimulation(request, wrong, 1U).ok());
  EXPECT_EQ(Observe().cursor, observed.cursor);
  auto overflow = request;
  overflow.signals.front().change->after_ms =
      std::numeric_limits<std::uint64_t>::max();
  EXPECT_FALSE(StartSimulation(overflow, 1U).ok());
  EXPECT_EQ(Observe().cursor, observed.cursor);
  clock->set(std::numeric_limits<core::TimePoint>::max() - 1);
  EXPECT_FALSE(StartSimulation(request, 1U).ok());
  EXPECT_EQ(Observe().cursor, observed.cursor);
  clock->set(0);
  const auto valid = StartSimulation(request, 1U);
  ASSERT_TRUE(valid.ok()); // effect-free errors did not consume this identity
  const auto cursor = Observe().cursor;
  EXPECT_FALSE(StartSimulation(Simulation("other"), 1U).ok());
  EXPECT_EQ(Observe().cursor, cursor);
}

TEST_F(HostIoSignalRuntimeTest,
       DisableCancelsItsPendingChangeButExactReplayKeepsOriginalReceipt) {
  Build();
  const auto request = Simulation();
  const auto first = StartSimulation(request);
  ASSERT_TRUE(first.ok());
  Step(core::ComponentAction::kDisable);
  ASSERT_TRUE(runtime->DrainPending().ok());
  EXPECT_EQ(Observe().availability, core::IoSignalAvailability::kUnavailable);
  const auto before = Observe();
  const auto replay = StartSimulation(request);
  ASSERT_TRUE(replay.ok());
  EXPECT_EQ(replay.value(), first.value());
  AdvanceAndRecord(2 * kDelay);
  EXPECT_EQ(Observe().latest_sample, before.latest_sample);
  EXPECT_EQ(Observe().cursor, before.cursor);
  EXPECT_FALSE(StartSimulation(Simulation("node", 2U, core::NodeAttemptNumber(11U))).ok());
}

TEST_F(HostIoSignalRuntimeTest,
       NodeEndCancelsPendingChangeKeepsAppliedValueAndOriginalReplay) {
  Build();
  const auto request =
      Simulation("node", 1U, core::NodeAttemptNumber(12U), true,
                 core::ProgramMockSimulationChangeDTO{250U, false});
  const auto started = StartSimulation(request, 1U);
  ASSERT_TRUE(started.ok());
  ASSERT_EQ(Observe().latest_sample->publication.value, true);
  const auto applied = Observe();
  ASSERT_TRUE(runtime->EndProgramNodeMockSimulation(request.scope, 1U).ok());
  ASSERT_TRUE(runtime->EndProgramNodeMockSimulation(request.scope, 1U).ok());
  AdvanceAndRecord(2 * kDelay);
  EXPECT_EQ(Observe().latest_sample, applied.latest_sample);
  EXPECT_EQ(Observe().cursor, applied.cursor);
  const auto replay = StartSimulation(request, 1U);
  ASSERT_TRUE(replay.ok());
  EXPECT_EQ(replay.value(), started.value());
  AdvanceAndRecord(3 * kDelay);
  EXPECT_EQ(Observe().cursor, applied.cursor);
}

TEST_F(HostIoSignalRuntimeTest,
       OlderNodeEndIsInertAndConflictingAttemptCannotCancelNewerWork) {
  Build();
  const auto old = Simulation("node", 1U, core::NodeAttemptNumber(13U), false);
  ASSERT_TRUE(StartSimulation(old, 1U).ok());
  const auto current =
      Simulation("node", 2U, core::NodeAttemptNumber(14U), true,
                 core::ProgramMockSimulationChangeDTO{250U, false});
  const auto started = StartSimulation(current, 1U);
  ASSERT_TRUE(started.ok());
  const auto before_end = Observe();
  ASSERT_TRUE(runtime->EndProgramNodeMockSimulation(old.scope, 1U).ok());
  auto conflict = current.scope;
  conflict.node.node_attempt_id = core::NodeAttemptNumber(99U);
  const auto rejected = runtime->EndProgramNodeMockSimulation(conflict, 1U);
  ASSERT_FALSE(rejected.ok());
  EXPECT_EQ(rejected.error().code, "mock_simulation_stale");
  auto foreign_authority = old.scope;
  foreign_authority.program_binding_id =
      core::ProgramBindingId("foreign-binding");
  EXPECT_FALSE(
      runtime->EndProgramNodeMockSimulation(foreign_authority, 1U).ok());
  EXPECT_EQ(Observe().cursor, before_end.cursor);
  AdvanceAndRecord(kDelay);
  EXPECT_EQ(Observe().latest_sample->publication.value, false);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence,
            before_end.latest_sample->publication.source_sequence + 1U);
  ASSERT_TRUE(runtime->EndProgramNodeMockSimulation(current.scope, 1U).ok());
  const auto replay = StartSimulation(current, 1U);
  ASSERT_TRUE(replay.ok());
  EXPECT_EQ(replay.value(), started.value());
}

TEST_F(HostIoSignalRuntimeTest,
       EndBeforeStartRetainsOnlyRealScopeAndPreventsLateResurrection) {
  Build();
  const auto never_started =
      Simulation("never-started", 3U, core::NodeAttemptNumber(15U), true);
  const auto untouched = Observe();
  ASSERT_TRUE(
      runtime->EndProgramNodeMockSimulation(never_started.scope, 2U).ok());
  const auto first_delayed = StartSimulation(never_started, 2U);
  ASSERT_FALSE(first_delayed.ok());
  EXPECT_EQ(first_delayed.error().code, "mock_simulation_ended");
  EXPECT_EQ(Observe().cursor, untouched.cursor);
  const auto earlier = Simulation("node", 1U, core::NodeAttemptNumber(16U), false);
  ASSERT_TRUE(StartSimulation(earlier, 2U).ok());
  const auto unseen = Simulation("node", 3U, core::NodeAttemptNumber(17U), true);
  const auto before_end = Observe();
  ASSERT_TRUE(runtime->EndProgramNodeMockSimulation(unseen.scope, 2U).ok());
  ASSERT_TRUE(runtime->EndProgramNodeMockSimulation(unseen.scope, 2U).ok());
  const auto delayed_start = StartSimulation(unseen, 2U);
  ASSERT_FALSE(delayed_start.ok());
  EXPECT_EQ(delayed_start.error().code, "mock_simulation_ended");
  EXPECT_FALSE(StartSimulation(earlier, 2U).ok());
  const auto another_node = Simulation("other", 1U, core::NodeAttemptNumber(18U));
  EXPECT_FALSE(
      runtime->EndProgramNodeMockSimulation(another_node.scope, 2U).ok());
  AdvanceAndRecord(2 * kDelay);
  EXPECT_EQ(Observe().cursor, before_end.cursor);
  EXPECT_EQ(Observe().latest_sample, before_end.latest_sample);
  const auto next = StartSimulation(
      Simulation("node", 4U, core::NodeAttemptNumber(19U), true, std::nullopt), 2U);
  ASSERT_TRUE(next.ok());
  EXPECT_EQ(Observe().latest_sample->publication.value, true);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence,
            before_end.latest_sample->publication.source_sequence + 1U);
}

TEST_F(HostIoSignalRuntimeTest,
       RunClockRequiresExplicitInitialContextAndOrdersFullWidthRevisions) {
  Build();
  const auto request = Simulation();
  const auto before = Observe();
  const auto missing = StartSimulation(request, 1U, false);
  ASSERT_FALSE(missing.ok());
  EXPECT_EQ(missing.error().code, "mock_simulation_run_context_required");
  EXPECT_EQ(Observe().cursor, before.cursor);
  ASSERT_TRUE(InitializeSimulationRun(request.scope).ok());
  ASSERT_TRUE(StartSimulation(request, 1U).ok());
  const auto maximum = std::numeric_limits<std::uint64_t>::max();
  ASSERT_TRUE(SetRunPaused(request.scope, maximum, false).ok());
  ASSERT_TRUE(SetRunPaused(request.scope, maximum, false).ok());
  const auto conflict = SetRunPaused(request.scope, maximum, true);
  ASSERT_FALSE(conflict.ok());
  EXPECT_EQ(conflict.error().code, "mock_simulation_stale");
  ASSERT_TRUE(SetRunPaused(request.scope, maximum - 1U, true).ok());
  auto foreign = request.scope;
  foreign.program_binding_id = core::ProgramBindingId("foreign-binding");
  EXPECT_FALSE(SetRunPaused(foreign, maximum, false).ok());
  EXPECT_FALSE(SetRunPaused(request.scope, 0U, false).ok());
  AdvanceAndRecord(kDelay);
  EXPECT_EQ(Observe().latest_sample->publication.value, true);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 3U);
}

TEST_F(HostIoSignalRuntimeTest,
       ProgramHaltFreezesRemainingDelayAndReplayDoesNotRefreshIt) {
  Build();
  const auto request = Simulation();
  const auto started = StartSimulation(request, 1U);
  ASSERT_TRUE(started.ok());
  Advance(100'000'000);
  ASSERT_TRUE(SetRunPaused(request.scope, 2U, true).ok());
  AdvanceAndRecord(1'000'000'000);
  EXPECT_EQ(Observe().latest_sample->publication.value, false);
  ASSERT_TRUE(Set(true).ok()); // manual toggle is still live while halted
  EXPECT_EQ(Observe().latest_sample->publication.value, true);
  ASSERT_TRUE(
      Set(false).ok()); // a later manual toggle also leaves the timer intact
  const auto paused = Observe();
  ASSERT_TRUE(SetRunPaused(request.scope, 2U, true).ok());
  ASSERT_TRUE(
      SetRunPaused(request.scope, 1U, false).ok()); // old packet is inert
  EXPECT_FALSE(SetRunPaused(request.scope, 2U, false).ok());
  EXPECT_EQ(Observe().cursor, paused.cursor);
  ASSERT_TRUE(SetRunPaused(request.scope, 3U, false).ok());
  Advance(1'100'000'000);
  ASSERT_TRUE(SetRunPaused(request.scope, 3U, false).ok()); // accepted replay
  const auto replay = StartSimulation(request, 1U);
  ASSERT_TRUE(replay.ok());
  EXPECT_EQ(replay.value(), started.value());
  AdvanceAndRecord(1'149'999'999);
  EXPECT_EQ(Observe().cursor, paused.cursor);
  AdvanceAndRecord(1'150'000'000);
  EXPECT_EQ(Observe().latest_sample->publication.value, true);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence,
            paused.latest_sample->publication.source_sequence + 1U);
  EXPECT_EQ(Observe().latest_sample->received_at_ns, 1'150'000'000);
}

TEST_F(HostIoSignalRuntimeTest,
       EndAndActualDisableClearPausedChangesWithoutResumeResurrection) {
  Build();
  const auto ended =
      Simulation("ended", 1U, core::NodeAttemptNumber(20U), true,
                 core::ProgramMockSimulationChangeDTO{250U, false});
  const auto original = StartSimulation(ended);
  ASSERT_TRUE(original.ok());
  Advance(100'000'000);
  ASSERT_TRUE(SetRunPaused(ended.scope, 2U, true).ok());
  ASSERT_TRUE(runtime->EndProgramNodeMockSimulation(ended.scope, 2U).ok());
  const auto applied = Observe();
  Advance(1'000'000'000);
  ASSERT_TRUE(SetRunPaused(ended.scope, 3U, false).ok());
  AdvanceAndRecord(2'000'000'000);
  EXPECT_EQ(Observe().cursor, applied.cursor);
  EXPECT_EQ(Observe().latest_sample->publication.value, true);
  const auto replay = StartSimulation(ended);
  ASSERT_TRUE(replay.ok());
  EXPECT_EQ(replay.value(), original.value());
  const auto disabled = Simulation("disabled", 1U, core::NodeAttemptNumber(21U), false);
  ASSERT_TRUE(StartSimulation(disabled).ok());
  Advance(2'100'000'000);
  ASSERT_TRUE(SetRunPaused(disabled.scope, 4U, true).ok());
  Step(core::ComponentAction::kDisable);
  ASSERT_TRUE(runtime->DrainPending().ok());
  const auto closed = Observe();
  EXPECT_EQ(closed.availability, core::IoSignalAvailability::kUnavailable);
  ASSERT_TRUE(SetRunPaused(disabled.scope, 5U, false).ok());
  AdvanceAndRecord(3'000'000'000);
  EXPECT_EQ(Observe().availability, core::IoSignalAvailability::kUnavailable);
  EXPECT_EQ(Observe().cursor, closed.cursor);
  EXPECT_EQ(Observe().latest_sample, closed.latest_sample);
}

TEST_F(HostIoSignalRuntimeTest,
       FailedResumePreparationKeepsPauseAndIdenticalRevisionCanRetry) {
  auto injected =
      std::make_shared<DequeuedFailureNodeScriptScheduler>(scheduler);
  Build(false, "installation.1", injected);
  const auto request = Simulation();
  const auto original = StartSimulation(request, 1U);
  ASSERT_TRUE(original.ok());
  Advance(100'000'000);
  ASSERT_TRUE(SetRunPaused(request.scope, 2U, true).ok());
  const auto before = Observe();
  injected->fail_dequeued = true;
  const auto failed = SetRunPaused(request.scope, 3U, false);
  ASSERT_FALSE(failed.ok());
  EXPECT_EQ(failed.error().code, "mock_simulation_resume_not_applied");
  ASSERT_EQ(injected->completed.wait_for(std::chrono::seconds(2)),
            std::future_status::ready);
  EXPECT_NO_THROW(injected->completed.get());
  AdvanceAndRecord(1'000'000'000);
  EXPECT_EQ(Observe().cursor, before.cursor);
  // The exact failed packet was never accepted. Same revision/body may retry;
  // the old accepted pause and remaining 150 ms were preserved, not refreshed.
  ASSERT_TRUE(SetRunPaused(request.scope, 3U, false).ok());
  Advance(1'100'000'000);
  ASSERT_TRUE(SetRunPaused(request.scope, 3U, false).ok());
  EXPECT_FALSE(SetRunPaused(request.scope, 3U, true).ok());
  AdvanceAndRecord(1'149'999'999);
  EXPECT_EQ(Observe().cursor, before.cursor);
  AdvanceAndRecord(1'150'000'000);
  EXPECT_EQ(Observe().latest_sample->publication.value, true);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence,
            before.latest_sample->publication.source_sequence + 1U);
  const auto replay = StartSimulation(request, 1U);
  ASSERT_TRUE(replay.ok());
  EXPECT_EQ(replay.value(), original.value());
}

TEST_F(HostIoSignalRuntimeTest,
       NewPausedStartAppliesInitialAndHoldsAllChangesIncludingZeroUntilResume) {
  Build();
  const auto positive =
      Simulation("positive", 1U, core::NodeAttemptNumber(22U), true,
                 core::ProgramMockSimulationChangeDTO{250U, false});
  ASSERT_TRUE(InitializeSimulationRun(positive.scope).ok());
  Advance(100'000'000);
  ASSERT_TRUE(SetRunPaused(positive.scope, 2U, true).ok());
  Advance(200'000'000);
  const auto started = StartSimulation(positive, 2U);
  ASSERT_TRUE(started.ok());
  EXPECT_EQ(started.value().started_at_ns, 200'000'000);
  EXPECT_EQ(Observe().latest_sample->publication.value, true);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 2U);
  Advance(1'000'000'000);
  const auto replay_while_paused = StartSimulation(positive, 2U);
  ASSERT_TRUE(replay_while_paused.ok());
  EXPECT_EQ(replay_while_paused.value(), started.value());
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 2U);
  ASSERT_TRUE(SetRunPaused(positive.scope, 3U, false).ok());
  AdvanceAndRecord(1'249'999'999);
  EXPECT_EQ(Observe().latest_sample->publication.value, true);
  AdvanceAndRecord(1'250'000'000);
  EXPECT_EQ(Observe().latest_sample->publication.value, false);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 3U);

  ASSERT_TRUE(SetRunPaused(positive.scope, 4U, true).ok());
  const auto zero = Simulation("zero", 1U, core::NodeAttemptNumber(23U), false,
                               core::ProgramMockSimulationChangeDTO{0U, true});
  const auto zero_started = StartSimulation(zero, 2U);
  ASSERT_TRUE(zero_started.ok());
  EXPECT_EQ(Observe().latest_sample->publication.value, false);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 4U);
  AdvanceAndRecord(2'000'000'000);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 4U);
  ASSERT_TRUE(SetRunPaused(zero.scope, 5U, false).ok());
  // The actual queued scheduler runs zero remaining delay only after Resume.
  AdvanceAndRecord(2'000'000'000);
  EXPECT_EQ(Observe().latest_sample->publication.value, true);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 5U);
  const auto zero_replay = StartSimulation(zero, 2U);
  ASSERT_TRUE(zero_replay.ok());
  EXPECT_EQ(zero_replay.value(), zero_started.value());
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 5U);
}

TEST_F(HostIoSignalRuntimeTest,
       FirstActualPausedContextHoldsNewZeroChangeUntilResume) {
  Build();
  const auto request =
      Simulation("first-paused", 1U, core::NodeAttemptNumber(24U),
                 false, core::ProgramMockSimulationChangeDTO{0U, true});
  const auto before = Observe();
  ASSERT_TRUE(SetRunPaused(request.scope, 7U, true).ok());
  EXPECT_EQ(Observe().cursor,
            before.cursor); // clock receipt is no source write
  const auto started = StartSimulation(request, 1U, false);
  ASSERT_TRUE(started.ok());
  EXPECT_EQ(Observe().latest_sample->publication.value, false);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 2U);
  AdvanceAndRecord(1'000'000'000);
  const auto replay = StartSimulation(request, 1U, false);
  ASSERT_TRUE(replay.ok());
  EXPECT_EQ(replay.value(), started.value());
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 2U);
  ASSERT_TRUE(SetRunPaused(request.scope, 8U, false).ok());
  AdvanceAndRecord(1'000'000'000);
  EXPECT_EQ(Observe().latest_sample->publication.value, true);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 3U);
}

TEST_F(HostIoSignalRuntimeTest,
       HeldMaskAndRunHaltAreIndependentCausesWithOneRemainingDelay) {
  Build();
  const auto request = Simulation();
  const auto original = StartSimulation(request, 1U);
  ASSERT_TRUE(original.ok());
  Advance(100'000'000);
  ASSERT_TRUE(SetRunPaused(request.scope, 2U, false,
                           {core::ProgramNodeInstanceId("node")})
                  .ok());
  const auto held = Observe();
  Advance(200'000'000);
  ASSERT_TRUE(SetRunPaused(request.scope, 3U, true,
                           {core::ProgramNodeInstanceId("node")})
                  .ok());
  Advance(300'000'000);
  ASSERT_TRUE(SetRunPaused(request.scope, 4U, true, {}).ok());
  Advance(400'000'000);
  ASSERT_TRUE(SetRunPaused(request.scope, 5U, true,
                           {core::ProgramNodeInstanceId("node")})
                  .ok());
  Advance(1'000'000'000);
  ASSERT_TRUE(SetRunPaused(request.scope, 6U, false,
                           {core::ProgramNodeInstanceId("node")})
                  .ok());
  EXPECT_EQ(Observe().cursor, held.cursor);
  Advance(1'100'000'000);
  ASSERT_TRUE(SetRunPaused(request.scope, 7U, false, {}).ok());
  AdvanceAndRecord(1'249'999'999);
  EXPECT_EQ(Observe().cursor, held.cursor);
  AdvanceAndRecord(1'250'000'000);
  EXPECT_EQ(Observe().latest_sample->publication.value, true);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence,
            held.latest_sample->publication.source_sequence + 1U);
  EXPECT_EQ(Observe().latest_sample->received_at_ns, 1'250'000'000);
  const auto completed = Observe();
  // A held notification arriving after an actual change never undoes it.
  ASSERT_TRUE(SetRunPaused(request.scope, 8U, false,
                           {core::ProgramNodeInstanceId("node")})
                  .ok());
  EXPECT_EQ(Observe().cursor, completed.cursor);
  const auto replay = StartSimulation(request, 1U);
  ASSERT_TRUE(replay.ok());
  EXPECT_EQ(replay.value(), original.value());
}

TEST_F(HostIoSignalRuntimeTest,
       FreshStartsSampleCompleteHeldMaskAndEndNeverRearmsChanges) {
  Build();
  const auto request =
      Simulation("future", 1U, core::NodeAttemptNumber(25U), true,
                 core::ProgramMockSimulationChangeDTO{0U, false});
  ASSERT_TRUE(SetRunPaused(request.scope, 1U, false,
                           {core::ProgramNodeInstanceId("future"),
                            core::ProgramNodeInstanceId("unused")})
                  .ok());
  // This plain service fixture trusts captured node IDs. The actual Kernel
  // validates them; mask-only nodes create no runtime entry or fake START.
  const auto first = StartSimulation(request, 2U, false);
  ASSERT_TRUE(first.ok());
  EXPECT_EQ(Observe().latest_sample->publication.value, true);
  AdvanceAndRecord(1'000'000'000);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 2U);
  ASSERT_TRUE(runtime->EndProgramNodeMockSimulation(request.scope, 2U).ok());
  ASSERT_TRUE(SetRunPaused(request.scope, 2U, false, {}).ok());
  AdvanceAndRecord(2'000'000'000);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 2U);
  const auto historical = StartSimulation(request, 2U, false);
  ASSERT_TRUE(historical.ok());
  EXPECT_EQ(historical.value(), first.value());

  ASSERT_TRUE(SetRunPaused(request.scope, 3U, false,
                           {core::ProgramNodeInstanceId("future")})
                  .ok());
  const auto newer = Simulation("future", 2U, core::NodeAttemptNumber(26U), false,
                                core::ProgramMockSimulationChangeDTO{0U, true});
  const auto started = StartSimulation(newer, 2U, false);
  ASSERT_TRUE(started.ok());
  EXPECT_EQ(Observe().latest_sample->publication.value, false);
  AdvanceAndRecord(3'000'000'000);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 3U);
  ASSERT_TRUE(SetRunPaused(newer.scope, 4U, false, {}).ok());
  AdvanceAndRecord(3'000'000'000);
  EXPECT_EQ(Observe().latest_sample->publication.value, true);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence, 4U);
}

TEST_F(HostIoSignalRuntimeTest,
       CombinedSnapshotOrderingRejectsMaskConflictsWithoutRefreshingDelay) {
  Build();
  const auto request = Simulation();
  ASSERT_TRUE(SetRunPaused(request.scope, 3U, false,
                           {core::ProgramNodeInstanceId("node")})
                  .ok());
  ASSERT_TRUE(StartSimulation(request, 1U, false).ok());
  const auto held = Observe();
  ASSERT_TRUE(SetRunPaused(request.scope, 3U, false,
                           {core::ProgramNodeInstanceId("node")})
                  .ok());
  const auto conflict = SetRunPaused(request.scope, 3U, false, {});
  ASSERT_FALSE(conflict.ok());
  EXPECT_EQ(conflict.error().code, "mock_simulation_stale");
  ASSERT_TRUE(SetRunPaused(request.scope, 2U, false, {}).ok());
  const auto duplicate = SetRunPaused(request.scope, 4U, false,
                                      {core::ProgramNodeInstanceId("node"),
                                       core::ProgramNodeInstanceId("node")});
  ASSERT_FALSE(duplicate.ok());
  EXPECT_EQ(duplicate.error().code, "mock_simulation_invalid");
  const auto unsorted = SetRunPaused(
      request.scope, 4U, false,
      {core::ProgramNodeInstanceId("z"), core::ProgramNodeInstanceId("a")});
  EXPECT_FALSE(unsorted.ok());
  const auto overlong =
      SetRunPaused(request.scope, 4U, false,
                   {core::ProgramNodeInstanceId(std::string(129U, 'x'))});
  ASSERT_FALSE(overlong.ok());
  EXPECT_EQ(overlong.error().code, "mock_simulation_invalid");
  const auto embedded_nul = SetRunPaused(
      request.scope, 4U, false,
      {core::ProgramNodeInstanceId(std::string("node\0suffix", 11U))});
  ASSERT_FALSE(embedded_nul.ok());
  EXPECT_EQ(embedded_nul.error().code, "mock_simulation_invalid");
  AdvanceAndRecord(1'000'000'000);
  EXPECT_EQ(Observe().cursor, held.cursor);
  ASSERT_TRUE(SetRunPaused(request.scope, 4U, false, {}).ok());
  Advance(1'100'000'000);
  ASSERT_TRUE(SetRunPaused(request.scope, 4U, false, {}).ok());
  ASSERT_TRUE(SetRunPaused(request.scope, 3U, true,
                           {core::ProgramNodeInstanceId("node")})
                  .ok());
  AdvanceAndRecord(1'249'999'999);
  EXPECT_EQ(Observe().cursor, held.cursor);
  AdvanceAndRecord(1'250'000'000);
  EXPECT_EQ(Observe().latest_sample->publication.value, true);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence,
            held.latest_sample->publication.source_sequence + 1U);
}

TEST_F(HostIoSignalRuntimeTest,
       FailedMixedHeldUpdateKeepsWholeAcceptedSnapshotForIdenticalRetry) {
  auto injected =
      std::make_shared<DequeuedFailureNodeScriptScheduler>(scheduler);
  Build(false, "installation.1", injected);
  const auto left = Simulation("left", 1U, core::NodeAttemptNumber(27U), false);
  const auto right =
      Simulation("right", 1U, core::NodeAttemptNumber(28U), true,
                 core::ProgramMockSimulationChangeDTO{400U, false});
  ASSERT_TRUE(
      SetRunPaused(left.scope, 1U, false, {core::ProgramNodeInstanceId("left")})
          .ok());
  const auto left_started = StartSimulation(left, 2U, false);
  ASSERT_TRUE(left_started.ok());
  ASSERT_TRUE(StartSimulation(right, 2U, false).ok());
  const auto before = Observe();
  Advance(100'000'000);
  injected->fail_dequeued = true;
  // This one snapshot would resume left and pause right. Preparation failure
  // must leave BOTH previous effective clock states and the revision intact.
  const auto failed = SetRunPaused(left.scope, 2U, false,
                                   {core::ProgramNodeInstanceId("right")});
  ASSERT_FALSE(failed.ok());
  EXPECT_EQ(failed.error().code, "mock_simulation_resume_not_applied");
  ASSERT_EQ(injected->completed.wait_for(std::chrono::seconds(2)),
            std::future_status::ready);
  EXPECT_NO_THROW(injected->completed.get());
  AdvanceAndRecord(399'999'999);
  EXPECT_EQ(Observe().cursor, before.cursor);
  AdvanceAndRecord(400'000'000);
  EXPECT_EQ(Observe().latest_sample->publication.value, false);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence,
            before.latest_sample->publication.source_sequence + 1U);
  Advance(500'000'000);
  ASSERT_TRUE(SetRunPaused(left.scope, 2U, false,
                           {core::ProgramNodeInstanceId("right")})
                  .ok());
  const auto right_completed = Observe();
  AdvanceAndRecord(749'999'999);
  EXPECT_EQ(Observe().cursor, right_completed.cursor);
  AdvanceAndRecord(750'000'000);
  EXPECT_EQ(Observe().latest_sample->publication.value, true);
  EXPECT_EQ(Observe().latest_sample->publication.source_sequence,
            right_completed.latest_sample->publication.source_sequence + 1U);
  const auto replay = StartSimulation(left, 2U, false);
  ASSERT_TRUE(replay.ok());
  EXPECT_EQ(replay.value(), left_started.value());
}

// OD-511 (a), ERROR-BOUNDS §2.2: the F4's rule rows are armed by node rules
// too. A cell whose only rule is a node rule (no global rule: `rules` = 0)
// still sizes its row's evidence (`rule_inputs`) and keys (`rule_read_keys`).
std::shared_ptr<const core::CheckedIoCondition> TwoSignalsAndAKey() {
  core::IoConditionDefinitionDTO definition;
  definition.inputs.push_back({core::IoSignalId{core::ControllableComponentId("plc"), "a"},
                               core::IoConditionValueKind::kBoolean});
  definition.inputs.push_back({core::IoSignalId{core::ControllableComponentId("plc"), "b"},
                               core::IoConditionValueKind::kBoolean});
  definition.inputs.push_back({core::IoConditionBlackboardKeyDTO{"part_lost"}, core::IoConditionValueKind::kBoolean});
  definition.nodes.emplace_back(std::in_place_type<core::IoConditionCompareDTO>, core::IoConditionComparison::kEqual,
                                core::IoConditionInputReferenceDTO{0U}, core::IoConditionInputReferenceDTO{1U});
  definition.nodes.emplace_back(std::in_place_type<core::IoConditionCompareDTO>, core::IoConditionComparison::kEqual,
                                core::IoConditionInputReferenceDTO{2U}, core::IoConditionValueDTO{true});
  definition.nodes.emplace_back(std::in_place_type<core::IoConditionAllDTO>, std::vector<std::size_t>{0U, 1U});
  auto checked = core::CheckIoCondition(std::move(definition), {3U, 3U, 2U, 2U, 128U, 128U});
  if (!checked.ok())
    return {};
  return std::make_shared<const core::CheckedIoCondition>(std::move(checked.value()));
}

TEST(HostRuleCapacities, ANodeRuleAloneSizesTheRowsEvidence) {
  const auto condition = TwoSignalsAndAKey();
  ASSERT_NE(condition, nullptr);
  HostRuleCapacities capacities;
  CountRule(condition.get(), {}, capacities);
  // Two matched samples; at most the two signal sources plus the
  // Program-values source as cursors and losses.
  EXPECT_EQ(capacities.rule_inputs, 3U);
  EXPECT_EQ(capacities.rule_read_keys, 1U);
}

TEST(HostRuleCapacities, TheLargestRuleSetsEachCapacity) {
  HostRuleCapacities capacities;
  const std::vector<std::string> waiting{"x", "y"};
  CountRule(nullptr, waiting, capacities);  // a global rule waiting for its Program keys
  EXPECT_EQ(capacities.rule_inputs, 1U);
  EXPECT_EQ(capacities.rule_read_keys, 2U);
  CountRule(TwoSignalsAndAKey().get(), {}, capacities);
  EXPECT_EQ(capacities.rule_inputs, 3U);
  EXPECT_EQ(capacities.rule_read_keys, 2U);
}

// OD-550 (4): the I/O ingress writes one recorder row {stamp, index, value}
// per observed change of a signal, in its component's I/O section; a
// repeated value writes none.
TEST(HostIoSignalRuntimeRecorderTest, RecordsEachObservedValueChangeInItsComponentSection) {
  auto clock = std::make_shared<core::FakeClock>();
  auto scheduler = std::make_shared<core::ManualScheduler>();
  const auto row_for = [](const core::IoSignalId &signal) {
    core::IoSignalDescriptorDTO descriptor{signal,
                                            core::InterruptSourceId("source." + signal.name),
                                            core::IoSignalValueType::kBoolean,
                                            core::IoSignalDirection::kOutput,
                                            core::IoSignalUpdateMode::kChangeOnly,
                                            core::IoTransitionCapability::kSampledOnly,
                                            {core::IoFreshnessMode::kProviderValidity, std::nullopt},
                                            {},
                                            std::nullopt};
    descriptor.output_resource = core::ResourceId("output." + signal.name);
    descriptor.readback = true;
    deployment::IoSignalProviderConfiguration provider;
    provider.profile = "ros2_control_gpio";
    provider.topic = "/io_device/commands";
    provider.group = "digital_outputs";
    provider.interface_name = signal.name;
    provider.state = deployment::IoGpioOutputState{"/io_device/states", "digital_outputs",
                                                   signal.name, 50.0};
    return deployment::RetainedIoSignalConfiguration{
        core::RuntimeUnitId("runtime.io"), core::CommandTargetId("outputs"),
        core::ResourceRoleId(signal.name), std::move(descriptor), std::move(provider)};
  };
  const core::IoSignalId lamp{core::ControllableComponentId("io"), "lamp"};
  const core::IoSignalId horn{core::ControllableComponentId("io"), "horn"};
  auto recorder = std::make_shared<ros2_control_execution::SignalRecorder>();
  const auto fixed_bytes = recorder->RingBytes();
  auto runtime = HostIoSignalRuntime::Create(1, {}, clock, scheduler, 0U, {},
                                             {row_for(lamp), row_for(horn)}, recorder,
                                             {{lamp, 125.0}, {horn, 125.0}});
  ASSERT_NE(runtime, nullptr);
  EXPECT_EQ(recorder->RingBytes() - fixed_bytes, 3750U * 4U * sizeof(std::uint64_t));
  runtime->Start();
  clock->set(100); // every receipt stamp below is past
  const auto publish = [&](const core::IoSignalId &signal, bool value, core::TimePoint at) {
    runtime->PublishAdapterUpdates(
        "io", {{signal, core::IoSampleValidity::kValid, value, std::nullopt,
                core::IoSignalSampleSource::kDevice}},
        at);
    ASSERT_TRUE(runtime->DrainPending().ok());
  };
  publish(lamp, true, 10);
  publish(lamp, true, 20); // unchanged: no row
  publish(horn, false, 30);
  publish(lamp, false, 40);

  recorder->Trigger(ros2_control_execution::SignalTrigger::kOperatorMark, 50);
  std::vector<ros2_control_execution::SignalRecording> recordings;
  recorder->Collect(60, true, recordings);
  ASSERT_EQ(recordings.size(), 1U);
  const auto &recording = recordings.front();
  const auto block = std::find_if(recording.blocks.begin(), recording.blocks.end(),
                                  [](const auto &candidate) {
                                    return candidate.kind ==
                                           ros2_control_execution::SignalSectionKind::kIo;
                                  });
  ASSERT_NE(block, recording.blocks.end());
  EXPECT_EQ(block->name, "io");
  ASSERT_EQ(block->stride_bytes, 3U * sizeof(std::uint64_t));
  ASSERT_EQ(block->rows, 3U);
  std::vector<std::array<std::uint64_t, 3U>> rows(block->rows);
  std::memcpy(rows.data(), recording.bytes.data() + block->offset,
              rows.size() * block->stride_bytes);
  // Signals are indexed by name within their component: horn 0, lamp 1.
  EXPECT_EQ(rows[0], (std::array<std::uint64_t, 3U>{10U, 1U, 1U}));
  EXPECT_EQ(rows[1], (std::array<std::uint64_t, 3U>{30U, 0U, 0U}));
  EXPECT_EQ(rows[2], (std::array<std::uint64_t, 3U>{40U, 1U, 0U}));
  runtime->Shutdown();
}

} // namespace
} // namespace manyforge::roboplan_backend::host_detail
