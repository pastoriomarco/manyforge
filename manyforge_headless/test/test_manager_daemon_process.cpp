#include <manyforge_core/types/application_identity.hpp>
#include "../src/program_runner_publisher_fault_internal.hpp"
#include "../src/manager_local_exchange_internal.hpp"
#include <fcntl.h>
#include <gtest/gtest.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <map>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <manyforge_component_manager/durable_store_set.hpp>
#include <manyforge_component_manager/manager_apply_journal.hpp>
#include <manyforge_component_manager/execution_host_unit_admission.hpp>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/cell_admission.hpp>
#include <manyforge_core/types/request_key.hpp>
#include <manyforge_deployment/artifact_codec.hpp>
#include <manyforge_deployment/activation_content_collection.hpp>
#include <manyforge_deployment/canonical_empty_admission.hpp>
#include <manyforge_deployment/ros2_control_execution_runtime_contract.hpp>
#include <manyforge_deployment/prepared_activation_repository.hpp>
#include <manyforge_deployment/program_binding.hpp>
#include <manyforge_deployment/program_contract.hpp>
#include <manyforge_deployment/program_reference_facts.hpp>
#include <manyforge_deployment/retained_bundle.hpp>
#include <manyforge_deployment/runtime_contract_registry.hpp>
#include <manyforge_deployment/verified_retained_bundle.hpp>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>
#include <manyforge_link_schema/l2_link_generated.h>
#include <manyforge_link_schema/execution_command_generated.h>
#include <manyforge_link_schema/execution_reply_generated.h>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_private_stream/engine_link.hpp>
#include <manyforge_private_stream/engine_link_connection.hpp>
#include <manyforge_private_stream/packet_framing.hpp>
#include <manyforge_private_stream/private_stream_server.hpp>
// The test-only reader of the link schemas' canonical-JSON view.
#include "json_view.hpp"

#include "manyforge_headless/cell_admission_readiness_reducer.hpp"
#include "manyforge_headless/gateway_core.hpp"
#include <functional>
#if defined(MANYFORGE_HEADLESS_TEST_ROS_EXECUTION_HOST)
#include "manyforge_headless/gateway_events.hpp"
#include "manyforge_headless/gateway_urgent_link.hpp"
#include "manyforge_headless/owner_publication.hpp"
#include <manyforge_link_schema/urgent_control_generated.h>
// The engine's own liveness answers (the scene element table).
#include "manyforge_headless/program_link.hpp"
#include <manyforge_program_engine/cycle_owner.hpp>
#include <manyforge_program_engine/engine_liveness.hpp>
#include <manyforge_program_engine/engine_surface.hpp>
#include <manyforge_program_engine/clock.hpp>
#include <manyforge_program_engine/event_loop.hpp>
#include <manyforge_program_engine/eventfd_waiter.hpp>
#include <manyforge_program_engine/program_command_port.hpp>
#include <manyforge_program_engine/records_writer.hpp>
#include <manyforge_program_engine/run_owner.hpp>
#include <manyforge_program_engine/run_starter.hpp>
#endif

namespace manyforge::headless {
namespace {

namespace component_manager = manyforge::component_manager;
namespace content_identity = manyforge::content_identity;
namespace core = manyforge::core;
namespace deployment = manyforge::deployment;

core::ProgramCycleStatusDTO IdleCycleStatus() {
  return {4U,
          core::ProgramCycleStateDTO::kIdleAfterReset,
          std::nullopt,
          std::nullopt,
          std::nullopt,
          std::nullopt};
}

TEST(ManagerCellAdmissionReadinessReducer,
     ProjectsOnlyOwnerCurrentHealthyConvergedSettledFacts) {
  const auto reduced = ReduceManagerCellAdmissionReadiness(
      {true, IdleCycleStatus(), true, 3U, 3U, true, true, 0U, 0U, 0U});

  EXPECT_TRUE(reduced.program_cycle_status_current);
  ASSERT_TRUE(reduced.program_cycle_status.has_value());
  EXPECT_EQ(reduced.program_cycle_status->state,
            core::ProgramCycleStateDTO::kIdleAfterReset);
  EXPECT_EQ(reduced.required_component_total, 3U);
  EXPECT_EQ(reduced.required_component_current_compatible_ready_converged, 3U);
  EXPECT_TRUE(reduced.deployment_status_current);
  EXPECT_TRUE(reduced.deployment_converged);
  EXPECT_EQ(reduced.blocking_fault_count, 0U);
  EXPECT_EQ(reduced.unresolved_owner_count, 0U);
  EXPECT_EQ(reduced.unsettled_effect_count, 0U);
}

TEST(ManagerCellAdmissionReadinessReducer,
     PreservesRunningStaleFaultedAndUnsettledClosureFacts) {
  auto running = IdleCycleStatus();
  running.state = core::ProgramCycleStateDTO::kRunning;
  running.program_run_id = core::ProgramRunNumber(107U);
  running.cycle_claim_generation = core::CellAdmissionClaimGeneration(9U);
  const auto reduced = ReduceManagerCellAdmissionReadiness(
      {false, running, false, 3U, 2U, false, false, 1U, 1U, 1U});

  ASSERT_TRUE(reduced.program_cycle_status.has_value());
  EXPECT_EQ(reduced.program_cycle_status->state,
            core::ProgramCycleStateDTO::kRunning);
  EXPECT_FALSE(reduced.program_cycle_status_current);
  EXPECT_FALSE(reduced.required_component_status_current);
  EXPECT_NE(reduced.required_component_total,
            reduced.required_component_current_compatible_ready_converged);
  EXPECT_FALSE(reduced.deployment_status_current);
  EXPECT_FALSE(reduced.deployment_converged);
  EXPECT_EQ(reduced.blocking_fault_count, 1U);
  EXPECT_EQ(reduced.unresolved_owner_count, 1U);
  EXPECT_EQ(reduced.unsettled_effect_count, 1U);
}

TEST(ManagerCellAdmissionReadinessReducer,
     RunnerContactLossRequiresPreviouslyQualifiedActiveRun) {
  const auto loss = [&](const std::optional<core::ProgramCycleStatusDTO> &cycle,
                        std::string_view predicate =
                            "program_runner_liveness_probe") {
    // A fault predicate carries the Runner's own typed error; every other
    // predicate is a lost contact.
    return MakeProgramRunnerContactLoss(
        cycle, predicate,
        predicate == "program_runner_fault"
            ? std::optional(core::MakeError("program_engine_internal_error"))
            : std::nullopt);
  };
  EXPECT_FALSE(loss(std::nullopt));
  EXPECT_FALSE(loss(IdleCycleStatus()));
  auto cycle = IdleCycleStatus();
  cycle.program_run_id = core::ProgramRunNumber(107U);
  cycle.cycle_claim_generation = core::CellAdmissionClaimGeneration(9U);
  for (const auto state : {core::ProgramCycleStateDTO::kStarting,
                           core::ProgramCycleStateDTO::kRunning,
                           core::ProgramCycleStateDTO::kStopping}) {
    cycle.state = state;
    for (const auto predicate :
         {"program_runner_liveness_probe", "program_runner_liveness_renewal",
          "program_runner_reconciliation_renewal",
          "program_runner_fault"}) {
      const auto fact = loss(cycle, predicate);
      ASSERT_TRUE(fact);
      EXPECT_EQ(fact->established_cycle, cycle);
      EXPECT_EQ(fact->failure_predicate, predicate);
    }
  }
  EXPECT_FALSE(loss(cycle, "required_native_receiver_observable"));
  EXPECT_FALSE(loss(cycle, "program_runner_publication_fault"));
  cycle.state = core::ProgramCycleStateDTO::kTerminalAwaitingReset;
  cycle.terminal_or_settlement_reference =
      core::ContentDigest("sha256:" + std::string(64U, 'a'));
  EXPECT_FALSE(loss(cycle));
  cycle.state = core::ProgramCycleStateDTO::kResetting;
  EXPECT_FALSE(loss(cycle));
  cycle.state = core::ProgramCycleStateDTO::kRunning;
  cycle.terminal_or_settlement_reference.reset();
  // A lost contact carries the contact-lost code.
  const auto bounded = loss(cycle, "program_runner_liveness_probe");
  ASSERT_TRUE(bounded);
  EXPECT_EQ(bounded->error.code, core::kProgramRunnerContactLostCode);
  // A fault carries the Runner's own typed error whole.
  auto fault = core::MakeError("program_engine_internal_error");
  fault.producer = "program_runner";
  const auto faulted = MakeProgramRunnerContactLoss(
      cycle, "program_runner_fault", std::move(fault));
  ASSERT_TRUE(faulted);
  EXPECT_EQ(faulted->error.code, "program_engine_internal_error");
}

// A Runner that fails right after a run's start, before any heartbeat saw the
// run, still loses that run (its alarm and its Stop).
TEST(ManagerCellAdmissionReadinessReducer,
     RunnerLossCountsForARunNoHeartbeatHasSeen) {
  auto running = IdleCycleStatus();
  running.state = core::ProgramCycleStateDTO::kRunning;
  running.program_run_id = core::ProgramRunNumber(107U);
  running.cycle_claim_generation = core::CellAdmissionClaimGeneration(9U);
  EXPECT_FALSE(MakeProgramRunnerContactLoss(IdleCycleStatus(),
                                            "program_runner_liveness_probe"));
  const auto unseen = RunnerLossCycle(IdleCycleStatus(), running);
  EXPECT_EQ(unseen, running);
  EXPECT_TRUE(
      MakeProgramRunnerContactLoss(unseen, "program_runner_liveness_probe"));
  EXPECT_EQ(RunnerLossCycle(std::nullopt, running), running);
  // An earlier run's published cycle does not hide the new run.
  auto earlier = running;
  earlier.program_run_id = core::ProgramRunNumber(106U);
  earlier.cycle_claim_generation = core::CellAdmissionClaimGeneration(8U);
  EXPECT_EQ(RunnerLossCycle(earlier, running), running);
  // A run a heartbeat has seen ended is no loss.
  auto ended = running;
  ended.state = core::ProgramCycleStateDTO::kTerminalAwaitingReset;
  ended.terminal_or_settlement_reference =
      core::ContentDigest("sha256:" + std::string(64U, 'a'));
  EXPECT_EQ(RunnerLossCycle(ended, running), ended);
  EXPECT_FALSE(MakeProgramRunnerContactLoss(RunnerLossCycle(ended, running),
                                            "program_runner_liveness_probe"));
  // Nothing active: the published cycle stays.
  EXPECT_EQ(RunnerLossCycle(IdleCycleStatus(), std::nullopt), IdleCycleStatus());
  EXPECT_FALSE(RunnerLossCycle(std::nullopt, std::nullopt).has_value());
}

/// A P3RunnerFault (p3.fbs) in its own buffer, as the heartbeat
/// acknowledgement carries it (test-only builder).
class RunnerFaultBuffer final {
 public:
  explicit RunnerFaultBuffer(const manyforge::link::P3RunnerFaultCode code) {
    const auto details = manyforge::link::CreateP3FaultDetails(builder_);
    builder_.Finish(
        manyforge::link::CreateP3RunnerFault(builder_, code, details));
  }
  [[nodiscard]] const manyforge::link::P3RunnerFault *get() const {
    return flatbuffers::GetRoot<manyforge::link::P3RunnerFault>(
        builder_.GetBufferPointer());
  }

 private:
  flatbuffers::FlatBufferBuilder builder_;
};

TEST(ManagerProgramRunnerFault, NullableTypedErrorIsClosedAndBounded) {
  using manyforge::link::P3RunnerFaultCode;
  EXPECT_FALSE(detail::DecodeProgramRunnerFault(nullptr));
  // OD-267, OD-470 (bd) 99: the closed set of Runner-fault codes (the typed
  // enum P3RunnerFaultCode), including the link-lost codes.
  for (const auto &[code, text] :
       {std::pair{P3RunnerFaultCode::program_bbkey_publication_failed,
                  "program_bbkey_publication_failed"},
        std::pair{P3RunnerFaultCode::program_engine_internal_error,
                  "program_engine_internal_error"},
        std::pair{P3RunnerFaultCode::execution_owner_connection_lost,
                  "execution_owner_connection_lost"},
        std::pair{P3RunnerFaultCode::manager_connection_lost, "manager_connection_lost"},
        std::pair{P3RunnerFaultCode::model_receiver_connection_lost,
                  "model_receiver_connection_lost"}}) {
    const RunnerFaultBuffer fault(code);
    const auto decoded = detail::DecodeProgramRunnerFault(fault.get());
    ASSERT_TRUE(decoded);
    EXPECT_EQ(decoded->code, text);
    EXPECT_EQ(decoded->producer, "program_runner");
  }
  // A code outside the enum has no name (the verifier does not check enum
  // ranges) and is refused like any other malformed fault.
  const RunnerFaultBuffer unknown(static_cast<P3RunnerFaultCode>(200U));
  EXPECT_THROW(static_cast<void>(detail::DecodeProgramRunnerFault(unknown.get())),
               std::invalid_argument);
}

TEST(ManagerProgramRunnerFault,
     CurrentFencedPublisherIsTypedWithoutInventingRunnerDeath) {
  auto cycle = IdleCycleStatus();
  cycle.state = core::ProgramCycleStateDTO::kRunning;
  cycle.program_run_id = core::ProgramRunNumber(107U);
  cycle.cycle_claim_generation = core::CellAdmissionClaimGeneration(9U);
  const RunnerFaultBuffer buffer(
      manyforge::link::P3RunnerFaultCode::program_bbkey_publication_failed);
  const auto *fault = buffer.get();
  EXPECT_NO_THROW(detail::CheckProgramRunnerHealth(nullptr, cycle, false));
  EXPECT_THROW(detail::CheckProgramRunnerHealth(fault, cycle, false),
               std::invalid_argument);
  try {
    detail::CheckProgramRunnerHealth(fault, cycle, true);
    FAIL() << "publisher failure did not stop normal renewal progression";
  } catch (const detail::ProgramRunnerFault &error) {
    EXPECT_EQ(error.cycle(), cycle);
    EXPECT_EQ(std::string(error.what()), core::ErrorJson(error.error()));
    EXPECT_EQ(error.error().code, "program_bbkey_publication_failed");
    EXPECT_EQ(error.error().producer, "program_runner");
    const auto loss = MakeProgramRunnerContactLoss(
        cycle, "program_runner_fault", error.error());
    ASSERT_TRUE(loss);
    EXPECT_EQ(loss->established_cycle, cycle);
    EXPECT_EQ(loss->failure_predicate, "program_runner_fault");
    EXPECT_EQ(loss->error.code, "program_bbkey_publication_failed");
    // A fault predicate without its fault is no loss.
    EXPECT_FALSE(MakeProgramRunnerContactLoss(cycle, "program_runner_fault"));
  }
}

TEST(ManagerProgramRunnerFault, FencedEngineInternalErrorIsTyped) {
  auto cycle = IdleCycleStatus();
  // liveness v3: the tick-worker fault is gone (not in P3RunnerFaultCode);
  // the engine's internal error (OD-411 R19) is a fault like it.
  const RunnerFaultBuffer fault(
      manyforge::link::P3RunnerFaultCode::program_engine_internal_error);
  try {
    detail::CheckProgramRunnerHealth(fault.get(), cycle, true);
    FAIL() << "the engine's internal error did not stop normal renewal progression";
  } catch (const detail::ProgramRunnerFault &error) {
    EXPECT_EQ(error.cycle(), cycle);
    EXPECT_EQ(error.error().code, "program_engine_internal_error");
    EXPECT_EQ(std::string(error.what()), core::ErrorJson(error.error()));
  }
}

TEST(ManagerCellAdmissionReadinessReducer,
     IdleToCapturedRunDoesNotInventAnAdmissionOutage) {
  const auto before = ReduceManagerCellAdmissionReadiness(
      {true, IdleCycleStatus(), true, 3U, 3U, true, true, 0U, 0U, 0U});
  auto after = before;
  auto &cycle = *after.program_cycle_status;
  cycle.state = core::ProgramCycleStateDTO::kStarting;
  cycle.program_run_id = core::ProgramRunNumber(107U);
  EXPECT_TRUE(IsSameProgramAdmissionProgress(before, after));
  cycle.cycle_claim_generation = core::CellAdmissionClaimGeneration(9U);
  EXPECT_TRUE(IsSameProgramAdmissionProgress(before, after));
  cycle.state = core::ProgramCycleStateDTO::kRunning;
  EXPECT_TRUE(IsSameProgramAdmissionProgress(before, after));
  EXPECT_FALSE(IsSameProgramAdmissionProgress(after, before));
  for (const auto state : {core::ProgramCycleStateDTO::kStopping,
                           core::ProgramCycleStateDTO::kResetting,
                           core::ProgramCycleStateDTO::kTerminalAwaitingReset,
                           core::ProgramCycleStateDTO::kRecoveryRequired}) {
    auto changed = after;
    changed.program_cycle_status->state = state;
    EXPECT_FALSE(IsSameProgramAdmissionProgress(before, changed));
  }
  auto changed = after;
  ++changed.program_cycle_status->cycle_generation;
  EXPECT_FALSE(IsSameProgramAdmissionProgress(before, changed));
  changed = after;
  changed.blocking_fault_count = 1U;
  EXPECT_FALSE(IsSameProgramAdmissionProgress(before, changed));
  changed = after;
  changed.program_cycle_status_current = false;
  EXPECT_FALSE(IsSameProgramAdmissionProgress(before, changed));
}

// K-6: `starting` names no run until its claim; idle -> unannounced start ->
// announced start or run is forward progress, never an admission outage.
TEST(ManagerCellAdmissionReadinessReducer,
     UnannouncedStartDoesNotInventAnAdmissionOutage) {
  const auto idle = ReduceManagerCellAdmissionReadiness(
      {true, IdleCycleStatus(), true, 3U, 3U, true, true, 0U, 0U, 0U});
  auto unannounced = idle;
  unannounced.program_cycle_status->state = core::ProgramCycleStateDTO::kStarting;
  EXPECT_TRUE(IsSameProgramAdmissionProgress(idle, unannounced));
  auto announced = unannounced;
  announced.program_cycle_status->program_run_id = core::ProgramRunNumber(107U);
  announced.program_cycle_status->cycle_claim_generation =
      core::CellAdmissionClaimGeneration(9U);
  EXPECT_TRUE(IsSameProgramAdmissionProgress(unannounced, announced));
  announced.program_cycle_status->state = core::ProgramCycleStateDTO::kRunning;
  EXPECT_TRUE(IsSameProgramAdmissionProgress(unannounced, announced));
  auto claimed_unannounced = unannounced;
  claimed_unannounced.program_cycle_status->cycle_claim_generation =
      core::CellAdmissionClaimGeneration(9U);
  EXPECT_FALSE(IsSameProgramAdmissionProgress(idle, claimed_unannounced));
}

TEST(ManagerCellAdmissionReadinessReducer,
     StartingToRunningDoesNotInventAnAdmissionOutage) {
  auto starting = IdleCycleStatus();
  starting.state = core::ProgramCycleStateDTO::kStarting;
  starting.program_run_id = core::ProgramRunNumber(107U);
  auto before = ReduceManagerCellAdmissionReadiness(
      {true, starting, true, 3U, 3U, true, true, 0U, 0U, 0U});
  auto after = before;
  after.program_cycle_status->state = core::ProgramCycleStateDTO::kRunning;
  after.program_cycle_status->cycle_claim_generation =
      core::CellAdmissionClaimGeneration(9U);
  EXPECT_TRUE(IsSameProgramAdmissionProgress(before, after));
  auto claimed_starting = after;
  claimed_starting.program_cycle_status->state =
      core::ProgramCycleStateDTO::kStarting;
  EXPECT_TRUE(IsSameProgramAdmissionProgress(before, claimed_starting));
  EXPECT_TRUE(IsSameProgramAdmissionProgress(claimed_starting, after));
  auto replaced_claim = claimed_starting;
  replaced_claim.program_cycle_status->cycle_claim_generation =
      core::CellAdmissionClaimGeneration(10U);
  EXPECT_FALSE(
      IsSameProgramAdmissionProgress(claimed_starting, replaced_claim));
  for (const auto state :
       {core::ProgramCycleStateDTO::kStopping,
        core::ProgramCycleStateDTO::kResetting,
        core::ProgramCycleStateDTO::kTerminalAwaitingReset}) {
    auto changed = after;
    changed.program_cycle_status->state = state;
    EXPECT_FALSE(IsSameProgramAdmissionProgress(before, changed));
  }
  auto changed = after;
  changed.program_cycle_status->program_run_id = core::ProgramRunNumber(108U);
  EXPECT_FALSE(IsSameProgramAdmissionProgress(before, changed));
  changed = after;
  ++changed.program_cycle_status->cycle_generation;
  EXPECT_FALSE(IsSameProgramAdmissionProgress(before, changed));
  changed = after;
  changed.blocking_fault_count = 1;
  EXPECT_FALSE(IsSameProgramAdmissionProgress(before, changed));
  changed = after;
  changed.deployment_status_current = false;
  EXPECT_FALSE(IsSameProgramAdmissionProgress(before, changed));
  before.program_cycle_status_current = false;
  EXPECT_FALSE(IsSameProgramAdmissionProgress(before, after));
}

constexpr std::string_view kDeploymentRevision =
    "sha256:1111111111111111111111111111111111111111111111111111111111111111";

/// A readable request name as its wire request key (32 hex): a Manager-minted
/// internal key whose sequence hashes the name, so equal names give equal
/// keys and distinct names distinct keys.
std::string TestRequestKeyText(const std::string_view name) {
  std::uint64_t sequence = 0xcbf29ce484222325ULL;
  for (const char character : name)
    sequence = (sequence ^ static_cast<unsigned char>(character)) *
               0x100000001b3ULL;
  return core::RequestKeyText(core::RequestKey::Make(
      core::RequestKeyClass::kInternal, 0U,
      static_cast<std::uint64_t>(core::RequestKeyMinter::kManager), sequence));
}

const content_identity::CanonicalValue &
RequiredMember(const content_identity::CanonicalValue &value,
               const std::string_view name) {
  const auto *member = value.find_object_member(name);
  if (member == nullptr) {
    // Name the value searched, so a failing process run shows which
    // response lacked the member.
    throw std::runtime_error("Manager source fixture lacks " +
                             std::string(name) + " in " +
                             content_identity::canonical_json(value));
  }
  return *member;
}

#if defined(MANYFORGE_HEADLESS_TEST_ROS_EXECUTION_HOST)
/// Whether one Manager source value pairs its active publication with Apply
/// records of the same generation: the Apply that installed the active
/// configuration is among the (at most three) records, and no record names a
/// committed Apply newer than it.
bool ManagerSourceHistoryIsOneGeneration(
    const content_identity::CanonicalValue &payload) {
  const auto &transaction = RequiredMember(
      RequiredMember(RequiredMember(payload, "active"), "publication"),
      "transaction");
  const auto &records =
      RequiredMember(RequiredMember(payload, "apply"), "records").as_array();
  if (records.size() > 3U) {
    return false;
  }
  if (RequiredMember(transaction, "kind").as_string() != "named_apply") {
    return std::none_of(records.begin(), records.end(), [](const auto &record) {
      return RequiredMember(record, "committed").as_bool();
    });
  }
  const auto active = RequiredMember(transaction, "apply_id").as_number();
  bool installer = false;
  for (const auto &record : records) {
    if (!RequiredMember(record, "committed").as_bool()) {
      continue;
    }
    const auto apply_id = RequiredMember(record, "apply_id").as_number();
    if (apply_id > active) {
      return false;
    }
    installer = installer || apply_id == active;
  }
  return installer;
}
#endif

const std::string &RequiredText(const content_identity::CanonicalValue &value,
                                const std::string_view name) {
  const auto *text =
      std::get_if<std::string>(&RequiredMember(value, name).storage());
  if (text == nullptr || text->empty()) {
    throw std::runtime_error("Manager Apply metadata has invalid " +
                             std::string(name));
  }
  return *text;
}

#if defined(MANYFORGE_HEADLESS_TEST_ROS_EXECUTION_HOST)
struct RuntimeOfferProjection final {
  std::string selected;
  std::string observed;
  std::string observed_epoch;
};

RuntimeOfferProjection
ReadRuntimeOfferProjection(const content_identity::CanonicalValue &payload) {
  const auto &runtime = RequiredMember(payload, "runtime");
  const auto &desired = RequiredMember(runtime, "desired_units").as_array();
  const auto &observed = RequiredMember(runtime, "observed_units").as_array();
  if (desired.size() != 1U || observed.size() != 1U) {
    throw std::runtime_error(
        "Manager source fixture must contain one runtime projection row");
  }
  return {
      RequiredText(desired.front(), "selected_runtime_contract_offer_digest"),
      RequiredText(observed.front(), "observed_runtime_contract_offer_digest"),
      RequiredText(observed.front(), "runtime_epoch"),
  };
}

/// What generate_manager_apply_package writes for every profile: one example
/// Scenario cell (the physical candidate), Close (the Apply of the empty
/// intent), the cell-scoped canonical-empty predecessor, the fixture Program
/// and its prepared activations.
struct ManagerApplyFixtureMetadata final {
  std::string admission_filename;
  std::string cell_id;
  std::string close_deployment_revision;
  std::string close_retained_bundle_id;
  std::string physical_candidate_retained_bundle_id;
  std::string physical_deployment_revision;
  std::string predecessor_graph_revision;
  std::string predecessor_retained_bundle_id;
  /// The stored prepared activation of the physical cell for the
  /// `program_apply_fixture` Scenario.
  std::string prepared_activation_id;
  std::string program_binding_id;
  std::string program_revision;
};

ManagerApplyFixtureMetadata ReadManagerApplyFixtureMetadata(
    const std::filesystem::path &metadata_path =
        MANYFORGE_HEADLESS_TEST_MANAGER_APPLY_METADATA) {
  std::ifstream stream(metadata_path, std::ios::binary);
  if (!stream) {
    throw std::runtime_error("Manager Apply fixture metadata is absent");
  }
  const std::string bytes{std::istreambuf_iterator<char>(stream),
                          std::istreambuf_iterator<char>()};
  const auto root = deployment::parse_strict_json_model_yaml(bytes).root();
  if (!root.is_object() || root.as_object().size() != 12U ||
      content_identity::canonical_json(root) != bytes) {
    throw std::runtime_error("Manager Apply fixture metadata is invalid");
  }
  static_cast<void>(RequiredText(root, "physical_graph_revision"));
  const auto &prepared = RequiredMember(root, "prepared_activations");
  return {
      RequiredText(root, "admission_filename"),
      RequiredText(root, "cell_id"),
      RequiredText(root, "close_deployment_revision"),
      RequiredText(root, "close_retained_bundle_id"),
      RequiredText(root, "physical_candidate_retained_bundle_id"),
      RequiredText(root, "physical_deployment_revision"),
      RequiredText(root, "predecessor_graph_revision"),
      RequiredText(root, "predecessor_retained_bundle_id"),
      RequiredText(RequiredMember(prepared, "program_apply_fixture"),
                   "prepared_activation_id"),
      RequiredText(root, "program_binding_id"),
      RequiredText(root, "program_revision"),
  };
}


#endif

class DaemonDirectory final {
public:
  explicit DaemonDirectory(bool preserve_on_failure = false)
      : preserve_on_failure_(preserve_on_failure) {
    auto pattern = (std::filesystem::temp_directory_path() /
                    "manyforge-headless-daemon-XXXXXX")
                       .string();
    buffer_.assign(pattern.begin(), pattern.end());
    buffer_.push_back('\0');
    const auto *created = ::mkdtemp(buffer_.data());
    if (created == nullptr) {
      throw std::runtime_error("Manager daemon test mkdtemp failed");
    }
    root_ = created;
    std::filesystem::create_directory(manager_root());
    std::filesystem::create_directory(manager_run_root());
    std::filesystem::create_directory(execution_state_root());
    std::filesystem::create_directory(execution_run_root());
    std::filesystem::create_directory(activation_root());
    // No children by default. Real hosts need both urgent peers.
    std::ofstream(application_processes())
        << R"({"api_version":"manyforge.application_processes.v1","processes":[]})";
  }

  ~DaemonDirectory() {
    if (preserve_on_failure_ &&
        (::testing::Test::HasFailure() || std::uncaught_exceptions() > initial_uncaught_exceptions_)) {
      // One private tree per run. Never delete a previous failed run here.
      std::cerr << "Manager process failure evidence retained at " << root_
                << '\n';
      return;
    }
    std::error_code error;
    std::filesystem::remove_all(root_, error);
  }

  [[nodiscard]] std::filesystem::path manager_root() const {
    return root_ / "manager";
  }
  [[nodiscard]] std::filesystem::path execution_state_root() const {
    return root_ / "execution-state";
  }
  [[nodiscard]] std::filesystem::path execution_run_root() const {
    return root_ / "execution-run";
  }
  [[nodiscard]] std::filesystem::path manager_run_root() const {
    return root_ / "manager-run";
  }
  [[nodiscard]] std::filesystem::path socket_path() const {
    return manager_run_root() / "manager-command.sock";
  }
  /// The Manager's status stream (OD-216).
  [[nodiscard]] std::filesystem::path status_socket_path() const {
    return manager_run_root() / "manager-status.sock";
  }
  [[nodiscard]] std::filesystem::path application_processes() const {
    return root_ / "application-processes.json";
  }
  [[nodiscard]] std::filesystem::path startup_stderr() const {
    return root_ / "manager-startup.stderr";
  }
  [[nodiscard]] std::filesystem::path execution_socket_path() const {
    return execution_run_root() / "execution-command.sock";
  }
  [[nodiscard]] std::filesystem::path
  program_runner_liveness_socket_path() const {
    return manager_run_root() / "program-runner-liveness.sock";
  }
  [[nodiscard]] std::filesystem::path installed_root() const {
    return root_ / "installed";
  }
  [[nodiscard]] std::filesystem::path apply_package_root() const {
    return root_ / "apply-package";
  }
  /// Trusted activation store: the Manager admits only prepared values
  /// published here (disjoint from every install/runtime root).
  [[nodiscard]] std::filesystem::path activation_root() const {
    return root_ / "activation";
  }

private:
  std::vector<char> buffer_;
  std::filesystem::path root_;
  bool preserve_on_failure_;
  const int initial_uncaught_exceptions_{std::uncaught_exceptions()};
};

// The Manager's status stream (OD-216), read as its clients do: one
// SEQPACKET connection to `manager-status.sock`, no request; the Manager
// sends a `snapshot` frame, then one `section` frame per section with a
// value and one `scene_change` frame per record it holds, then a `section`
// frame per change, a `scene_change` frame per new record and `keepalive`
// frames per tick.
constexpr std::string_view kStatusStreamApiVersion =
    "manyforge.manager_status_stream.v5";
/// One byte above the stream's frame bound (409,600 bytes): a larger packet
/// is reported by MSG_TRUNC and refused.
constexpr std::size_t kStatusFrameBufferBytes = 409'601U;

/// One client connection to the status stream; closed on destruction.
class StatusConnection final {
public:
  explicit StatusConnection(const DaemonDirectory &directory)
      : fd_(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0)) {
    if (fd_ < 0) {
      throw std::runtime_error("Manager status client socket failed");
    }
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const auto spelling = directory.status_socket_path().string();
    if (spelling.size() >= sizeof(address.sun_path)) {
      static_cast<void>(::close(fd_));
      throw std::runtime_error("Manager status socket path is too long");
    }
    std::copy(spelling.begin(), spelling.end(), address.sun_path);
    if (::connect(fd_, reinterpret_cast<sockaddr *>(&address),
                  sizeof(address)) != 0) {
      static_cast<void>(::close(fd_));
      fd_ = -1;
    }
  }

  ~StatusConnection() {
    if (fd_ >= 0) {
      static_cast<void>(::close(fd_));
    }
  }

  StatusConnection(const StatusConnection &) = delete;
  StatusConnection &operator=(const StatusConnection &) = delete;

  /// False when no Manager listens on the status socket.
  [[nodiscard]] bool connected() const noexcept { return fd_ >= 0; }

  /// The next frame, or nullopt when none arrives by `deadline`. Throws when
  /// the Manager closed the connection or sent an invalid frame.
  [[nodiscard]] std::optional<content_identity::CanonicalValue>
  Receive(const std::chrono::steady_clock::time_point deadline) const {
    for (;;) {
      const auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              deadline - std::chrono::steady_clock::now());
      pollfd inbound{fd_, POLLIN, 0};
      const int ready = ::poll(
          &inbound, 1,
          static_cast<int>(std::max<std::int64_t>(0, remaining.count())));
      if (ready < 0 && errno == EINTR) {
        continue;
      }
      if (ready < 0) {
        throw std::runtime_error("Manager status stream poll failed");
      }
      if (ready == 0) {
        return std::nullopt;
      }
      break;
    }
    std::string buffer(kStatusFrameBufferBytes, '\0');
    ssize_t received = -1;
    do {
      received = ::recv(fd_, buffer.data(), buffer.size(), MSG_TRUNC);
    } while (received < 0 && errno == EINTR);
    if (received == 0) {
      throw std::runtime_error("Manager status stream closed");
    }
    if (received < 0 || static_cast<std::size_t>(received) >= buffer.size()) {
      throw std::runtime_error("Manager status frame is invalid or too large");
    }
    buffer.resize(static_cast<std::size_t>(received));
    return content_identity::parse_canonical_json(
        buffer, content_identity::CanonicalJsonParseLimits{
                    content_identity::kMaximumCanonicalJsonBytes,
                    content_identity::kMaximumCanonicalJsonDepth,
                    content_identity::kMaximumCanonicalJsonNodes});
  }

private:
  int fd_;
};

const std::string &StatusFrameType(const content_identity::CanonicalValue &frame) {
  return RequiredMember(frame, "type").as_string();
}

std::uint64_t StatusFrameTick(const content_identity::CanonicalValue &frame) {
  return static_cast<std::uint64_t>(RequiredMember(frame, "tick").as_number());
}

/// One status section's newest value, named like the old status-file record
/// fields: `generation` rises only when the payload bytes change, and
/// `observed_at_ns` is the producer's time of that value.
struct StatusSection final {
  std::uint64_t source_generation{};
  std::int64_t observed_at_ns{};
  content_identity::CanonicalValue payload;
};

StatusSection
ReadStatusSectionFrame(const content_identity::CanonicalValue &frame) {
  const auto &section = RequiredMember(frame, "section");
  if (RequiredMember(section, "oversized").as_bool()) {
    throw std::runtime_error("Manager status section is oversized: " +
                             RequiredMember(frame, "name").as_string());
  }
  return {static_cast<std::uint64_t>(
              RequiredMember(section, "generation").as_number()),
          content_identity::parse_nonnegative_int64(
              RequiredMember(section, "observed_at_ns")),
          RequiredMember(section, "payload")};
}

/// The current value of the status section `name`: connects, reads the
/// snapshot and then section frames until every section it lists with a
/// value has arrived at or above its listed generation, and closes (one
/// connection per call, as a reader of the old status files read them).
/// nullopt when no Manager listens or the section has no value yet
/// (generation 0). A refused subscription (the Manager serves at most four;
/// a closed reader's slot is freed at its writer's next send, within one
/// 500 ms status tick) is retried until the deadline.
std::optional<StatusSection> ReadStatusSection(const DaemonDirectory &directory,
                                               const std::string_view name) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  for (;;) {
    const StatusConnection connection(directory);
    if (!connection.connected()) {
      return std::nullopt;
    }
    const auto snapshot = connection.Receive(deadline);
    if (!snapshot.has_value()) {
      throw std::runtime_error("Manager status stream sent no snapshot");
    }
    if (StatusFrameType(*snapshot) == "error" &&
        std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      continue;
    }
    if (StatusFrameType(*snapshot) != "snapshot") {
      throw std::runtime_error("Manager status stream did not start with a "
                               "snapshot: " +
                               content_identity::canonical_json(*snapshot));
    }
    std::vector<std::pair<std::string, std::uint64_t>> pending;
    for (const auto &[section, generation] :
         RequiredMember(*snapshot, "generations").as_object()) {
      if (generation.as_number() >= 1.0) {
        pending.emplace_back(
            section, static_cast<std::uint64_t>(generation.as_number()));
      }
    }
    std::optional<StatusSection> value;
    while (!pending.empty()) {
      const auto frame = connection.Receive(deadline);
      if (!frame.has_value()) {
        throw std::runtime_error(
            "Manager status stream did not send its current sections");
      }
      if (StatusFrameType(*frame) == "keepalive" ||
          StatusFrameType(*frame) == "scene_change") {
        continue;
      }
      if (StatusFrameType(*frame) != "section") {
        throw std::runtime_error("Manager status stream sent " +
                                 content_identity::canonical_json(*frame));
      }
      const auto &frame_name = RequiredMember(*frame, "name").as_string();
      auto section = ReadStatusSectionFrame(*frame);
      std::erase_if(pending, [&](const auto &entry) {
        return entry.first == frame_name &&
               section.source_generation >= entry.second;
      });
      if (frame_name == name) {
        value = std::move(section);
      }
    }
    return value;
  }
}

/// The scene change records the Manager holds (OD-400 amendment): connects,
/// reads the snapshot and then frames until the `scene_change` frame of the
/// snapshot's `scene_change_head` has arrived, and closes. Records in frame
/// order (oldest first).
std::vector<content_identity::CanonicalValue>
ReadSceneChanges(const DaemonDirectory &directory) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  const StatusConnection connection(directory);
  if (!connection.connected())
    throw std::runtime_error("no Manager status stream");
  const auto snapshot = connection.Receive(deadline);
  if (!snapshot.has_value() || StatusFrameType(*snapshot) != "snapshot")
    throw std::runtime_error("Manager status stream sent no snapshot");
  const auto head = static_cast<std::uint64_t>(
      RequiredMember(*snapshot, "scene_change_head").as_number());
  std::vector<content_identity::CanonicalValue> records;
  std::uint64_t last = 0U;
  while (last < head) {
    const auto frame = connection.Receive(deadline);
    if (!frame.has_value())
      throw std::runtime_error("Manager status stream did not send its scene changes");
    if (StatusFrameType(*frame) != "scene_change")
      continue;
    if (RequiredMember(*frame, "oversized").as_bool())
      throw std::runtime_error("Manager scene change is oversized");
    last = static_cast<std::uint64_t>(RequiredMember(*frame, "sequence").as_number());
    records.push_back(RequiredMember(*frame, "record"));
  }
  return records;
}

/// One named status section, read like the old status-file channel: every
/// Read is one `ReadStatusSection`.
class StatusSectionReader final {
public:
  StatusSectionReader(const DaemonDirectory &directory, std::string name)
      : directory_(directory), name_(std::move(name)) {}

  [[nodiscard]] std::optional<StatusSection> Read() const {
    return ReadStatusSection(directory_, name_);
  }

private:
  const DaemonDirectory &directory_;
  std::string name_;
};

std::string SendCommand(const std::filesystem::path &path,
                        const std::string &request);
void SendCommandAndDisconnect(const std::filesystem::path &path,
                              const std::string &request);

class ManagerProcess final {
public:
  explicit ManagerProcess(
      const DaemonDirectory &directory,
      std::string package_root =
          MANYFORGE_HEADLESS_TEST_CANONICAL_EMPTY_PACKAGE_ROOT,
      std::string admission_filename = "canonical-empty-admission.json",
      std::string executable = MANYFORGE_HEADLESS_TEST_MANAGER_DAEMON,
      std::string program_runner_liveness_socket = {},
      std::vector<std::string> extra_arguments = {}) {
    // The whole command line is built before fork: the child only execs.
    std::vector<std::string> arguments{
        executable,
        "--install-root",
        package_root,
        "--activation-root",
        directory.activation_root().string(),
        "--canonical-empty-admission-filename",
        admission_filename,
        "--manager-state-root",
        directory.manager_root().string(),
        "--manager-run-root",
        directory.manager_run_root().string(),
        "--execution-state-root",
        directory.execution_state_root().string(),
        "--execution-run-root",
        directory.execution_run_root().string()};
    if (!program_runner_liveness_socket.empty()) {
      arguments.emplace_back("--program-runner-liveness-socket");
      arguments.push_back(program_runner_liveness_socket);
    }
    arguments.emplace_back("--application-processes");
    arguments.push_back(directory.application_processes().string());
    arguments.emplace_back("--reconciliation-period-ms");
    arguments.emplace_back("10");
    arguments.insert(arguments.end(), extra_arguments.begin(),
                     extra_arguments.end());
    std::vector<char *> argv;
    for (auto &argument : arguments) {
      argv.push_back(argument.data());
    }
    argv.push_back(nullptr);
    const auto startup_stderr = directory.startup_stderr().string();
    pid_ = ::fork();
    if (pid_ < 0) {
      throw std::runtime_error("Manager daemon test fork failed");
    }
    if (pid_ == 0) {
      const int stderr_fd =
          ::open(startup_stderr.c_str(),
                 O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, S_IRUSR | S_IWUSR);
      if (stderr_fd < 0 || ::dup2(stderr_fd, STDERR_FILENO) < 0) {
        ::_exit(127);
      }
      static_cast<void>(::close(stderr_fd));
      ::execv(executable.c_str(), argv.data());
      ::_exit(127);
    }
  }

  ~ManagerProcess() {
    if (pid_ > 0) {
      static_cast<void>(::kill(pid_, SIGKILL));
      int status = 0;
      static_cast<void>(::waitpid(pid_, &status, 0));
    }
  }

  ManagerProcess(const ManagerProcess &) = delete;
  ManagerProcess &operator=(const ManagerProcess &) = delete;

  void WaitReady(const DaemonDirectory &directory) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
      int status = 0;
      const auto waited = ::waitpid(pid_, &status, WNOHANG);
      if (waited == pid_) {
        pid_ = -1;
        std::ifstream input(directory.startup_stderr(), std::ios::binary);
        const std::string detail{std::istreambuf_iterator<char>(input),
                                 std::istreambuf_iterator<char>()};
        throw std::runtime_error(
            "Manager daemon exited before readiness" +
            (detail.empty() ? std::string{} : ": " + detail));
      }
      // The status socket is bound after the start-up publication of every
      // status section (OD-216), so its presence means they are readable.
      if (std::filesystem::is_socket(directory.socket_path()) &&
          std::filesystem::is_socket(directory.status_socket_path())) {
        try {
          const auto response =
              SendCommand(directory.socket_path(),
                          "{\"api_version\":\"manyforge.manager_command.v6\","
                          "\"command\":\"scene_owner_read\"}");
          if (response.find("\"ok\":true") != std::string::npos) {
            return;
          }
        } catch (...) {
          // A stale socket may survive an ungraceful predecessor. Readiness
          // requires a response from the replacement, not path existence.
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    throw std::runtime_error("Manager daemon readiness timed out");
  }

  [[nodiscard]] pid_t pid() const noexcept { return pid_; }

  int Stop(const int signal) {
    if (pid_ <= 0) {
      throw std::runtime_error("Manager daemon is not running");
    }
    if (::kill(pid_, signal) != 0) {
      throw std::runtime_error("Manager daemon signal failed");
    }
    int status = 0;
    if (::waitpid(pid_, &status, 0) != pid_) {
      throw std::runtime_error("Manager daemon wait failed");
    }
    pid_ = -1;
    return status;
  }

  int Wait() {
    if (pid_ <= 0) {
      throw std::runtime_error("Manager daemon is not running");
    }
    int status = 0;
    if (::waitpid(pid_, &status, 0) != pid_) {
      throw std::runtime_error("Manager daemon wait failed");
    }
    pid_ = -1;
    return status;
  }

private:
  pid_t pid_{-1};
};

#if defined(MANYFORGE_HEADLESS_TEST_ROS_EXECUTION_HOST)
std::string ApplicationStartIdOf(const DaemonDirectory &directory);

// OD-589: orderly shutdown needs a Headless reader for the host's final
// export. These tests run only Headless's urgent endpoint in the child.
// Keep the real follower here through host exit, without claiming a History
// commit. The temporary subscription proves the role session is open.
class HeadlessEventPeer final {
public:
  explicit HeadlessEventPeer(const DaemonDirectory &directory)
      : events_(directory.execution_run_root(), ApplicationStartIdOf(directory)) {
    const auto opening = events_.Subscribe();
    events_.Start();
    const auto first = opening->Next(std::chrono::seconds(8));
    opening->Close();
    if (!first || !events_.Connected())
      throw std::runtime_error("Headless event snapshot unavailable: " +
                               (first ? content_identity::canonical_json(*first) : "timeout"));
  }

private:
  gateway::ExecutionEvents events_;
};

/// Use the launcher's supervisor and OD-541 descriptor handoff. Headless
/// has no API traffic in these tests. Where EngineProgramSurfaces supplies
/// the engine in-process, only its urgent endpoint needs a separate peer.
void ConfigureHostPeers(const DaemonDirectory &directory, const std::string &cell_id = {}) {
  using Value = content_identity::CanonicalValue;
  const auto self = std::filesystem::read_symlink("/proc/self/exe").string();
  const auto process = [](const char *role, const char *start, Value::Array argv) {
    return Value(Value::Object{{"argv", Value(std::move(argv))},
                               {"environment", Value(Value::Object{})},
                               {"role", Value(role)},
                               {"start", Value(start)}});
  };
  Value::Array processes;
  processes.push_back(process("headless", "immediate",
                              {Value(self), Value("--urgent-peer"), Value("headless")}));
  if (cell_id.empty()) {
    processes.push_back(process("program_runner", "after_baseline",
                                {Value(self), Value("--urgent-peer"), Value("engine")}));
  } else {
    processes.push_back(process(
        "program_runner", "after_baseline",
        {Value(MANYFORGE_HEADLESS_TEST_PROGRAM_ENGINE),
         Value("--manager-run-root"), Value(directory.manager_run_root().string()),
         Value("--execution-run-root"), Value(directory.execution_run_root().string()),
         Value("--manager-liveness-socket"), Value(directory.program_runner_liveness_socket_path().string()),
         Value("--cell-id"), Value(cell_id)}));
  }
  std::ofstream output(directory.application_processes());
  output.exceptions(std::ios::failbit | std::ios::badbit);
  output << content_identity::canonical_json(Value(Value::Object{
      {"api_version", Value("manyforge.application_processes.v1")},
      {"processes", Value(std::move(processes))}}));
  output.close();
}
#endif

[[maybe_unused]] std::vector<pid_t> ReadDirectChildren(const pid_t parent) {
  std::vector<pid_t> children;
  std::error_code error;
  std::filesystem::directory_iterator iterator(
      "/proc", std::filesystem::directory_options::skip_permission_denied,
      error);
  const std::filesystem::directory_iterator end;
  while (!error && iterator != end) {
    const auto pid_spelling = iterator->path().filename().string();
    if (!pid_spelling.empty() &&
        std::all_of(pid_spelling.begin(), pid_spelling.end(),
                    [](const unsigned char character) {
                      return std::isdigit(character) != 0;
                    })) {
      std::ifstream status(iterator->path() / "status");
      std::string field;
      pid_t observed_parent = 0;
      char process_state = '\0';
      while (status >> field) {
        if (field == "State:") {
          static_cast<void>(status >> process_state);
        } else if (field == "PPid:") {
          static_cast<void>(status >> observed_parent);
        }
        status.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
      }
      if (observed_parent == parent && process_state != 'Z') {
        children.push_back(static_cast<pid_t>(std::stol(pid_spelling)));
      }
    }
    iterator.increment(error);
  }
  std::sort(children.begin(), children.end());
  return children;
}

#if defined(MANYFORGE_HEADLESS_TEST_ROS_EXECUTION_HOST)
std::filesystem::path PrepareManagerApplyInstalledTargets(
    const DaemonDirectory &directory,
    const std::filesystem::path &host_source,
    const std::filesystem::path &worker_source,
    std::string_view installed_host_id) {
  std::filesystem::create_directory(directory.installed_root());
  const auto manager = directory.installed_root() / "manyforge_manager_daemon";
  const auto host = directory.installed_root() / installed_host_id;
  const auto candidate_worker =
      directory.installed_root() / "manyforge_roboplan_candidate_worker";
  std::filesystem::copy_file(MANYFORGE_HEADLESS_TEST_MANAGER_DAEMON, manager,
                             std::filesystem::copy_options::overwrite_existing);
  std::filesystem::copy_file(host_source, host,
                             std::filesystem::copy_options::overwrite_existing);
  std::filesystem::copy_file(worker_source,
                             candidate_worker,
                             std::filesystem::copy_options::overwrite_existing);
  constexpr auto protected_executable_permissions =
      std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
      std::filesystem::perms::owner_exec | std::filesystem::perms::group_read |
      std::filesystem::perms::group_exec | std::filesystem::perms::others_read |
      std::filesystem::perms::others_exec;
  std::filesystem::permissions(manager, protected_executable_permissions,
                               std::filesystem::perm_options::replace);
  std::filesystem::permissions(
      host, std::filesystem::status(host_source).permissions(),
      std::filesystem::perm_options::replace);
  std::filesystem::permissions(
      candidate_worker,
      std::filesystem::status(worker_source)
          .permissions(),
      std::filesystem::perm_options::replace);
  return manager;
}

#endif

#if defined(MANYFORGE_HEADLESS_TEST_ROS_EXECUTION_HOST)
std::filesystem::path PrepareManagerApplyInstalledTargets(
    const DaemonDirectory &directory,
    const std::filesystem::path &ros_host_source =
        MANYFORGE_HEADLESS_TEST_ROS_EXECUTION_HOST) {
  return PrepareManagerApplyInstalledTargets(
      directory, ros_host_source,
      MANYFORGE_HEADLESS_TEST_ROS_EXECUTION_WORKER,
      "manyforge_ros2_control_execution_host");
}

#endif

#if defined(MANYFORGE_HEADLESS_TEST_ROS_EXECUTION_HOST)
struct ExecutionReadyObservation final {
  std::string response;
  std::string application_start_id;
  bool observed_closed{};
};

ExecutionReadyObservation WaitForExecutionReady(
    const DaemonDirectory &directory,
    const std::string_view expected_retained_bundle_id,
    const std::chrono::seconds timeout = std::chrono::seconds(20)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  ExecutionReadyObservation observation;
  while (std::chrono::steady_clock::now() < deadline) {
    try {
      observation.response = SendCommand(
          directory.execution_socket_path(),
          R"({"api_version":"manyforge.execution_command.v6","command":"status"})");
      if (observation.response.find("\"code\":\"execution_owner_not_ready\"") !=
          std::string::npos) {
        observation.observed_closed = true;
      }
      if (observation.response.find("\"ok\":true") != std::string::npos &&
          observation.response.find(expected_retained_bundle_id) !=
              std::string::npos) {
        // The Kernel's owner identity is the application start A (1.1).
        constexpr std::string_view kStartIdPrefix = "\"application_start_id\":\"";
        const auto start_begin = observation.response.find(kStartIdPrefix);
        if (start_begin == std::string::npos) {
          throw std::runtime_error(
              "ready execution response has no application start identity");
        }
        const auto value_begin = start_begin + kStartIdPrefix.size();
        const auto value_end = observation.response.find('"', value_begin);
        if (value_end == std::string::npos || value_end == value_begin) {
          throw std::runtime_error(
              "ready execution response has an invalid application start identity");
        }
        observation.application_start_id =
            observation.response.substr(value_begin, value_end - value_begin);
        return observation;
      }
    } catch (const std::exception &error) {
      observation.observed_closed = true;
      observation.response = std::string("transport_error:") + error.what();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  std::ifstream manager_log(directory.startup_stderr(), std::ios::binary);
  std::string manager_detail{std::istreambuf_iterator<char>(manager_log),
                             std::istreambuf_iterator<char>()};
  constexpr std::size_t kMaximumFailureDetailBytes = 16U * 1024U;
  if (manager_detail.size() > kMaximumFailureDetailBytes) {
    manager_detail.erase(
        0U, manager_detail.size() - kMaximumFailureDetailBytes);
  }
  throw std::runtime_error("execution owner did not reopen exact product: " +
                           observation.response +
                           (manager_detail.empty()
                                ? std::string{}
                                : std::string("; manager stderr: ") +
                                      manager_detail));
}

#endif

#if defined(MANYFORGE_HEADLESS_TEST_ROS_EXECUTION_HOST)
RuntimeOfferProjection WaitForRuntimeOfferProjection(
    const StatusSectionReader &manager_source,
    const std::string_view expected_application_start_id,
    const std::chrono::seconds timeout = std::chrono::seconds(20)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    try {
      const auto snapshot = manager_source.Read();
      if (snapshot.has_value()) {
        const auto projection = ReadRuntimeOfferProjection(snapshot->payload);
        if (!projection.selected.empty() && !projection.observed.empty() &&
            projection.selected == projection.observed &&
            // The Kernel owner epoch is exactly A (contract 1.1).
            expected_application_start_id == projection.observed_epoch) {
          return projection;
        }
      }
    } catch (const std::exception &) {
      // Publication may still be converging to the execution owner epoch.
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  throw std::runtime_error(
      "Manager source did not publish the expected runtime offer projection");
}

struct HostProcesses {
  pid_t host{-1};
  pid_t engine{-1};
  pid_t headless{-1};
  std::vector<pid_t> children;
};

/// The real host and its two producers are all direct Manager children.
/// Identify them by executable before a test can stall or kill one.
HostProcesses WaitForHostProcesses(const DaemonDirectory &directory, const pid_t manager) {
  const auto host_link = directory.execution_run_root() /
                         std::string(engine_link::kExecutionEngineSocketName);
  const auto manager_link = directory.manager_run_root() /
                            std::string(engine_link::kManagerEngineSocketName);
  const auto links_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (!(std::filesystem::is_socket(host_link) && std::filesystem::is_socket(manager_link))) {
    if (std::chrono::steady_clock::now() >= links_deadline)
      throw std::runtime_error("the Program engine's links were not served");
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
  while (std::chrono::steady_clock::now() < deadline) {
    std::error_code error;
    if (std::filesystem::is_socket(directory.program_runner_liveness_socket_path(), error)) {
      HostProcesses peers;
      peers.children = ReadDirectChildren(manager);
      for (const auto pid : peers.children) {
        const auto exe = "/proc/" + std::to_string(pid) + "/exe";
        if (std::filesystem::equivalent(exe, MANYFORGE_HEADLESS_TEST_PROGRAM_ENGINE, error))
          peers.engine = pid;
        else if (std::filesystem::equivalent(exe, "/proc/self/exe", error))
          peers.headless = pid;
        else if (std::filesystem::equivalent(
                     exe, directory.installed_root() / "manyforge_ros2_control_execution_host", error))
          peers.host = pid;
      }
      if (peers.children.size() == 3U && peers.host > 0 && peers.engine > 0 && peers.headless > 0)
        return peers;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  std::ifstream input(directory.startup_stderr());
  const std::string detail{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  throw std::runtime_error("Manager's host and producers did not become ready: " + detail);
}
#endif

/// The execution host's sockets (`execution-*.sock`) carry typed frames
/// (OD-470 (b), (s)): a command is its ExecutionCommand frame, built from the
/// command's JSON through the schema's JSON view (the root `schema_version`
/// added, OD-470 (j)), and the reply is one ExecutionReply packet, read back
/// as its JSON view. The Manager's sockets carry the JSON as it is.
[[nodiscard]] bool IsExecutionHostSocket(const std::filesystem::path &path) {
  return path.filename().string().starts_with("execution-");
}

[[nodiscard]] std::string ExecutionCommandFrame(const std::string &json) {
  auto members = deployment::parse_strict_json_model_yaml(json).root().as_object();
  members.emplace_back("schema_version",
                       content_identity::CanonicalValue(static_cast<double>(link::catalog::kExecutionCommandSchemaVersion)));
  const auto frame = link::json_view::MessageFromJson(
      "ExecutionCommand", content_identity::canonical_json(content_identity::CanonicalValue(std::move(members))));
  return {reinterpret_cast<const char *>(frame.data()), frame.size()};
}

/// One ExecutionReply packet, verified, as its JSON view.
[[nodiscard]] std::string ExecutionReplyJson(const std::string &bytes) {
  flatbuffers::Verifier verifier(reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size());
  if (!link::ExecutionReplyBufferHasIdentifier(bytes.data()) ||
      !link::VerifyExecutionReplyBuffer(verifier))
    throw std::runtime_error("execution host reply is not a verified frame");
  return link::json_view::MessageToJson("ExecutionReply",
                                        reinterpret_cast<const std::uint8_t *>(bytes.data()));
}

[[nodiscard]] std::string ExecutionReplyText(const int client) {
  std::string bytes(core::kMaximumCellAdmissionJsonResponseBytes, '\0');
  const auto count = ::recv(client, bytes.data(), bytes.size(), MSG_TRUNC);
  if (count <= 0 || static_cast<std::size_t>(count) > bytes.size())
    throw std::runtime_error("execution host reply is absent or oversized");
  bytes.resize(static_cast<std::size_t>(count));
  return ExecutionReplyJson(bytes);
}

/// A host stand-in's reply frame: the reply's JSON through the schema's view
/// with the root `schema_version` (OD-470 (b), (j)), the one ExecutionReply
/// packet the host sends (C13).
[[nodiscard]] std::string ExecutionReplyFrame(const std::string &json) {
  auto members = deployment::parse_strict_json_model_yaml(json).root().as_object();
  members.emplace_back("schema_version",
                       content_identity::CanonicalValue(static_cast<double>(link::catalog::kExecutionReplySchemaVersion)));
  const auto frame = link::json_view::MessageFromJson(
      "ExecutionReply", content_identity::canonical_json(content_identity::CanonicalValue(std::move(members))));
  return {reinterpret_cast<const char *>(frame.data()), frame.size()};
}

/// The command of the one request frame a host stand-in received on
/// `client`, verified with the host's bounds (VerifiedExecutionCommand).
[[nodiscard]] link::Command ExecutionCommandReceived(const int client) {
  std::string bytes(gateway::kMaximumExecutionPacketBytes, '\0');
  const auto count = ::recv(client, bytes.data(), bytes.size(), MSG_TRUNC);
  if (count <= 0 || static_cast<std::size_t>(count) > bytes.size())
    throw std::runtime_error("execution command is absent or oversized");
  flatbuffers::Verifier::Options options;
  options.max_depth = link::catalog::kExecutionCommandVerifierMaxDepth;
  options.max_tables = link::catalog::kExecutionCommandVerifierMaxTables;
  flatbuffers::Verifier verifier(reinterpret_cast<const std::uint8_t *>(bytes.data()),
                                 static_cast<std::size_t>(count), options);
  if (!link::VerifyExecutionCommandBuffer(verifier))
    throw std::runtime_error("execution command is not a verified frame");
  const auto *command = link::GetExecutionCommand(bytes.data());
  if (command->schema_version() != link::catalog::kExecutionCommandSchemaVersion)
    throw std::runtime_error("execution command names another schema version");
  return command->command_type();
}

/// The host's answer the run readiness read waits for (execution_reply.fbs
/// ReadComponentModelReply): an empty component model with no manual
/// operation.
[[nodiscard]] std::string ComponentModelReply() {
  return ExecutionReplyFrame(
      R"({"api_version":"manyforge.execution_command_response.v8","authoring_allowed":true,"cell_latch":{"causes":[],"latched":false},"command":"read_component_model","component_states":[],"execution_blocks":[],"manual_operation_resident":false,"ok":true,"program_motion_component_ids":[],"required_signal_ids":[],"rule_holds":[],"signal_samples":[]})");
}

/// One request's bytes as they are, on the socket's own framing: the typed
/// encoder is bypassed, so a request the schema cannot express (an unknown
/// member) reaches the product's own refusal.
std::string SendCommandBytes(const std::filesystem::path &path,
                             const std::string &request) {
  const bool host = IsExecutionHostSocket(path);
  const int client = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (client < 0) {
    throw std::runtime_error("Manager command client socket failed");
  }
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  const auto spelling = path.string();
  if (spelling.size() >= sizeof(address.sun_path)) {
    static_cast<void>(::close(client));
    throw std::runtime_error("Manager command path is too long");
  }
  std::copy(spelling.begin(), spelling.end(), address.sun_path);
  if (::connect(client, reinterpret_cast<sockaddr *>(&address),
                sizeof(address)) != 0) {
    static_cast<void>(::close(client));
    throw std::runtime_error("Manager command client connect failed");
  }
  const auto sent =
      ::send(client, request.data(), request.size(), MSG_NOSIGNAL);
  if (sent < 0 || static_cast<std::size_t>(sent) != request.size()) {
    static_cast<void>(::close(client));
    throw std::runtime_error("Manager command send failed");
  }
  if (host) {
    std::string reply;
    try {
      reply = ExecutionReplyText(client);
    } catch (...) {
      static_cast<void>(::close(client));
      throw;
    }
    static_cast<void>(::close(client));
    return reply;
  }
  // The reply's marked packets (packet_framing.hpp).
  std::string response;
  bool over = false;
  const auto read = private_stream::ReadMessage(
      client, -1, response, core::kMaximumCellAdmissionJsonResponseBytes, over,
      std::nullopt);
  static_cast<void>(::close(client));
  if (read != private_stream::PacketRead::kLast || over || response.empty()) {
    throw std::runtime_error("Manager command response is invalid");
  }
  return response;
}

std::string SendCommand(const std::filesystem::path &path,
                        const std::string &json_request) {
  return SendCommandBytes(path, IsExecutionHostSocket(path)
                                    ? ExecutionCommandFrame(json_request)
                                    : json_request);
}

#if defined(MANYFORGE_HEADLESS_TEST_ROS_EXECUTION_HOST)
/// A decoder-level wire test's request: typed when the schema can express it;
/// a malformed one (a wrong type, an unknown member, an unknown enumerator) is
/// not expressible to the typed encoder and is sent as the raw bytes of its
/// JSON, which the host refuses as a frame that does not verify. A well-formed
/// request that failed to encode would fail the test on the reply it expects.
std::string SendDecoderCommand(const std::filesystem::path &path,
                               const std::string &json_request) {
  std::string frame;
  try {
    frame = ExecutionCommandFrame(json_request);
  } catch (const std::exception &) {
    return SendCommandBytes(path, json_request);
  }
  return SendCommandBytes(path, frame);
}
#endif

void SendCommandAndDisconnect(const std::filesystem::path &path,
                              const std::string &request) {
  const int client = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (client < 0) {
    throw std::runtime_error("Manager command client socket failed");
  }
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  const auto spelling = path.string();
  if (spelling.size() >= sizeof(address.sun_path)) {
    static_cast<void>(::close(client));
    throw std::runtime_error("Manager command path is too long");
  }
  std::copy(spelling.begin(), spelling.end(), address.sun_path);
  if (::connect(client, reinterpret_cast<sockaddr *>(&address),
                sizeof(address)) != 0) {
    static_cast<void>(::close(client));
    throw std::runtime_error("Manager command client connect failed");
  }
  const auto sent =
      ::send(client, request.data(), request.size(), MSG_NOSIGNAL);
  if (sent < 0 || static_cast<std::size_t>(sent) != request.size()) {
    static_cast<void>(::close(client));
    throw std::runtime_error("Manager command send failed");
  }
  if (::shutdown(client, SHUT_RDWR) != 0) {
    static_cast<void>(::close(client));
    throw std::runtime_error("Manager command client shutdown failed");
  }
  static_cast<void>(::close(client));
}

std::string ReadStartupStderr(const DaemonDirectory &directory) {
  std::ifstream input(directory.startup_stderr(), std::ios::binary);
  return {std::istreambuf_iterator<char>(input),
          std::istreambuf_iterator<char>()};
}

struct AuthoringAdmissionProjection final {
  bool authoring_allowed{};
  std::uint64_t admission_generation{};
};

AuthoringAdmissionProjection
ReadAuthoringAdmissionProjection(const DaemonDirectory &directory) {
  const auto response = SendCommand(
      directory.execution_socket_path(),
      R"({"api_version":"manyforge.execution_command.v6","command":"cell_admission_get"})");
  const auto root = deployment::parse_strict_json_model_yaml(response).root();
  const auto *ok = std::get_if<bool>(&RequiredMember(root, "ok").storage());
  const auto &admission = RequiredMember(root, "authoring_admission");
  const auto *allowed = std::get_if<bool>(
      &RequiredMember(admission, "authoring_allowed").storage());
  const auto generation =
      RequiredMember(admission, "admission_generation").as_number();
  if (ok == nullptr || !*ok || allowed == nullptr || generation < 1.0 ||
      generation > 9007199254740991.0 ||
      static_cast<double>(static_cast<std::uint64_t>(generation)) !=
          generation) {
    throw std::runtime_error(
        "stable Kernel returned an invalid authoring-admission projection");
  }
  return {*allowed, static_cast<std::uint64_t>(generation)};
}

[[maybe_unused]] AuthoringAdmissionProjection WaitForAuthoringAdmission(
    const DaemonDirectory &directory,
    const std::chrono::seconds timeout = std::chrono::seconds(10)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  std::optional<AuthoringAdmissionProjection> last;
  while (std::chrono::steady_clock::now() < deadline) {
    try {
      last = ReadAuthoringAdmissionProjection(directory);
      if (last->authoring_allowed) {
        return *last;
      }
    } catch (...) {
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  throw std::runtime_error("Kernel authoring admission did not become ready" +
                           (last.has_value()
                                ? std::string("; last generation=") +
                                      std::to_string(last->admission_generation)
                                : std::string{}));
}

#if defined(MANYFORGE_HEADLESS_TEST_ROS_EXECUTION_HOST)
/// Publish one prepared activation with its complete captured closure into
/// the daemon's trusted activation store, as the native preparer does.
void PublishPreparedActivationClosure(const DaemonDirectory &directory,
                                      const deployment::PreparedActivationInput &prepared) {
  // Publish the complete captured closure under the same writer lock used by
  // the native preparer. The Manager's collector may run concurrently.
  const deployment::ActivationContentWriterLock writing(directory.activation_root());
  const auto &closure = prepared.closure();
  std::vector<std::string_view> raw_values;
  for (const auto &artifact : closure.raw_artifacts)
    raw_values.emplace_back(artifact.bytes);
  deployment::FilesystemRawArtifactStore activation_raw(directory.activation_root());
  const auto raw_stored = activation_raw.put_all_if_absent(raw_values);
  for (std::size_t index = 0; index < raw_stored.size(); ++index) {
    const auto &expected = closure.raw_artifacts[index];
    if (raw_stored[index].content_addressed_store_key != expected.content_addressed_store_key ||
        raw_stored[index].content_digest != expected.content_digest ||
        raw_stored[index].byte_size != expected.bytes.size())
      throw std::runtime_error("prepared fixture raw artifact identity mismatch");
  }
  std::vector<deployment::CatalogArtifactPublication> catalog_values;
  for (const auto &artifact : closure.catalog_artifacts)
    catalog_values.push_back({artifact.content_addressed_store_key,
                              artifact.content_digest, artifact.bytes});
  deployment::FilesystemCatalogArtifactStore activation_catalogs(directory.activation_root());
  const auto catalog_stored = activation_catalogs.put_all_if_absent(catalog_values);
  for (std::size_t index = 0; index < catalog_stored.size(); ++index) {
    const auto &expected = closure.catalog_artifacts[index];
    if (catalog_stored[index].content_addressed_store_key != expected.content_addressed_store_key ||
        catalog_stored[index].content_digest != expected.content_digest ||
        catalog_stored[index].byte_size != expected.bytes.size())
      throw std::runtime_error("prepared fixture catalog artifact identity mismatch");
  }
  deployment::FilesystemRetainedBundleRepository activation_bundles(directory.activation_root());
  static_cast<void>(activation_bundles.put_if_absent(closure.retained_bundle));
  if (closure.program) {
    deployment::FilesystemProgramRepository programs(directory.activation_root());
    static_cast<void>(programs.put_if_absent(closure.program, *closure.retained_bundle));
  }
  if (closure.program_binding) {
    if (!closure.retained_model_map)
      throw std::logic_error("prepared fixture Binding has no retained model map");
    deployment::FilesystemProgramBindingRepository bindings(directory.activation_root());
    static_cast<void>(bindings.put_if_absent(closure.program_binding,
        *closure.retained_bundle, *closure.retained_model_map, activation_catalogs));
  }
  static_cast<void>(
      deployment::FilesystemPreparedActivationRepository(directory.activation_root())
          .put_if_absent(prepared));
}

/// Assemble and publish one real prepared activation for the exact candidate
/// this test applies, and return its Apply summary. The fixture Program is
/// re-verified against that candidate; if its roles do not resolve there the
/// value is honestly non-executable.
content_identity::CanonicalValue PublishTestPreparedActivation(
    const DaemonDirectory &directory,
    const deployment::RetainedBundle &candidate,
    const ManagerApplyFixtureMetadata &fixture) {
  const auto package_root = directory.apply_package_root();
  const deployment::FilesystemVerifiedRetainedBundleSource bundles(package_root);
  const auto physical = bundles.get_verified(
      core::RetainedBundleId(fixture.physical_candidate_retained_bundle_id));
  if (physical == nullptr) {
    throw std::runtime_error("Manager Apply fixture lost its physical bundle");
  }
  const auto authored = deployment::FilesystemVerifiedProgramSource(package_root)
                            .get_verified(core::ProgramRevision(fixture.program_revision),
                                          *physical);
  if (authored == nullptr) {
    throw std::runtime_error("Manager Apply fixture Program is unavailable");
  }
  const auto &map_products =
      candidate.value().compiled_products.symbol_role_maps;
  if (map_products.size() > 1U) {
    throw std::runtime_error(
        "Manager Apply fixture candidate has multiple model maps");
  }
  std::optional<deployment::VerifiedRetainedModelMap> model_map;
  if (!map_products.empty()) {
    model_map =
        deployment::FilesystemVerifiedRetainedModelMapSource(package_root)
            .get_verified({candidate.retained_bundle_id(),
                           map_products.front().product_id});
  } else if (!candidate.value().cell_graph.controllable_components.empty() ||
             !candidate.value().cell_graph.model_instances.empty()) {
    throw std::runtime_error(
        "Manager Apply fixture candidate omits required model data");
  }
  deployment::FilesystemCatalogArtifactStore catalogs(package_root);
  const auto program = deployment::verify_program_binding_contract(
      authored->canonical_program_bytes(), candidate, model_map, catalogs);
  if (program == nullptr) {
    throw std::runtime_error("Manager Apply fixture Program is unavailable");
  }
  deployment::FilesystemRawArtifactStore raw_artifacts(package_root);
  const auto prepared = deployment::assemble_prepared_activation(
      {deployment::PreparedScenarioOrigin{
           "scenario.test",
           core::ContentDigest(
               "sha256:1414141414141414141414141414141414141414141414"
               "141414141414141414"),
           "/fixtures/scenario.test.scenario"},
       core::ContentDigest(
           "sha256:2020202020202020202020202020202020202020202020"
           "202020202020202020"),
       "optional"},
      candidate, model_map, *program, catalogs,
      raw_artifacts);
  PublishPreparedActivationClosure(directory, prepared);
  content_identity::CanonicalValue::Object summary;
  for (const auto &[name, value] : prepared.normalized_root().as_object()) {
    if (name != "activation_payload") summary.emplace_back(name, value);
  }
  return content_identity::CanonicalValue(std::move(summary));
}

/// Assemble and publish the prepared activation of the fixture's Close (the
/// Apply of the empty intent) applied without a Program, and return its id.
std::string PublishTestCloseWithoutProgram(
    const DaemonDirectory &directory,
    const ManagerApplyFixtureMetadata &fixture,
    // Another captured input makes another prepared activation of the Close.
    const std::string_view captured_input_digest =
        "sha256:2121212121212121212121212121212121212121212121"
        "212121212121212121") {
  const auto package_root = directory.apply_package_root();
  const auto close =
      deployment::FilesystemVerifiedRetainedBundleSource(package_root)
          .get_verified(core::RetainedBundleId(fixture.close_retained_bundle_id));
  if (close == nullptr) {
    throw std::runtime_error("Manager Apply fixture lost its Close bundle");
  }
  const auto &map_products = close->value().compiled_products.symbol_role_maps;
  std::optional<deployment::VerifiedRetainedModelMap> model_map;
  if (!map_products.empty()) {
    model_map =
        deployment::FilesystemVerifiedRetainedModelMapSource(package_root)
            .get_verified({close->retained_bundle_id(),
                           map_products.front().product_id});
  }
  deployment::FilesystemRawArtifactStore raw_artifacts(package_root);
  const auto prepared = deployment::assemble_prepared_activation_without_program(
      {deployment::PreparedScenarioOrigin{
           "scenario.close",
           core::ContentDigest(
               "sha256:1515151515151515151515151515151515151515151515"
               "151515151515151515"),
           "/fixtures/scenario.close.scenario"},
       core::ContentDigest(std::string(captured_input_digest)),
       "optional"},
      *close, model_map, raw_artifacts);
  PublishPreparedActivationClosure(directory, prepared);
  return prepared.prepared_activation_id().value();
}
#endif

std::string ApplyRequest(
    const DaemonDirectory &directory,
    const std::uint64_t expected_admission_generation,
    const std::string_view deployment_revision = kDeploymentRevision,
    const std::string_view expected_graph_revision = "current-graph",
    const std::string_view expected_retained_bundle_id = "current-bundle",
    // A readable request name, sent as its request key.
    const std::string_view request_name = "request-1",
    const bool preview_only = false,
    // "receipt" echoes the previewed impact digest (explicit acceptance), an
    // empty value accepts nothing, anything else is sent verbatim.
    const std::string_view accepted_impact = "receipt",
    const std::string_view prepared_activation_id_override = {}) {
  using content_identity::CanonicalValue;
  std::string resolved_graph_revision(expected_graph_revision);
  std::string resolved_retained_bundle_id(expected_retained_bundle_id);
  if (expected_graph_revision == "current-graph" ||
      expected_retained_bundle_id == "current-bundle") {
    StatusSectionReader manager_source(directory, "manager");
    const auto current = manager_source.Read();
    if (!current.has_value()) {
      throw std::runtime_error(
          "Manager current projection is unavailable in test setup");
    }
    const auto &active = RequiredMember(current->payload, "active");
    if (expected_graph_revision == "current-graph") {
      resolved_graph_revision = RequiredText(active, "graph_revision");
    }
    if (expected_retained_bundle_id == "current-bundle") {
      resolved_retained_bundle_id = RequiredText(active, "retained_bundle_id");
    }
  }
  const auto expected = CanonicalValue(CanonicalValue::Object{
      {"graph_revision", CanonicalValue(resolved_graph_revision)},
      {"retained_bundle_id", CanonicalValue(resolved_retained_bundle_id)},
  });
  // Negative preview tests intentionally have no candidate package (or have
  // displaced it). Use well-formed absent identities so the Manager, not
  // fixture lookup, reports the expected rejection.
  std::string candidate_bundle = "sha256:" + std::string(64U, '1');
  std::string candidate_graph = "sha256:" + std::string(64U, '2');
  // Negative previews never reach impact derivation; they keep a
  // well-formed absent identity.
  std::string prepared_activation_id =
      "sha256:1616161616161616161616161616161616161616161616161616161616161616";
  CanonicalValue prepared_summary(nullptr);
  if (!preview_only) {
    candidate_bundle.clear();
    candidate_graph.clear();
    const deployment::FilesystemVerifiedRetainedBundleSource bundles(
        directory.apply_package_root());
    const auto retained_root =
        directory.apply_package_root() / "retained-bundles" / "sha256";
    // Close and the canonical-empty admission share the empty intent's
    // deployment revision: an explicit prepared activation selects its own
    // bundle, never whichever one the directory happens to list first.
    std::string override_bundle;
    if (!prepared_activation_id_override.empty()) {
      const auto prepared =
          deployment::FilesystemPreparedActivationRepository(
              directory.activation_root())
              .get_verified(core::ContentDigest(
                  std::string(prepared_activation_id_override)));
      if (prepared == nullptr) {
        throw std::runtime_error(
            "Manager Apply fixture prepared activation is unavailable");
      }
      override_bundle = prepared->retained_bundle_id().value();
    }
    for (const auto &entry : std::filesystem::directory_iterator(retained_root)) {
      if (!entry.is_regular_file() || entry.path().extension() != ".json")
        continue;
      const auto bundle = bundles.get_verified(core::RetainedBundleId(
          "sha256:" + entry.path().stem().string()));
      if (bundle != nullptr &&
          bundle->value().deployment_revision.value() == deployment_revision &&
          (override_bundle.empty() ||
           bundle->retained_bundle_id().value() == override_bundle)) {
        candidate_bundle = bundle->retained_bundle_id().value();
        candidate_graph = bundle->value().cell_graph.graph_revision.value();
        if (prepared_activation_id_override.empty()) {
#if defined(MANYFORGE_HEADLESS_TEST_ROS_EXECUTION_HOST)
          prepared_summary = PublishTestPreparedActivation(
              directory, *bundle, ReadManagerApplyFixtureMetadata());
#else
          // The Manager Apply fixture (and its prepared activation) exists
          // only when the selected ROS execution host fixture is configured.
          throw std::logic_error(
              "publishing a prepared activation needs the selected ROS execution "
              "host test fixture");
#endif
          prepared_activation_id =
              RequiredText(prepared_summary, "prepared_activation_id");
        } else {
          prepared_activation_id = prepared_activation_id_override;
          const auto prepared =
              deployment::FilesystemPreparedActivationRepository(
                  directory.activation_root())
                  .get_verified(core::ContentDigest(prepared_activation_id));
          if (prepared == nullptr) {
            throw std::runtime_error(
                "Manager Apply fixture prepared activation is unavailable");
          }
          CanonicalValue::Object summary;
          for (const auto &[name, value] :
               prepared->normalized_root().as_object()) {
            if (name != "activation_payload") {
              summary.emplace_back(name, value);
            }
          }
          prepared_summary = CanonicalValue(std::move(summary));
        }
        break;
      }
    }
    if (candidate_bundle.empty() || candidate_graph.empty()) {
      throw std::runtime_error("Manager retained fixture has no matching candidate");
    }
  }
  const auto preview_request =
      content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
          {"api_version", CanonicalValue("manyforge.manager_command.v6")},
          {"command", CanonicalValue("deployment_candidate_preview")},
          {"candidate_graph_revision", CanonicalValue(candidate_graph)},
          {"candidate_retained_bundle_id", CanonicalValue(candidate_bundle)},
          {"deployment_revision",
           CanonicalValue(std::string(deployment_revision))},
          {"expected_admission_generation",
           CanonicalValue(static_cast<double>(expected_admission_generation))},
          {"expected_current", expected},
          {"prepared_activation_id", CanonicalValue(prepared_activation_id)},
      }));
  const auto preview_response =
      SendCommand(directory.socket_path(), preview_request);
  if (preview_only) {
    return preview_response;
  }
  const auto preview =
      deployment::parse_strict_json_model_yaml(preview_response).root();
  const auto *ok = std::get_if<bool>(&RequiredMember(preview, "ok").storage());
  if (ok == nullptr || !*ok) {
    throw std::runtime_error("Manager candidate preview failed in test setup: " +
                             preview_response);
  }
  return content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
      {"admission_context",
       CanonicalValue(CanonicalValue::Object{
           {"expected_admission_generation",
            CanonicalValue(static_cast<double>(expected_admission_generation))},
           {"kind", CanonicalValue("direct")},
       })},
      {"accepted_impact_digest",
       accepted_impact == "receipt"
           ? RequiredMember(RequiredMember(preview, "candidate_receipt"),
                            "impact_digest")
       : accepted_impact.empty()
           ? CanonicalValue(nullptr)
           : CanonicalValue(std::string(accepted_impact))},
      {"api_version", CanonicalValue("manyforge.manager_command.v6")},
      {"candidate_receipt", RequiredMember(preview, "candidate_receipt")},
      {"apply_kind", CanonicalValue("apply")},
      {"attribution",
       CanonicalValue(CanonicalValue::Object{
           {"assurance", CanonicalValue("unverified")},
           {"principal_id", CanonicalValue(nullptr)},
           {"transport", CanonicalValue("http")},
       })},
      {"command", CanonicalValue("apply")},
      {"deployment_revision", CanonicalValue(std::string(deployment_revision))},
      {"expected_current", expected},
      {"prepared_activation", prepared_summary},
      {"reject_if_affected_busy", CanonicalValue(true)},
      {"scene_initialization", CanonicalValue("preserve")},
      {"request_key", CanonicalValue(TestRequestKeyText(request_name))},
      {"source_label", CanonicalValue("manager-process-test")},
  }));
}

[[maybe_unused]] std::string
ApplyStatusRequest(const std::string_view submission_response) {
  using content_identity::CanonicalValue;
  const auto response =
      deployment::parse_strict_json_model_yaml(submission_response).root();
  const auto *apply_id =
      std::get_if<double>(&RequiredMember(response, "apply_id").storage());
  const auto generation =
      RequiredMember(response, "apply_generation").as_number();
  if (apply_id == nullptr || *apply_id < 1.0 || *apply_id > 9007199254740991.0 ||
      static_cast<double>(static_cast<std::uint64_t>(*apply_id)) != *apply_id ||
      generation < 1.0 ||
      generation > 9007199254740991.0 ||
      static_cast<double>(static_cast<std::uint64_t>(generation)) !=
          generation) {
    throw std::runtime_error("Manager Apply submission receipt is invalid");
  }
  return content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
      {"api_version",
       CanonicalValue(std::string("manyforge.manager_command.v6"))},
      {"apply_generation", CanonicalValue(generation)},
      {"apply_id", CanonicalValue(*apply_id)},
      {"command", CanonicalValue(std::string("apply_status"))},
  }));
}

std::string SceneAddRequest(
    const StatusSection &scene_source, const std::string_view request_name,
    const std::uint64_t expected_admission_generation, const double box_x = 0.1,
    const std::string_view scene_resource_id = "scene-process-box",
    const content_identity::CanonicalValue *shape = nullptr) {
  using content_identity::CanonicalValue;
  const auto &projection = RequiredMember(
      RequiredMember(scene_source.payload, "access"), "active_projection");
  const auto &cell_id = RequiredMember(
      RequiredMember(scene_source.payload, "snapshot"), "cell_id");
  return content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue("manyforge.manager_command.v6")},
      {"command", CanonicalValue("scene_commit")},
      {"transaction",
       CanonicalValue(CanonicalValue::Object{
           {"attribution", CanonicalValue(CanonicalValue::Object{
                               {"assurance", CanonicalValue("unverified")},
                               {"principal_id", CanonicalValue(nullptr)},
                               {"transport", CanonicalValue("http")},
                           })},
           {"expected_admission_generation",
            CanonicalValue(static_cast<double>(expected_admission_generation))},
           {"expected_projection_revision", projection},
           {"operation",
            CanonicalValue(CanonicalValue::Object{
                {"frame_ref", CanonicalValue(CanonicalValue::Object{
                                  {"cell_id", cell_id},
                                  {"kind", CanonicalValue("cell_frame")},
                              })},
                {"kind", CanonicalValue("add_object")},
                {"pose",
                 CanonicalValue(CanonicalValue::Object{
                     {"orientation", CanonicalValue(CanonicalValue::Object{
                                         {"w", CanonicalValue(1.0)},
                                         {"x", CanonicalValue(0.0)},
                                         {"y", CanonicalValue(0.0)},
                                         {"z", CanonicalValue(0.0)},
                                     })},
                     {"position_m", CanonicalValue(CanonicalValue::Object{
                                        {"x_m", CanonicalValue(0.0)},
                                        {"y_m", CanonicalValue(0.0)},
                                        {"z_m", CanonicalValue(0.15)},
                                    })},
                 })},
                {"scene_resource_id",
                 CanonicalValue(std::string(scene_resource_id))},
                {"shape",
                 shape != nullptr
                     ? *shape
                     : CanonicalValue(CanonicalValue::Object{
                           {"box_dimensions_m",
                            CanonicalValue(CanonicalValue::Object{
                                {"x_m", CanonicalValue(box_x)},
                                {"y_m", CanonicalValue(0.2)},
                                {"z_m", CanonicalValue(0.3)},
                            })},
                           {"type", CanonicalValue("box")},
                       })},
            })},
           {"program_reset_scene_authorization", CanonicalValue(nullptr)},
           {"request_context",
            CanonicalValue(CanonicalValue::Object{
                {"request_key",
                 CanonicalValue(TestRequestKeyText(request_name))},
                {"source_label", CanonicalValue("manager-process-test")},
            })},
       })},
  }));
}

std::string ScenePoseRequest(const StatusSection &scene_source,
                             const std::string_view scene_resource_id) {
  using content_identity::CanonicalValue;
  const auto &projection = RequiredMember(
      RequiredMember(scene_source.payload, "access"), "active_projection");
  return content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue("manyforge.manager_command.v6")},
      {"command", CanonicalValue("scene_pose_query")},
      {"expected_projection_revision", projection},
      {"scene_resource_ids", CanonicalValue(CanonicalValue::Array{
                                 CanonicalValue(std::string(scene_resource_id)),
                             })},
  }));
}

// The active projection with its Scene revision advanced by one: a request
// naming a revision the owner has not reached.
std::string ScenePoseRequestAheadOfOwner(const StatusSection &scene_source,
                                         const std::string_view scene_resource_id) {
  using content_identity::CanonicalValue;
  const auto &projection = RequiredMember(
      RequiredMember(scene_source.payload, "access"), "active_projection");
  const auto &scene = RequiredMember(projection, "scene_revision");
  return content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue("manyforge.manager_command.v6")},
      {"command", CanonicalValue("scene_pose_query")},
      {"expected_projection_revision",
       CanonicalValue(CanonicalValue::Object{
           {"graph_revision", RequiredMember(projection, "graph_revision")},
           {"retained_bundle_id",
            RequiredMember(projection, "retained_bundle_id")},
           {"scene_revision",
            CanonicalValue(CanonicalValue::Object{
                {"content_hash", RequiredMember(scene, "content_hash")},
                {"revision_id",
                 CanonicalValue(
                     RequiredMember(scene, "revision_id").as_number() + 1.0)},
                {"scene_id", RequiredMember(scene, "scene_id")},
            })},
       })},
      {"scene_resource_ids", CanonicalValue(CanonicalValue::Array{
                                 CanonicalValue(std::string(scene_resource_id)),
                             })},
  }));
}

std::string
ScenePreviewRequest(const StatusSection &scene_source,
                    const std::string_view request_name,
                    const std::uint64_t expected_admission_generation) {
  using content_identity::CanonicalValue;
  const auto transaction = deployment::parse_strict_json_model_yaml(
                               SceneAddRequest(scene_source, request_name,
                                               expected_admission_generation))
                               .root();
  return content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue("manyforge.manager_command.v6")},
      {"candidate_request",
       CanonicalValue(CanonicalValue::Object{
           {"frame_resolution", CanonicalValue(nullptr)},
           {"request", RequiredMember(transaction, "transaction")},
       })},
      {"command", CanonicalValue("scene_candidate_preview")},
  }));
}

const content_identity::CanonicalValue &
SceneRuntimeIdentityValue(const StatusSection &scene_runtime_source) {
  return RequiredMember(RequiredMember(scene_runtime_source.payload, "state"),
                        "runtime_identity");
}

std::string SceneRuntimeObserverOpenRequest(
    const StatusSection &scene_runtime_source,
    const std::string_view source_epoch,
    const std::string_view source_id = "pose_observer",
    const std::string_view object_id = "lite6_robot",
    const std::string_view policy_id = "viewer.measured_robot",
    const bool eligible = false) {
  using content_identity::CanonicalValue;
  return content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue("manyforge.manager_command.v6")},
      {"bindings",
       CanonicalValue(CanonicalValue::Array{
           CanonicalValue(CanonicalValue::Object{
               {"eligible", CanonicalValue(eligible)},
               {"object_id", CanonicalValue(std::string(object_id))},
               {"policy_id", CanonicalValue(std::string(policy_id))},
           }),
       })},
      {"command", CanonicalValue("scene_runtime_observer_open")},
      {"expected_runtime_identity",
       SceneRuntimeIdentityValue(scene_runtime_source)},
      {"source_epoch", CanonicalValue(std::string(source_epoch))},
      {"source_id", CanonicalValue(std::string(source_id))},
  }));
}

void ExpectPoseSourceNotConfigured(const std::string &response,
                                   const std::string_view source,
                                   const std::string_view object) {
  const auto reply = deployment::parse_strict_json_model_yaml(response).root();
  EXPECT_EQ(RequiredMember(reply, "ok"), content_identity::CanonicalValue(false))
      << response;
  const auto &error = RequiredMember(reply, "error");
  EXPECT_EQ(RequiredMember(error, "code").as_string(),
            "scene_runtime_pose_source_not_configured") << response;
  const auto &details = RequiredMember(error, "details");
  EXPECT_EQ(RequiredMember(details, "source_id").as_string(), source);
  EXPECT_EQ(RequiredMember(details, "object_id").as_string(), object);
}

#if defined(MANYFORGE_HEADLESS_TEST_ROS_EXECUTION_HOST)
content_identity::CanonicalValue
DifferentSceneRuntimeIdentityValue(const StatusSection &scene_runtime_source) {
  using content_identity::CanonicalValue;
  const auto &identity = SceneRuntimeIdentityValue(scene_runtime_source);
  return CanonicalValue(CanonicalValue::Object{
      {"deployment_generation",
       RequiredMember(identity, "deployment_generation")},
      {"graph_revision", RequiredMember(identity, "graph_revision")},
      {"program_generation", RequiredMember(identity, "program_generation")},
      {"retained_bundle_id", RequiredMember(identity, "retained_bundle_id")},
      {"runtime_generation",
       CanonicalValue(
           RequiredMember(identity, "runtime_generation").as_number() + 1.0)},
  });
}

std::string SceneRuntimeObserveRequest(
    const StatusSection &scene_runtime_source,
    const std::string_view source_epoch, const std::uint64_t source_sequence,
    const std::uint64_t lifetime_ns = 1000000000ULL,
    const double position = 0.25,
    const content_identity::CanonicalValue *expected_identity = nullptr,
    const std::string_view source_id = "pose_observer",
    const std::string_view object_id = "lite6_robot",
    const std::string_view policy_id = "viewer.measured_robot",
    const bool eligible = false) {
  using content_identity::CanonicalValue;
  return content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue("manyforge.manager_command.v6")},
      {"command", CanonicalValue("scene_runtime_observe")},
      {"eligible", CanonicalValue(eligible)},
      {"expected_runtime_identity",
       expected_identity == nullptr
           ? SceneRuntimeIdentityValue(scene_runtime_source)
           : *expected_identity},
      {"lifetime_ns", CanonicalValue(static_cast<double>(lifetime_ns))},
      {"object_id", CanonicalValue(std::string(object_id))},
      {"payload",
       CanonicalValue(CanonicalValue::Object{
           {"api_version", CanonicalValue("manyforge.ros_pose_observation.v2")},
           {"kind", CanonicalValue("joint_state")},
           {"positions", CanonicalValue(CanonicalValue::Array{
                             CanonicalValue(position),
                             CanonicalValue(0.0), CanonicalValue(0.0),
                             CanonicalValue(0.0), CanonicalValue(0.0),
                             CanonicalValue(0.0),
                         })},
       })},
      {"policy_id", CanonicalValue(std::string(policy_id))},
      {"payload_quality", CanonicalValue("good")},
      {"source_epoch", CanonicalValue(std::string(source_epoch))},
      {"source_id", CanonicalValue(std::string(source_id))},
      {"source_sequence", CanonicalValue(static_cast<double>(source_sequence))},
  }));
}

// The Apply launches one pose-source process per declared source. Each opens
// its own observer session for its source id once it is up, and that session
// replaces any open for the same id. A test that opens a session of its own
// first waits, on the viewer-session board, for the launched ones, so its
// result does not depend on how fast the processes start. Returns the
// source_epoch_order of each launched session by source id (empty when a
// process never opened one within a bound for a lost peer).
std::map<std::string, double>
WaitForLaunchedPoseSessions(const StatusSectionReader &viewer_sessions,
                            const std::vector<std::string> &source_ids) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  while (std::chrono::steady_clock::now() < deadline) {
    const auto snapshot = viewer_sessions.Read();
    if (snapshot.has_value()) {
      std::map<std::string, double> orders;
      for (const auto &row : RequiredMember(snapshot->payload, "sessions").as_array()) {
        const auto &source_id = RequiredMember(row, "source_id").as_string();
        if (std::find(source_ids.begin(), source_ids.end(), source_id) != source_ids.end())
          orders[source_id] = RequiredMember(row, "source_epoch_order").as_number();
      }
      if (orders.size() == source_ids.size()) return orders;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return {};
}

std::string SceneRuntimePoseObserveRequest(
    const StatusSection &scene_runtime_source,
    const std::string_view source_epoch, const std::uint64_t source_sequence,
    const std::uint64_t lifetime_ns = 1000000000ULL,
    const double position = 0.25,
    const std::string_view source_id = "pose_planning_observer",
    const std::string_view object_id = "scene-process-box") {
  using content_identity::CanonicalValue;
  return content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue("manyforge.manager_command.v6")},
      {"command", CanonicalValue("scene_runtime_observe")},
      {"eligible", CanonicalValue(true)},
      {"expected_runtime_identity",
       SceneRuntimeIdentityValue(scene_runtime_source)},
      {"lifetime_ns", CanonicalValue(static_cast<double>(lifetime_ns))},
      {"object_id", CanonicalValue(std::string(object_id))},
      {"payload",
       CanonicalValue(CanonicalValue::Object{
           {"api_version", CanonicalValue("manyforge.ros_pose_observation.v2")},
           {"kind", CanonicalValue("simulation_entity_pose")},
           {"pose", CanonicalValue(CanonicalValue::Object{
                        {"frame_id", CanonicalValue("universe")},
                        {"frame_kind", CanonicalValue("cell_frame")},
                        {"orientation_xyzw",
                         CanonicalValue(CanonicalValue::Array{
                             CanonicalValue(0.0), CanonicalValue(0.0),
                             CanonicalValue(0.0), CanonicalValue(1.0)})},
                        {"position_m",
                         CanonicalValue(CanonicalValue::Array{
                             CanonicalValue(position), CanonicalValue(-0.5),
                             CanonicalValue(0.75)})},
                        {"source_stamp_ns", CanonicalValue(1250000000.0)},
                    })},
           {"source", CanonicalValue(CanonicalValue::Object{
                          {"entity", CanonicalValue("/box")}})},
       })},
      {"policy_id", CanonicalValue("scene")},
      {"payload_quality", CanonicalValue("good")},
      {"source_epoch", CanonicalValue(std::string(source_epoch))},
      {"source_id", CanonicalValue(std::string(source_id))},
      {"source_sequence", CanonicalValue(static_cast<double>(source_sequence))},
  }));
}

std::string SceneRuntimeBeforePlanningLatchRequest(
    const StatusSection &scene_runtime_source,
    const StatusSection &) {
  using content_identity::CanonicalValue;
  return content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
      {"api_version", CanonicalValue("manyforge.manager_command.v6")},
      {"command", CanonicalValue("scene_runtime_latch_before_planning")},
      {"expected_runtime_identity",
       SceneRuntimeIdentityValue(scene_runtime_source)},
  }));
}
#endif

// Every application start begins from an empty current/ directory
// (OD-122 (2), (8)): a Manager given a previous run's state is refused at
// start with a typed start-up error, before any listed process is started
// (OD-242); nothing is recreated or resumed.
void ExpectPreviousRunRefused(ManagerProcess &manager,
                              const DaemonDirectory &directory) {
  const auto status = manager.Wait();
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 70);
  const auto startup_error = ReadStartupStderr(directory);
  EXPECT_NE(
      startup_error.find("\"code\":\"manager_run_folder_holds_previous_run\""),
      std::string::npos)
      << startup_error;
  // The supervisor writes `started <role> pid=<pid>` for each process it
  // starts.
  EXPECT_EQ(startup_error.find(" pid="), std::string::npos) << startup_error;
}

TEST(ManagerDaemonProcess,
     RejectsPreManifestRootWithTypedStartupErrorBeforeIngress) {
  DaemonDirectory legacy;
  const deployment::FilesystemCanonicalEmptyRetainedBundleSource source(
      MANYFORGE_HEADLESS_TEST_CANONICAL_EMPTY_PACKAGE_ROOT);
  const auto admission = source.load_verified();
  const auto legacy_journal =
      legacy.manager_root() /
      std::string(component_manager::kManagerBootstrapJournalFilename);
  {
    component_manager::SqliteManagerBootstrapJournal journal(
        legacy_journal, admission.cell_id());
  }

  ManagerProcess manager(legacy);
  const auto status = manager.Wait();
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 70);
  const auto startup_error = ReadStartupStderr(legacy);
  EXPECT_NE(
      startup_error.find("\"code\":\"runtime_compatibility_manifest_missing\""),
      std::string::npos);
  EXPECT_NE(
      startup_error.find("\"required_action\":\"clean_canonical_bootstrap\""),
      std::string::npos);
  EXPECT_FALSE(std::filesystem::exists(legacy.socket_path()));
  EXPECT_FALSE(std::filesystem::exists(legacy.execution_socket_path()));
  EXPECT_FALSE(std::filesystem::exists(legacy.status_socket_path()));
  EXPECT_TRUE(std::filesystem::exists(legacy_journal));
  EXPECT_FALSE(std::filesystem::exists(
      legacy.manager_root() /
      std::string(component_manager::kManagerStateMarkerFilename)));

  DaemonDirectory clean;
  ManagerProcess supported(clean);
  supported.WaitReady(clean);
  EXPECT_TRUE(std::filesystem::exists(
      clean.manager_root() /
      std::string(component_manager::kManagerStateMarkerFilename)));
}

TEST(ManagerDaemonProcess, SiteSettingsReadUsesTheValidatedStartupDocument) {
  DaemonDirectory directory;
  // Startup configuration lives outside the initially empty state root.
  const auto settings = directory.application_processes().parent_path() / "site.json";
  std::ofstream(settings)
      << R"({"schema":"manyforge.site.v3","device_addresses":{"arm":"192.168.1.3"},"disk_machine_minimum_bytes":0})";
  ManagerProcess manager(directory,
                         MANYFORGE_HEADLESS_TEST_CANONICAL_EMPTY_PACKAGE_ROOT,
                         "canonical-empty-admission.json",
                         MANYFORGE_HEADLESS_TEST_MANAGER_DAEMON, {},
                         {"--site-settings", settings.string()});
  manager.WaitReady(directory);
  std::ofstream(settings, std::ios::trunc)
      << R"({"schema":"manyforge.site.v1"})";

  const auto reply = SendCommand(
      directory.socket_path(),
      R"({"api_version":"manyforge.manager_command.v6","command":"site_settings"})");
  EXPECT_NE(reply.find(R"("read":"site_settings")"), std::string::npos) << reply;
  EXPECT_NE(reply.find(R"("schema":"manyforge.site.v3")"), std::string::npos) << reply;
  EXPECT_NE(reply.find(R"("disk_machine_minimum_bytes":0)"), std::string::npos) << reply;
  EXPECT_NE(reply.find(R"("device_addresses":{"arm":"192.168.1.3"})"),
            std::string::npos) << reply;
}

// The Manager writes every store file through one writer and drains it at
// shutdown before the stores close: no write-ahead log stays behind and the
// files hold the start's records.
TEST(ManagerDaemonProcess, ShutdownWithoutAHostChildCompletesOnOneSignal) {
  DaemonDirectory directory;
  ManagerProcess manager(directory);
  manager.WaitReady(directory);
  // The canonical empty cell has no host. The adapter holds the peer fd,
  // so a sent Halt would wait forever for a reply or a peer close.
  const auto status = manager.Stop(SIGTERM);
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0);
  const auto log = ReadStartupStderr(directory);
  EXPECT_EQ(log.find("application stop: waiting at halt"), std::string::npos) << log;
  EXPECT_NE(log.find("application stop: manager_records written"), std::string::npos) << log;
}

TEST(ManagerDaemonProcess, OneStoreWriterDrainsBeforeTheStoresClose) {
  DaemonDirectory directory;
  ManagerProcess manager(directory);
  manager.WaitReady(directory);
  std::size_t threads = 0U;
  for ([[maybe_unused]] const auto &task : std::filesystem::directory_iterator(
           "/proc/" + std::to_string(manager.pid()) + "/task")) {
    ++threads;
  }
  // The main thread, the command lane (OD-298), the scene lane (OD-498 (i):
  // the scene element, the one-shot intake and `scene_runtime_observe`), the
  // Apply lane, the one store
  // writer and the status stream's acceptor (OD-216; no status reader is
  // connected and no liveness socket is configured here), and Headless's run
  // path to the Program engine (S1.10, OD-416 M1 and M2): the run relay's one
  // event loop (P1, P2, M1 and M2; OD-497 (21)), and the run-start worker (S2.9: Headless's run-start reads are served off the
  // command lane; run readiness reads the execution host, whose scene lane
  // reads the command lane), and the engine link thread (OD-470 (bh) 113:
  // L2 is read on its own thread; no engine is connected here, so its writer
  // has not started), and the Manager urgent-control reader (OD-541).
  // No History directory is configured here
  // (S1.10b: no History threads).
  EXPECT_EQ(threads, 10U);
  const auto stopped = manager.Stop(SIGTERM);
  ASSERT_TRUE(WIFEXITED(stopped));
  EXPECT_EQ(WEXITSTATUS(stopped), 0);

  const auto bootstrap_path =
      directory.manager_root() /
      std::string(component_manager::kManagerBootstrapJournalFilename);
  const auto publication_path =
      directory.manager_root() /
      std::string(component_manager::kActiveBundlePublicationStoreFilename);
  const auto apply_path =
      directory.manager_root() /
      std::string(component_manager::kManagerApplyJournalFilename);
  for (const auto &database : {bootstrap_path, publication_path, apply_path}) {
    ASSERT_TRUE(std::filesystem::exists(database)) << database;
    const std::filesystem::path wal(database.string() + "-wal");
    std::error_code error;
    EXPECT_TRUE(!std::filesystem::exists(wal) ||
                std::filesystem::file_size(wal, error) == 0U)
        << wal;
  }
  const auto admission =
      deployment::FilesystemCanonicalEmptyRetainedBundleSource(
          MANYFORGE_HEADLESS_TEST_CANONICAL_EMPTY_PACKAGE_ROOT)
          .load_verified();
  component_manager::SqliteManagerBootstrapJournal bootstrap(
      bootstrap_path, admission.cell_id());
  EXPECT_EQ(bootstrap.ReadSnapshot().phase,
            component_manager::ManagerBootstrapJournalPhase::
                kAcceptedTargetPersisted);
  component_manager::SqliteActiveBundlePublicationStore publication(
      publication_path, admission.cell_id());
  EXPECT_EQ(publication.VerifyIntegrity().current_generation.value(), 1U);
}

// The run-folder check (OD-242, OD-378) reads the Manager's stores: a folder
// whose bootstrap journal holds a phase is refused although no publication
// was made yet (a bootstrap that a previous start left half-finished).
TEST(ManagerDaemonProcess, AHalfFinishedBootstrapIsRefusedAsAPreviousRun) {
  DaemonDirectory directory;
  const auto admission =
      deployment::FilesystemCanonicalEmptyRetainedBundleSource(
          MANYFORGE_HEADLESS_TEST_CANONICAL_EMPTY_PACKAGE_ROOT)
          .load_verified();
  {
    component_manager::ExternallyProvisionedManagerStores stores(
        directory.manager_root(), admission);
    ASSERT_TRUE(stores.bootstrap_journal()
                    .EnsureIntent({
                        core::BootstrapId(
                            "bootstrap-0123456789abcdef0123456789abcdef"),
                        core::BootstrapGeneration(1U),
                        admission.cell_id(),
                        admission.retained_bundle_id(),
                        admission.graph_revision(),
                        {},
                    })
                    .inserted);
    const auto inventory = stores.StartupInventory();
    ASSERT_EQ(inventory.active_bundle_publication.receipt_count, 0);
    ASSERT_TRUE(stores.apply_journal().ReadStatusInventory().empty());
  }
  ManagerProcess manager(directory);
  ExpectPreviousRunRefused(manager, directory);
}

// A folder that a cleanly stopped run left behind holds its publication; a
// new start on it is refused before any process is started.
TEST(ManagerDaemonProcess, AFolderWhosePublicationStoreHoldsARunIsRefused) {
  DaemonDirectory directory;
  {
    ManagerProcess manager(directory);
    manager.WaitReady(directory);
    const auto stopped = manager.Stop(SIGTERM);
    ASSERT_TRUE(WIFEXITED(stopped));
    ASSERT_EQ(WEXITSTATUS(stopped), 0);
  }
  {
    const auto admission =
        deployment::FilesystemCanonicalEmptyRetainedBundleSource(
            MANYFORGE_HEADLESS_TEST_CANONICAL_EMPTY_PACKAGE_ROOT)
            .load_verified();
    component_manager::SqliteActiveBundlePublicationStore publication(
        directory.manager_root() /
            std::string(
                component_manager::kActiveBundlePublicationStoreFilename),
        admission.cell_id());
    ASSERT_EQ(publication.VerifyIntegrity().current_generation.value(), 1U);
  }
  ManagerProcess replacement(directory);
  ExpectPreviousRunRefused(replacement, directory);
}

// OD-187: the Manager's stop has no time limit. A listed process that ignores
// SIGTERM is waited for; a second stop request (here a second SIGTERM, as the
// launchers pass it on) kills it with one typed line naming the process,
// logs the forced step, and the Manager still finishes its own records and
// exits with the "stop incomplete" status.
TEST(ManagerDaemonProcess, ASecondStopRequestForcesTheStopAndTheStatusSaysSo) {
  DaemonDirectory directory;
  const auto termed = directory.application_processes().parent_path() / "headless.termed";
  const auto ready = directory.application_processes().parent_path() / "headless.ready";
  std::ofstream(directory.application_processes(), std::ios::trunc)
      << R"({"api_version":"manyforge.application_processes.v1","processes":[)"
      << R"({"role":"headless","argv":["/bin/sh","-c","trap ': > )"
      << termed.string() << R"(' TERM; : > )" << ready.string()
      << R"(; while :; do sleep 0.05; done"],"environment":{},"start":"immediate"}]})";
  ManagerProcess manager(directory);
  manager.WaitReady(directory);
  const auto wait_for = [](const std::filesystem::path &path) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!std::filesystem::exists(path) &&
           std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return std::filesystem::exists(path);
  };
  ASSERT_TRUE(wait_for(ready));
  ASSERT_EQ(::kill(manager.pid(), SIGTERM), 0);
  // The process got its SIGTERM and stays: the Manager waits for its exit.
  ASSERT_TRUE(wait_for(termed));
  const auto status = manager.Stop(SIGTERM);
  ASSERT_TRUE(WIFEXITED(status));
  // kApplicationStopIncompleteExitStatus (application_process_supervisor.hpp).
  EXPECT_EQ(WEXITSTATUS(status), 74);
  std::ifstream input(directory.startup_stderr(), std::ios::binary);
  const std::string text{std::istreambuf_iterator<char>(input),
                         std::istreambuf_iterator<char>()};
  const auto waiting = text.find("application stop: waiting at headless: pid=");
  const auto forced = text.find(
      R"({"code":"application_stop_forced","step":"application_processes"})");
  const auto killed = text.find(
      R"({"code":"application_process_killed","role":"headless","pid":)");
  const auto records = text.find("application stop: manager_records written");
  ASSERT_NE(waiting, std::string::npos) << text;
  ASSERT_NE(forced, std::string::npos) << text;
  ASSERT_NE(killed, std::string::npos) << text;
  ASSERT_NE(records, std::string::npos) << text;
  EXPECT_LT(waiting, forced) << text;
  EXPECT_LT(forced, killed) << text;
  EXPECT_LT(killed, records) << text;
  // No execution host runs here: nothing to halt, so no Halt line counts.
  EXPECT_EQ(text.find("application_process_killed\",\"role\":\"execution_host"),
            std::string::npos)
      << text;
}

// The Manager's status sections at one connection: the snapshot's
// generations and the section frames that follow it, in arrival order.
struct StatusStreamState final {
  std::string application_start_id;
  std::vector<std::pair<std::string, std::uint64_t>> generations;
  std::vector<std::pair<std::string, std::uint64_t>> sections;
  std::uint64_t tick{};
  std::uint64_t scene_change_head{};
};

StatusStreamState ReadStatusStreamState(const StatusConnection &connection) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  const auto snapshot = connection.Receive(deadline);
  if (!snapshot.has_value() || StatusFrameType(*snapshot) != "snapshot" ||
      RequiredMember(*snapshot, "api_version").as_string() !=
          kStatusStreamApiVersion) {
    throw std::runtime_error("Manager status stream sent no snapshot");
  }
  StatusStreamState state{
      RequiredMember(*snapshot, "application_start_id").as_string(),
      {},
      {},
      StatusFrameTick(*snapshot),
      static_cast<std::uint64_t>(
          RequiredMember(*snapshot, "scene_change_head").as_number())};
  std::size_t listed = 0U;
  for (const auto &[name, generation] :
       RequiredMember(*snapshot, "generations").as_object()) {
    state.generations.emplace_back(
        name, static_cast<std::uint64_t>(generation.as_number()));
    listed += generation.as_number() >= 1.0 ? 1U : 0U;
  }
  while (state.sections.size() < listed) {
    const auto frame = connection.Receive(deadline);
    if (!frame.has_value()) {
      throw std::runtime_error(
          "Manager status stream did not send its current sections");
    }
    if (StatusFrameType(*frame) == "section") {
      state.sections.emplace_back(
          RequiredMember(*frame, "name").as_string(),
          ReadStatusSectionFrame(*frame).source_generation);
    }
  }
  return state;
}

// OD-216: the Manager serves its state from memory on its status stream. A
// reader receives the whole current state at connect, in the fixed section
// order; a reader that connects later receives the same current state.
TEST(ManagerDaemonProcess,
     StatusStreamSendsFullStateAtConnectAndLateReaderGetsCurrentState) {
  DaemonDirectory directory;
  ManagerProcess manager(directory);
  manager.WaitReady(directory);
  StatusStreamState first;
  {
    const StatusConnection connection(directory);
    ASSERT_TRUE(connection.connected());
    first = ReadStatusStreamState(connection);
  }
  EXPECT_FALSE(first.application_start_id.empty());
  // History is not configured. The other four sections have start-up values, viewer pose
  // sessions included (published when the scene runtime opens); there is
  // no scene change (OD-400) before a scene commit.
  ASSERT_EQ(first.generations.size(), 5U);
  for (const auto &[name, generation] : first.generations) {
    if (name == "history") {
      EXPECT_EQ(generation, 0U);
      continue;
    }
    EXPECT_GE(generation, 1U) << name;
  }
  EXPECT_EQ(first.scene_change_head, 0U);
  const std::vector<std::string> order{"manager", "logical_scene",
                                       "scene_runtime", "viewer_pose_sessions"};
  ASSERT_EQ(first.sections.size(), order.size());
  for (std::size_t index = 0U; index < order.size(); ++index) {
    EXPECT_EQ(first.sections[index].first, order[index]);
    const auto listed = std::find_if(
        first.generations.begin(), first.generations.end(),
        [&](const auto &entry) { return entry.first == order[index]; });
    ASSERT_NE(listed, first.generations.end());
    EXPECT_GE(first.sections[index].second, listed->second) << order[index];
  }

  // Later than one status tick: the late reader is served the current state,
  // unchanged while the cell is idle.
  std::this_thread::sleep_for(std::chrono::milliseconds(600));
  const StatusConnection late(directory);
  ASSERT_TRUE(late.connected());
  const auto second = ReadStatusStreamState(late);
  EXPECT_EQ(second.application_start_id, first.application_start_id);
  EXPECT_EQ(second.generations, first.generations);
  EXPECT_EQ(second.sections, first.sections);
  EXPECT_GT(second.tick, first.tick);
}

// The Manager's status tick reaches a kept connection as keepalives while no
// section changes: each frame's higher tick proves the main loop ran since.
TEST(ManagerDaemonProcess, StatusStreamTickAdvancesWithoutChanges) {
  DaemonDirectory directory;
  ManagerProcess manager(directory);
  manager.WaitReady(directory);
  const StatusConnection connection(directory);
  ASSERT_TRUE(connection.connected());
  const auto state = ReadStatusStreamState(connection);
  std::vector<std::uint64_t> ticks{state.tick};
  const auto window =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (const auto frame = connection.Receive(window)) {
    EXPECT_EQ(StatusFrameType(*frame), "keepalive")
        << content_identity::canonical_json(*frame);
    ticks.push_back(StatusFrameTick(*frame));
  }
  ASSERT_GE(ticks.size(), 3U);
  for (std::size_t index = 1U; index < ticks.size(); ++index) {
    EXPECT_GT(ticks[index], ticks[index - 1U]);
  }
}

// OD-216: the Manager writes no status files and no longer takes the option
// that named their directory.
TEST(ManagerDaemonProcess, NoStatusFilesAreWritten) {
  DaemonDirectory directory;
  const auto root = directory.manager_root().parent_path();
  {
    ManagerProcess manager(directory);
    manager.WaitReady(directory);
    const auto published = ReadStatusSection(directory, "manager");
    ASSERT_TRUE(published.has_value());
    EXPECT_GE(published->source_generation, 1U);
    const auto stopped = manager.Stop(SIGTERM);
    ASSERT_TRUE(WIFEXITED(stopped));
    EXPECT_EQ(WEXITSTATUS(stopped), 0);
  }
  for (const auto &entry :
       std::filesystem::recursive_directory_iterator(root)) {
    const auto name = entry.path().filename().string();
    EXPECT_TRUE(name != "manager-source.json" &&
                name != "logical-scene-source.json" &&
                name != "scene-runtime-source.json" &&
                name != "viewer-pose-sessions.json")
        << entry.path();
  }

  DaemonDirectory refused_directory;
  ManagerProcess refused(
      refused_directory, MANYFORGE_HEADLESS_TEST_CANONICAL_EMPTY_PACKAGE_ROOT,
      "canonical-empty-admission.json", MANYFORGE_HEADLESS_TEST_MANAGER_DAEMON,
      {},
      {"--projection-root",
       (refused_directory.manager_root().parent_path() / "publications")
           .string()});
  const auto status = refused.Wait();
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_NE(WEXITSTATUS(status), 0);
  // The typed problem names the option.
  for (const std::string_view part : {"arguments[--projection-root]", "unknown_member"}) {
    EXPECT_NE(ReadStartupStderr(refused_directory).find(part), std::string::npos)
        << ReadStartupStderr(refused_directory);
  }
  EXPECT_FALSE(std::filesystem::exists(refused_directory.socket_path()));
  EXPECT_FALSE(std::filesystem::exists(refused_directory.status_socket_path()));
}

// A status reader that never reads holds only its own writer: commands are
// answered in their usual time and another reader keeps receiving ticks.
// (Without section changes its socket buffer does not fill in this window,
// so the Manager's drop of a full reader is not observed here.)
TEST(ManagerDaemonProcess,
     ASilentStatusReaderDelaysNeitherCommandsNorOtherReaders) {
  DaemonDirectory directory;
  ManagerProcess manager(directory);
  manager.WaitReady(directory);
  const StatusConnection silent(directory);
  ASSERT_TRUE(silent.connected());
  const StatusConnection reader(directory);
  ASSERT_TRUE(reader.connected());
  const auto first_tick = ReadStatusStreamState(reader).tick;
  auto last_tick = first_tick;
  auto slowest = std::chrono::steady_clock::duration::zero();
  const std::string commands[]{
      R"({"api_version":"manyforge.manager_command.v6","command":"scene_runtime_owner_read"})",
      R"({"api_version":"manyforge.manager_command.v6","command":"scene_owner_read"})"};
  std::size_t sent = 0U;
  const auto window_end =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (std::chrono::steady_clock::now() < window_end) {
    const auto started = std::chrono::steady_clock::now();
    const auto response =
        SendCommand(directory.socket_path(), commands[sent++ % 2U]);
    slowest = std::max(slowest, std::chrono::steady_clock::now() - started);
    EXPECT_NE(response.find("\"ok\":true"), std::string::npos) << response;
    const auto drain_until =
        std::min(std::chrono::steady_clock::now() +
                     std::chrono::milliseconds(100),
                 window_end);
    while (const auto frame = reader.Receive(drain_until)) {
      last_tick = std::max(last_tick, StatusFrameTick(*frame));
    }
  }
  EXPECT_GE(sent, 10U);
  // Commands answer in milliseconds; a second would mean they waited.
  EXPECT_LT(slowest, std::chrono::seconds(1));
  // Three seconds at one tick per 500 ms.
  EXPECT_GE(last_tick, first_tick + 4U);
  // A further reader is still served the current state.
  EXPECT_TRUE(ReadStatusSection(directory, "manager").has_value());
}

TEST(ManagerDaemonProcess, ApplyAcknowledgementRequiresAnExactRequestContext) {
  using content_identity::CanonicalValue;
  DaemonDirectory directory;
  ManagerProcess manager(directory);
  manager.WaitReady(directory);
  const auto valid = SendCommand(directory.socket_path(),
      R"({"api_version":"manyforge.manager_command.v6","apply_generation":1,"apply_id":999,"command":"apply_acknowledge","request_context":{"request_key":"40000000000000010000000000000a01","source_label":"composer"}})");
  const auto accepted_shape = deployment::parse_strict_json_model_yaml(valid).root();
  EXPECT_EQ(RequiredMember(RequiredMember(accepted_shape, "error"), "code"),
            CanonicalValue("apply_status_not_found")) << valid;
  EXPECT_EQ(RequiredMember(RequiredMember(RequiredMember(accepted_shape, "error"), "details"), "effect"),
            CanonicalValue("none")) << valid;
  for (const auto *request : {
      R"({"api_version":"manyforge.manager_command.v6","apply_generation":1,"apply_id":999,"command":"apply_acknowledge"})",
      R"({"api_version":"manyforge.manager_command.v6","apply_generation":1,"apply_id":999,"command":"apply_acknowledge","extra":true,"request_context":{"request_key":"40000000000000010000000000000a01","source_label":"composer"}})",
      R"({"api_version":"manyforge.manager_command.v6","apply_generation":1,"apply_id":999,"command":"apply_acknowledge","request_context":{"extra":true,"request_key":"40000000000000010000000000000a01","source_label":"composer"}})"}) {
    const auto bytes = SendCommand(directory.socket_path(), request);
    const auto rejected = deployment::parse_strict_json_model_yaml(bytes).root();
    EXPECT_EQ(RequiredMember(RequiredMember(rejected, "error"), "code"),
              CanonicalValue("invalid_request")) << bytes;
    EXPECT_EQ(RequiredMember(RequiredMember(RequiredMember(rejected, "error"), "details"), "effect"),
              CanonicalValue("none")) << bytes;
  }
}

// New's release finds no failed Apply holding a fresh cell; the command
// takes only its request context.
TEST(ManagerDaemonProcess, ApplyReleaseForNewReleasesNothingOnAFreshCell) {
  using content_identity::CanonicalValue;
  DaemonDirectory directory;
  ManagerProcess manager(directory);
  manager.WaitReady(directory);
  const auto valid = SendCommand(directory.socket_path(),
      R"({"api_version":"manyforge.manager_command.v6","command":"apply_release_for_new","request_context":{"request_key":"40000000000000010000000000000b01","source_label":"composer"}})");
  const auto released = deployment::parse_strict_json_model_yaml(valid).root();
  EXPECT_EQ(RequiredMember(released, "ok"), CanonicalValue(true)) << valid;
  EXPECT_EQ(RequiredMember(released, "released"), CanonicalValue(nullptr)) << valid;
  for (const auto *request : {
      R"({"api_version":"manyforge.manager_command.v6","command":"apply_release_for_new"})",
      R"({"api_version":"manyforge.manager_command.v6","apply_generation":1,"apply_id":999,"command":"apply_release_for_new","request_context":{"request_key":"40000000000000010000000000000b01","source_label":"composer"}})"}) {
    const auto bytes = SendCommand(directory.socket_path(), request);
    const auto rejected = deployment::parse_strict_json_model_yaml(bytes).root();
    EXPECT_EQ(RequiredMember(RequiredMember(rejected, "error"), "code"),
              CanonicalValue("invalid_request")) << bytes;
  }
}

TEST(ManagerDaemonProcess,
     PublishesWithoutComposerAndRefusesAPreviousRunsState) {
  DaemonDirectory directory;
  std::uint64_t first_manager_generation = 0U;
  std::uint64_t first_scene_runtime_generation = 0U;
  std::string unavailable_response;
  {
    ManagerProcess manager(directory);
    manager.WaitReady(directory);
    StatusSectionReader manager_source(directory, "manager");
    StatusSectionReader scene_source(directory, "logical_scene");
    StatusSectionReader scene_runtime_source(directory, "scene_runtime");
    const auto manager_snapshot = manager_source.Read();
    const auto scene_snapshot = scene_source.Read();
    const auto scene_runtime_snapshot = scene_runtime_source.Read();
    ASSERT_TRUE(manager_snapshot.has_value());
    ASSERT_TRUE(scene_snapshot.has_value());
    ASSERT_TRUE(scene_runtime_snapshot.has_value());
    const auto manager_payload_bytes =
        content_identity::canonical_json(manager_snapshot->payload);
    EXPECT_EQ(manager_payload_bytes.find("node_environment"),
              std::string::npos);
    first_manager_generation = manager_snapshot->source_generation;
    first_scene_runtime_generation = scene_runtime_snapshot->source_generation;

    unavailable_response = ApplyRequest(
        directory, 1U, kDeploymentRevision,
        "current-graph", "current-bundle", "request-1", true);
    EXPECT_EQ(ApplyRequest(directory, 1U,
                           kDeploymentRevision, "current-graph",
                           "current-bundle", "request-1", true),
              unavailable_response);
    EXPECT_NE(unavailable_response.find("\"deployment_candidate_rejected\""),
              std::string::npos);
    EXPECT_EQ(unavailable_response.find("\"state\":\"accepted\""),
              std::string::npos);

    SendCommandAndDisconnect(
        directory.socket_path(),
        "{\"api_version\":\"manyforge.manager_command.v6\","
        "\"command\":\"scene_owner_read\"}");
    const auto post_disconnect_response =
        SendCommand(directory.socket_path(),
                    "{\"api_version\":\"manyforge.manager_command.v6\","
                    "\"command\":\"scene_owner_read\"}");
    EXPECT_NE(post_disconnect_response.find("\"ok\":true"), std::string::npos);
    EXPECT_EQ(::kill(manager.pid(), 0), 0);

    // The Manager's own Apply list; its journal file is written afterwards.
    const auto apply_snapshot = manager_source.Read();
    ASSERT_TRUE(apply_snapshot.has_value());
    EXPECT_TRUE(RequiredMember(RequiredMember(apply_snapshot->payload, "apply"),
                               "records")
                    .as_array()
                    .empty());

    // Concurrent status readers, as many as the Manager serves at once, each
    // reading a few times (a closed reader's slot frees within one tick).
    std::atomic<bool> read_failed{false};
    std::vector<std::thread> readers;
    for (int index = 0; index < 4; ++index) {
      readers.emplace_back([&] {
        try {
          StatusSectionReader reader(directory, "manager");
          for (int read = 0; read < 3; ++read) {
            const auto snapshot = reader.Read();
            if (!snapshot.has_value()) {
              read_failed.store(true);
              return;
            }
          }
        } catch (...) {
          read_failed.store(true);
        }
      });
    }
    for (int reconcile = 0; reconcile < 20; ++reconcile) {
      const auto response =
          SendCommand(directory.socket_path(),
                      "{\"api_version\":\"manyforge.manager_command.v6\","
                      "\"command\":\"scene_owner_read\"}");
      EXPECT_NE(response.find("\"ok\":true"), std::string::npos);
    }
    for (auto &reader : readers) {
      reader.join();
    }
    EXPECT_FALSE(read_failed.load());
    const auto reconciled_manager_snapshot = manager_source.Read();
    const auto reconciled_scene_runtime_snapshot = scene_runtime_source.Read();
    ASSERT_TRUE(reconciled_manager_snapshot.has_value());
    ASSERT_TRUE(reconciled_scene_runtime_snapshot.has_value());
    EXPECT_EQ(reconciled_manager_snapshot->source_generation,
              first_manager_generation);
    EXPECT_EQ(reconciled_scene_runtime_snapshot->source_generation,
              first_scene_runtime_generation);

    const auto status = manager.Stop(SIGKILL);
    EXPECT_TRUE(WIFSIGNALED(status));
    EXPECT_EQ(WTERMSIG(status), SIGKILL);
  }

  // Every application start begins from an empty current/ directory
  // (OD-122 (2), (8)): a Manager given a previous run's state is refused at
  // start; nothing is recreated or resumed. The refused start lists one
  // process, and it is not started (OD-242).
  {
    std::ofstream(directory.application_processes(), std::ios::trunc)
        << R"({"api_version":"manyforge.application_processes.v1","processes":[)"
        << R"({"role":"headless","argv":["/bin/sh","-c",":"],"environment":{},"start":"immediate"}]})";
    ManagerProcess replacement(directory);
    ExpectPreviousRunRefused(replacement, directory);
    EXPECT_EQ(ReadStartupStderr(directory).find("started headless"),
              std::string::npos);
  }
}

TEST(ManagerDaemonProcess,
     PeriodicOwnerPublicationIsNotStarvedByCommandTraffic) {
  DaemonDirectory directory;
  ManagerProcess manager(directory);
  manager.WaitReady(directory);
  // The main loop's status tick (OD-216) proves it ran: an unchanged value is
  // no longer republished, so the tick replaces the old file's write time.
  const StatusConnection status(directory);
  ASSERT_TRUE(status.connected());
  const auto before_tick = ReadStatusStreamState(status).tick;

  std::atomic<bool> stop{false};
  std::atomic<bool> failed{false};
  std::vector<std::thread> senders;
  for (int index = 0; index < 4; ++index) {
    senders.emplace_back([&] {
      try {
        while (!stop.load()) {
          const auto response =
              SendCommand(directory.socket_path(),
                          "{\"api_version\":\"manyforge.manager_command.v6\","
                          "\"command\":\"scene_owner_read\"}");
          if (response.find("\"ok\":true") == std::string::npos) {
            failed.store(true);
            return;
          }
        }
      } catch (...) {
        failed.store(true);
      }
    });
  }
  // Two further ticks (500 ms each) while the traffic runs.
  auto after_tick = before_tick;
  const auto tick_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (after_tick < before_tick + 2U) {
    const auto frame = status.Receive(tick_deadline);
    if (!frame.has_value()) {
      break;
    }
    after_tick = std::max(after_tick, StatusFrameTick(*frame));
  }
  stop.store(true);
  for (auto &sender : senders) {
    sender.join();
  }

  EXPECT_FALSE(failed.load());
  EXPECT_GE(after_tick, before_tick + 2U);
}

TEST(ManagerDaemonProcess,
     CanonicalEmptySceneRuntimeRefusesUnconfiguredObserverAndSceneWrites) {
  DaemonDirectory directory;
  {
    ManagerProcess manager(directory);
    manager.WaitReady(directory);
    StatusSectionReader runtime_source(directory, "scene_runtime");
    StatusSectionReader scene_source(directory, "logical_scene");
    const auto runtime = runtime_source.Read();
    const auto scene = scene_source.Read();
    ASSERT_TRUE(runtime.has_value());
    ASSERT_TRUE(scene.has_value());
    ExpectPoseSourceNotConfigured(
        SendCommand(directory.socket_path(),
                    SceneRuntimeObserverOpenRequest(*runtime, "observer-epoch-1")),
        "pose_observer", "lite6_robot");
    const auto added_object = SendCommand(
        directory.socket_path(),
        SceneAddRequest(*scene, "scene-runtime-planning-object.1", 1U));
    EXPECT_NE(added_object.find("\"authoring_not_ready\""), std::string::npos)
        << added_object;
    const auto advanced_scene = SendCommand(
        directory.socket_path(),
        SceneAddRequest(*scene, "scene-runtime-fence.1", 1U, 0.2,
                        "scene-process-fence-box"));
    EXPECT_NE(advanced_scene.find("\"authoring_not_ready\""), std::string::npos)
        << advanced_scene;
    const auto after = scene_source.Read();
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->source_generation, scene->source_generation);
    const auto absent = SendCommand(directory.socket_path(),
                                    ScenePoseRequest(*after, "scene-process-box"));
    EXPECT_NE(absent.find("\"object_not_found\""), std::string::npos) << absent;
    EXPECT_TRUE(WIFSIGNALED(manager.Stop(SIGKILL)));
  }

  ManagerProcess replacement(directory);
  ExpectPreviousRunRefused(replacement, directory);
}

#if defined(MANYFORGE_HEADLESS_TEST_ROS_EXECUTION_HOST)
TEST(ManagerDaemonProcess,
     SceneRuntimeObservationIngressFencesIdentityAndFreshness) {
  const std::filesystem::path fixture_root(MANYFORGE_HEADLESS_TEST_SCENE_OBSERVERS_FIXTURE_ROOT);
  const auto fixture = ReadManagerApplyFixtureMetadata(fixture_root / "metadata.json");
  DaemonDirectory directory;
  std::filesystem::copy(fixture_root / "retained-package", directory.apply_package_root(),
                        std::filesystem::copy_options::recursive);
  const auto prepared = deployment::FilesystemPreparedActivationRepository(directory.apply_package_root())
                            .get_verified(core::ContentDigest(fixture.prepared_activation_id));
  ASSERT_NE(prepared, nullptr);
  PublishPreparedActivationClosure(directory, *prepared);
  const auto installed_manager = PrepareManagerApplyInstalledTargets(directory);
  ConfigureHostPeers(directory, fixture.cell_id);
  {
    ManagerProcess manager(directory, directory.apply_package_root().string(),
                           fixture.admission_filename, installed_manager.string(),
                           directory.program_runner_liveness_socket_path().string());
    manager.WaitReady(directory);
    WaitForHostProcesses(directory, manager.pid());
    const HeadlessEventPeer event_peer(directory);
    const auto submitted = SendCommand(
        directory.socket_path(),
        ApplyRequest(directory, WaitForAuthoringAdmission(directory).admission_generation,
                     fixture.physical_deployment_revision, fixture.predecessor_graph_revision,
                     fixture.predecessor_retained_bundle_id, "scene-observers-apply.1", false,
                     "receipt", fixture.prepared_activation_id));
    ASSERT_NE(submitted.find("\"apply_id\""), std::string::npos) << submitted;
    auto applied = submitted;
    const auto status_request = ApplyStatusRequest(submitted);
    const auto apply_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (applied.find("\"state\":\"succeeded\"") == std::string::npos &&
           std::chrono::steady_clock::now() < apply_deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      applied = SendCommand(directory.socket_path(), status_request);
    }
    ASSERT_NE(applied.find("\"state\":\"succeeded\""), std::string::npos)
        << applied << "\nmanager stderr:\n" << ReadStartupStderr(directory);
    const auto ready = WaitForExecutionReady(directory, fixture.physical_candidate_retained_bundle_id);
    ASSERT_FALSE(ready.application_start_id.empty());
    StatusSectionReader scene_runtime_source(directory, "scene_runtime");
    StatusSectionReader scene_source(directory, "logical_scene");
    StatusSectionReader viewer_sessions(directory, "viewer_pose_sessions");
    auto initial = scene_runtime_source.Read();
    const auto projection_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    const auto active_runtime = [&] {
      if (!initial.has_value()) return false;
      const auto &identity = SceneRuntimeIdentityValue(*initial);
      return identity.is_object() && RequiredText(identity, "retained_bundle_id") ==
                                         fixture.physical_candidate_retained_bundle_id;
    };
    while (!active_runtime() && std::chrono::steady_clock::now() < projection_deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      initial = scene_runtime_source.Read();
    }
    ASSERT_TRUE(active_runtime()) << ReadStartupStderr(directory);
    const auto initial_scene = scene_source.Read();
    ASSERT_TRUE(initial_scene.has_value());
    // The launched pose-source processes open their sessions on their own
    // time; the test opens its own only after all of them have.
    const auto launched = WaitForLaunchedPoseSessions(
        viewer_sessions, {"pose_observer", "pose_planning_observer", "pose_writer"});
    ASSERT_EQ(launched.size(), 3U) << ReadStartupStderr(directory);
    const auto initial_sessions = viewer_sessions.Read();
    ASSERT_TRUE(initial_sessions.has_value());
    EXPECT_EQ(RequiredMember(initial_sessions->payload, "runtime_identity"),
              SceneRuntimeIdentityValue(*initial));
    const auto first_epoch_order = launched.at("pose_observer") + 1.0;
    const auto order_field = [](const double order) {
      return "\"source_epoch_order\":" + std::to_string(static_cast<std::uint64_t>(order));
    };

    const auto owner_read = SendCommand(
        directory.socket_path(),
        R"({"api_version":"manyforge.manager_command.v6","command":"scene_runtime_owner_read"})");
    EXPECT_NE(owner_read.find("\"ok\":true"), std::string::npos);
    // The reply names no owner epoch (contract 1.4).
    EXPECT_EQ(owner_read.find("\"scene_runtime_owner_epoch\":"),
              std::string::npos);
    EXPECT_NE(owner_read.find("\"initialization_state\":\"open\""),
              std::string::npos);
    EXPECT_NE(owner_read.find("\"runtime_identity\":"), std::string::npos);
    EXPECT_EQ(owner_read.find("\"pose_sources\":"), std::string::npos);

    auto between_request =
        deployment::parse_strict_json_model_yaml(
            SceneRuntimeBeforePlanningLatchRequest(*initial, *initial_scene))
            .root();
    auto between_fields = between_request.as_object();
    for (auto &[name, value] : between_fields)
      if (name == "command")
        value = content_identity::CanonicalValue(
            "scene_runtime_latch_between_nodes");
    std::erase_if(between_fields, [](const auto &entry) {
      return entry.first == "expected_projection_revision";
    });
    const auto between =
        SendCommand(directory.socket_path(),
                    content_identity::canonical_json(
                        content_identity::CanonicalValue(between_fields)));
    EXPECT_NE(between.find("\"ok\":true"), std::string::npos) << between;
    EXPECT_NE(between.find("\"latched_observation_count\":0"),
              std::string::npos)
        << between;
    between_fields.emplace_back(
        "scene_resource_ids",
        content_identity::CanonicalValue(
            content_identity::CanonicalValue::Array{
                content_identity::CanonicalValue("scene_object")}));
    const auto scoped =
        SendCommand(directory.socket_path(),
                    content_identity::canonical_json(
                        content_identity::CanonicalValue(between_fields)));
    EXPECT_NE(scoped.find("\"ok\":true"), std::string::npos) << scoped;
    EXPECT_NE(scoped.find("\"latched_observation_count\":0"), std::string::npos)
        << scoped;

    auto crossed_between = between_fields;
    for (auto &[name, value] : crossed_between)
      if (name == "expected_runtime_identity")
        value = DifferentSceneRuntimeIdentityValue(*initial);
    const auto crossed_latch =
        SendCommand(directory.socket_path(),
                    content_identity::canonical_json(
                        content_identity::CanonicalValue(crossed_between)));
    EXPECT_NE(crossed_latch.find("scene_runtime_identity_changed"),
              std::string::npos)
        << crossed_latch;

    const auto opened_first = SendCommand(
        directory.socket_path(),
        SceneRuntimeObserverOpenRequest(*initial, "observer-epoch-1"));
    EXPECT_NE(opened_first.find(order_field(first_epoch_order)), std::string::npos)
        << opened_first;
    const auto retry_open = SendCommand(
        directory.socket_path(),
        SceneRuntimeObserverOpenRequest(*initial, "observer-epoch-1"));
    EXPECT_NE(retry_open.find(order_field(first_epoch_order)), std::string::npos)
        << retry_open;
    const auto opened_sessions = viewer_sessions.Read();
    ASSERT_TRUE(opened_sessions.has_value());
    const auto &opened_rows = RequiredMember(opened_sessions->payload, "sessions").as_array();
    ASSERT_EQ(opened_rows.size(), 3U);
    const auto opened_row = std::find_if(opened_rows.begin(), opened_rows.end(), [](const auto &row) {
      return RequiredMember(row, "source_id").as_string() == "pose_observer";
    });
    ASSERT_NE(opened_row, opened_rows.end());
    EXPECT_EQ(RequiredMember(*opened_row, "source_epoch").as_string(), "observer-epoch-1");
    EXPECT_EQ(RequiredMember(*opened_row, "source_epoch_order").as_number(), first_epoch_order);
    // Eligible object bindings observe as "scene"; the application policy
    // is the Deployment link row only.
    const auto policy_named_binding =
        SendCommand(directory.socket_path(),
                    SceneRuntimeObserverOpenRequest(
                        *initial, "observer-epoch-1", "pose_observer",
                        "registration-box", "continuous_unattached", true));
    EXPECT_NE(policy_named_binding.find("invalid_request"),
              std::string::npos)
        << policy_named_binding;
    const auto changed_registration =
        SendCommand(directory.socket_path(),
                    SceneRuntimeObserverOpenRequest(
                        *initial, "observer-epoch-1", "pose_observer",
                        "registration-box", "scene", true));
    EXPECT_NE(
        changed_registration.find("scene_runtime_observer_request_conflict"),
        std::string::npos)
        << changed_registration;
    const auto monotonic_before_observation =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count();
    const auto accepted = SendCommand(
        directory.socket_path(),
        SceneRuntimeObserveRequest(*initial, "observer-epoch-1", 1U));
    const auto monotonic_after_observation =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count();
    EXPECT_NE(accepted.find("\"disposition\":\"observed_only\""),
              std::string::npos)
        << accepted;
    EXPECT_NE(accepted.find("\"fresh\":true"), std::string::npos) << accepted;
    EXPECT_NE(accepted.find("\"scene_application_status\":\"not_requested\""),
              std::string::npos)
        << accepted;
    EXPECT_NE(accepted.find("\"scene_projection_revision\":null"),
              std::string::npos)
        << accepted;
    EXPECT_NE(accepted.find("\"scene_request_id\":null"), std::string::npos)
        << accepted;
    EXPECT_NE(accepted.find("\"scene_update_status\":null"), std::string::npos)
        << accepted;
    const auto accepted_snapshot = scene_runtime_source.Read();
    ASSERT_TRUE(accepted_snapshot.has_value());
    const auto &accepted_pose_sources =
        RequiredMember(RequiredMember(accepted_snapshot->payload, "state"),
                       "pose_sources")
            .as_array();
    ASSERT_EQ(accepted_pose_sources.size(), 1U);
    const auto observed_at_ns =
        RequiredMember(accepted_pose_sources.front(), "observed_at_ns")
            .as_number();
    EXPECT_GE(observed_at_ns,
              static_cast<double>(monotonic_before_observation));
    EXPECT_LE(observed_at_ns, static_cast<double>(monotonic_after_observation));
    const auto duplicate = SendCommand(
        directory.socket_path(),
        SceneRuntimeObserveRequest(*initial, "observer-epoch-1", 1U));
    EXPECT_EQ(duplicate, accepted);
    const auto changed_intent =
        SendCommand(directory.socket_path(),
                    SceneRuntimeObserveRequest(*initial, "observer-epoch-1", 1U,
                                               1000000000ULL, 0.5));
    EXPECT_NE(changed_intent.find("scene_runtime_observation_request_conflict"),
              std::string::npos)
        << changed_intent;
    const auto wrong_identity = DifferentSceneRuntimeIdentityValue(*initial);
    const auto crossed_runtime = SendCommand(
        directory.socket_path(),
        SceneRuntimeObserveRequest(*initial, "observer-epoch-1", 2U,
                                   1000000000ULL, 0.25, &wrong_identity));
    EXPECT_NE(crossed_runtime.find("scene_runtime_identity_changed"),
              std::string::npos)
        << crossed_runtime;

    const auto writable_open =
        SendCommand(directory.socket_path(),
                    SceneRuntimeObserverOpenRequest(
                        *initial, "writer-epoch-1", "pose_writer",
                        "scene_object", "scene", true));
    EXPECT_NE(writable_open.find("\"ok\":true"), std::string::npos)
        << writable_open;
    // This source is installed for a different object.
    ExpectPoseSourceNotConfigured(
        SendCommand(directory.socket_path(), SceneRuntimeObserverOpenRequest(
            *initial, "writer-epoch-1", "pose_planning_observer",
            "scene_object", "scene", true)),
        "pose_planning_observer", "scene_object");
    const auto undeclared_observation =
        SendCommand(directory.socket_path(),
                    SceneRuntimeObserveRequest(*initial, "writer-epoch-1", 1U,
                                               1000000000ULL, 0.25, nullptr,
                                               "pose_writer", "scene_object",
                                               "before_planning", true));
    EXPECT_NE(
        undeclared_observation.find("scene_runtime_observation_not_declared"),
        std::string::npos)
        << undeclared_observation;

    const auto before_planning_open =
        SendCommand(directory.socket_path(),
                    SceneRuntimeObserverOpenRequest(
                        *initial, "planner-epoch-1", "pose_planning_observer",
                        "scene-process-box", "scene", true));
    EXPECT_NE(before_planning_open.find("\"ok\":true"), std::string::npos)
        << before_planning_open;
    // The installed link uses observe_only, so observations never write or latch.
    const auto never_seen_latch = SendCommand(
        directory.socket_path(),
        SceneRuntimeBeforePlanningLatchRequest(*initial, *initial_scene));
    EXPECT_NE(never_seen_latch.find("\"latched_observation_count\":0"),
              std::string::npos)
        << never_seen_latch;
    const auto added_object = SendCommand(
        directory.socket_path(),
        SceneAddRequest(*initial_scene, "scene-observers-add-object.1",
                        WaitForAuthoringAdmission(directory).admission_generation));
    ASSERT_NE(added_object.find("\"ok\":true"), std::string::npos) << added_object;
    auto scene_before_latch = scene_source.Read();
    const auto scene_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while ((!scene_before_latch.has_value() ||
            scene_before_latch->source_generation <= initial_scene->source_generation) &&
           std::chrono::steady_clock::now() < scene_deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      scene_before_latch = scene_source.Read();
    }
    ASSERT_TRUE(scene_before_latch.has_value());
    ASSERT_GT(scene_before_latch->source_generation, initial_scene->source_generation);
    const auto original_pose = SendCommand(
        directory.socket_path(), ScenePoseRequest(*scene_before_latch, "scene-process-box"));
    ASSERT_NE(original_pose.find("\"ok\":true"), std::string::npos) << original_pose;
    const auto before_planning = SendCommand(
        directory.socket_path(),
        SceneRuntimePoseObserveRequest(*initial, "planner-epoch-1", 1U));
    EXPECT_NE(before_planning.find(
                  "\"scene_application_status\":\"not_requested\""),
              std::string::npos)
        << before_planning;
    EXPECT_NE(before_planning.find("\"scene_projection_revision\":null"),
              std::string::npos)
        << before_planning;
    const auto latched = SendCommand(
        directory.socket_path(),
        SceneRuntimeBeforePlanningLatchRequest(*initial, *scene_before_latch));
    EXPECT_NE(latched.find("\"latched_observation_count\":0"),
              std::string::npos)
        << latched;
    const auto scene_after_latch = scene_source.Read();
    ASSERT_TRUE(scene_after_latch.has_value());
    EXPECT_EQ(scene_after_latch->source_generation, scene_before_latch->source_generation);
    const auto observed_pose =
        SendCommand(directory.socket_path(),
                    ScenePoseRequest(*scene_after_latch, "scene-process-box"));
    EXPECT_EQ(observed_pose, original_pose);
    const auto repeated_latch = SendCommand(
        directory.socket_path(),
        SceneRuntimeBeforePlanningLatchRequest(*initial, *scene_after_latch));
    EXPECT_NE(repeated_latch.find("\"latched_observation_count\":0"),
              std::string::npos)
        << repeated_latch;
    const auto expiring = SendCommand(
        directory.socket_path(),
        SceneRuntimePoseObserveRequest(*initial, "planner-epoch-1", 2U, 1U));
    EXPECT_NE(expiring.find("\"scene_application_status\":\"not_requested\""),
              std::string::npos)
        << expiring;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    const auto stale_observation_latch = SendCommand(
        directory.socket_path(),
        SceneRuntimeBeforePlanningLatchRequest(*initial, *scene_after_latch));
    EXPECT_NE(
        stale_observation_latch.find("\"latched_observation_count\":0"),
        std::string::npos)
        << stale_observation_latch;
    const auto scene_after_stale_latch = scene_source.Read();
    ASSERT_TRUE(scene_after_stale_latch.has_value());
    EXPECT_EQ(scene_after_stale_latch->source_generation, scene_before_latch->source_generation);

    const auto observed = scene_runtime_source.Read();
    ASSERT_TRUE(observed.has_value());
    const auto observed_bytes =
        content_identity::canonical_json(observed->payload);
    EXPECT_NE(observed_bytes.find("\"source_id\":\"pose_observer\""),
              std::string::npos);
    EXPECT_NE(observed_bytes.find("\"kind\":\"joint_state\""),
              std::string::npos);

    const auto opened_replacement = SendCommand(
        directory.socket_path(),
        SceneRuntimeObserverOpenRequest(*initial, "observer-epoch-2"));
    EXPECT_NE(opened_replacement.find(order_field(first_epoch_order + 1.0)),
              std::string::npos)
        << opened_replacement;
    const auto replaced_sessions = viewer_sessions.Read();
    ASSERT_TRUE(replaced_sessions.has_value());
    const auto &replaced_rows = RequiredMember(replaced_sessions->payload, "sessions").as_array();
    const auto replaced = std::find_if(replaced_rows.begin(), replaced_rows.end(),
        [](const auto &row) {
          return RequiredMember(row, "source_id").as_string() == "pose_observer";
        });
    ASSERT_NE(replaced, replaced_rows.end());
    EXPECT_EQ(RequiredMember(*replaced, "source_epoch").as_string(), "observer-epoch-2");
    EXPECT_EQ(RequiredMember(*replaced, "source_epoch_order").as_number(),
              first_epoch_order + 1.0);
    const auto stale = SendCommand(
        directory.socket_path(),
        SceneRuntimeObserveRequest(*initial, "observer-epoch-1", 2U));
    EXPECT_NE(stale.find("scene_runtime_observer_session_stale"),
              std::string::npos)
        << stale;
    const auto replacement_accepted = SendCommand(
        directory.socket_path(),
        SceneRuntimeObserveRequest(*initial, "observer-epoch-2", 1U, 1U));
    EXPECT_NE(replacement_accepted.find(order_field(first_epoch_order + 1.0)),
              std::string::npos)
        << replacement_accepted;

    const auto freshness_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    bool observed_stale = false;
    while (std::chrono::steady_clock::now() < freshness_deadline) {
      const auto snapshot = scene_runtime_source.Read();
      if (snapshot.has_value()) {
        const auto &sources = RequiredMember(RequiredMember(snapshot->payload, "state"),
                                             "pose_sources").as_array();
        observed_stale = std::any_of(sources.begin(), sources.end(), [](const auto &source) {
          return RequiredText(source, "source_id") == "pose_observer" &&
                 RequiredText(source, "source_epoch") == "observer-epoch-2" &&
                 RequiredMember(source, "fresh") == content_identity::CanonicalValue(false);
        });
        if (observed_stale) break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_TRUE(observed_stale);
    const auto stopped = manager.Stop(SIGTERM);
    ASSERT_TRUE(WIFEXITED(stopped));
    EXPECT_EQ(WEXITSTATUS(stopped), 0);
  }
}

// Audit R2 review finding 1: the first fresh pose source installs the scene
// runtime's first expiry from the scene lane while the command lane waits
// without a limit. The publication wakes the command lane, which then
// publishes the expiry: the board shows the source stale with no further
// command.
TEST(ManagerDaemonProcess, AFirstFreshPoseGoesStaleOnTheBoardWithoutAnotherCommand) {
  const std::filesystem::path fixture_root(MANYFORGE_HEADLESS_TEST_SCENE_OBSERVERS_FIXTURE_ROOT);
  const auto fixture = ReadManagerApplyFixtureMetadata(fixture_root / "metadata.json");
  DaemonDirectory directory;
  std::filesystem::copy(fixture_root / "retained-package", directory.apply_package_root(),
                        std::filesystem::copy_options::recursive);
  const auto prepared = deployment::FilesystemPreparedActivationRepository(directory.apply_package_root())
                            .get_verified(core::ContentDigest(fixture.prepared_activation_id));
  ASSERT_NE(prepared, nullptr);
  PublishPreparedActivationClosure(directory, *prepared);
  const auto installed_manager = PrepareManagerApplyInstalledTargets(directory);
  ConfigureHostPeers(directory, fixture.cell_id);
  {
    ManagerProcess manager(directory, directory.apply_package_root().string(),
                           fixture.admission_filename, installed_manager.string(),
                           directory.program_runner_liveness_socket_path().string());
    manager.WaitReady(directory);
    WaitForHostProcesses(directory, manager.pid());
    const HeadlessEventPeer event_peer(directory);
    const auto submitted = SendCommand(
        directory.socket_path(),
        ApplyRequest(directory, WaitForAuthoringAdmission(directory).admission_generation,
                     fixture.physical_deployment_revision, fixture.predecessor_graph_revision,
                     fixture.predecessor_retained_bundle_id, "scene-observers-expiry.1", false,
                     "receipt", fixture.prepared_activation_id));
    ASSERT_NE(submitted.find("\"apply_id\""), std::string::npos) << submitted;
    auto applied = submitted;
    const auto status_request = ApplyStatusRequest(submitted);
    const auto apply_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (applied.find("\"state\":\"succeeded\"") == std::string::npos &&
           std::chrono::steady_clock::now() < apply_deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      applied = SendCommand(directory.socket_path(), status_request);
    }
    ASSERT_NE(applied.find("\"state\":\"succeeded\""), std::string::npos)
        << applied << "\nmanager stderr:\n" << ReadStartupStderr(directory);
    const auto ready = WaitForExecutionReady(directory, fixture.physical_candidate_retained_bundle_id);
    ASSERT_FALSE(ready.application_start_id.empty());
    StatusSectionReader scene_runtime_source(directory, "scene_runtime");
    auto initial = scene_runtime_source.Read();
    const auto projection_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    const auto active_runtime = [&] {
      if (!initial.has_value()) return false;
      const auto &identity = SceneRuntimeIdentityValue(*initial);
      return identity.is_object() && RequiredText(identity, "retained_bundle_id") ==
                                         fixture.physical_candidate_retained_bundle_id;
    };
    while (!active_runtime() && std::chrono::steady_clock::now() < projection_deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      initial = scene_runtime_source.Read();
    }
    ASSERT_TRUE(active_runtime()) << ReadStartupStderr(directory);
    // The Apply also launches a pose_observer process, which opens its own
    // session for this source id. The test opens its session only after that
    // one is open, so the later open is always the test's.
    const StatusSectionReader viewer_sessions(directory, "viewer_pose_sessions");
    const auto launched = WaitForLaunchedPoseSessions(viewer_sessions, {"pose_observer"});
    ASSERT_EQ(launched.size(), 1U) << ReadStartupStderr(directory);
    const auto opened = SendCommand(directory.socket_path(),
                                    SceneRuntimeObserverOpenRequest(*initial, "observer-epoch-1"));
    ASSERT_NE(opened.find("\"source_epoch_order\":" +
                          std::to_string(static_cast<std::uint64_t>(launched.at("pose_observer") + 1.0))),
              std::string::npos)
        << opened;

    // From here only scene-lane observations and board reads: nothing asks
    // the command lane for a pass. The pause lets the Apply's own wakes
    // settle, so the lane waits without a limit (no fresh source yet).
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const auto source_fresh = [&]() -> std::optional<bool> {
      const auto snapshot = scene_runtime_source.Read();
      if (!snapshot.has_value()) return std::nullopt;
      const auto &sources =
          RequiredMember(RequiredMember(snapshot->payload, "state"), "pose_sources").as_array();
      for (const auto &source : sources)
        if (RequiredText(source, "source_id") == "pose_observer" &&
            RequiredText(source, "source_epoch") == "observer-epoch-1")
          return RequiredMember(source, "fresh") == content_identity::CanonicalValue(true);
      return std::nullopt;
    };
    const auto observe = [&](const std::uint64_t sequence, const std::uint64_t lifetime_ns) {
      const auto accepted = SendCommand(
          directory.socket_path(),
          SceneRuntimeObserveRequest(*initial, "observer-epoch-1", sequence, lifetime_ns));
      EXPECT_NE(accepted.find("\"fresh\":true"), std::string::npos) << accepted;
    };
    const auto stale_within = [&](const std::chrono::steady_clock::duration bound) {
      const auto deadline = std::chrono::steady_clock::now() + bound;
      while (std::chrono::steady_clock::now() < deadline) {
        if (source_fresh() == false) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
      return false;
    };

    // 1. The first expiry: the only fresh source.
    constexpr std::uint64_t kShortLifetimeNs = 300'000'000ULL;
    const auto first_observed_at = std::chrono::steady_clock::now();
    observe(1U, kShortLifetimeNs);
    ASSERT_TRUE(stale_within(std::chrono::seconds(5))) << ReadStartupStderr(directory);
    EXPECT_GE(std::chrono::steady_clock::now() - first_observed_at,
              std::chrono::nanoseconds(kShortLifetimeNs));

    // 2. An earlier expiry: the lane waits for a 20 s expiry; a shorter
    //    lifetime moves it to 300 ms. Without the wake the board would show
    //    the source stale only after 20 s.
    observe(2U, 20'000'000'000ULL);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    ASSERT_TRUE(source_fresh().value_or(false));
    observe(3U, kShortLifetimeNs);
    EXPECT_TRUE(stale_within(std::chrono::seconds(5))) << ReadStartupStderr(directory);
    const auto stopped = manager.Stop(SIGTERM);
    ASSERT_TRUE(WIFEXITED(stopped));
    EXPECT_EQ(WEXITSTATUS(stopped), 0);
  }
}
#endif

TEST(ManagerDaemonProcess, EnforcesOneProcessOwnerPerManagerStateRoot) {
  DaemonDirectory directory;
  ManagerProcess owner(directory);
  owner.WaitReady(directory);
  ManagerProcess contender(directory);
  const auto contender_status = contender.Wait();
  ASSERT_TRUE(WIFEXITED(contender_status));
  EXPECT_EQ(WEXITSTATUS(contender_status), 70);
  EXPECT_EQ(::kill(owner.pid(), 0), 0);
  const auto owner_status = owner.Stop(SIGTERM);
  EXPECT_TRUE(WIFEXITED(owner_status));
  EXPECT_EQ(WEXITSTATUS(owner_status), 0);
}

TEST(ManagerDaemonProcess,
     SceneCommandsFailClosedWithoutKernelAndAPreviousRunIsRefused) {
  DaemonDirectory directory;
  std::string request;
  {
    ManagerProcess manager(directory);
    manager.WaitReady(directory);
    StatusSectionReader scene_source(directory, "logical_scene");
    const auto initial = scene_source.Read();
    ASSERT_TRUE(initial.has_value());
    const auto owner_read =
        SendCommand(directory.socket_path(),
                    "{\"api_version\":\"manyforge.manager_command.v6\","
                    "\"command\":\"scene_owner_read\"}");
    EXPECT_NE(owner_read.find("\"ok\":true"), std::string::npos);
    // A read naming its resources (OD-380): the same reply with only their
    // rows, here none. The selection decodes as scene_pose_query's does.
    EXPECT_EQ(SendCommand(directory.socket_path(),
                          R"({"api_version":"manyforge.manager_command.v6",)"
                          R"("command":"scene_owner_read",)"
                          R"("scene_resource_ids":["absent","box"]})"),
              owner_read);
    for (const auto *selection :
         {R"("scene_resource_ids":[])", R"("scene_resource_ids":["b","a"])",
          R"("scene_resource_ids":["a","a"])", R"("scene_resource_ids":"a")",
          R"("unknown":true)"}) {
      const auto refused = SendCommand(
          directory.socket_path(),
          std::string(R"({"api_version":"manyforge.manager_command.v6",)"
                      R"("command":"scene_owner_read",)") +
              selection + "}");
      EXPECT_NE(refused.find("\"code\":\"invalid_request\""),
                std::string::npos)
          << selection << ": " << refused;
    }
    const auto preview = SendCommand(
        directory.socket_path(),
        ScenePreviewRequest(*initial, "scene-process-preview.1", 1U));
    EXPECT_NE(preview.find("\"ok\":false"), std::string::npos) << preview;
    EXPECT_NE(
        preview.find("\"reason\":\"scene_candidate_operation_unsupported\""),
        std::string::npos)
        << preview;
    const auto after_preview = scene_source.Read();
    ASSERT_TRUE(after_preview.has_value());
    EXPECT_EQ(after_preview->payload, initial->payload);
    EXPECT_EQ(after_preview->source_generation, initial->source_generation);
    request = SceneAddRequest(*initial, "scene-process-request.1", 1U);
    const auto committed = SendCommand(directory.socket_path(), request);
    EXPECT_NE(committed.find("\"ok\":false"), std::string::npos);
    EXPECT_NE(committed.find("\"authoring_not_ready\""), std::string::npos);
    EXPECT_NE(committed.find("\"replay_status\":\"accepted_new\""),
              std::string::npos);
    const auto replayed = SendCommand(directory.socket_path(), request);
    EXPECT_NE(replayed.find("\"authoring_not_ready\""), std::string::npos);
    EXPECT_NE(replayed.find("\"replay_status\":\"replayed_exact\""),
              std::string::npos);
    // OD-400: the refused commit is one `scene_change` record, replayed to
    // a new subscriber; its exact replay adds none.
    const auto records = ReadSceneChanges(directory);
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(RequiredMember(records[0], "sequence").as_number(), 1.0);
    EXPECT_EQ(RequiredMember(records[0], "operation_kind").as_string(),
              "add_object");
    EXPECT_EQ(RequiredMember(records[0], "scene_resource_id").as_string(),
              "scene-process-box");
    EXPECT_EQ(RequiredMember(records[0], "outcome").as_string(), "refused");
    EXPECT_EQ(RequiredMember(RequiredMember(records[0], "error"), "code")
                  .as_string(),
              "authoring_not_ready");
    EXPECT_TRUE(RequiredMember(records[0], "scene_revision_id").is_null());

    const auto published = scene_source.Read();
    ASSERT_TRUE(published.has_value());
    EXPECT_EQ(published->source_generation, initial->source_generation);
    const auto pose =
        SendCommand(directory.socket_path(),
                    ScenePoseRequest(*published, "scene-process-box"));
    EXPECT_NE(pose.find("\"object_not_found\""), std::string::npos);
    const auto stale_pose =
        SendCommand(directory.socket_path(),
                    ScenePoseRequest(*initial, "scene-process-box"));
    EXPECT_NE(stale_pose.find("\"object_not_found\""), std::string::npos);
    EXPECT_NE(stale_pose.find(
                  "\"details\":{\"scene_resource_id\":\"scene-process-box\"}"),
              std::string::npos)
        << stale_pose;
    // The owner resolves against its current projection, a same or newer
    // revision of the expected Scene; one it has not reached is refused.
    const auto ahead_pose = SendCommand(
        directory.socket_path(),
        ScenePoseRequestAheadOfOwner(*published, "scene-process-box"));
    EXPECT_NE(ahead_pose.find("\"scene_projection_changed\""),
              std::string::npos)
        << ahead_pose;
    const auto absent_pose = SendCommand(
        directory.socket_path(), ScenePoseRequest(*published, "absent-object"));
    EXPECT_NE(absent_pose.find("\"object_not_found\""), std::string::npos);
    EXPECT_NE(absent_pose.find(
                  "\"details\":{\"scene_resource_id\":\"absent-object\"}"),
              std::string::npos)
        << absent_pose;

    const auto conflict = SendCommand(
        directory.socket_path(),
        SceneAddRequest(*initial, "scene-process-request.1", 1U, 0.15));
    EXPECT_NE(conflict.find("\"request_id_conflict\""), std::string::npos)
        << conflict;
    const auto stale = SendCommand(
        directory.socket_path(),
        SceneAddRequest(*initial, "scene-process-request.stale", 1U));
    EXPECT_NE(stale.find("\"authoring_not_ready\""), std::string::npos);

    const auto status = manager.Stop(SIGKILL);
    EXPECT_TRUE(WIFSIGNALED(status));
  }

  ManagerProcess replacement(directory);
  ExpectPreviousRunRefused(replacement, directory);
}

// A mesh scene object carries captured content (OD-335). Without a digest
// the Manager takes the active Apply's capture of the URI; a supplied digest
// must name a blob in the activation raw-artifact store. A refusal is typed
// and reaches no scene owner.
TEST(ManagerDaemonProcess, SceneMeshObjectsRequireCapturedContent) {
  using content_identity::CanonicalValue;
  DaemonDirectory directory;
  ManagerProcess manager(directory);
  manager.WaitReady(directory);
  StatusSectionReader scene_source(directory, "logical_scene");
  const auto initial = scene_source.Read();
  ASSERT_TRUE(initial.has_value());
  const auto mesh = [](const std::optional<std::string> &digest) {
    CanonicalValue::Object shape;
    if (digest.has_value())
      shape.emplace_back("mesh_content_digest", CanonicalValue(*digest));
    shape.emplace_back("mesh_resource_uri", CanonicalValue("meshes/part.obj"));
    shape.emplace_back("mesh_scale", CanonicalValue(CanonicalValue::Object{
                                         {"x_m", CanonicalValue(1.0)},
                                         {"y_m", CanonicalValue(1.0)},
                                         {"z_m", CanonicalValue(1.0)},
                                     }));
    shape.emplace_back("type", CanonicalValue("mesh"));
    return CanonicalValue(std::move(shape));
  };

  // No Apply captured the URI (the cell runs its bootstrap configuration).
  const auto uncaptured_shape = mesh(std::nullopt);
  const auto uncaptured = SendCommand(
      directory.socket_path(),
      SceneAddRequest(*initial, "scene-mesh.uncaptured", 1U, 0.1, "scene-mesh",
                      &uncaptured_shape));
  EXPECT_NE(uncaptured.find("\"code\":\"scene_mesh_unavailable\""),
            std::string::npos)
      << uncaptured;
  // The typed details name the URI no Apply captured.
  EXPECT_NE(uncaptured.find("\"resource_uri\":\""), std::string::npos) << uncaptured;
  EXPECT_NE(uncaptured.find("meshes/part.obj"), std::string::npos) << uncaptured;
  EXPECT_EQ(uncaptured.find("\"content_digest\""), std::string::npos) << uncaptured;

  // A supplied digest whose blob is not stored.
  const std::string bytes = "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n";
  const auto digest = content_identity::sha256_digest(bytes);
  const auto unstored_shape = mesh(digest);
  const auto unstored = SendCommand(
      directory.socket_path(),
      SceneAddRequest(*initial, "scene-mesh.unstored", 1U, 0.1, "scene-mesh",
                      &unstored_shape));
  EXPECT_NE(unstored.find("\"code\":\"scene_mesh_unavailable\""),
            std::string::npos)
      << unstored;
  // The typed details name the digest that is not stored.
  EXPECT_NE(unstored.find("\"content_digest\":\"" + digest + "\""), std::string::npos)
      << unstored;
  const auto published = scene_source.Read();
  ASSERT_TRUE(published.has_value());
  EXPECT_EQ(published->source_generation, initial->source_generation);

  // Stored (after the start-up content collection ran, which would remove an
  // unreferenced blob): the request passes to the scene owner.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  const auto collected = [&] {
    std::ifstream input(directory.startup_stderr(), std::ios::binary);
    const std::string log{std::istreambuf_iterator<char>(input),
                          std::istreambuf_iterator<char>()};
    return log.find("Manager activation content collection") != std::string::npos;
  };
  while (!collected() && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  ASSERT_TRUE(collected());
  const auto blob = directory.activation_root() / "raw-artifacts" / "sha256" /
                    (digest.substr(7U) + ".blob");
  std::filesystem::create_directories(blob.parent_path());
  {
    std::ofstream output(blob, std::ios::binary);
    output << bytes;
  }
  const auto stored = SendCommand(
      directory.socket_path(),
      SceneAddRequest(*initial, "scene-mesh.stored", 1U, 0.1, "scene-mesh",
                      &unstored_shape));
  EXPECT_EQ(stored.find("scene_mesh_unavailable"), std::string::npos) << stored;
  // The owner's own commit result (no Manager refusal).
  EXPECT_NE(stored.find("\"replay_status\":\"accepted_new\""), std::string::npos)
      << stored;
}

#if defined(MANYFORGE_HEADLESS_TEST_ROS_EXECUTION_HOST)
/// The engine's P1, P2 and P3 surfaces, by the engine's own code, in
/// process (C13; main.cpp Serve without its links): the event loop with its
/// cycle owner, the StatusPort on program-status.sock (P2, the Manager's P2
/// state: OD-470 (ay) "the Manager answers P3 from its P2 state"), the
/// ProgramCommandPort on program-command.sock (P1, whose Hello opens the
/// Manager's link with P2's snapshot) and the EngineLiveness behind the
/// gateway's ProgramLivenessServer (P3). The loop runs on its own thread and
/// ends on the destructor's stop.
class EngineProgramSurfaces final {
public:
  EngineProgramSurfaces(const DaemonDirectory &directory, const std::string &cell_id)
      : start_(ApplicationStartIdOf(directory)),
        log_(start_, nullptr,
             [](core::LogSeverity, std::string_view, std::string_view) {},
             [] { return std::int64_t{0}; }),
        liveness_(program_engine::LivenessIdentity{
                      cell_id, std::string(program_engine::kEngineOwnerId), start_},
                  progress_, log_, true),
        loop_(clock_, log_),
        status_socket_(directory.manager_run_root(), gateway::kProgramStatusSocketName),
        status_(status_socket_.fd(), loop_, liveness_, start_, log_),
        command_socket_(directory.manager_run_root(), gateway::kProgramCommandSocketName),
        commands_(command_socket_.fd(), loop_, liveness_, liveness_, status_,
                  program_engine::SurfaceFacts{start_,
                                               [this] { return log_.AttemptHealth(); },
                                               [this] { return log_.RecordHealth(); }},
                  [this] { return owner_.CurrentValues(); }, log_),
        requests_(loop_),
        starter_(program_engine::RunStarterConfig{start_, nullptr, true}),
        owner_(clock_, loop_, requests_, starter_, commands_, status_, scene_targets_),
        liveness_server_(directory.program_runner_liveness_socket_path(),
                         [this](const std::string_view packet) { return liveness_.Handle(packet); }) {
    status_.Attach(owner_);
    owner_.SetFaultLatch(&liveness_);
    loop_.SetWakeFd(wake_.fd());
    thread_ = std::thread([this] { loop_.RunUntil(stop_, progress_, [](core::ErrorDTO) {}); });
    liveness_server_.Start();
  }
  ~EngineProgramSurfaces() {
    liveness_server_.Close();
    stop_.store(true, std::memory_order_release);
    wake_.Signal();
    thread_.join();
    commands_.Close();
    status_.Close();
  }
  EngineProgramSurfaces(const EngineProgramSurfaces &) = delete;
  EngineProgramSurfaces &operator=(const EngineProgramSurfaces &) = delete;

  /// The engine's fault latch, as its publishers and run owner call it.
  [[nodiscard]] program_engine::EngineLiveness &liveness() noexcept { return liveness_; }

private:
  std::string start_;
  program_engine::SteadyMonotonicClock clock_;
  program_engine::EventFdWaiter wake_;
  program_engine::LoopProgress progress_;
  program_engine::RecordsWriter log_;
  program_engine::EngineLiveness liveness_;
  program_engine::EventLoop loop_;
  gateway::ProgramSocket status_socket_;
  program_engine::StatusPort status_;
  gateway::ProgramSocket command_socket_;
  program_engine::ProgramCommandPort commands_;
  program_engine::LoopOwnerRequests requests_;
  program_engine::ProgramRunStarter starter_;
  program_engine::AppliedSceneTargets scene_targets_;
  program_engine::CycleOwner owner_;
  gateway::ProgramLivenessServer liveness_server_;
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

TEST(ManagerDaemonProcess,
     NativeLivenessWarningsNameTheirScopeAndRearmAfterActualSuccess) {
  const auto fixture = ReadManagerApplyFixtureMetadata();
  DaemonDirectory directory;
  std::filesystem::copy(MANYFORGE_HEADLESS_TEST_MANAGER_APPLY_PACKAGE_ROOT,
                        directory.apply_package_root(),
                        std::filesystem::copy_options::recursive);
  const auto installed_manager = PrepareManagerApplyInstalledTargets(directory);
  ConfigureHostPeers(directory);
  const auto socket = directory.program_runner_liveness_socket_path();
  ManagerProcess manager(directory, directory.apply_package_root().string(),
                         fixture.admission_filename,
                         installed_manager.string(), socket.string());
  manager.WaitReady(directory);

  const std::string prefix =
      "Manager native liveness renewal remains fail-closed:";
  const auto warning_count = [&] {
    const auto text = ReadStartupStderr(directory);
    std::size_t count = 0U;
    for (auto position = text.find(prefix); position != std::string::npos;
         position = text.find(prefix, position + prefix.size()))
      ++count;
    return count;
  };
  const auto wait_for_warning = [&](const std::size_t expected) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (warning_count() < expected &&
           std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_EQ(warning_count(), expected) << ReadStartupStderr(directory);
  };
  const auto heartbeat = std::chrono::nanoseconds(
      deployment::execution_runtime_contract::manager_liveness_policy()
          .heartbeat_period_ns);
  const auto expect_unchanged_over_heartbeats = [&](const std::size_t expected) {
    const auto deadline = std::chrono::steady_clock::now() + 3 * heartbeat;
    while (std::chrono::steady_clock::now() < deadline) {
      EXPECT_EQ(warning_count(), expected) << ReadStartupStderr(directory);
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  };

  wait_for_warning(1U);
  EXPECT_NE(ReadStartupStderr(directory).find("cell=" + fixture.cell_id),
            std::string::npos);
  EXPECT_NE(ReadStartupStderr(directory).find(
                "predicate=program_runner_liveness_probe "
                "scope=cell-role:program_runner"),
            std::string::npos);
  // The cause is the typed problem: the socket path is missing.
  EXPECT_NE(ReadStartupStderr(directory).find("Program Runner liveness.socket"),
            std::string::npos);
  EXPECT_NE(ReadStartupStderr(directory).find("missing"), std::string::npos);
  EXPECT_FALSE(ReadAuthoringAdmissionProjection(directory).authoring_allowed);
  expect_unchanged_over_heartbeats(1U);

  // A stale same-user socket changes the actual connection failure, without
  // introducing another server or modifying the renewal packet contract.
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  const auto spelling = socket.string();
  ASSERT_LT(spelling.size(), sizeof(address.sun_path));
  const int stale = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  ASSERT_GE(stale, 0);
  std::copy(spelling.begin(), spelling.end(), address.sun_path);
  const int bound = ::bind(stale, reinterpret_cast<sockaddr *>(&address),
                           sizeof(address));
  static_cast<void>(::close(stale));
  ASSERT_EQ(bound, 0);
  wait_for_warning(2U);
  EXPECT_NE(ReadStartupStderr(directory).find("Program Runner liveness.connect"),
            std::string::npos);
  expect_unchanged_over_heartbeats(2U);
  std::filesystem::remove(socket);

  // The engine's own P1, P2 and P3 code in process (EngineProgramSurfaces),
  // so its fault latch can be driven through its production entry points.
  EngineProgramSurfaces engine(directory, fixture.cell_id);
  // Owner-issued admission proves the complete validated renewal/readiness
  // path succeeded; a probe alone is not recovery.
  EXPECT_TRUE(WaitForAuthoringAdmission(directory).authoring_allowed);
  const auto recovered_warnings = warning_count();
  expect_unchanged_over_heartbeats(recovered_warnings);
  // After recovery, a failure the real engine raises while the application
  // runs: a lost value publication latches `program_bbkey_publication_failed`
  // (ValuePublisher::Latch -> CellValueSource/RunOwner::OnPublicationFault ->
  // EngineLiveness::LatchPublicationFault); the heartbeat ack carries it as
  // its runner fault. The same fault twice gives the same warning text (same
  // cell, bundle, predicate and cause), so only the success-edge reset lets
  // the second one through.
  const auto lost = program_engine::TypedError::Make(core::error_codes::kProgramBbkeyPublicationFailed,
                                                     std::nullopt, {.producer = "program_engine"});
  auto reference = engine.liveness().LatchPublicationFault(lost);
  ASSERT_TRUE(reference.has_value());
  wait_for_warning(recovered_warnings + 1U);
  EXPECT_NE(ReadStartupStderr(directory).find(
                "predicate=program_runner_fault scope=cell-role:program_runner "
                "cause="),
            std::string::npos)
      << ReadStartupStderr(directory);
  EXPECT_FALSE(ReadAuthoringAdmissionProjection(directory).authoring_allowed);
  // The deduplicated warning does not repeat while the fault lasts.
  expect_unchanged_over_heartbeats(recovered_warnings + 1U);
  // A host-confirmed loss settles it (CellValueSource::Settle /
  // RunOwner::OnLossSettled -> ClearPublicationFault): a real success.
  ASSERT_TRUE(engine.liveness().ClearPublicationFault(*reference));
  EXPECT_TRUE(WaitForAuthoringAdmission(directory).authoring_allowed);
  expect_unchanged_over_heartbeats(recovered_warnings + 1U);
  // The same fault again: the success reset the dedupe, so it warns again.
  reference = engine.liveness().LatchPublicationFault(lost);
  ASSERT_TRUE(reference.has_value());
  wait_for_warning(recovered_warnings + 2U);
  EXPECT_FALSE(ReadAuthoringAdmissionProjection(directory).authoring_allowed);
  const auto text = ReadStartupStderr(directory);
  const auto first = text.find("program_bbkey_publication_failed");
  ASSERT_NE(first, std::string::npos);
  const auto line_of = [&](const std::size_t at) {
    const auto begin = text.rfind(prefix, at);
    return text.substr(begin, text.find('\n', at) - begin);
  };
  // The typed cause names the code twice in one line; the second warning is
  // the next line's.
  const auto second = text.find("program_bbkey_publication_failed",
                                text.find('\n', first) + 1U);
  ASSERT_NE(second, std::string::npos);
  EXPECT_EQ(line_of(first), line_of(second));
  ASSERT_TRUE(engine.liveness().ClearPublicationFault(*reference));
  const auto stopped = manager.Stop(SIGTERM);
  EXPECT_TRUE(WIFEXITED(stopped));
}

TEST(ManagerDaemonProcess,
     StalledManagerOrRunnerStopsNothingAndAdmissionFollowsReadiness) {
  // Reports never expire. A Manager stalled for 1 s or 10 s, or a stalled
  // Program Runner, leaves the execution host running (no Full Stop, no
  // inhibit, no exit); admission follows readiness and is open again after
  // the next successful report.
  const auto fixture = ReadManagerApplyFixtureMetadata();
  DaemonDirectory directory;
  std::filesystem::copy(MANYFORGE_HEADLESS_TEST_MANAGER_APPLY_PACKAGE_ROOT,
                        directory.apply_package_root(),
                        std::filesystem::copy_options::recursive);
  const auto installed_manager = PrepareManagerApplyInstalledTargets(directory);
  ConfigureHostPeers(directory, fixture.cell_id);
  const auto socket = directory.program_runner_liveness_socket_path();
  ManagerProcess manager(directory, directory.apply_package_root().string(),
                         fixture.admission_filename,
                         installed_manager.string(), socket.string());
  manager.WaitReady(directory);
  const auto peers = WaitForHostProcesses(directory, manager.pid());
  ASSERT_TRUE(WaitForAuthoringAdmission(directory).authoring_allowed);
  const auto host = peers.host;
  const auto expect_host_kept = [&](const char *after) {
    SCOPED_TRACE(after);
    EXPECT_EQ(::kill(host, 0), 0);
    EXPECT_EQ(ReadDirectChildren(manager.pid()), peers.children);
    EXPECT_TRUE(WaitForAuthoringAdmission(directory).authoring_allowed);
    EXPECT_EQ(ReadStartupStderr(directory).find(
                  "Manager heartbeat renewal was rejected"),
              std::string::npos)
        << ReadStartupStderr(directory);
  };
  for (const auto stall : {std::chrono::milliseconds(1500),
                           std::chrono::milliseconds(10000)}) {
    ASSERT_EQ(::kill(manager.pid(), SIGSTOP), 0);
    std::this_thread::sleep_for(stall);
    ASSERT_EQ(::kill(manager.pid(), SIGCONT), 0);
    expect_host_kept("Manager stall");
  }
  // OD-296 (a): the Runner exchange has no time limit. A stalled (alive)
  // Runner only holds the Manager's Runner lane: no contact loss is
  // declared, so readiness and admission stay as they were.
  ASSERT_EQ(::kill(peers.engine, SIGSTOP), 0);
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));
  EXPECT_TRUE(ReadAuthoringAdmissionProjection(directory).authoring_allowed);
  EXPECT_EQ(::kill(host, 0), 0);
  ASSERT_EQ(::kill(peers.engine, SIGCONT), 0);
  expect_host_kept("Program Runner stall");
  const auto stopped = manager.Stop(SIGTERM);
  EXPECT_TRUE(WIFEXITED(stopped));
}

TEST(ManagerDaemonProcess,
     ALateExecutionHostReplyIsLoggedNeverHaltsAndTheHostIsKept) {
  // OD-290 (a): a slow host reply is information, never a trigger. An
  // exchange waits with no time limit and never holds the Manager's loop;
  // one still outstanding at the next observation tick is logged once, and
  // once more when its reply arrives. Nothing is halted, the host unit is
  // not faulted and the host is kept. Only the Apply's first exchange, its
  // fence admission observation, is slow: the test-boundary build of the
  // real host holds that one reply until the test releases it, and every
  // other host lane keeps serving. (The Apply's component inspection runs in
  // the unit's busy phase, which the late-reply log leaves to its owner, so
  // it cannot stand in here.)
  const auto fixture = ReadManagerApplyFixtureMetadata();
  DaemonDirectory directory;
  std::filesystem::copy(MANYFORGE_HEADLESS_TEST_MANAGER_APPLY_PACKAGE_ROOT,
                        directory.apply_package_root(),
                        std::filesystem::copy_options::recursive);
  const auto installed_manager = PrepareManagerApplyInstalledTargets(
      directory, MANYFORGE_HEADLESS_TEST_ROS_LATE_REPLY_EXECUTION_HOST);
  ConfigureHostPeers(directory, fixture.cell_id);
  const auto socket = directory.program_runner_liveness_socket_path();
  ManagerProcess manager(directory, directory.apply_package_root().string(),
                         fixture.admission_filename,
                         installed_manager.string(), socket.string());
  manager.WaitReady(directory);
  const auto peers = WaitForHostProcesses(directory, manager.pid());
  ASSERT_TRUE(WaitForAuthoringAdmission(directory).authoring_allowed);
  const HeadlessEventPeer event_peer(directory);
  const auto host = peers.host;
  const auto count = [&](const std::string_view text) {
    const auto log = ReadStartupStderr(directory);
    std::size_t found = 0U;
    for (auto at = log.find(text); at != std::string::npos;
         at = log.find(text, at + text.size()))
      ++found;
    return found;
  };
  // The one stderr line that carries `text` (empty when absent).
  const auto line_of = [&](const std::string_view text) {
    const auto log = ReadStartupStderr(directory);
    const auto at = log.find(text);
    if (at == std::string::npos) return std::string{};
    const auto begin = log.rfind('\n', at);
    const auto first = begin == std::string::npos ? 0U : begin + 1U;
    return log.substr(first, log.find('\n', at) - first);
  };
  // Polls a fact the Manager or the host publishes; the deadline only ends a
  // failed wait.
  const auto wait_until = [](const auto &fact) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!fact() && std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return fact();
  };
  using content_identity::CanonicalValue;
  const auto read_events = [&] {
    return SendCommand(
        directory.execution_socket_path(),
        content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
            {"api_version", CanonicalValue("manyforge.execution_command.v6")},
            {"after_sequence", CanonicalValue(0.0)},
            {"command", CanonicalValue("events")},
            {"limit", CanonicalValue(1.0)}})));
  };
  constexpr std::string_view event = "\"code\":\"execution_host_late_reply\"";
  constexpr std::string_view settled =
      "\"code\":\"execution_host_late_reply_settled\"";
  constexpr std::string_view shutdown_requested =
      "execution host child shutdown requested";
  const auto run_root = directory.execution_run_root();
  const auto entered = run_root / "reply-late.entered";

  // Select the hold, then start an Apply: its fence admission observation
  // reply is held.
  {
    const auto staged = run_root / "reply-late.mode.staged";
    std::ofstream(staged, std::ios::binary | std::ios::trunc)
        << "fence_observe_admission";
    std::filesystem::rename(staged, run_root / "reply-late.mode");
  }
  const auto submitted = SendCommand(
      directory.socket_path(),
      ApplyRequest(directory,
                   WaitForAuthoringAdmission(directory).admission_generation,
                   fixture.physical_deployment_revision,
                   fixture.predecessor_graph_revision,
                   fixture.predecessor_retained_bundle_id,
                   "manager-late-reply-apply.1"));
  ASSERT_NE(submitted.find("\"apply_id\""), std::string::npos) << submitted;
  const auto apply_status_request = ApplyStatusRequest(submitted);
  const auto apply_succeeded = [&] {
    return SendCommand(directory.socket_path(), apply_status_request)
               .find("\"state\":\"succeeded\"") != std::string::npos;
  };
  ASSERT_TRUE(wait_until([&] { return std::filesystem::exists(entered); }))
      << ReadStartupStderr(directory);
  ASSERT_TRUE(wait_until([&] { return count(event) != 0U; }))
      << ReadStartupStderr(directory);
  // One line naming the held exchange; no Halt.
  EXPECT_EQ(count(event), 1U) << ReadStartupStderr(directory);
  const auto late_line = line_of(event);
  EXPECT_NE(late_line.find("\"exchange\":\"fence_observe_admission\""),
            std::string::npos)
      << late_line;
  EXPECT_EQ(late_line.find("\"halt\""), std::string::npos) << late_line;
  const auto events = read_events();
  EXPECT_NE(events.find("\"last_stop_event_id\":null"), std::string::npos)
      << events;
  // The host is kept and the Apply waits for the reply (no time limit).
  EXPECT_EQ(::kill(host, 0), 0);
  EXPECT_EQ(ReadDirectChildren(manager.pid()), peers.children);
  EXPECT_FALSE(apply_succeeded());
  // A Stop never uses the management channel: the Halt goes on the
  // Manager's urgent-control link (OD-541), which no held reply delays;
  // test_manager_urgent_link covers that link.
  EXPECT_EQ(count(settled), 0U) << ReadStartupStderr(directory);

  // Release the held reply: the Apply reads it and goes on to succeed, and
  // the Manager logs that it arrived. The host was never stopped or
  // replaced.
  std::ofstream(run_root / "reply-late.release") << "release\n";
  ASSERT_TRUE(wait_until([&] { return count(settled) != 0U; }))
      << ReadStartupStderr(directory);
  EXPECT_NE(line_of(settled).find("\"exchange\":\"fence_observe_admission\""),
            std::string::npos)
      << line_of(settled);
  ASSERT_TRUE(wait_until(apply_succeeded))
      << SendCommand(directory.socket_path(), apply_status_request)
      << "\nmanager stderr:\n" << ReadStartupStderr(directory);
  EXPECT_EQ(::kill(host, 0), 0);
  EXPECT_EQ(ReadDirectChildren(manager.pid()), peers.children);
  EXPECT_EQ(count(shutdown_requested), 0U) << ReadStartupStderr(directory);
  EXPECT_EQ(count("stopping execution host child"), 0U)
      << ReadStartupStderr(directory);
  // Still one line for the held exchange. A later exchange that is slow on
  // a loaded machine logs its own line (OD-290 (a)); it is not counted here.
  EXPECT_EQ(count("\"code\":\"execution_host_late_reply\","
                  "\"exchange\":\"fence_observe_admission\""),
            1U)
      << ReadStartupStderr(directory);

  // The host is kept until the application ends: the orderly stop is the
  // first and only time the Manager asks it to shut down.
  const auto shutdown = SendCommand(
      directory.socket_path(),
      R"({"api_version":"manyforge.manager_command.v6","command":"shutdown_runtime"})");
  EXPECT_NE(shutdown.find("\"ok\":true"), std::string::npos) << shutdown;
  const auto status = manager.Wait();
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0) << ReadStartupStderr(directory);
  EXPECT_EQ(count(shutdown_requested), 1U) << ReadStartupStderr(directory);
}

// C13: the Manager's three one-packet exchanges against their real peers.
// packet_framing.hpp's marked framing is not theirs: P3 (the engine's
// ProgramLivenessServer) and the execution host's sockets (one typed
// ExecutionCommand / ExecutionReply packet each way, OD-470 (b), (s)) take
// one raw packet. A Manager that marked its packets met them nowhere: the
// engine dropped the liveness probe ("packet is not a P3 frame"), the host
// refused the Halt and the carrier Stop as not matching their schema. Each
// site is driven here by the Manager's own code against the real peer:
//   P3            the real engine process opens the authoring admission
//                 only when the Manager's liveness exchange succeeds;
//   carrier loss  the Manager's send and read (detail::SendLocalRequest and
//                 detail::ReadLocalReply, which SendLocalPacketWithoutWaiting
//                 and SettleCarrierStops use) carry the typed
//                 `set_carried_object_lost` frame on the real host's
//                 execution-command.sock, and its typed answer comes back;
//                 the marked spelling of the same frame is refused, so the
//                 check tells the two apart (the carrier Stop itself goes on
//                 the urgent-control link, OD-541: test_manager_urgent_link);
//   urgent Halt   the application stop's Halt completes on the real host.
TEST(ManagerDaemonProcess, TheManagersOnePacketExchangesMeetTheirRealPeers) {
  const auto fixture = ReadManagerApplyFixtureMetadata();
  DaemonDirectory directory;
  std::filesystem::copy(MANYFORGE_HEADLESS_TEST_MANAGER_APPLY_PACKAGE_ROOT,
                        directory.apply_package_root(),
                        std::filesystem::copy_options::recursive);
  const auto installed_manager = PrepareManagerApplyInstalledTargets(directory);
  ConfigureHostPeers(directory, fixture.cell_id);
  const auto socket = directory.program_runner_liveness_socket_path();
  ManagerProcess manager(directory, directory.apply_package_root().string(),
                         fixture.admission_filename, installed_manager.string(),
                         socket.string());
  manager.WaitReady(directory);
  const auto peers = WaitForHostProcesses(directory, manager.pid());

  const HeadlessEventPeer event_peer(directory);
  // P3.
  ASSERT_TRUE(WaitForAuthoringAdmission(directory).authoring_allowed)
      << ReadStartupStderr(directory);
  EXPECT_EQ(ReadStartupStderr(directory).find("Program Runner liveness acknowledgement"),
            std::string::npos)
      << ReadStartupStderr(directory);
  EXPECT_EQ(ReadDirectChildren(manager.pid()), peers.children);

  // Carrier loss.
  using content_identity::CanonicalValue;
  const auto attribution = CanonicalValue(CanonicalValue::Object{
      {"assurance", CanonicalValue("unverified")},
      {"principal_id", CanonicalValue(nullptr)},
      {"transport", CanonicalValue("internal")}});
  const auto frame_of = [&](const std::string_view command, CanonicalValue request) {
    return ExecutionCommandFrame(content_identity::canonical_json(
        CanonicalValue(CanonicalValue::Object{
            {"api_version", CanonicalValue("manyforge.execution_command.v6")},
            {"attribution", attribution},
            {"command", CanonicalValue(std::string(command))},
            {"request", std::move(request)}})));
  };
  const auto signal = frame_of(
      "set_carried_object_lost",
      CanonicalValue(CanonicalValue::Object{
          {"carried_object_attachment_id", CanonicalValue(nullptr)},
          {"command_target_id", CanonicalValue("regression-gripper")},
          {"controllable_component_id", CanonicalValue("regression-arm")},
          {"level", CanonicalValue(true)},
          {"loss_event_id", CanonicalValue(nullptr)},
          {"scene_resource_id", CanonicalValue(nullptr)},
          {"set_key", CanonicalValue(nullptr)}}));
  const auto control = directory.execution_run_root() / "execution-command.sock";
  // One exchange as the Manager makes it: its send, then its read.
  const auto exchange = [&](const std::string &request) {
    const int connection = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (connection < 0) throw std::runtime_error("control client socket failed");
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const auto spelling = control.string();
    std::copy(spelling.begin(), spelling.end(), address.sun_path);
    std::string reply;
    try {
      if (::connect(connection, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0)
        throw std::runtime_error("control client connect failed");
      if (!detail::SendLocalRequest(connection, request, "Kernel carried-object-lost signal",
                                    core::kMaximumCellAdmissionJsonResponseBytes,
                                    [] { return false; }))
        throw std::runtime_error("the host closed before the request");
      for (;;) {
        if (detail::WaitForLocalPeer(connection, POLLIN, -1) !=
            detail::LocalPeerWaitEnd::kReady)
          throw std::runtime_error("the host closed before the reply");
        const auto read = detail::ReadLocalReply(
            connection, core::kMaximumCellAdmissionJsonResponseBytes, reply);
        if (read == detail::LocalReplyRead::kReply) break;
        if (read != detail::LocalReplyRead::kNotYet)
          throw std::runtime_error("the host's reply is absent or oversized");
      }
    } catch (...) {
      static_cast<void>(::close(connection));
      throw;
    }
    static_cast<void>(::close(connection));
    return ExecutionReplyJson(reply);
  };
  // The host uses this reason for an empty, oversized, or unverifiable frame.
  constexpr std::string_view not_its_schema = "\"reason\":\"frame_not_verified\"";
  const auto answer = exchange(signal);
  EXPECT_EQ(answer.find(not_its_schema), std::string::npos) << answer;
  // The host refuses packet_framing.hpp's last-packet marker before the frame.
  const auto marked = exchange(std::string(1U, '\x02') + signal);
  EXPECT_NE(marked.find(not_its_schema), std::string::npos) << marked;

  // Urgent Halt: the application stop's Halt.
  const auto shutdown = SendCommand(
      directory.socket_path(),
      R"({"api_version":"manyforge.manager_command.v6","command":"shutdown_runtime"})");
  EXPECT_NE(shutdown.find("\"ok\":true"), std::string::npos) << shutdown;
  const auto status = manager.Wait();
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0) << ReadStartupStderr(directory);
  const auto log = ReadStartupStderr(directory);
  EXPECT_NE(log.find("application stop: halt complete"), std::string::npos) << log;
  EXPECT_EQ(log.find("application stop: halt not confirmed"), std::string::npos) << log;
}

TEST(ManagerDaemonProcess,
     RobotiqPositionHostApplyPublishesAControllableCellWithoutMotion) {
  const auto fixture = ReadManagerApplyFixtureMetadata(
      MANYFORGE_HEADLESS_TEST_ROBOTIQ_POSITION_METADATA);
  DaemonDirectory directory(true);
  std::filesystem::copy(MANYFORGE_HEADLESS_TEST_ROBOTIQ_POSITION_PACKAGE_ROOT,
                        directory.apply_package_root(),
                        std::filesystem::copy_options::recursive);
  const deployment::FilesystemPreparedActivationRepository package_activations(
      directory.apply_package_root());
  const auto prepared = package_activations.get_verified(
      core::ContentDigest(fixture.prepared_activation_id));
  ASSERT_NE(prepared, nullptr);
  PublishPreparedActivationClosure(directory, *prepared);
  const auto installed_manager = PrepareManagerApplyInstalledTargets(directory);
  ConfigureHostPeers(directory, fixture.cell_id);
  ManagerProcess manager(directory, directory.apply_package_root().string(),
                         fixture.admission_filename,
                         installed_manager.string(),
                         directory.program_runner_liveness_socket_path().string());
  manager.WaitReady(directory);
  WaitForHostProcesses(directory, manager.pid());

  StatusSectionReader manager_source(directory, "manager");
  const auto initial = manager_source.Read();
  ASSERT_TRUE(initial.has_value());
  const auto request = ApplyRequest(
      directory,
      WaitForAuthoringAdmission(directory).admission_generation,
      fixture.physical_deployment_revision,
      fixture.predecessor_graph_revision,
      fixture.predecessor_retained_bundle_id,
      "manager-robotiq-position-apply.1", false, "receipt",
      fixture.prepared_activation_id);
  const auto submitted = SendCommand(directory.socket_path(), request);
  ASSERT_NE(submitted.find("\"apply_id\""), std::string::npos)
      << submitted;
  auto applied = submitted;
  const auto status_request = ApplyStatusRequest(submitted);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(20);
  while (applied.find("\"state\":\"succeeded\"") ==
             std::string::npos &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    applied = SendCommand(directory.socket_path(), status_request);
  }
  ASSERT_NE(applied.find("\"state\":\"succeeded\""),
            std::string::npos)
      << applied << "\nmanager stderr:\n" << ReadStartupStderr(directory);
  const auto applied_status = SendCommand(directory.socket_path(), status_request);
  EXPECT_NE(applied_status.find("\"failure_acknowledgement\":\"unavailable\""),
            std::string::npos);
  const auto ready = WaitForExecutionReady(
      directory, fixture.physical_candidate_retained_bundle_id);
  EXPECT_FALSE(ready.application_start_id.empty());
  const auto status = SendCommand(
      directory.execution_socket_path(),
      R"({"api_version":"manyforge.execution_command.v6","command":"status"})");
  ASSERT_NE(status.find("\"ok\":true"), std::string::npos) << status;
  EXPECT_NE(status.find("tool.gripper.command"), std::string::npos)
      << status;
  EXPECT_EQ(status.find("execution.trajectory.execute"), std::string::npos)
      << status;
}

TEST(
    ManagerDaemonProcess,
    PneumaticCommandedFeedbackAliasInitialApplyPublishesAControllableCellWithoutMotion) {
  const auto fixture = ReadManagerApplyFixtureMetadata(
      MANYFORGE_HEADLESS_TEST_PNEUMATIC_COMMANDED_FEEDBACK_METADATA);
  DaemonDirectory directory(true);
  std::filesystem::copy(
      MANYFORGE_HEADLESS_TEST_PNEUMATIC_COMMANDED_FEEDBACK_PACKAGE_ROOT,
      directory.apply_package_root(), std::filesystem::copy_options::recursive);
  // Inspect the actual generated product: the command and feedback bindings
  // share one pneumatic target, so this exercises the scalar alias closure.
  const deployment::FilesystemVerifiedRetainedBundleSource bundles(
      directory.apply_package_root());
  const auto candidate = bundles.get_verified(
      core::RetainedBundleId(fixture.physical_candidate_retained_bundle_id));
  ASSERT_NE(candidate, nullptr);
  const auto &graph = candidate->value().cell_graph;
  ASSERT_EQ(graph.controllable_components.size(), 1U);
  ASSERT_EQ(graph.runtime_units.size(), 1U);
  ASSERT_EQ(graph.control_bindings.size(), 2U);
  const auto configuration = deployment::
      ros2_control_execution_runtime_contract::require_configuration(
          *candidate, graph.runtime_units.front().runtime_unit_id);
  ASSERT_EQ(configuration.gripper_target_configurations.size(), 1U);
  const auto &gripper = configuration.gripper_target_configurations.front();
  EXPECT_EQ(gripper.actuation_kind, "pneumatic");
  EXPECT_EQ(gripper.output_mode, core::GripperOutputMode::kCommanded);
  ASSERT_EQ(configuration.controller_profiles.size(), 1U);
  EXPECT_EQ(configuration.controller_profiles.front().lane, "mock");
  EXPECT_EQ(configuration.controller_profiles.front().model_family_id,
            "lite_gripper");
  const auto command_binding = std::find_if(
      graph.control_bindings.begin(), graph.control_bindings.end(),
      [](const auto &binding) {
        return binding.capability_id.value() == "tool.gripper.command";
      });
  const auto feedback_binding = std::find_if(
      graph.control_bindings.begin(), graph.control_bindings.end(),
      [](const auto &binding) {
        return binding.capability_id.value() == "tool.gripper.feedback";
      });
  ASSERT_NE(command_binding, graph.control_bindings.end());
  ASSERT_NE(feedback_binding, graph.control_bindings.end());
  EXPECT_EQ(command_binding->controllable_component_id,
            graph.controllable_components.front().controllable_component_id);
  EXPECT_EQ(command_binding->controllable_component_id,
            gripper.controllable_component_id);
  EXPECT_EQ(command_binding->command_target_id, gripper.command_target_id);
  EXPECT_EQ(feedback_binding->controllable_component_id,
            command_binding->controllable_component_id);
  EXPECT_EQ(feedback_binding->command_target_id,
            command_binding->command_target_id);
  EXPECT_EQ(feedback_binding->control_domain_id,
            command_binding->control_domain_id);
  EXPECT_EQ(feedback_binding->provider_runtime_unit_id,
            command_binding->provider_runtime_unit_id);
  EXPECT_EQ(feedback_binding->resource_bindings,
            command_binding->resource_bindings);

  const deployment::FilesystemPreparedActivationRepository package_activations(
      directory.apply_package_root());
  const auto prepared = package_activations.get_verified(
      core::ContentDigest(fixture.prepared_activation_id));
  ASSERT_NE(prepared, nullptr);
  PublishPreparedActivationClosure(directory, *prepared);
  const auto installed_manager = PrepareManagerApplyInstalledTargets(directory);
  ConfigureHostPeers(directory, fixture.cell_id);
  ManagerProcess manager(directory, directory.apply_package_root().string(),
                         fixture.admission_filename, installed_manager.string(),
                         directory.program_runner_liveness_socket_path().string());
  manager.WaitReady(directory);
  WaitForHostProcesses(directory, manager.pid());

  StatusSectionReader manager_source(directory, "manager");
  const auto initial = manager_source.Read();
  ASSERT_TRUE(initial.has_value());
  const auto request = ApplyRequest(
      directory,
      WaitForAuthoringAdmission(directory).admission_generation,
      fixture.physical_deployment_revision, fixture.predecessor_graph_revision,
      fixture.predecessor_retained_bundle_id,
      "manager-pneumatic-commanded-feedback-apply.1", false, "receipt",
      fixture.prepared_activation_id);
  const auto submitted = SendCommand(directory.socket_path(), request);
  ASSERT_NE(submitted.find("\"apply_id\""), std::string::npos) << submitted;
  auto applied = submitted;
  const auto status_request = ApplyStatusRequest(submitted);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(20);
  while (applied.find("\"state\":\"succeeded\"") == std::string::npos &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    applied = SendCommand(directory.socket_path(), status_request);
  }
  ASSERT_NE(applied.find("\"state\":\"succeeded\""), std::string::npos)
      << applied << "\nmanager stderr:\n"
      << ReadStartupStderr(directory);
  const auto ready = WaitForExecutionReady(
      directory, fixture.physical_candidate_retained_bundle_id);
  EXPECT_FALSE(ready.application_start_id.empty());
  // The Manager's own source refreshes on its next observation cycle, which
  // may follow the Apply's terminal record and the host's readiness.
  auto current = manager_source.Read();
  const auto source_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while ((!current.has_value() ||
          RequiredText(RequiredMember(current->payload, "active"),
                       "retained_bundle_id") !=
              fixture.physical_candidate_retained_bundle_id) &&
         std::chrono::steady_clock::now() < source_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    current = manager_source.Read();
  }
  ASSERT_TRUE(current.has_value());
  EXPECT_EQ(RequiredText(RequiredMember(current->payload, "active"),
                         "retained_bundle_id"),
            fixture.physical_candidate_retained_bundle_id);
  // OD-641: the applied configuration's alarm resource inventory is published
  // in the same value as its identity (the gripper's bound resources).
  const auto &inventory =
      RequiredMember(RequiredMember(current->payload, "active"), "alarm_resources");
  EXPECT_EQ(inventory, BuildAlarmResourceInventory(*candidate));
  EXPECT_FALSE(RequiredMember(inventory, "resource_ids").as_array().empty());
  const auto status = SendCommand(
      directory.execution_socket_path(),
      R"({"api_version":"manyforge.execution_command.v6","command":"status"})");
  ASSERT_NE(status.find("\"ok\":true"), std::string::npos) << status;
  EXPECT_NE(status.find("tool.gripper.command"), std::string::npos) << status;
  EXPECT_EQ(status.find("execution.trajectory.execute"), std::string::npos)
      << status;
}

TEST(ManagerDaemonProcess,
     DestructiveApplyImpactRequiresExplicitAcceptanceOfItsExactDigest) {
  const auto fixture = ReadManagerApplyFixtureMetadata();
  DaemonDirectory directory;
  std::filesystem::copy(MANYFORGE_HEADLESS_TEST_MANAGER_APPLY_PACKAGE_ROOT,
                        directory.apply_package_root(),
                        std::filesystem::copy_options::recursive);
  const auto package_root = directory.apply_package_root().string();
  const auto installed_manager = PrepareManagerApplyInstalledTargets(directory);
  ConfigureHostPeers(directory, fixture.cell_id);
  ManagerProcess manager(directory, package_root, fixture.admission_filename,
                         installed_manager.string(),
                         directory.program_runner_liveness_socket_path().string());
  manager.WaitReady(directory);
  WaitForHostProcesses(directory, manager.pid());
  StatusSectionReader manager_source(directory, "manager");
  const auto before = manager_source.Read();
  ASSERT_TRUE(before.has_value());
  // First Apply the physical fixture cell with its Program.
  const auto physical_submitted = SendCommand(
      directory.socket_path(),
      ApplyRequest(directory,
                   WaitForAuthoringAdmission(directory).admission_generation,
                   fixture.physical_deployment_revision,
                   fixture.predecessor_graph_revision,
                   fixture.predecessor_retained_bundle_id,
                   "impact-physical-apply.1"));
  const auto physical_status_request = ApplyStatusRequest(physical_submitted);
  auto physical_applied = physical_submitted;
  const auto physical_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(20);
  while (physical_applied.find("\"state\":\"succeeded\"") == std::string::npos &&
         std::chrono::steady_clock::now() < physical_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    physical_applied = SendCommand(directory.socket_path(), physical_status_request);
  }
  ASSERT_NE(physical_applied.find("\"state\":\"succeeded\""), std::string::npos)
      << physical_applied << "\nmanager stderr:\n" << ReadStartupStderr(directory);
  const auto physical =
      deployment::FilesystemVerifiedRetainedBundleSource(
          directory.apply_package_root())
          .get_verified(core::RetainedBundleId(
              fixture.physical_candidate_retained_bundle_id));
  ASSERT_NE(physical, nullptr);
  const auto physical_graph_revision =
      physical->value().cell_graph.graph_revision.value();

  // Then Close (the Apply of the empty intent) without a Program: the active
  // physical cell's components are removed, a destructive impact.
  const auto close_prepared_activation_id =
      PublishTestCloseWithoutProgram(directory, fixture);
  const auto admission =
      WaitForAuthoringAdmission(directory).admission_generation;
  std::string last_request;
  const auto submit = [&](const std::string_view request_name,
                          const std::string_view accepted) {
    last_request =
        ApplyRequest(directory, admission,
                     fixture.close_deployment_revision,
                     physical_graph_revision,
                     fixture.physical_candidate_retained_bundle_id, request_name,
                     false, accepted, close_prepared_activation_id);
    const auto response = SendCommand(directory.socket_path(), last_request);
    return response;
  };

  const auto unaccepted = submit("impact-unaccepted", "");
  EXPECT_NE(unaccepted.find("\"code\":\"confirmation_required\""),
            std::string::npos)
      << unaccepted;
  EXPECT_NE(unaccepted.find("\"details\":{}"),
            std::string::npos)
      << unaccepted;
  const auto wrong = submit(
      "impact-wrong",
      "sha256:0000000000000000000000000000000000000000000000000000000000000000");
  EXPECT_NE(wrong.find("\"code\":\"confirmation_required\""),
            std::string::npos)
      << wrong;
  EXPECT_NE(wrong.find("\"details\":{}"),
            std::string::npos)
      << wrong;
  // Neither refusal recorded an operation or changed the active selection.
  const auto unchanged = manager_source.Read();
  ASSERT_TRUE(unchanged.has_value());
  const auto unchanged_payload =
      content_identity::canonical_json(unchanged->payload);
  EXPECT_EQ(unchanged_payload.find(TestRequestKeyText("impact-unaccepted")),
            std::string::npos);
  EXPECT_EQ(unchanged_payload.find(TestRequestKeyText("impact-wrong")),
            std::string::npos);

  const auto accepted = submit("impact-accepted", "receipt");
  EXPECT_EQ(accepted.find("\"code\":\"confirmation_required\""),
            std::string::npos)
      << accepted;
  EXPECT_NE(accepted.find("\"ok\":true"), std::string::npos) << accepted;

  // Once that exact request is durable, a conflicting replay is not a
  // pre-acceptance no-op even though the conflict is found synchronously.
  auto changed_replay =
      deployment::parse_strict_json_model_yaml(last_request).root().as_object();
  for (auto &[name, value] : changed_replay) {
    if (name == "source_label") {
      value = content_identity::CanonicalValue("changed-replay-source");
    }
  }
  const auto replay = deployment::parse_strict_json_model_yaml(SendCommand(
                          directory.socket_path(),
                          content_identity::canonical_json(
                              content_identity::CanonicalValue(
                                  std::move(changed_replay)))))
                          .root();
  ASSERT_EQ(RequiredMember(replay, "ok"),
            content_identity::CanonicalValue(false));
  const auto &replay_error = RequiredMember(replay, "error");
  EXPECT_EQ(RequiredText(replay_error, "code"), "apply_rejected");
  // Error responses always carry details; this refusal carries no effect.
  EXPECT_EQ(RequiredMember(replay_error, "details").find_object_member("effect"), nullptr)
      << content_identity::canonical_json(replay);
}

// OD-507 (P2): the receipt table is the one owner of the stored prepared
// activations. Ten abandoned previews after an Apply keep their prepared
// activations and the applied one (the store had a count bound of 8 before),
// and a Manager restarted on the same activation root bootstraps with them
// stored: no special case.
TEST(ManagerDaemonProcess,
     TheTrimKeepsTheAppliedAndHeldActivationsAndARestartStillBootstraps) {
  const auto fixture = ReadManagerApplyFixtureMetadata();
  DaemonDirectory directory;
  std::filesystem::copy(MANYFORGE_HEADLESS_TEST_MANAGER_APPLY_PACKAGE_ROOT,
                        directory.apply_package_root(),
                        std::filesystem::copy_options::recursive);
  const auto package_root = directory.apply_package_root().string();
  const auto installed_manager = PrepareManagerApplyInstalledTargets(directory);
  const auto stored = [&](const std::string_view prepared_activation_id) {
    return std::filesystem::exists(
        directory.activation_root() / "prepared-activations" /
        (std::string(prepared_activation_id.substr(7U)) + ".json"));
  };
  std::string applied_id;
  std::vector<std::string> previewed;
  {
    ConfigureHostPeers(directory, fixture.cell_id);
    ManagerProcess manager(directory, package_root, fixture.admission_filename,
                           installed_manager.string(),
                           directory.program_runner_liveness_socket_path().string());
    manager.WaitReady(directory);
    WaitForHostProcesses(directory, manager.pid());
    const auto request = ApplyRequest(
        directory, WaitForAuthoringAdmission(directory).admission_generation,
        fixture.physical_deployment_revision, fixture.predecessor_graph_revision,
        fixture.predecessor_retained_bundle_id, "trim-physical-apply.1");
    applied_id = RequiredText(
        RequiredMember(deployment::parse_strict_json_model_yaml(request).root(),
                       "prepared_activation"),
        "prepared_activation_id");
    const auto submitted = SendCommand(directory.socket_path(), request);
    const auto status_request = ApplyStatusRequest(submitted);
    auto applied = submitted;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (applied.find("\"state\":\"succeeded\"") == std::string::npos &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      applied = SendCommand(directory.socket_path(), status_request);
    }
    ASSERT_NE(applied.find("\"state\":\"succeeded\""), std::string::npos)
        << applied << "\nmanager stderr:\n" << ReadStartupStderr(directory);
    const auto physical =
        deployment::FilesystemVerifiedRetainedBundleSource(
            directory.apply_package_root())
            .get_verified(core::RetainedBundleId(
                fixture.physical_candidate_retained_bundle_id));
    ASSERT_NE(physical, nullptr);
    const auto admission =
        WaitForAuthoringAdmission(directory).admission_generation;
    // Ten previews of ten prepared Closes, none applied.
    for (std::size_t index = 0U; index < 10U; ++index) {
      auto digest = std::string("sha256:") + std::string(64U, 'c');
      digest.back() = static_cast<char>('0' + index);
      previewed.push_back(PublishTestCloseWithoutProgram(directory, fixture, digest));
      static_cast<void>(ApplyRequest(
          directory, admission, fixture.close_deployment_revision,
          physical->value().cell_graph.graph_revision.value(),
          fixture.physical_candidate_retained_bundle_id,
          "trim-abandoned." + std::to_string(index), false, "receipt",
          previewed.back()));
    }
    EXPECT_TRUE(stored(applied_id));
    for (const auto &id : previewed) EXPECT_TRUE(stored(id)) << id;
    const auto stopped = manager.Stop(SIGTERM);
    EXPECT_TRUE(WIFEXITED(stopped)) << stopped;
  }
  // A restart: a new Manager state folder, the same activation root.
  for (const auto &root :
       {directory.manager_root(), directory.manager_run_root(),
        directory.execution_state_root(), directory.execution_run_root()}) {
    std::filesystem::remove_all(root);
    std::filesystem::create_directory(root);
  }
  ConfigureHostPeers(directory);
  ManagerProcess restarted(directory, package_root, fixture.admission_filename,
                           installed_manager.string());
  EXPECT_NO_THROW(restarted.WaitReady(directory))
      << ReadStartupStderr(directory);
  EXPECT_TRUE(stored(applied_id));
  for (const auto &id : previewed) EXPECT_TRUE(stored(id)) << id;
}

TEST(ManagerDaemonProcess,
     NamedApplyUsesTheRealManagedFenceAndAPreviousRunIsRefused) {
  const auto fixture = ReadManagerApplyFixtureMetadata();
  DaemonDirectory directory(true);
  std::filesystem::copy(MANYFORGE_HEADLESS_TEST_MANAGER_APPLY_PACKAGE_ROOT,
                        directory.apply_package_root(),
                        std::filesystem::copy_options::recursive);
  const auto package_root = directory.apply_package_root().string();
  const auto installed_manager = PrepareManagerApplyInstalledTargets(directory);
  ConfigureHostPeers(directory, fixture.cell_id);
  const auto wait_execution_response = [&] {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    std::string status;
    while (std::chrono::steady_clock::now() < deadline) {
      try {
        status = SendCommand(
            directory.execution_socket_path(),
            R"({"api_version":"manyforge.execution_command.v6","command":"status"})");
        if (status.find("\"ok\":true") != std::string::npos ||
            status.find("\"code\":\"execution_owner_not_ready\"") !=
                std::string::npos) {
          return status;
        }
      } catch (const std::exception &error) {
        status = std::string("transport_error:") + error.what();
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return status;
  };
  std::string preserved_scene_snapshot;
  std::string request;
  {
    ManagerProcess manager(directory, package_root, fixture.admission_filename,
                           installed_manager.string(),
                           directory.program_runner_liveness_socket_path().string());
    manager.WaitReady(directory);
    WaitForHostProcesses(directory, manager.pid());
    // OD-290 (a): the host's status is consumed at a later observation, so
    // the Manager answers before its runtime has converged. The Apply is
    // available once it has; the Manager publishes that before readiness,
    // which the Kernel's authoring admission follows.
    ASSERT_TRUE(WaitForAuthoringAdmission(directory).authoring_allowed);
    StatusSectionReader manager_source(directory, "manager");
    StatusSectionReader scene_source(directory, "logical_scene");
    StatusSectionReader scene_runtime_source(directory, "scene_runtime");
    const auto before = manager_source.Read();
    const auto scene_before = scene_source.Read();
    const auto scene_runtime_before = scene_runtime_source.Read();
    ASSERT_TRUE(before.has_value());
    ASSERT_TRUE(scene_before.has_value());
    const auto *const predecessor_snapshot =
        scene_before->payload.find_object_member("snapshot");
    ASSERT_NE(predecessor_snapshot, nullptr);
    ASSERT_TRUE(predecessor_snapshot->is_object());
    preserved_scene_snapshot = content_identity::canonical_json(*predecessor_snapshot);
    ASSERT_TRUE(scene_runtime_before.has_value());
    EXPECT_NE(content_identity::canonical_json(before->payload)
                  .find("\"apply\":{\"mutation_available\":true"),
              std::string::npos);
    EXPECT_NE(content_identity::canonical_json(scene_runtime_before->payload)
                  .find(fixture.predecessor_retained_bundle_id),
              std::string::npos);
    request = ApplyRequest(
        directory,
        WaitForAuthoringAdmission(directory).admission_generation,
        fixture.physical_deployment_revision,
        fixture.predecessor_graph_revision,
        fixture.predecessor_retained_bundle_id, "manager-program-apply.1");

    // Model a browser disappearing after the kernel accepted its packet but
    // before it received any HTTP/RPC receipt. Manager must finish without
    // that client, and a replacement observer must reconstruct the result
    // from the authoritative inventory alone.
    SendCommandAndDisconnect(directory.socket_path(), request);
    std::string applied;
    // Every value Manager publishes while the Apply progresses is one
    // generation: a committed Apply is never shown beside the predecessor
    // publication (the transition lane once paired its last pre-Apply
    // runtime with a journal that already held the Apply's receipt).
    std::optional<std::string> split_generation;
    const auto apply_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < apply_deadline) {
      const auto observed = manager_source.Read();
      if (observed.has_value()) {
        applied = content_identity::canonical_json(observed->payload);
        if (!split_generation.has_value() &&
            !ManagerSourceHistoryIsOneGeneration(observed->payload)) {
          split_generation = applied;
        }
        if (applied.find("\"" + TestRequestKeyText("manager-program-apply.1") +
                         "\"") !=
                std::string::npos &&
            applied.find(R"("terminal_state":"succeeded")") !=
                std::string::npos) {
          break;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    // Apply status, the logical Scene, and the Scene-runtime identity are
    // separate owner publications. The Apply worker may publish its terminal
    // record before the Manager's bounded observation cycle has refreshed the
    // latter two projections. Configuration-only Apply preserves the actual
    // logical Scene; wait for the candidate runtime with that exact snapshot.
    const auto projection_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < projection_deadline) {
      const auto observed_scene = scene_source.Read();
      const auto observed_scene_runtime = scene_runtime_source.Read();
      if (observed_scene.has_value() && observed_scene_runtime.has_value() &&
          observed_scene->payload.find_object_member("snapshot") != nullptr &&
          content_identity::canonical_json(
              *observed_scene->payload.find_object_member("snapshot")) ==
              preserved_scene_snapshot &&
          content_identity::canonical_json(observed_scene_runtime->payload)
                  .find(fixture.physical_candidate_retained_bundle_id) !=
              std::string::npos) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_FALSE(split_generation.has_value())
        << split_generation.value_or("");
    {
      const auto settled = manager_source.Read();
      ASSERT_TRUE(settled.has_value());
      EXPECT_TRUE(ManagerSourceHistoryIsOneGeneration(settled->payload))
          << content_identity::canonical_json(settled->payload);
    }
    SCOPED_TRACE(applied);
    EXPECT_NE(applied.find(R"("terminal_state":"succeeded")"),
              std::string::npos)
        << [&] {
             // The daemon's own diagnostics name the failed Apply phase.
             std::ifstream stderr_file(directory.startup_stderr());
             const std::string text{std::istreambuf_iterator<char>(stderr_file),
                                    std::istreambuf_iterator<char>()};
             return text.size() > 6000U ? text.substr(text.size() - 6000U) : text;
           }();
    EXPECT_NE(applied.find(fixture.physical_candidate_retained_bundle_id),
              std::string::npos);
    const auto execution_status = wait_execution_response();
    EXPECT_NE(execution_status.find("\"ok\":true"), std::string::npos)
        << execution_status;
    const auto replayed = SendCommand(directory.socket_path(), request);
    EXPECT_NE(replayed.find("\"replay_status\":\"replayed_exact\""),
              std::string::npos)
        << replayed;

    // The Manager's own Apply list; its journal file is written afterwards.
    {
      const auto listed = manager_source.Read();
      ASSERT_TRUE(listed.has_value());
      const auto &records =
          RequiredMember(RequiredMember(listed->payload, "apply"), "records")
              .as_array();
      ASSERT_EQ(records.size(), 1U);
      EXPECT_EQ(RequiredText(records.front(), "terminal_state"), "succeeded");
      EXPECT_EQ(RequiredText(records.front(), "candidate_retained_bundle_id"),
                fixture.physical_candidate_retained_bundle_id);
    }

    // Optional export is reached only after this test's real Manager Apply
    // and its durable journal report the same successful candidate.
    if (const char* export_path = std::getenv("MANYFORGE_REAL_APPLY_FIXTURE_EXPORT")) {
      // Export mode only: reads the live file, which may lag the Manager.
      component_manager::SqliteManagerApplyJournal journal(
          directory.manager_root() /
              std::string(component_manager::kManagerApplyJournalFilename),
          core::CellId(fixture.cell_id));
      const auto inventory = journal.ReadStatusInventory();
      ASSERT_EQ(inventory.size(), 1U);
      ASSERT_TRUE(inventory.front().terminal_outcome.has_value());
      const auto& intent = inventory.front().intent;
      ASSERT_TRUE(inventory.front().terminal_outcome->terminal_outcome.succeeded());
      ASSERT_NE(applied.find(R"("terminal_state":"succeeded")"), std::string::npos);
      ASSERT_NE(applied.find(intent.intent_digest.value()), std::string::npos);
      ASSERT_TRUE(intent.intent.prepared_activation.program_binding_id.has_value());
      ASSERT_EQ(intent.intent.prepared_activation.program_binding_id->value(), fixture.program_binding_id);
      ASSERT_EQ(intent.intent.candidate_retained_bundle_id.value(), fixture.physical_candidate_retained_bundle_id);
      const auto package = directory.apply_package_root();
      const auto bundle = deployment::FilesystemVerifiedRetainedBundleSource(package)
          .get_verified(intent.intent.candidate_retained_bundle_id);
      ASSERT_NE(bundle, nullptr);
      ASSERT_EQ(bundle->value().cell_graph.graph_revision, intent.intent.candidate_graph_revision);
      ASSERT_EQ(bundle->value().compiled_products.symbol_role_maps.size(), 1U);
      const auto map = deployment::FilesystemVerifiedRetainedModelMapSource(package)
          .get_verified({bundle->retained_bundle_id(), bundle->value().compiled_products.symbol_role_maps.front().product_id});
      ASSERT_TRUE(map.has_value());
      deployment::FilesystemCatalogArtifactStore catalogs(package);
      const auto program = deployment::FilesystemVerifiedProgramSource(package).get_verified(
          core::ProgramRevision(fixture.program_revision), *bundle);
      ASSERT_NE(program, nullptr);
      const auto contract = deployment::verify_program_binding_contract(
          program->canonical_program_bytes(), *bundle, map, catalogs);
      const auto binding = deployment::FilesystemVerifiedProgramBindingSource(package).get_verified(
          *intent.intent.prepared_activation.program_binding_id, *bundle, *map, catalogs);
      ASSERT_NE(binding, nullptr);
      ASSERT_EQ(binding->value().program_revision.value(), fixture.program_revision);
      const auto facts = deployment::CaptureProgramFrameFacts(
          contract->value(), *map, intent.intent_digest.value(), binding->value().program_binding_id.value(),
          fixture.program_revision, bundle->retained_bundle_id().value(),
          bundle->value().cell_graph.graph_revision.value());
      const char* source_root = std::getenv("MANYFORGE_REAL_APPLY_FIXTURE_SOURCE_ROOT");
      ASSERT_NE(source_root, nullptr);
      const auto source_hash = [&](const char* name) {
        std::ifstream in(std::filesystem::path(source_root) / name, std::ios::binary);
        if (!in) throw std::runtime_error("fixture provenance source is unavailable");
        const std::string bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        return content_identity::sha256_digest(bytes);
      };
      const auto fact_bytes = content_identity::canonical_json(facts);
      using V = content_identity::CanonicalValue;
      const auto provenance = V(V::Object{
          {"producer_test_source_sha256", V(source_hash("manyforge_headless/test/test_manager_daemon_process.cpp"))},
          {"package_generator_source_sha256", V(source_hash("manyforge_headless/test/generate_manager_apply_package.cpp"))},
          {"frame_capture_source_sha256", V(source_hash("manyforge_deployment/src/program_reference_facts.cpp"))},
          {"captured_input_digest", V(intent.intent.prepared_activation.captured_input_digest.value())},
          {"prepared_activation_id", V(intent.intent.prepared_activation.prepared_activation_id.value())},
          {"program_sha256", V(content_identity::sha256_digest(program->canonical_program_bytes()))},
          {"binding_sha256", V(content_identity::sha256_digest(binding->canonical_bytes()))},
          {"frame_facts_sha256", V(content_identity::sha256_digest(fact_bytes))},
          {"manager_snapshot_sha256", V(content_identity::sha256_digest(applied))},
      });
      const auto destination = std::filesystem::path(export_path);
      std::filesystem::create_directories(destination);
      const auto emit = [&](const char* name, std::string_view bytes) {
        std::ofstream out(destination / name, std::ios::binary | std::ios::trunc);
        if (!out || !(out << bytes)) throw std::runtime_error("could not export committed Apply fixture");
      };
      emit("program.json", program->canonical_program_bytes());
      emit("program_binding.json", binding->canonical_bytes());
      emit("program_frame_facts.json", fact_bytes);
      emit("committed_manager_snapshot.json", applied);
      emit("provenance.json", content_identity::canonical_json(provenance));
    }

    const auto manager_after = manager_source.Read();
    const auto scene_after = scene_source.Read();
    const auto scene_runtime_after = scene_runtime_source.Read();
    ASSERT_TRUE(manager_after.has_value());
    ASSERT_TRUE(scene_after.has_value());
    ASSERT_TRUE(scene_runtime_after.has_value());
    EXPECT_NE(content_identity::canonical_json(manager_after->payload)
                  .find(fixture.physical_candidate_retained_bundle_id),
              std::string::npos);
    EXPECT_NE(content_identity::canonical_json(scene_after->payload)
                  .find(fixture.physical_candidate_retained_bundle_id),
              std::string::npos);
    const auto *const applied_snapshot = scene_after->payload.find_object_member("snapshot");
    ASSERT_NE(applied_snapshot, nullptr);
    EXPECT_EQ(content_identity::canonical_json(*applied_snapshot), preserved_scene_snapshot);
    EXPECT_EQ(content_identity::canonical_json(scene_after->payload).find("apply_fixture_marker"),
              std::string::npos);
    EXPECT_NE(content_identity::canonical_json(scene_runtime_after->payload)
                  .find(fixture.physical_candidate_retained_bundle_id),
              std::string::npos);
    const auto status = manager.Stop(SIGKILL);
    EXPECT_TRUE(WIFSIGNALED(status));
  }

  ManagerProcess replacement(
      directory, package_root, fixture.admission_filename,
      installed_manager.string(), directory.program_runner_liveness_socket_path().string());
  ExpectPreviousRunRefused(replacement, directory);
}

TEST(ManagerDaemonProcess,
     AnExecutionHostExitEndsTheApplication) {
  const auto fixture = ReadManagerApplyFixtureMetadata();
  DaemonDirectory directory;
  std::filesystem::copy(MANYFORGE_HEADLESS_TEST_MANAGER_APPLY_PACKAGE_ROOT,
                        directory.apply_package_root(),
                        std::filesystem::copy_options::recursive);
  const auto package_root = directory.apply_package_root().string();
  const auto installed_manager = PrepareManagerApplyInstalledTargets(directory);
  ConfigureHostPeers(directory, fixture.cell_id);
  std::string apply_request;
  std::string applied_application_start_id;
  RuntimeOfferProjection initial_offer;
  {
    ManagerProcess manager(directory, package_root, fixture.admission_filename,
                           installed_manager.string(),
                           directory.program_runner_liveness_socket_path().string());
    manager.WaitReady(directory);
    const auto peers = WaitForHostProcesses(directory, manager.pid());
    StatusSectionReader manager_source(directory, "manager");
    StatusSectionReader scene_source(directory, "logical_scene");
    const auto before = manager_source.Read();
    ASSERT_TRUE(before.has_value());
    apply_request =
        ApplyRequest(directory,
                     WaitForAuthoringAdmission(directory).admission_generation,
                     fixture.physical_deployment_revision,
                     fixture.predecessor_graph_revision,
                     fixture.predecessor_retained_bundle_id,
                     "manager-physical-recovery-apply.1");

    const auto submitted = SendCommand(directory.socket_path(), apply_request);
    const auto status_request = ApplyStatusRequest(submitted);
    auto applied = submitted;
    const auto apply_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (applied.find("\"state\":\"succeeded\"") == std::string::npos &&
           std::chrono::steady_clock::now() < apply_deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      applied = SendCommand(directory.socket_path(), status_request);
    }
    ASSERT_NE(applied.find("\"state\":\"succeeded\""), std::string::npos)
        << applied;
    ASSERT_NE(applied.find(fixture.physical_candidate_retained_bundle_id),
              std::string::npos)
        << applied;

    const auto initial = WaitForExecutionReady(
        directory, fixture.physical_candidate_retained_bundle_id);
    ASSERT_FALSE(initial.application_start_id.empty());
    applied_application_start_id = initial.application_start_id;
    initial_offer =
        WaitForRuntimeOfferProjection(manager_source, initial.application_start_id);
    EXPECT_EQ(initial_offer.selected, initial_offer.observed);
    EXPECT_EQ(initial.application_start_id,
              initial_offer.observed_epoch);

    const auto advanced_scene_projection = scene_source.Read();
    ASSERT_TRUE(advanced_scene_projection.has_value());
    const auto advanced_scene = SendCommand(
        directory.socket_path(),
        SceneAddRequest(
            *advanced_scene_projection, "manager-physical-recovery-scene.1",
            WaitForAuthoringAdmission(directory).admission_generation));
    EXPECT_NE(advanced_scene.find("\"ok\":true"), std::string::npos)
        << advanced_scene;
    const auto scene_advance_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    std::optional<StatusSection> after_scene_advance;
    while (std::chrono::steady_clock::now() < scene_advance_deadline &&
           (!after_scene_advance.has_value() ||
            after_scene_advance->source_generation <=
                advanced_scene_projection->source_generation)) {
      after_scene_advance = scene_source.Read();
      if (after_scene_advance.has_value() &&
          after_scene_advance->source_generation >
              advanced_scene_projection->source_generation) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(after_scene_advance.has_value());
    EXPECT_GT(after_scene_advance->source_generation,
              advanced_scene_projection->source_generation);
    static_cast<void>(after_scene_advance->source_generation);

    const auto first_child = peers.host;
    ASSERT_EQ(::kill(first_child, SIGKILL), 0);

    // Any application process exit ends the application (OD-122 (1)): the
    // Manager observes the host's exit, prints it, runs the one stop
    // sequence and exits with its fixed status. Nothing relaunches the host.
    const auto status = manager.Wait();
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 72);
    std::ifstream input(directory.startup_stderr(), std::ios::binary);
    const std::string stderr_text{std::istreambuf_iterator<char>(input),
                                  std::istreambuf_iterator<char>()};
    EXPECT_NE(stderr_text.find("execution_host exited with signal 9"),
              std::string::npos)
        << stderr_text;
    // The killed host closes its event stream as it exits: whichever the
    // Manager observes first ends the application (OD-470 (bj) 127). A
    // stream loss seen before the exit stays the end, and the exit its stop
    // reaped is logged (the line above) and kept as the end's process
    // (OD-518, G-10); an exit seen first is the end itself. Either way the
    // process is the host's SIGKILL.
    std::ifstream end_file(directory.manager_run_root() / "application-end.json",
                           std::ios::binary);
    const std::string end_text{std::istreambuf_iterator<char>(end_file),
                               std::istreambuf_iterator<char>()};
    const auto end = content_identity::parse_canonical_json(end_text.substr(
        0, end_text.find_last_not_of('\n') + 1U));
    const auto &ended_by = RequiredMember(end, "ended_by").as_string();
    const auto &process = RequiredMember(end, "process");
    if (ended_by == "execution_host_stream_lost") {
      EXPECT_NE(stderr_text.find("execution_host event stream lost"), std::string::npos)
          << stderr_text;
    } else {
      EXPECT_EQ(ended_by, "process_exit") << end_text;
    }
    ASSERT_TRUE(process.is_object()) << end_text;
    EXPECT_EQ(RequiredMember(process, "role").as_string(), "execution_host") << end_text;
    EXPECT_EQ(RequiredMember(process, "pid").as_number(), static_cast<double>(first_child))
        << end_text;
    EXPECT_EQ(RequiredMember(process, "signal").as_number(), 9.0) << end_text;
  }

  ManagerProcess replacement(
      directory, package_root, fixture.admission_filename,
      installed_manager.string(), directory.program_runner_liveness_socket_path().string());
  ExpectPreviousRunRefused(replacement, directory);
}
#endif

TEST(ManagerDaemonProcess,
     EmptyRosApplyConfiguresInactiveMockThenExplicitActivation) {
#if !defined(MANYFORGE_HEADLESS_TEST_ROS_EXECUTION_HOST)
  if (std::getenv("MANYFORGE_ROS2_CONTROL_EXECUTION_HOST") != nullptr) {
    FAIL() << "Explicit ros-e2e lane did not register the production ROS host "
              "fixture";
  }
  GTEST_SKIP() << "Requires the production ROS host and sourced ros-e2e "
                  "container environment";
#else
  const auto *ros_host = std::getenv("MANYFORGE_ROS2_CONTROL_EXECUTION_HOST");
  if (ros_host == nullptr) {
    GTEST_SKIP() << "Requires the explicitly sourced ros-e2e lane";
  }
  ASSERT_TRUE(std::filesystem::equivalent(
      ros_host, MANYFORGE_HEADLESS_TEST_ROS_EXECUTION_HOST));
  using content_identity::CanonicalValue;
  const auto read_file = [](const std::filesystem::path &path) {
    std::ifstream input(path, std::ios::binary);
    if (!input.good()) throw std::runtime_error("Fixture input is unavailable: " + path.string());
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
  };
  // The same sourced ament lookup used by ros2 launch records the selected
  // overlay input. Refuse qualification against an older image launch file.
  const auto *launch_evidence = std::getenv("MANYFORGE_MANAGER_ROS_LAUNCH_EVIDENCE");
  ASSERT_NE(launch_evidence, nullptr);
  const auto launch_input = deployment::parse_strict_json_model_yaml(read_file(launch_evidence)).root();
  ASSERT_EQ(RequiredText(launch_input, "source_launch_file"),
            std::filesystem::canonical(MANYFORGE_HEADLESS_TEST_ROS_LAUNCH_SOURCE).string());
  const auto launch_hash = content_identity::sha256_digest(read_file(RequiredText(launch_input, "launch_file")));
  EXPECT_EQ(launch_hash, RequiredText(launch_input, "launch_sha256"));
  EXPECT_EQ(launch_hash, content_identity::sha256_digest(read_file(MANYFORGE_HEADLESS_TEST_ROS_LAUNCH_SOURCE)));
  EXPECT_EQ(launch_hash, RequiredText(launch_input, "source_sha256"));
  std::cerr << "actual Mock controller launch input="
            << content_identity::canonical_json(launch_input) << '\n';
  DaemonDirectory directory(true);
  const auto fixture_root =
      std::filesystem::path(MANYFORGE_HEADLESS_TEST_MANAGER_ROS_APPLY_FIXTURE);
  std::ifstream metadata_stream(fixture_root / "metadata.json",
                                std::ios::binary);
  ASSERT_TRUE(metadata_stream.good());
  const std::string metadata_bytes{
      std::istreambuf_iterator<char>(metadata_stream),
      std::istreambuf_iterator<char>()};
  const auto metadata =
      deployment::parse_strict_json_model_yaml(metadata_bytes).root();
  ASSERT_TRUE(metadata.is_object());
  ASSERT_EQ(metadata.as_object().size(), 8U);
  ASSERT_EQ(content_identity::canonical_json(metadata), metadata_bytes);
  const auto cell = RequiredText(metadata, "cell_id");
  const auto component = RequiredText(metadata, "component_id");
  const auto candidate_id =
      RequiredText(metadata, "candidate_retained_bundle_id");
  const auto predecessor_id =
      RequiredText(metadata, "predecessor_retained_bundle_id");
  std::filesystem::copy(fixture_root / "activation",
                        directory.apply_package_root(),
                        std::filesystem::copy_options::recursive);
  // The package and daemon activation repositories are distinct capabilities.
  // Publish the genuine stored product with its whole closure, as the
  // preparer does: the host reads the selected Program, its Binding and their
  // catalog bytes from the activation root.
  const deployment::FilesystemPreparedActivationRepository package_activations(
      directory.apply_package_root());
  const auto prepared_activation = package_activations.get_verified(
      core::ContentDigest(RequiredText(metadata, "prepared_activation_id")));
  ASSERT_NE(prepared_activation, nullptr);
  PublishPreparedActivationClosure(directory, *prepared_activation);
  // Reuse the real installed-target loader and Program runner with only the
  // selected ROS executable and its actual shared candidate worker.
  const auto installed_manager = PrepareManagerApplyInstalledTargets(
      directory, MANYFORGE_HEADLESS_TEST_ROS_EXECUTION_HOST,
      MANYFORGE_HEADLESS_TEST_ROS_EXECUTION_WORKER,
      "manyforge_ros2_control_execution_host");
  deployment::FilesystemVerifiedRetainedBundleSource bundles(
      directory.apply_package_root());
  const auto predecessor =
      bundles.get_verified(core::RetainedBundleId(predecessor_id));
  const auto candidate =
      bundles.get_verified(core::RetainedBundleId(candidate_id));
  ASSERT_NE(predecessor, nullptr);
  ASSERT_NE(candidate, nullptr);
  ASSERT_TRUE(predecessor->value().cell_graph.controllable_components.empty());
  // The Mock Lite 6 is a robot controller (ARCHITECTURE.md "Robot controllers: owners and
  // members"): owner, arm member and the
  // gripper mounted on the arm are three components; `component` is the arm.
  ASSERT_EQ(candidate->value().cell_graph.controllable_components.size(), 3U);
  EXPECT_EQ(std::count_if(
                candidate->value().cell_graph.controllable_components.begin(),
                candidate->value().cell_graph.controllable_components.end(),
                [&](const auto &row) {
                  return row.controllable_component_id.value() == component;
                }),
            1);
  for (const auto *bundle : {predecessor.get(), candidate.get()}) {
    ASSERT_EQ(bundle->value().cell_graph.runtime_units.size(), 1U);
    EXPECT_EQ(bundle->value()
                  .cell_graph.runtime_units.front()
                  .runtime_profile_id.value(),
              "manyforge.ros2_control_execution_runtime");
  }
  ConfigureHostPeers(directory, cell);
  ManagerProcess manager(directory, directory.apply_package_root().string(),
                         RequiredText(metadata, "admission_filename"),
                         installed_manager.string(),
                         directory.program_runner_liveness_socket_path().string());
  manager.WaitReady(directory);
  WaitForHostProcesses(directory, manager.pid());
  const HeadlessEventPeer event_peer(directory);
  StatusSectionReader manager_source(directory, "manager");
  StatusSectionReader scene_source(directory, "logical_scene");
  StatusSectionReader runtime_source(directory, "scene_runtime");
  const auto before = manager_source.Read();
  const auto scene_before = scene_source.Read();
  const auto runtime_before = runtime_source.Read();
  ASSERT_TRUE(before.has_value());
  ASSERT_TRUE(scene_before.has_value());
  ASSERT_TRUE(runtime_before.has_value());
  EXPECT_EQ(RequiredText(RequiredMember(before->payload, "active"),
                         "retained_bundle_id"),
            predecessor_id);
  // The component model and component actions are served
  // on the execution host's component socket.
  const auto control_command = [&](CanonicalValue::Object request) {
    request.emplace_back("api_version",
                         CanonicalValue("manyforge.execution_command.v6"));
    const auto bytes = SendCommand(
        directory.execution_run_root() / "execution-component.sock",
        content_identity::canonical_json(CanonicalValue(std::move(request))));
    const auto response =
        deployment::parse_strict_json_model_yaml(bytes).root();
    if (RequiredMember(response, "ok") != CanonicalValue(true))
      throw std::runtime_error("Actual component command failed: " + bytes);
    return response;
  };
  // Events use the stable owner/journal even before a physical product exists.
  const auto idle_identity = deployment::parse_strict_json_model_yaml(SendCommand(
      directory.execution_socket_path(),
      R"({"api_version":"manyforge.execution_command.v6","command":"identity"})")).root();
  ASSERT_EQ(RequiredMember(idle_identity, "ok"), CanonicalValue(false));
  // The event cursor is the sequence alone; the journal belongs to this
  // application start, so no owner epoch is named (contract 1.1).
  const auto read_event_metadata = [&](const bool expected_ready) {
    const auto response = deployment::parse_strict_json_model_yaml(SendCommand(
        directory.execution_socket_path(), content_identity::canonical_json(
            CanonicalValue(CanonicalValue::Object{
                {"api_version", CanonicalValue("manyforge.execution_command.v6")},
                {"command", CanonicalValue("events")},
                {"after_sequence", CanonicalValue(0.0)}, {"limit", CanonicalValue(1.0)}})))).root();
    EXPECT_EQ(RequiredMember(response, "ok"), CanonicalValue(true))
        << content_identity::canonical_json(response);
    EXPECT_EQ(RequiredMember(response, "execution_owner_ready"), CanonicalValue(expected_ready));
    const auto& faults = RequiredMember(response, "runtime_faults");
    EXPECT_EQ(faults.as_object().size(), 3U);
    EXPECT_EQ(RequiredMember(faults, "operation_journal_write_fault"), CanonicalValue(nullptr));
    EXPECT_EQ(RequiredMember(faults, "program_runner_loss"), CanonicalValue(nullptr));
    EXPECT_EQ(RequiredMember(faults, "kernel_internal_fault"), CanonicalValue(nullptr));
    EXPECT_EQ(RequiredText(RequiredMember(response, "event_page"), "schema_version"),
              "manyforge.execution_event_page.v4");
  };
  read_event_metadata(false);
  const auto request =
      ApplyRequest(directory,
                   WaitForAuthoringAdmission(directory).admission_generation,
                   RequiredText(metadata, "deployment_revision"),
                   RequiredText(metadata, "predecessor_graph_revision"),
                   predecessor_id, "empty-ros-one-mock.1", false, "receipt",
                   RequiredText(metadata, "prepared_activation_id"));
  // Decode genuine Apply envelopes with an intentionally unowned parent claim.
  // The parent names an admission generation other than the previewed
  // receipt's, so every valid-shape control is refused before any effect.
  {
    const auto replace = [](CanonicalValue value, const std::string &name,
                            CanonicalValue member) {
      auto fields = value.as_object();
      for (auto &[key, field] : fields) {
        if (key == name) {
          field = std::move(member);
          return CanonicalValue(std::move(fields));
        }
      }
      throw std::logic_error("parent claim fixture field is absent");
    };
    const CanonicalValue intent(CanonicalValue::Object{
        {"claim_kind", CanonicalValue("authoring_mutation")},
        {"owner_role", CanonicalValue("authoring_owner")},
        {"owner_transaction_id", CanonicalValue(nullptr)},
        {"request_key",
         CanonicalValue(TestRequestKeyText("parent.decoder.request"))},
        {"expected_admission_generation",
         CanonicalValue(
             RequiredMember(RequiredMember(deployment::parse_strict_json_model_yaml(
                                               request)
                                               .root(),
                                           "admission_context"),
                            "expected_admission_generation")
                 .as_number() +
             1.0)},
        {"scope",
         CanonicalValue(CanonicalValue::Object{
             {"resources", CanonicalValue(CanonicalValue::Array{})},
             {"configurations", CanonicalValue(CanonicalValue::Array{})}})},
        {"program_cycle_evidence", CanonicalValue(nullptr)},
        {"intervention_evidence", CanonicalValue(nullptr)}});
    const CanonicalValue claim(CanonicalValue::Object{
        {"intent", intent},
        {"claim_generation", CanonicalValue(2.0)},
        {"acquired_admission_generation", CanonicalValue(3.0)},
        {"accepted_at_ns", CanonicalValue(7.0)}});
    const auto submit_parent = [&](CanonicalValue parent) {
      auto command = deployment::parse_strict_json_model_yaml(request).root();
      command = replace(std::move(command), "admission_context",
                        CanonicalValue(CanonicalValue::Object{
                            {"kind", CanonicalValue("parent_authoring_claim")},
                            {"claim", std::move(parent)}}));
      return deployment::parse_strict_json_model_yaml(
                 SendCommand(directory.socket_path(),
                             content_identity::canonical_json(command)))
          .root();
    };
    // The typed problem's path of a refused reply: its `invalid_request`
    // arm's `problem` member (OD-516 (3.1)).
    const auto ProblemPathOf = [](const CanonicalValue &reply) {
      return RequiredText(
          RequiredMember(
              RequiredMember(RequiredMember(reply, "error"), "details"),
              "problem"),
          "path");
    };
    for (const auto &field :
         {"claim_generation", "acquired_admission_generation"}) {
      const auto rejected =
          submit_parent(replace(claim, field, CanonicalValue(0.0)));
      EXPECT_EQ(RequiredText(RequiredMember(rejected, "error"), "code"),
                "invalid_request");
      // The refusal is the typed problem of the parent claim field (OD-516
      // (3.1)): the path names the field, no rendered sentence.
      EXPECT_NE(ProblemPathOf(rejected).find(field), std::string::npos)
          << ProblemPathOf(rejected);
    }
    // An authoring claim intent carries no transaction id and no payload digest.
    const auto with_intent = [&](CanonicalValue parent_intent) {
      return replace(claim, "intent", std::move(parent_intent));
    };
    const auto numbered = submit_parent(with_intent(
        replace(intent, "owner_transaction_id", CanonicalValue(1.0))));
    EXPECT_EQ(RequiredText(RequiredMember(numbered, "error"), "code"),
              "invalid_request");
    EXPECT_NE(ProblemPathOf(numbered).find("owner_transaction_id"),
              std::string::npos)
        << ProblemPathOf(numbered);
    auto digest_fields = intent.as_object();
    digest_fields.emplace_back(
        "request_payload_digest",
        CanonicalValue("sha256:" + std::string(64U, 'a')));
    const auto digested =
        submit_parent(with_intent(CanonicalValue(std::move(digest_fields))));
    EXPECT_EQ(RequiredText(RequiredMember(digested, "error"), "code"),
              "invalid_request");
    EXPECT_NE(ProblemPathOf(digested).find("intent"), std::string::npos)
        << ProblemPathOf(digested);
    const auto bad_timestamp = submit_parent(
        replace(claim, "accepted_at_ns", CanonicalValue("not-a-timestamp")));
    EXPECT_EQ(RequiredText(RequiredMember(bad_timestamp, "error"), "code"),
              "invalid_request");
    EXPECT_NE(ProblemPathOf(bad_timestamp).find("accepted_at_ns"),
              std::string::npos)
        << ProblemPathOf(bad_timestamp);
    // An earlier claim generation still wins over a malformed final timestamp.
    const auto precedence = submit_parent(replace(
        replace(claim, "accepted_at_ns", CanonicalValue("not-a-timestamp")),
        "claim_generation", CanonicalValue(0.0)));
    EXPECT_EQ(RequiredText(RequiredMember(precedence, "error"), "code"),
              "invalid_request");
    EXPECT_NE(ProblemPathOf(precedence).find("claim_generation"),
              std::string::npos)
        << ProblemPathOf(precedence);
    for (const auto &timestamp :
         {CanonicalValue(7.0), CanonicalValue("9007199254740992")}) {
      const auto valid =
          submit_parent(replace(claim, "accepted_at_ns", timestamp));
      EXPECT_EQ(RequiredText(RequiredMember(valid, "error"), "code"),
                "deployment_candidate_receipt_mismatch")
          << content_identity::canonical_json(valid);
      // `deployment_candidate_receipt_mismatch` has no details arm: its typed
      // error carries the code alone, so no `details.effect` member is expected.
      EXPECT_TRUE(RequiredMember(RequiredMember(valid, "error"), "details")
                      .as_object().empty())
          << content_identity::canonical_json(valid);
      EXPECT_EQ(RequiredText(valid, "request_key"),
                TestRequestKeyText("empty-ros-one-mock.1"));
    }
  }
  const auto submitted = SendCommand(directory.socket_path(), request);
  const auto submission =
      deployment::parse_strict_json_model_yaml(submitted).root();
  ASSERT_EQ(RequiredMember(submission, "ok"), CanonicalValue(true))
      << submitted;

  // Reuse the existing process suite's bounded observation interval. A guard,
  // failure or unknown outcome never qualifies as a successful first Apply.
  const auto apply_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(20);
  std::string last;
  bool succeeded = false;
  while (std::chrono::steady_clock::now() < apply_deadline) {
    const auto status = manager_source.Read();
    if (status.has_value()) {
      last = content_identity::canonical_json(status->payload);
      EXPECT_TRUE(ManagerSourceHistoryIsOneGeneration(status->payload)) << last;
      if (last.find("\"" + TestRequestKeyText("empty-ros-one-mock.1") +
                    "\"") !=
              std::string::npos &&
          last.find("\"terminal_state\":\"succeeded\"") != std::string::npos) {
        succeeded = true;
        break;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  ASSERT_TRUE(succeeded) << last;
  read_event_metadata(true);  // Same stable journal and envelope after composition.
  // The Manager's own Apply list; its journal file is written afterwards.
  {
    const auto listed = manager_source.Read();
    ASSERT_TRUE(listed.has_value());
    const auto &records =
        RequiredMember(RequiredMember(listed->payload, "apply"), "records")
            .as_array();
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(RequiredText(RequiredMember(records.front(), "fence"), "state"),
              "released");
    EXPECT_EQ(RequiredMember(records.front(), "committed"),
              CanonicalValue(true));
  }

  const auto read_component = [&](const std::string &component_id) {
    const auto model = control_command(
        {{"command", CanonicalValue("read_component_model")}});
    for (const auto &state :
         RequiredMember(model, "component_states").as_array())
      if (RequiredText(state, "component_id") == component_id) return state;
    throw std::runtime_error("Actual component state is absent: " +
                             content_identity::canonical_json(model));
  };
  // An added component starts not prepared; the operator prepares it
  // (ARCHITECTURE.md "Component model"). The arm is a robot controller member: offline with
  // `owner_unavailable` until its owner is prepared. The gripper
  // mounted on it is its own component ("Tools as components").
  const auto arm_state = read_component(component);
  EXPECT_EQ(RequiredText(arm_state, "lifecycle"), "offline");
  const auto owner = RequiredText(arm_state, "owner_id");
  std::string gripper_component;
  for (const auto &row : candidate->value().cell_graph.controllable_components) {
    const auto id = row.controllable_component_id.value();
    if (id != component && id != owner) gripper_component = id;
  }
  ASSERT_FALSE(gripper_component.empty());
  EXPECT_EQ(RequiredText(read_component(owner), "lifecycle"), "not_prepared");
  // An added component starts not_prepared, or offline until its process
  // reports.
  const auto gripper_state = read_component(gripper_component);
  EXPECT_TRUE(RequiredText(gripper_state, "lifecycle") == "not_prepared" ||
              RequiredText(gripper_state, "lifecycle") == "offline")
      << content_identity::canonical_json(gripper_state);

  const auto observe_ros = [&](const std::string &state, const std::string &label) {
    const auto output = directory.execution_run_root() / (label + ".ros-observation.json");
    const auto log = directory.execution_run_root() / (label + ".ros-observation.log");
    const auto execution_root = directory.execution_run_root().string();
    const auto helper = std::filesystem::path(MANYFORGE_HEADLESS_TEST_SOURCE_ROOT) /
                        "manyforge_deployment/test/prepare_activation_tool.py";
    const auto child = ::fork();
    if (child < 0) throw std::runtime_error("ROS observation fork failed");
    if (child == 0) {
      const auto fd = ::open(log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
      if (fd < 0 || ::dup2(fd, STDOUT_FILENO) < 0 || ::dup2(fd, STDERR_FILENO) < 0) _exit(126);
      ::close(fd);
      ::execl(MANYFORGE_HEADLESS_TEST_PYTHON, MANYFORGE_HEADLESS_TEST_PYTHON,
              helper.c_str(), "--observe-manager-ros", "--execution-root", execution_root.c_str(),
              "--component", component.c_str(), "--gripper-component", gripper_component.c_str(),
              "--state", state.c_str(), "--label", label.c_str(),
              "--output", output.c_str(), static_cast<char *>(nullptr));
      _exit(127);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    int result = 0;
    while (std::chrono::steady_clock::now() < deadline) {
      const auto waited = ::waitpid(child, &result, WNOHANG);
      if (waited == child) {
        if (!WIFEXITED(result) || WEXITSTATUS(result) != 0)
          throw std::runtime_error("Actual ROS observation failed: " + read_file(log));
        std::cerr << "actual ROS observation=" << read_file(output) << '\n';
        return;
      }
      if (waited < 0 && errno != EINTR)
        throw std::runtime_error("ROS observation wait lost child ownership: " + read_file(log));
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ::kill(child, SIGKILL);
    while (::waitpid(child, &result, 0) < 0 && errno == EINTR) {}
    throw std::runtime_error("Actual ROS observation timed out: " + read_file(log));
  };

  // This is the installed Kernel's actual per-component command gate, not
  // Manager convergence or process presence. Reading it never dispatches
  // motion.
  const auto read_command_gate = [&] {
    const auto bytes = SendCommand(
        directory.execution_socket_path(),
        R"({"api_version":"manyforge.execution_command.v6","command":"targets"})");
    const auto response =
        deployment::parse_strict_json_model_yaml(bytes).root();
    if (RequiredMember(response, "ok") != CanonicalValue(true))
      throw std::runtime_error("Actual execution targets read failed: " +
                               bytes);
    const auto &components =
        RequiredMember(RequiredMember(response, "targets"), "components")
            .as_array();
    const auto row = std::find_if(components.begin(), components.end(), [&](const auto &entry) {
      return RequiredText(entry, "controllable_component_id") == component;
    });
    if (row == components.end())
      throw std::runtime_error("Actual execution target membership mismatch: " +
                               bytes);
    return RequiredMember(*row, "availability");
  };
  EXPECT_EQ(RequiredMember(read_command_gate(), "command_eligible"),
            CanonicalValue(false));

  // Produce the same intrinsic manual OperationIntent as the existing native
  // process test. Every identity, binding, role, axis and goal comes from the
  // installed owner's actual status; no Program-node/route authority is minted.
  const auto submit_current_joint_hold = [&](const std::string &request_id,
                                             std::optional<CanonicalValue>
                                                 automatic_retry_context =
                                                     std::nullopt,
                                             bool non_motion_capability =
                                                 false) {
    const auto bytes = SendCommand(
        directory.execution_socket_path(),
        R"({"api_version":"manyforge.execution_command.v6","command":"status"})");
    const auto response =
        deployment::parse_strict_json_model_yaml(bytes).root();
    if (RequiredMember(response, "ok") != CanonicalValue(true))
      throw std::runtime_error("Actual motion producer status unavailable: " + bytes);
    const auto &actual = RequiredMember(response, "status");
    const auto &identity = RequiredMember(actual, "identity");
    const auto &components = RequiredMember(RequiredMember(actual, "targets"), "components").as_array();
    const auto arm_row = std::find_if(components.begin(), components.end(), [&](const auto &entry) {
      return RequiredText(entry, "controllable_component_id") == component;
    });
    if (arm_row == components.end())
      throw std::runtime_error("Actual motion producer component closure differs");
    const auto &targets = RequiredMember(*arm_row, "targets").as_array();
    const auto target = std::find_if(targets.begin(), targets.end(), [&](const auto &row) {
      return RequiredText(row, "presentation") == "motion";
    });
    if (target == targets.end())
      throw std::runtime_error("Actual motion target is absent");
    const auto &command = RequiredMember(*target, "command");
    const auto &manual = RequiredMember(command, "manual_control");
    const auto &observed_targets = RequiredMember(RequiredMember(actual, "control_state"), "observed_targets").as_array();
    const auto observed_row = std::find_if(observed_targets.begin(), observed_targets.end(), [&](const auto &row) {
      return RequiredText(row, "controllable_component_id") == component &&
          RequiredText(row, "command_target_id") == RequiredText(*target, "command_target_id") &&
          RequiredText(row, "operation_capability_id") == RequiredText(*target, "operation_capability_id");
    });
    if (observed_row == observed_targets.end())
      throw std::runtime_error("Actual motion observation is absent");
    const auto &observed = RequiredMember(*observed_row, "observed");
    if (!observed.is_object() || RequiredMember(observed, "complete") != CanonicalValue(true) ||
        RequiredText(observed, "source_epoch").empty() || RequiredMember(observed, "sequence").as_number() <= 0.0)
      throw std::runtime_error("Actual motion observation is incomplete");
    CanonicalValue::Array joint_names;
    for (const auto &joint : RequiredMember(command, "joints").as_array())
      joint_names.emplace_back(RequiredMember(joint, "source_joint_name"));
    if (CanonicalValue(joint_names) != RequiredMember(observed, "source_joint_names") ||
        joint_names.size() != RequiredMember(observed, "positions_rad").as_array().size())
      throw std::runtime_error("Actual motion axes differ from the compiled direct target");
    CanonicalValue payload(CanonicalValue::Object{
        {"kind", CanonicalValue("motion")}, {"move_id", CanonicalValue(request_id + ".hold")},
        {"base_frame", RequiredMember(command, "base_frame")},
        // Active TCP: Robot control moves at the robot's Active TCP.
        {"tcp_endpoint", CanonicalValue(CanonicalValue::Object{
            {"kind", CanonicalValue("current")}})},
        {"tolerances", CanonicalValue(CanonicalValue::Object{
            {"joint_position_tol_rad", CanonicalValue(0.01)}, {"translation_tol_m", CanonicalValue(0.001)},
            {"rotation_tol_rad", CanonicalValue(0.01)}})},
        {"speed_profile", CanonicalValue(CanonicalValue::Object{
            {"velocity_scale", CanonicalValue(0.5)}, {"acceleration_scale", CanonicalValue(0.5)},
            {"max_tcp_linear_speed_mps", CanonicalValue(nullptr)}})},
        {"timeouts", CanonicalValue(CanonicalValue::Object{
            {"planning_timeout_s", CanonicalValue(2.0)}, {"execution_timeout_s", CanonicalValue(10.0)}})},
        {"cache_mode", CanonicalValue("default")},
        {"target_mode", CanonicalValue("absolute")}, {"target_reference", CanonicalValue(nullptr)},
        {"offset_reference", CanonicalValue(nullptr)},
        {"motion", CanonicalValue(CanonicalValue::Object{
            {"kind", CanonicalValue("joint_goal")}, {"joint_names", CanonicalValue(std::move(joint_names))},
            {"positions_rad", RequiredMember(observed, "positions_rad")}})},
        {"collision_rules", CanonicalValue(CanonicalValue::Array{})},
        {"per_joint_dynamics_limits", CanonicalValue(CanonicalValue::Object{})},
        {"motion_interrupt_scopes", CanonicalValue(CanonicalValue::Array{})},
        {"runtime_object_bindings", CanonicalValue(CanonicalValue::Array{})}});
    CanonicalValue::Object participant{
        {"target", RequiredMember(command, "target")},
        {"required_capability_id",
         non_motion_capability
             ? CanonicalValue("tool.gripper.command")
             : RequiredMember(*target, "operation_capability_id")},
        {"action_span", CanonicalValue(nullptr)},
        {"payload", std::move(payload)}};
    if (automatic_retry_context)
      participant.emplace_back("automatic_retry_context",
                               *automatic_retry_context);
    CanonicalValue operation(CanonicalValue::Object{
        {"request_context",
         CanonicalValue(CanonicalValue::Object{
             {"request_key", CanonicalValue(TestRequestKeyText(request_id))},
             {"source_label", CanonicalValue("manager_ros_apply_fixture")}})},
        {"program_revision", RequiredMember(manual, "program_revision")},
        {"program_binding_id", RequiredMember(manual, "program_binding_id")},
        {"program_run_id", CanonicalValue(nullptr)},
        {"expected_graph_revision", RequiredMember(identity, "graph_revision")},
        {"expected_retained_bundle_id",
         RequiredMember(identity, "retained_bundle_id")},
        {"expected_scene_revision", CanonicalValue(nullptr)},
        {"participants", CanonicalValue(CanonicalValue::Array{
                             CanonicalValue(std::move(participant))})}});
    const auto submit_json = content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
            {"api_version", CanonicalValue("manyforge.execution_command.v6")},
            {"command", CanonicalValue("submit")},
            {"operation", std::move(operation)},
            {"attribution", CanonicalValue(CanonicalValue::Object{
                                {"assurance", CanonicalValue("unverified")},
                                {"principal_id", CanonicalValue(nullptr)},
                                {"transport", CanonicalValue("http")}})}}));
    // The participant has no retry-context member: a request carrying one is
    // not expressible to the typed encoder and is sent as its raw bytes.
    const auto submitted_motion =
        automatic_retry_context
            ? SendCommandBytes(directory.execution_socket_path(), submit_json)
            : SendCommand(directory.execution_socket_path(), submit_json);
    return deployment::parse_strict_json_model_yaml(submitted_motion).root();
  };

  // Runs one component action and waits for its result in the component's
  // state (`202`-style acceptance, then `last_action`).
  const auto run_action = [&](const std::string &action,
                              const std::string &component_id) {
    const auto accepted = control_command(
        {{"command", CanonicalValue("component_action")},
         {"request", CanonicalValue(CanonicalValue::Object{
                         {"action", CanonicalValue(action)},
                         {"component_id", CanonicalValue(component_id)}})}});
    const auto started =
        RequiredMember(RequiredMember(accepted, "accepted"), "started_at_ns");
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (std::chrono::steady_clock::now() < deadline) {
      const auto state = read_component(component_id);
      const auto *last = state.find_object_member("last_action");
      if (state.find_object_member("action") == nullptr && last != nullptr &&
          RequiredText(*last, "action") == action &&
          RequiredMember(*last, "started_at_ns") == started) {
        if (RequiredText(*last, "outcome") != "succeeded")
          throw std::runtime_error("Component action did not succeed: " +
                                   content_identity::canonical_json(state));
        return state;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    throw std::runtime_error("Component action did not finish: " + action);
  };
  EXPECT_EQ(RequiredText(run_action("prepare", owner), "lifecycle"), "prepared");
  EXPECT_EQ(RequiredText(run_action("prepare", component), "lifecycle"), "prepared");
  EXPECT_EQ(RequiredText(run_action("prepare", gripper_component), "lifecycle"), "prepared");
  // Prepared: both controllers configured and inactive.
  observe_ros("inactive", "after-prepare");
  EXPECT_EQ(RequiredMember(read_command_gate(), "command_eligible"),
            CanonicalValue(false));

  // A prepared component takes no command.
  const auto refused_motion = submit_current_joint_hold("empty-ros-one-mock.prepared-motion");
  ASSERT_EQ(RequiredMember(refused_motion, "ok"), CanonicalValue(false))
      << content_identity::canonical_json(refused_motion);

  EXPECT_EQ(RequiredText(run_action("enable", component), "lifecycle"), "enabled");
  EXPECT_EQ(RequiredText(run_action("enable", gripper_component), "lifecycle"), "enabled");
  observe_ros("active", "after-enable");
  const auto ready_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(20);
  CanonicalValue command_gate(nullptr);
  do {
    command_gate = read_command_gate();
    if (RequiredMember(command_gate, "command_eligible") ==
        CanonicalValue(true))
      break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  } while (std::chrono::steady_clock::now() < ready_deadline);
  EXPECT_EQ(RequiredMember(command_gate, "command_eligible"),
            CanonicalValue(true));
  // These private commands require the genuine managed cell above. The
  // standalone CLI cannot construct this stable-cell owner relationship.
  const auto execution_command = [&](CanonicalValue::Object request) {
    const auto bytes = SendCommand(directory.execution_socket_path(),
        content_identity::canonical_json(CanonicalValue(std::move(request))));
    return deployment::parse_strict_json_model_yaml(bytes).root();
  };
  const CanonicalValue::Object capability_request{
      {"api_version", CanonicalValue("manyforge.execution_command.v6")},
      {"command", CanonicalValue("reset_robot_position_capability")}};
  const auto capability = execution_command(capability_request);
  // The reply's own members and the execution reply's schema version.
  ASSERT_EQ(capability.as_object().size(), 6U);
  EXPECT_EQ(RequiredMember(capability, "schema_version"), CanonicalValue(2.0));
  ASSERT_EQ(RequiredMember(capability, "ok"), CanonicalValue(true));
  EXPECT_EQ(RequiredText(capability, "api_version"), "manyforge.execution_command_response.v8");
  EXPECT_EQ(RequiredText(capability, "command"), "reset_robot_position_capability");
  const auto &position_capability = RequiredMember(capability, "reset_robot_position");
  ASSERT_EQ(position_capability.as_object().size(), 2U);
  EXPECT_EQ(RequiredMember(position_capability, "available"), CanonicalValue(true));
  EXPECT_EQ(RequiredMember(position_capability, "reason"), CanonicalValue(nullptr));
  const auto &position_identity = RequiredMember(capability, "identity");
  EXPECT_EQ(RequiredText(position_identity, "schema_version"), "manyforge.execution_identity.v3");
  const CanonicalValue::Object reset_authorization{
      {"cycle_generation", CanonicalValue(1.0)},
      {"request_key", CanonicalValue(TestRequestKeyText("absent.reset"))},
      {"request_payload_digest", CanonicalValue("sha256:" + std::string(64U, '1'))},
      {"program_run_id", CanonicalValue(nullptr)},
      {"cycle_claim_generation", CanonicalValue(nullptr)},
      {"terminal_or_settlement_reference", CanonicalValue(nullptr)},
      {"reset_claim_generation", CanonicalValue(1.0)},
      // The runner's current cycle status (OD-139).
      {"program_cycle_status", CanonicalValue(CanonicalValue::Object{
           {"cycle_generation", CanonicalValue(1.0)},
           {"state", CanonicalValue("resetting")},
           {"program_run_id", CanonicalValue(nullptr)},
           {"cycle_claim_generation", CanonicalValue(nullptr)},
           {"terminal_or_settlement_reference", CanonicalValue(nullptr)},
           {"accepted_reset", CanonicalValue(CanonicalValue::Object{
                {"request_key", CanonicalValue(TestRequestKeyText("absent.reset"))},
                {"request_payload_digest", CanonicalValue("sha256:" + std::string(64U, '1'))},
                {"reload_initial_scene", CanonicalValue(false)},
                {"reset_robot_position", CanonicalValue(true)},
                {"reset_claim_generation", CanonicalValue(1.0)}})}})}};
  CanonicalValue::Object expected_deployment;
  for (const auto *key : {"application_start_id", "active_publication_generation", "retained_bundle_id", "graph_revision"})
    expected_deployment.emplace_back(key, RequiredMember(position_identity, key));
  const auto reset_command = [](CanonicalValue::Object authorization, CanonicalValue::Object expected) {
    return CanonicalValue::Object{
        {"api_version", CanonicalValue("manyforge.execution_command.v6")},
        {"command", CanonicalValue("reset_robot_position")},
        {"authorization", CanonicalValue(std::move(authorization))},
        {"expected_deployment_identity", CanonicalValue(std::move(expected))}};
  };
  const auto refused_reset = execution_command(reset_command(reset_authorization, expected_deployment));
  ASSERT_EQ(RequiredMember(refused_reset, "ok"), CanonicalValue(false));
  const auto &reset_error = RequiredMember(refused_reset, "error");
  EXPECT_EQ(RequiredText(reset_error, "code"), "authoring_not_ready");
  // The reason is the error's own member; the `authoring_admission` details
  // arm has no effect member.
  EXPECT_EQ(RequiredText(reset_error, "reason"), "program_reset_claim_not_exact");
  // A member the schema does not have cannot be expressed by the typed
  // encoder: it is sent as the raw bytes of its JSON, and the host refuses it
  // as a frame that does not verify.
  std::vector<CanonicalValue::Object> unknown_member_commands;
  auto extra_authorization = reset_authorization;
  extra_authorization.emplace_back("trusted", CanonicalValue(true));
  unknown_member_commands.push_back(reset_command(std::move(extra_authorization), expected_deployment));
  auto caller_targets = expected_deployment;
  caller_targets.emplace_back("joint_positions_rad", CanonicalValue(CanonicalValue::Array{CanonicalValue(0.0)}));
  unknown_member_commands.push_back(reset_command(reset_authorization, std::move(caller_targets)));
  auto extra_capability = capability_request;
  extra_capability.emplace_back("unexpected", CanonicalValue(true));
  unknown_member_commands.push_back(std::move(extra_capability));
  for (auto &request : unknown_member_commands) {
    const auto bytes = SendCommandBytes(
        directory.execution_socket_path(),
        content_identity::canonical_json(CanonicalValue(std::move(request))));
    const auto invalid = deployment::parse_strict_json_model_yaml(bytes).root();
    ASSERT_EQ(RequiredMember(invalid, "ok"), CanonicalValue(false));
    EXPECT_EQ(RequiredText(RequiredMember(invalid, "error"), "code"), "execution_command_invalid");
    EXPECT_EQ(RequiredText(RequiredMember(invalid, "error"), "reason"), "frame_not_verified");
  }
  // Claims of the wrong form are expressible: the typed frame carries them to
  // the host's own check.
  std::vector<CanonicalValue::Object> malformed_reset_commands;
  for (const auto *field : {"cycle_claim_generation", "reset_claim_generation"}) {
    auto wrong_claim = reset_authorization;
    for (auto &[key, value] : wrong_claim)
      if (key == field)
        value = key == "cycle_claim_generation" ? CanonicalValue(1.0) : CanonicalValue(nullptr);
    malformed_reset_commands.push_back(reset_command(std::move(wrong_claim), expected_deployment));
  }
  for (auto &request : malformed_reset_commands) {
    const auto invalid = execution_command(std::move(request));
    ASSERT_EQ(RequiredMember(invalid, "ok"), CanonicalValue(false));
    EXPECT_EQ(RequiredText(RequiredMember(invalid, "error"), "code"), "execution_command_invalid");
  }
  // Submit, rather than preview, consumes the real current route/readiness,
  // ordinary manual Cell claim and configured resource admission gate.
  static_cast<void>(WaitForAuthoringAdmission(directory));
  const auto retry_context = [](CanonicalValue remaining) {
    return CanonicalValue(
        CanonicalValue::Object{{"remaining_retries", std::move(remaining)}});
  };
  // The abandoned retry-policy field is refused even when its old count
  // would have been valid. Program policy is not a native operation input.
  for (const auto remaining : {1.0, 10.0}) {
    const auto refused = submit_current_joint_hold(
        "retry-context-no-program-" + std::to_string(remaining),
        retry_context(CanonicalValue(remaining)));
    ASSERT_EQ(RequiredMember(refused, "ok"), CanonicalValue(false));
    EXPECT_EQ(RequiredText(RequiredMember(refused, "error"), "code"),
              "execution_command_invalid")
        << content_identity::canonical_json(refused);
  }
  std::vector<CanonicalValue> malformed_retry_contexts;
  for (const auto &remaining :
       {CanonicalValue(0.0), CanonicalValue(11.0), CanonicalValue(1.5),
        CanonicalValue(true), CanonicalValue("1"), CanonicalValue(nullptr)})
    malformed_retry_contexts.push_back(retry_context(remaining));
  malformed_retry_contexts.emplace_back(nullptr);
  malformed_retry_contexts.emplace_back(CanonicalValue::Object{});
  malformed_retry_contexts.emplace_back(
      CanonicalValue::Object{{"remaining_retries", CanonicalValue(1.0)},
                             {"unknown_field", CanonicalValue(false)}});
  malformed_retry_contexts.emplace_back(
      CanonicalValue::Object{{"unknown_field", CanonicalValue(1.0)}});
  for (std::size_t index = 0; index < malformed_retry_contexts.size();
       ++index) {
    const auto refused = submit_current_joint_hold(
        "malformed-retry-context-" + std::to_string(index),
        malformed_retry_contexts[index]);
    ASSERT_EQ(RequiredMember(refused, "ok"), CanonicalValue(false));
    EXPECT_EQ(RequiredText(RequiredMember(refused, "error"), "code"),
              "execution_command_invalid")
        << content_identity::canonical_json(refused);
  }
  const auto non_motion_context = submit_current_joint_hold(
      "retry-context-non-motion", retry_context(CanonicalValue(1.0)), true);
  ASSERT_EQ(RequiredMember(non_motion_context, "ok"), CanonicalValue(false));
  EXPECT_EQ(RequiredText(RequiredMember(non_motion_context, "error"), "code"),
            "execution_command_invalid");
  const auto accepted_motion =
      submit_current_joint_hold("empty-ros-one-mock.active-motion");
  ASSERT_EQ(RequiredMember(accepted_motion, "ok"), CanonicalValue(true))
      << content_identity::canonical_json(accepted_motion);
  // The operation number (an integer on the wire).
  const auto operation_id =
      RequiredMember(RequiredMember(accepted_motion, "accepted"), "operation_id");
  ASSERT_TRUE(operation_id.is_number())
      << content_identity::canonical_json(accepted_motion);
  const auto motion_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(20);
  CanonicalValue actual_motion(nullptr);
  while (std::chrono::steady_clock::now() < motion_deadline) {
    const auto bytes = SendCommand(directory.execution_socket_path(),
        content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
            {"api_version", CanonicalValue("manyforge.execution_command.v6")},
            {"command", CanonicalValue("read")}, {"operation_id", operation_id}})));
    const auto actual = deployment::parse_strict_json_model_yaml(bytes).root();
    ASSERT_EQ(RequiredMember(actual, "ok"), CanonicalValue(true)) << bytes;
    actual_motion = RequiredMember(actual, "operation");
    const auto state = RequiredText(actual_motion, "state");
    if (state == "completed" || state == "failed" || state == "intervention_required" ||
        state == "stopped" || state == "cancelled_pre_dispatch") break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  ASSERT_TRUE(actual_motion.is_object());
  ASSERT_EQ(RequiredText(actual_motion, "state"), "completed")
      << content_identity::canonical_json(actual_motion);
  const auto &motion_participants = RequiredMember(actual_motion, "participants").as_array();
  ASSERT_EQ(motion_participants.size(), 1U);
  const auto &motion_participant = motion_participants.front();
  EXPECT_EQ(actual_motion.find_object_member("motion_retry_candidate"), nullptr);
  EXPECT_EQ(actual_motion.find_object_member("motion_retry_disposition"), nullptr);
  EXPECT_EQ(motion_participant.find_object_member("automatic_retry_context"), nullptr);
  EXPECT_EQ(motion_participant.find_object_member("execution_scope"), nullptr);
  EXPECT_EQ(RequiredText(motion_participant, "controllable_component_id"), component);
  EXPECT_EQ(RequiredText(motion_participant, "state"), "completed");
  EXPECT_EQ(RequiredMember(motion_participant, "terminal_error"),
            CanonicalValue(nullptr));
  const auto arm = std::find_if(
      candidate->value().cell_graph.control_bindings.begin(),
      candidate->value().cell_graph.control_bindings.end(),
      [](const auto &binding) {
        return binding.capability_id.value() == "execution.trajectory.execute";
      });
  ASSERT_NE(arm, candidate->value().cell_graph.control_bindings.end());
  EXPECT_EQ(RequiredText(motion_participant, "control_binding_id"), arm->control_binding_id.value());
  EXPECT_EQ(RequiredText(motion_participant, "control_domain_id"), arm->control_domain_id.value());

  // These commands reach the actual private decoder and stable Kernel. This
  // product has no sealed signals, so valid shapes refuse without registration
  // or effects; malformed counter/condition shapes must stop at the decoder.
  // The applied Program's blackboard installs the I/O signal service, so a
  // forged watch token is refused as not current (io_watch_generation_stale).
  const CanonicalValue io_attribution(CanonicalValue::Object{
      {"transport", CanonicalValue("internal")},
      {"assurance", CanonicalValue("unverified")},
      {"principal_id", CanonicalValue(nullptr)}});
  const auto io_command = [&](const std::string &name, const std::string &field,
                              CanonicalValue payload) {
    return deployment::parse_strict_json_model_yaml(
               SendDecoderCommand(
                   directory.execution_socket_path(),
                   content_identity::canonical_json(
                       CanonicalValue(CanonicalValue::Object{
                           {"api_version",
                            CanonicalValue("manyforge.execution_command.v6")},
                           {"command", CanonicalValue(name)},
                           {"attribution", io_attribution},
                           {field, std::move(payload)}}))))
        .root();
  };
  // The target is absent, so a valid Reset reaches Kernel validation without
  // an output write.
  CanonicalValue::Object reset_request{
      {"request_context",
       CanonicalValue(CanonicalValue::Object{
           {"request_key",
            CanonicalValue(TestRequestKeyText("reset.output-ack.decoder"))},
           {"source_label", CanonicalValue("native-output-ack-test")}})},
      // An absent operation number.
      {"operation_id", CanonicalValue(999999.0)},
      {"expected_operation_revision", CanonicalValue(1.0)},
      {"reason", CanonicalValue(nullptr)}};
  const auto decoded =
      io_command("reset", "request", CanonicalValue(reset_request));
  ASSERT_EQ(RequiredMember(decoded, "ok"), CanonicalValue(false));
  EXPECT_NE(RequiredText(RequiredMember(decoded, "error"), "code"),
            "execution_command_invalid");

  CanonicalValue::Object io_token{
      {"catalog_generation", CanonicalValue("18446744073709551615")},
      {"registration_id", CanonicalValue("18446744073709551615")},
      {"scope",
       CanonicalValue(CanonicalValue::Object{
           {"program_run_id", CanonicalValue(155.0)},
           {"node",
            CanonicalValue(CanonicalValue::Object{
                {"node_instance_id", CanonicalValue("io_wait")},
                {"node_attempt_id", CanonicalValue(1.0)}})}})}};
  for (const auto &command : {"read_io_watch", "release_io_watch"}) {
    const auto refused =
        io_command(command, "registration", CanonicalValue(io_token));
    ASSERT_EQ(RequiredMember(refused, "ok"), CanonicalValue(false));
    EXPECT_EQ(
        RequiredText(RequiredMember(refused, "error"), "reason"),
        "io_watch_generation_stale")
        << content_identity::canonical_json(refused);
    for (const auto &bad :
         {CanonicalValue(1.0), CanonicalValue("01"),
          CanonicalValue("18446744073709551616"), CanonicalValue("0")}) {
      auto malformed = io_token;
      for (auto &[key, value] : malformed)
        if (key == "registration_id")
          value = bad;
      const auto invalid = io_command(command, "registration",
                                      CanonicalValue(std::move(malformed)));
      EXPECT_EQ(RequiredText(RequiredMember(invalid, "error"), "code"),
                "execution_command_invalid");
    }
  }
  CanonicalValue::Object io_request{
      {"schema_version", CanonicalValue("manyforge.io_watch_request.v4")},
      {"trigger", CanonicalValue("level")},
      {"program_binding_id", CanonicalValue("binding.io-wire")},
      {"claim_generation", CanonicalValue(1.0)},
      {"program_run_id", CanonicalValue(155.0)},
      {"node_instance_id", CanonicalValue("io_wait")},
      {"node_attempt_id", CanonicalValue(1.0)},
      {"signal", CanonicalValue(CanonicalValue::Object{
          {"component_id", CanonicalValue("io_target")},
          {"signal_name", CanonicalValue("ready_input")}})},
      {"condition", CanonicalValue(CanonicalValue::Object{
                        {"kind", CanonicalValue("level")},
                        {"expected_value", CanonicalValue(false)}})}};
  const auto unscoped_watch =
      io_command("register_io_watch", "request", CanonicalValue(io_request));
  EXPECT_EQ(RequiredText(RequiredMember(unscoped_watch, "error"), "reason"),
            "io_watch_scope_stale");
  CanonicalValue::Object io_scope_release{
      {"schema_version", CanonicalValue("manyforge.io_watch_scope_release.v2")},
      {"program_binding_id", CanonicalValue("binding.io-wire")},
      {"claim_generation", CanonicalValue(1.0)},
      {"program_run_id", CanonicalValue(155.0)},
      {"node_instance_id", CanonicalValue("io_wait")},
      {"node_attempt_id", CanonicalValue(1.0)}};
  const auto stale_scope_release = io_command(
      "release_io_watch", "scope_request", CanonicalValue(io_scope_release));
  EXPECT_EQ(
      RequiredText(RequiredMember(stale_scope_release, "error"), "reason"),
      "io_watch_scope_stale");
  const auto read_scope_refused = io_command("read_io_watch", "scope_request",
                                             CanonicalValue(io_scope_release));
  EXPECT_EQ(RequiredText(RequiredMember(read_scope_refused, "error"), "code"),
            "execution_command_invalid");
  io_scope_release.emplace_back("unexpected", CanonicalValue(false));
  const auto malformed_scope = io_command("release_io_watch", "scope_request",
                                          CanonicalValue(io_scope_release));
  EXPECT_EQ(RequiredText(RequiredMember(malformed_scope, "error"), "code"),
            "execution_command_invalid");

  // Valid output values pass the decoder but this invented Program binding has
  // no captured node origin. The existing origin gate refuses before Kernel
  // owner validation or any provider effect.
  const auto submit_output_value = [&](CanonicalValue command_value,
                                       std::optional<CanonicalValue>
                                           caller_timeout = std::nullopt) {
    CanonicalValue::Object payload{
        {"kind", CanonicalValue("capability_command")},
        {"command_schema_id", CanonicalValue("io-write-schema")},
        {"command_schema_revision", CanonicalValue("io-write-schema-revision")},
        {"command_value", std::move(command_value)},
        {"caller_options", CanonicalValue(CanonicalValue::Array{})}};
    if (caller_timeout)
      payload.emplace_back("completion_timeout_s", *caller_timeout);
    return io_command(
        "submit", "operation",
        CanonicalValue(CanonicalValue::Object{
            {"request_context",
             CanonicalValue(CanonicalValue::Object{
                 {"request_key",
                  CanonicalValue(TestRequestKeyText("io-write-wire"))},
                 {"source_label", CanonicalValue("io-write-wire")}})},
            {"program_revision", CanonicalValue("revision.io-write-wire")},
            {"program_binding_id", CanonicalValue("binding.io-write-wire")},
            {"program_run_id", CanonicalValue(156.0)},
            {"expected_graph_revision", CanonicalValue("graph.io-write-wire")},
            {"expected_retained_bundle_id",
             CanonicalValue("bundle.io-write-wire")},
            {"expected_scene_revision", CanonicalValue(nullptr)},
            {"participants",
             CanonicalValue(
                 CanonicalValue::Array{CanonicalValue(CanonicalValue::Object{
                     {"target", CanonicalValue(CanonicalValue::Object{
                         {"component_id", CanonicalValue("io_device")},
                         {"command_target_id", CanonicalValue("outputs")}})},
                     {"required_capability_id",
                      CanonicalValue("io.output.command")},
                     {"action_span", CanonicalValue(nullptr)},
                     {"payload", CanonicalValue(std::move(payload))}})})}}));
  };
  for (const bool value : {false, true}) {
    const auto stale_output =
        submit_output_value(CanonicalValue(CanonicalValue::Object{
            {"kind", CanonicalValue("io_signal_write")},
            {"resource_role_id", CanonicalValue("valve_enable")},
            {"value", CanonicalValue(value)}}));
    // Output writes are no longer operations (one write path through
    // `POST /api/io/{signal_id}/set`): the `io_signal_write` command value is
    // refused at the decoder.
    ASSERT_EQ(RequiredMember(stale_output, "ok"), CanonicalValue(false));
    EXPECT_EQ(RequiredText(RequiredMember(stale_output, "error"), "code"),
              "execution_command_invalid")
        << content_identity::canonical_json(stale_output);
  }
  for (const auto &value : {CanonicalValue(nullptr), CanonicalValue(0.0),
                            CanonicalValue("false")}) {
    const auto malformed_output =
        submit_output_value(CanonicalValue(CanonicalValue::Object{
            {"kind", CanonicalValue("io_signal_write")},
            {"resource_role_id", CanonicalValue("valve_enable")},
            {"value", value}}));
    EXPECT_EQ(RequiredText(RequiredMember(malformed_output, "error"), "code"),
              "execution_command_invalid");
  }

  for (const auto &timeout : {CanonicalValue(1.0), CanonicalValue(nullptr)}) {
    const auto forbidden = submit_output_value(
        CanonicalValue(CanonicalValue::Object{
            {"kind", CanonicalValue("io_signal_write")},
            {"resource_role_id", CanonicalValue("valve_enable")},
            {"value", CanonicalValue(false)}}),
        timeout);
    EXPECT_EQ(RequiredText(RequiredMember(forbidden, "error"), "code"),
              "execution_command_invalid");
  }
  const auto gripper = CanonicalValue(CanonicalValue::Object{
      {"kind", CanonicalValue("gripper_position")},
      {"position", CanonicalValue(CanonicalValue::Object{
                       {"kind", CanonicalValue("angular_rad")},
                       {"value_rad", CanonicalValue(0.1)}})},
      {"max_effort", CanonicalValue(nullptr)}});
  const auto gripper_without_timeout = submit_output_value(gripper);
  EXPECT_EQ(
      RequiredText(RequiredMember(gripper_without_timeout, "error"), "code"),
      "execution_command_invalid");
  const auto gripper_with_timeout =
      submit_output_value(gripper, CanonicalValue(1.0));
  EXPECT_EQ(RequiredText(RequiredMember(gripper_with_timeout, "error"), "code"),
            "invalid_request");
  EXPECT_EQ(RequiredText(RequiredMember(gripper_with_timeout, "error"), "reason"),
            "program_execution_scope_missing");

  for (auto &[key, value] : io_request)
    if (key == "condition")
      value = CanonicalValue(
          CanonicalValue::Object{{"kind", CanonicalValue("rising_edge")},
                                 {"expected_value", CanonicalValue(false)}});
  const auto unsupported =
      io_command("register_io_watch", "request", CanonicalValue(io_request));
  // `level` is the schema's only condition kind: another kind is not a frame
  // the host verifies (IoWatchConditionKind, shared.fbs).
  EXPECT_EQ(RequiredText(RequiredMember(unsupported, "error"), "code"),
            "execution_command_invalid");
  EXPECT_EQ(RequiredText(RequiredMember(unsupported, "error"), "reason"),
            "frame_not_verified");
  io_request.emplace_back("unknown", CanonicalValue(false));
  const auto malformed_watch =
      io_command("register_io_watch", "request", CanonicalValue(io_request));
  EXPECT_EQ(RequiredText(RequiredMember(malformed_watch, "error"), "code"),
            "execution_command_invalid");

  CanonicalValue::Object io_query{
      {"schema_version", CanonicalValue("manyforge.target_observation_query.v3")},
      {"program_binding_id", CanonicalValue("binding.io-wire")},
      {"kind", CanonicalValue("io_signal")},
      {"signal", CanonicalValue(CanonicalValue::Object{
          {"component_id", CanonicalValue("io_target")},
          {"signal_name", CanonicalValue("ready_input")}})}};
  const auto query_io = [&](CanonicalValue query) {
    return deployment::parse_strict_json_model_yaml(
               SendDecoderCommand(
                   directory.execution_socket_path(),
                   content_identity::canonical_json(
                       CanonicalValue(CanonicalValue::Object{
                           {"api_version",
                            CanonicalValue("manyforge.execution_command.v6")},
                           {"command", CanonicalValue("query_target")},
                           {"query", std::move(query)}}))))
        .root();
  };
  // The service is installed (the applied Program's blackboard); this
  // invented signal is bound to nothing in it.
  const auto missing_service = query_io(CanonicalValue(io_query));
  EXPECT_EQ(RequiredText(RequiredMember(missing_service, "error"), "code"),
            "io_signal_unbound");
  CanonicalValue::Object mock_set{
      {"schema_version", CanonicalValue("manyforge.mock_io_input_request.v3")},
      {"program_binding_id", CanonicalValue("binding.io-wire")},
      {"signal", CanonicalValue(CanonicalValue::Object{
          {"component_id", CanonicalValue("io_target")},
          {"signal_name", CanonicalValue("ready_input")}})},
      {"expected_source_epoch", CanonicalValue("installation.io-wire")},
      {"value", CanonicalValue(false)}};
  const auto missing_mock =
      io_command("set_mock_io_input", "request", CanonicalValue(mock_set));
  EXPECT_EQ(RequiredText(RequiredMember(missing_mock, "error"), "code"),
            "io_signal_unbound");
  for (auto &[key, value] : mock_set)
    if (key == "value")
      value = CanonicalValue("false");
  const auto malformed_mock =
      io_command("set_mock_io_input", "request", CanonicalValue(mock_set));
  EXPECT_EQ(RequiredText(RequiredMember(malformed_mock, "error"), "code"),
            "execution_command_invalid");
  io_query.emplace_back("coordinate_role_id", CanonicalValue("fake_axis"));
  const auto mixed_coordinate = query_io(CanonicalValue(std::move(io_query)));
  EXPECT_EQ(RequiredText(RequiredMember(mixed_coordinate, "error"), "code"),
            "execution_command_invalid");
  // The owner automatically acknowledges clean completed manual work.
  // Wait for its actual retirement, rather than racing that owner for a
  // recovery assessment; a completed manual move needs no Program Reset.
  const auto retired_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(20);
  CanonicalValue retired_motion(nullptr);
  do {
    retired_motion = execution_command(CanonicalValue::Object{
        {"api_version", CanonicalValue("manyforge.execution_command.v6")},
        {"command", CanonicalValue("read")},
        {"operation_id", operation_id}});
    ASSERT_EQ(RequiredMember(retired_motion, "ok"), CanonicalValue(true));
    if (RequiredMember(retired_motion, "resident") == CanonicalValue(false))
      break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  } while (std::chrono::steady_clock::now() < retired_deadline);
  ASSERT_EQ(RequiredMember(retired_motion, "resident"), CanonicalValue(false));
  EXPECT_EQ(RequiredText(RequiredMember(retired_motion, "operation"), "state"),
            "completed");
  const auto read_recovery = [&] {
    return deployment::parse_strict_json_model_yaml(
               SendDecoderCommand(
                   directory.execution_socket_path(),
                   content_identity::canonical_json(
                       CanonicalValue(CanonicalValue::Object{
                           {"api_version",
                            CanonicalValue("manyforge.execution_command.v6")},
                           {"command",
                            CanonicalValue("get_operation_recovery")},
                           {"operation_id", operation_id}}))))
        .root();
  };
  const auto recovery = read_recovery();
  ASSERT_EQ(RequiredMember(recovery, "ok"), CanonicalValue(false))
      << content_identity::canonical_json(recovery);
  EXPECT_EQ(
      RequiredText(RequiredMember(recovery, "error"), "reason"),
      "operation_recovery_unavailable");
  // These inert fences exercise wire validation only. No resident owner can
  // authorize an effect. Live-owner replay/fence behavior has focused Core
  // tests.
  CanonicalValue::Object recovery_request{
      {"request_key", CanonicalValue(TestRequestKeyText("managed-recovery-wire"))},
      {"action", CanonicalValue("reset_cycle")},
      {"principal_id", CanonicalValue("operator.recovery-wire-test")},
      {"expected_assessment_revision", CanonicalValue(1.0)},
      {"expected_control_command_epoch", CanonicalValue(0.0)},
      {"expected_execution_id", CanonicalValue(1.0)},
      {"reason", CanonicalValue("wire validation only")}};
  const auto apply_recovery = [&](CanonicalValue request_value,
                                  const CanonicalValue &operation_revision) {
    return deployment::parse_strict_json_model_yaml(
               SendDecoderCommand(
                   directory.execution_socket_path(),
                   content_identity::canonical_json(
                       CanonicalValue(CanonicalValue::Object{
                           {"api_version",
                            CanonicalValue("manyforge.execution_command.v6")},
                           {"command",
                            CanonicalValue("apply_operation_recovery")},
                           {"expected_operation_revision", operation_revision},
                           {"operation_id", operation_id},
                           {"request", std::move(request_value)}}))))
        .root();
  };

  const CanonicalValue stale_revision(
      RequiredMember(actual_motion, "operation_revision").as_number() + 1.0);
  for (const auto flag : {std::optional<bool>{}, std::optional<bool>{false},
                          std::optional<bool>{true}}) {
    auto request_value = recovery_request;
    if (flag.has_value())
      request_value.emplace_back("fresh_motion_attempt", CanonicalValue(*flag));
    const auto refused = apply_recovery(
        CanonicalValue(std::move(request_value)), stale_revision);
    ASSERT_EQ(RequiredMember(refused, "ok"), CanonicalValue(false));
    EXPECT_EQ(RequiredText(RequiredMember(refused, "error"), "reason"),
              flag.value_or(false) ? "operation_recovery_unavailable"
                                   : "operation_recovery_stale")
        << content_identity::canonical_json(refused);
  }
  auto final_failure_request = recovery_request;
  std::erase_if(final_failure_request,
                [](const auto &field) { return field.first == "action"; });
  final_failure_request.emplace_back(
      "action", CanonicalValue("report_final_motion_failure"));
  const auto stale_final_failure = apply_recovery(
      CanonicalValue(std::move(final_failure_request)), stale_revision);
  ASSERT_EQ(RequiredMember(stale_final_failure, "ok"), CanonicalValue(false));
  EXPECT_EQ(RequiredText(RequiredMember(stale_final_failure, "error"), "code"),
            "execution_command_invalid")
      << content_identity::canonical_json(stale_final_failure);
  std::vector<CanonicalValue> malformed_requests;
  for (const auto &flag :
       {CanonicalValue(nullptr), CanonicalValue(0.0), CanonicalValue(1.0),
        CanonicalValue("false"), CanonicalValue(CanonicalValue::Array{}),
        CanonicalValue(CanonicalValue::Object{})}) {
    auto request_value = recovery_request;
    request_value.emplace_back("fresh_motion_attempt", flag);
    malformed_requests.emplace_back(std::move(request_value));
  }
  auto unknown_field = recovery_request;
  unknown_field.emplace_back("unknown_field", CanonicalValue(false));
  malformed_requests.emplace_back(std::move(unknown_field));
  auto extra_field = recovery_request;
  extra_field.emplace_back("fresh_motion_attempt", CanonicalValue(false));
  extra_field.emplace_back("unknown_field", CanonicalValue(false));
  malformed_requests.emplace_back(std::move(extra_field));
  auto missing_field = recovery_request;
  std::erase_if(missing_field,
                [](const auto &field) { return field.first == "reason"; });
  missing_field.emplace_back("fresh_motion_attempt", CanonicalValue(true));
  malformed_requests.emplace_back(std::move(missing_field));
  auto replaced_field = recovery_request;
  std::erase_if(replaced_field,
                [](const auto &field) { return field.first == "reason"; });
  replaced_field.emplace_back("unknown_field", CanonicalValue(false));
  malformed_requests.emplace_back(std::move(replaced_field));
  for (const auto &request_value : malformed_requests) {
    const auto refused = apply_recovery(request_value, stale_revision);
    ASSERT_EQ(RequiredMember(refused, "ok"), CanonicalValue(false));
    EXPECT_EQ(RequiredText(RequiredMember(refused, "error"), "code"),
              "execution_command_invalid")
        << content_identity::canonical_json(refused);
  }
  EXPECT_EQ(read_recovery(), recovery);
  const auto execution = WaitForExecutionReady(directory, candidate_id);
  EXPECT_FALSE(execution.application_start_id.empty());
  const auto scene_after = scene_source.Read();
  const auto runtime_after = runtime_source.Read();
  ASSERT_TRUE(scene_after.has_value());
  ASSERT_TRUE(runtime_after.has_value());
  EXPECT_NE(
      content_identity::canonical_json(scene_after->payload).find(candidate_id),
      std::string::npos);
  EXPECT_NE(content_identity::canonical_json(runtime_after->payload)
                .find(candidate_id),
            std::string::npos);
  EXPECT_EQ(RequiredMember(RequiredMember(scene_after->payload, "snapshot"),
                           "objects"),
            RequiredMember(RequiredMember(scene_before->payload, "snapshot"),
                           "objects"));
  EXPECT_EQ(RequiredMember(RequiredMember(scene_after->payload, "snapshot"),
                           "carried_object_attachments"),
            RequiredMember(RequiredMember(scene_before->payload, "snapshot"),
                           "carried_object_attachments"));
  EXPECT_EQ(RequiredMember(RequiredMember(scene_after->payload, "snapshot"),
                           "revision"),
            RequiredMember(RequiredMember(scene_before->payload, "snapshot"),
                           "revision"));
  EXPECT_EQ(RequiredMember(RequiredMember(scene_after->payload, "access"),
                           "projection_leases_open"),
            CanonicalValue(true));
  EXPECT_EQ(RequiredText(
                RequiredMember(RequiredMember(scene_after->payload, "access"),
                               "active_projection"),
                "retained_bundle_id"),
            candidate_id);
  EXPECT_EQ(RequiredText(run_action("disable", component), "lifecycle"), "prepared");
  EXPECT_EQ(RequiredText(run_action("disable", gripper_component), "lifecycle"), "prepared");
  observe_ros("inactive", "after-disable");
  EXPECT_EQ(RequiredMember(read_command_gate(), "command_eligible"), CanonicalValue(false));

  // Exact config replay does not introduce activation or child work.
  EXPECT_NE(SendCommand(directory.socket_path(), request)
                .find("\"replay_status\":\"replayed_exact\""),
            std::string::npos);
  {
    // The Manager's own Apply list; its journal file is written afterwards.
    const auto listed = manager_source.Read();
    ASSERT_TRUE(listed.has_value());
    EXPECT_EQ(RequiredMember(RequiredMember(listed->payload, "apply"),
                             "records")
                  .as_array()
                  .size(),
              1U);
  }

  // Let the actual Manager child owner settle normal runtime shutdown before
  // the successful fixture removes the controller launch artifact directory.
  const auto stopped = manager.Stop(SIGTERM);
  ASSERT_TRUE(WIFEXITED(stopped));
  EXPECT_EQ(WEXITSTATUS(stopped), 0);
  EXPECT_FALSE(std::filesystem::exists(directory.socket_path()));
  EXPECT_FALSE(std::filesystem::exists(directory.execution_socket_path()));
#endif
}


// --- S1.8: the command lane and the scene element on L2 ---------------------
// Waits are bounded waits on sockets or on the engine link's frames, never
// sleeps.

namespace el = manyforge::engine_link;
using content_identity::CanonicalValue;

constexpr auto kLaneBound = std::chrono::seconds(5);

/// A connected (blocking) same-user SEQPACKET socket to `path`; -1 on failure.
int ConnectSeqpacket(const std::filesystem::path &path) {
  const int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (fd < 0) return -1;
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  const auto spelling = path.string();
  if (spelling.size() >= sizeof(address.sun_path)) {
    static_cast<void>(::close(fd));
    return -1;
  }
  std::copy(spelling.begin(), spelling.end(), address.sun_path);
  if (::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
    static_cast<void>(::close(fd));
    return -1;
  }
  return fd;
}

/// One request on the one-shot socket and its reply, awaited at most
/// kLaneBound: nullopt when none came by then.
std::optional<std::string> SendCommandWithin(const std::filesystem::path &path,
                                             const std::string &request) {
  const int client = ConnectSeqpacket(path);
  if (client < 0) return std::nullopt;
  std::optional<std::string> reply;
  if (::send(client, request.data(), request.size(), MSG_NOSIGNAL) ==
      static_cast<ssize_t>(request.size())) {
    // The reply's marked packets (packet_framing.hpp).
    std::string bytes;
    bool over = false;
    if (private_stream::ReadMessage(client, -1, bytes,
                                    core::kMaximumCellAdmissionJsonResponseBytes, over,
                                    private_stream::FramingClock::now() + kLaneBound) ==
            private_stream::PacketRead::kLast &&
        !over)
      reply = std::move(bytes);
  }
  static_cast<void>(::close(client));
  return reply;
}

std::string ApplicationStartIdOf(const DaemonDirectory &directory) {
  const StatusConnection connection(directory);
  return ReadStatusStreamState(connection).application_start_id;
}

/// The engine's L2 frames as the engine reads them: the typed frame, its
/// tables shown in today's canonical-JSON view (the production writer,
/// schema_json; OD-470 (ab)).
namespace l2 {
inline constexpr std::string_view kSceneRevision = "scene_revision";
struct Error {
  std::string code;
  /// The error's reason (`ErrorReason`'s name), empty when it has none.
  std::string reason;
  CanonicalValue::Object details;
  std::string producer;
  /// The whole error (with its cause), for failure messages.
  std::string json;
};
struct Result {
  std::uint64_t request_id{};
  std::variant<CanonicalValue::Object, Error> outcome;
  [[nodiscard]] bool ok() const noexcept { return outcome.index() == 0U; }
};
struct Fact {
  std::string fact;
  CanonicalValue::Object subject;
  CanonicalValue::Object value;
};
/// The Manager's error frame: the link ends after it.
struct ErrorFrame {
  Error error;
};
using Frame = std::variant<Result, Fact, ErrorFrame>;

namespace sj = link::schema_json;

const CanonicalValue &Field(const CanonicalValue::Object &object, const std::string_view name) {
  for (const auto &[member, value] : object)
    if (member == name) return value;
  throw std::runtime_error("an L2 frame lacks " + std::string(name));
}
/// The union value `type` of union `name`.
const sj::EnumValueDesc &UnionValue(const std::string_view name, const std::uint8_t type) {
  const auto &values = sj::EnumAt(sj::EnumIndex(name));
  for (std::size_t i = 0U; i < values.count; ++i)
    if (values.values[i].value == type) return values.values[i];
  throw std::runtime_error("an L2 frame names an unknown " + std::string(name));
}
CanonicalValue::Object TableJson(const void *table, const int index) {
  return sj::ToCanonicalValue(reinterpret_cast<const flatbuffers::Table *>(table), index)
      .as_object();
}
Error ErrorOf(const link::LinkError &error) {
  const auto json = TableJson(&error, sj::TableIndex("LinkError"));
  const auto *producer = sj::FindMember(json, "producer");
  const auto *reason = sj::FindMember(json, "reason");
  return Error{Field(json, "code").as_string(),
               reason != nullptr && reason->is_string() ? reason->as_string() : "",
               Field(json, "details").as_object(),
               producer != nullptr && producer->is_string() ? producer->as_string() : "",
               content_identity::canonical_json(CanonicalValue(json))};
}
Frame FrameOf(const link::L2Frame &frame) {
  if (const auto *result = frame.message_as_result()) {
    Result out{result->request_id(), {}};
    if (result->error() != nullptr) {
      out.outcome = ErrorOf(*result->error());
    } else {
      const auto &arm =
          UnionValue("L2Result", static_cast<std::uint8_t>(result->value_type()));
      out.outcome = TableJson(result->value(), arm.table);
    }
    return out;
  }
  if (const auto *fact = frame.message_as_fact()) {
    const auto &arm = UnionValue("L2Fact", static_cast<std::uint8_t>(fact->fact_type()));
    const auto json = TableJson(fact->fact(), arm.table);
    return Fact{arm.json, Field(json, "subject").as_object(), Field(json, "value").as_object()};
  }
  if (const auto *error = frame.message_as_error())
    return ErrorFrame{ErrorOf(*error->error())};
  throw std::runtime_error("an L2 frame the engine does not take");
}
}  // namespace l2

/// The engine's end of L2 (`manager-engine.sock`), as the engine holds it:
/// its hello (with its owner-route bound, kOwnerRoutes), typed requests whose
/// body is built from today's JSON form of its members (the production
/// reader: a request outside the catalog's rows or the schema cannot be
/// built, ViewError), and the Manager's frames read on this thread with a
/// bounded wait.
class EngineOnManager final {
public:
  EngineOnManager(const DaemonDirectory &directory,
                  const std::string &application_start_id)
      : start_(application_start_id),
        fd_(ConnectSeqpacket(directory.manager_run_root() /
                             std::string(el::kManagerEngineSocketName))) {
    if (fd_.get() < 0) throw std::runtime_error("cannot connect to manager-engine.sock");
    Write(el::EncodeHello(el::Link::kL2, el::Role::program_runner, start_, kOwnerRoutes));
  }

  /// The engine's owner-route bound in its hello: the receiver's frame
  /// slots (routes x 2) for this test's outstanding requests.
  static constexpr std::uint32_t kOwnerRoutes = 64U;

  /// Sends one request of `element` (default: the scene element); returns its
  /// request id.
  std::uint64_t Send(std::string command, CanonicalValue::Object members,
                     CanonicalValue::Object element = {
                         {"kind", CanonicalValue("scene")}}) {
    // The element names the catalog row; nothing else is an element member.
    if (element.size() != 1U || element.front().first != "kind" ||
        !element.front().second.is_string())
      throw link::json_view::ViewError(link::ProblemKind::mismatch, "an L2 element is its kind only", "", "");
    const auto &requests = link::json_view::EnumAt(link::json_view::EnumIndex("L2Request"));
    const link::json_view::EnumValueDesc *row = nullptr;
    for (std::size_t i = 0U; i < requests.count; ++i)
      if (requests.values[i].element != nullptr &&
          requests.values[i].element == element.front().second.as_string() &&
          requests.values[i].command == command)
        row = &requests.values[i];
    if (row == nullptr) throw link::json_view::ViewError(link::ProblemKind::mismatch, "no L2 request row " + command, "", "");
    flatbuffers::FlatBufferBuilder fbb;
    const auto body =
        link::json_view::FromJson(fbb, row->table, CanonicalValue(std::move(members)));
    const auto request = link::CreateL2RequestFrame(
        fbb, next_id_, flatbuffers::nullopt, 0, link::CreateL2Element(fbb),
        static_cast<link::L2Request>(row->value), body);
    fbb.Finish(link::CreateL2Frame(fbb, link::L2Message::request, request.Union()),
               link::L2FrameIdentifier());
    Write(std::string(reinterpret_cast<const char *>(fbb.GetBufferPointer()), fbb.GetSize()));
    return next_id_++;
  }

  /// Sends bytes as one engine message (a frame the schema does not allow).
  void SendRaw(const std::string &bytes) { Write(bytes); }

  /// The next frame from the Manager within kLaneBound.
  std::optional<l2::Frame> Next() {
    if (!pending_.empty()) {
      auto frame = std::move(pending_.front());
      pending_.pop_front();
      return frame;
    }
    return Read(std::chrono::steady_clock::now() + kLaneBound);
  }

  /// True when no result frame arrived within `window` (facts may arrive;
  /// frames stay for Next).
  bool NoResultWithin(const std::chrono::milliseconds window) {
    const auto deadline = std::chrono::steady_clock::now() + window;
    if (std::any_of(pending_.begin(), pending_.end(), [](const l2::Frame &frame) {
          return std::holds_alternative<l2::Result>(frame);
        }))
      return false;
    for (;;) {
      auto frame = Read(deadline);
      if (!frame.has_value()) return true;
      const bool result = std::holds_alternative<l2::Result>(*frame);
      pending_.push_back(std::move(*frame));
      if (result) return false;
    }
  }

  /// The next result frame, skipping scene revision facts.
  std::optional<l2::Result> NextResult() {
    for (;;) {
      auto frame = Next();
      if (!frame.has_value()) return std::nullopt;
      if (auto *result = std::get_if<l2::Result>(&*frame)) return std::move(*result);
    }
  }

private:
  void Write(const std::string &bytes) {
    if (private_stream::SendMessage(fd_.get(), -1, bytes, el::kMaximumEngineFrameBytes,
                                    private_stream::FramingClock::now() + kLaneBound) !=
        private_stream::MessageSent::kSent)
      throw std::runtime_error("the engine's frame could not be sent on L2");
  }

  /// One frame of the Manager by `deadline` (its hello checked and skipped),
  /// or nullopt (none by then, or the link closed).
  std::optional<l2::Frame> Read(const std::chrono::steady_clock::time_point deadline) {
    for (;;) {
      std::string message;
      bool over = false;
      if (private_stream::ReadMessage(fd_.get(), -1, message, el::kMaximumManagerFrameBytes,
                                      over, deadline) != private_stream::PacketRead::kLast)
        return std::nullopt;
      if (over || !el::Verify(el::Link::kL2, message))
        throw std::runtime_error("the Manager sent an L2 frame that does not verify");
      if (const auto *hello = el::HelloOf(el::Link::kL2, message)) {
        if (el::CheckHello(el::Link::kL2, *hello, el::Role::manager, start_) !=
            el::HelloCheck::kAccepted)
          throw std::runtime_error("the Manager's hello does not name this start");
        continue;
      }
      return l2::FrameOf(*link::GetL2Frame(message.data()));
    }
  }

  std::string start_;
  private_stream::Fd fd_;
  std::uint64_t next_id_{1U};
  std::deque<l2::Frame> pending_;
};

/// The `members` of one one-shot command: the command without its envelope.
CanonicalValue::Object MembersOf(const std::string &command) {
  const auto root = deployment::parse_strict_json_model_yaml(command).root();
  CanonicalValue::Object members;
  for (const auto &[name, value] : root.as_object())
    if (name != "api_version" && name != "command") members.emplace_back(name, value);
  return members;
}

const CanonicalValue *ValueMember(const l2::Result &result, const std::string_view name) {
  if (!result.ok()) return nullptr;
  for (const auto &[member, value] : std::get<CanonicalValue::Object>(result.outcome))
    if (member == name) return &value;
  return nullptr;
}

std::string RefusalCode(const l2::Result &result) {
  return result.ok() ? std::string("ok")
                     : std::get<l2::Error>(result.outcome).code;
}
/// The refusal whole, with its cause, for failure messages.
std::string RefusalText(const l2::Result &result) {
  return result.ok() ? std::string("ok")
                     : std::get<l2::Error>(result.outcome).json;
}

const CanonicalValue &FactValue(const l2::Fact &fact, const std::string_view name) {
  for (const auto &[member, value] : fact.value)
    if (member == name) return value;
  throw std::runtime_error("fact lacks " + std::string(name));
}

constexpr std::string_view kSceneOwnerReadV5 =
    R"({"api_version":"manyforge.manager_command.v6","command":"scene_owner_read"})";

// F2, JR-37: a client that connects and never sends its request holds up
// neither another one-shot client nor the engine's link.
TEST(ManagerDaemonProcess, ASilentCommandClientHoldsUpNoOtherClientNorTheEngineLink) {
  DaemonDirectory directory;
  ManagerProcess manager(directory);
  manager.WaitReady(directory);
  const int silent = ConnectSeqpacket(directory.socket_path());
  ASSERT_GE(silent, 0);
  const int second_silent = ConnectSeqpacket(directory.socket_path());
  ASSERT_GE(second_silent, 0);

  const auto read = SendCommandWithin(directory.socket_path(),
                                      std::string(kSceneOwnerReadV5));
  ASSERT_TRUE(read.has_value()) << "a silent client held the command lane";
  EXPECT_NE(read->find("\"ok\":true"), std::string::npos) << *read;

  EngineOnManager engine(directory, ApplicationStartIdOf(directory));
  const auto id = engine.Send("scene_owner_read", {});
  const auto result = engine.NextResult();
  ASSERT_TRUE(result.has_value()) << "a silent client held the engine link";
  EXPECT_EQ(result->request_id, id);
  EXPECT_TRUE(result->ok()) << RefusalText(*result);

  // The silent clients still get their answer when they send.
  const std::string request(kSceneOwnerReadV5);
  ASSERT_EQ(::send(silent, request.data(), request.size(), MSG_NOSIGNAL),
            static_cast<ssize_t>(request.size()));
  pollfd ready{silent, POLLIN, 0};
  EXPECT_EQ(::poll(&ready, 1,
                   static_cast<int>(std::chrono::milliseconds(kLaneBound).count())),
            1);
  static_cast<void>(::close(silent));
  static_cast<void>(::close(second_silent));
}

// S1.10 (O21, G1): the run-start reads are Manager read kinds, on the
// one-shot socket and on the engine link's `manager` element, answered as
// {read, value}. Without the node environment (no --artifact-root) the
// applied-Program reads are refused by name. The run relay's sockets exist.
TEST(ManagerDaemonProcess, TheRunStartReadsAreServedOnBothManagerSurfaces) {
  DaemonDirectory directory;
  ManagerProcess manager(directory);
  manager.WaitReady(directory);
  const auto status = SendCommandWithin(
      directory.socket_path(),
      R"({"api_version":"manyforge.manager_command.v6","command":"manager_status"})");
  ASSERT_TRUE(status.has_value());
  EXPECT_NE(status->find("\"ok\":true"), std::string::npos) << *status;
  EXPECT_NE(status->find("\"read\":\"manager_status\""), std::string::npos)
      << *status;
  const auto applied = SendCommandWithin(
      directory.socket_path(),
      R"({"api_version":"manyforge.manager_command.v6","command":"applied_selection"})");
  ASSERT_TRUE(applied.has_value());
  EXPECT_NE(applied->find("node_environment_projection_unavailable"),
            std::string::npos)
      << *applied;

  EngineOnManager engine(directory, ApplicationStartIdOf(directory));
  const CanonicalValue::Object manager_element{{"kind", CanonicalValue("manager")}};
  const auto id = engine.Send("manager_status", {}, manager_element);
  const auto result = engine.NextResult();
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->request_id, id);
  ASSERT_TRUE(result->ok()) << RefusalText(*result);
  const auto *read = ValueMember(*result, "read");
  ASSERT_NE(read, nullptr);
  EXPECT_EQ(read->as_string(), "manager_status");
  // OD-470 (s): a command the manager element does not serve has no schema
  // row; the engine cannot build it (was: refused `invalid_request` naming
  // `command`).
  EXPECT_THROW(static_cast<void>(engine.Send("scene_commit", {}, manager_element)),
               link::json_view::ViewError);
  // OD-470 (x)/(y): the frame facts read replaces the model-map read.
  const auto digest = CanonicalValue("sha256:" + std::string(64U, '1'));
  const auto facts = engine.Send("program_frame_facts",
                                 {{"graph_revision", digest},
                                  {"program_binding_id", digest},
                                  {"program_revision", digest},
                                  {"record_digest", digest},
                                  {"retained_bundle_id", digest}},
                                 manager_element);
  const auto facts_result = engine.NextResult();
  ASSERT_TRUE(facts_result.has_value());
  EXPECT_EQ(facts_result->request_id, facts);
  EXPECT_EQ(RefusalCode(*facts_result), "node_environment_projection_unavailable");
  // The removed model-map read has no row either (OD-470 (y), (s)).
  EXPECT_THROW(static_cast<void>(engine.Send("retained_model_map",
                                             {{"retained_bundle_id", digest}}, manager_element)),
               link::json_view::ViewError);

  EXPECT_TRUE(std::filesystem::exists(directory.manager_run_root() / "manager-run.sock"));
  EXPECT_TRUE(
      std::filesystem::exists(directory.manager_run_root() / "manager-run-status.sock"));
}

// Audit R5: run readiness reads the host once, on its component lane (the
// component model carries the manual-operation fact). Before: it also read
// `control_state` on the host's ordinary lane and waited behind whatever
// command that lane served. After: the answer needs no ordinary-lane
// connection at all, while that lane's stand-in never accepts one.
TEST(ManagerDaemonProcess, RunReadinessReadsOnlyTheHostComponentLane) {
  using private_stream::Fd;
  DaemonDirectory directory;
  ManagerProcess manager(directory);
  manager.WaitReady(directory);

  const auto listen_at = [](const std::filesystem::path &path) {
    Fd listener(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const auto name = path.string();
    if (listener.get() < 0 || name.size() >= sizeof(address.sun_path))
      throw std::runtime_error("cannot create the host stand-in listener");
    std::copy(name.begin(), name.end(), address.sun_path);
    if (::bind(listener.get(), reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 ||
        ::chmod(path.c_str(), S_IRUSR | S_IWUSR) != 0 ||
        ::listen(listener.get(), 1) != 0)
      throw std::runtime_error("cannot open the host stand-in listener " + name);
    return listener;
  };
  const auto readable = [](const int fd) {
    pollfd poll_fd{fd, POLLIN, 0};
    return ::poll(&poll_fd, 1,
                  static_cast<int>(std::chrono::milliseconds(kLaneBound).count())) == 1 &&
           (poll_fd.revents & POLLIN) != 0;
  };
  const auto expect_command = [&](const int client, const link::Command command) {
    ASSERT_GE(client, 0);
    ASSERT_TRUE(readable(client)) << link::EnumNameCommand(command);
    ASSERT_EQ(ExecutionCommandReceived(client), command);
  };
  const auto send = [](const int client, const std::string_view reply) {
    return ::send(client, reply.data(), reply.size(), MSG_NOSIGNAL);
  };

  const auto component = listen_at(directory.execution_run_root() / "execution-component.sock");
  const auto control = listen_at(directory.execution_socket_path());
  EngineOnManager engine(directory, ApplicationStartIdOf(directory));
  const auto id = engine.Send(
      "run_readiness", {}, {{"kind", CanonicalValue("manager")}});

  ASSERT_TRUE(readable(component.get()));
  Fd model_client(::accept4(component.get(), nullptr, nullptr, SOCK_CLOEXEC));
  ASSERT_NO_FATAL_FAILURE(
      expect_command(model_client.get(), link::Command::read_component_model));
  const auto model_reply = ComponentModelReply();
  ASSERT_EQ(send(model_client.get(), model_reply),
            static_cast<ssize_t>(model_reply.size()));

  const auto readiness = engine.NextResult();
  ASSERT_TRUE(readiness.has_value()) << "run readiness waited on the host's ordinary lane";
  EXPECT_EQ(readiness->request_id, id);
  ASSERT_TRUE(readiness->ok()) << RefusalText(*readiness);
  const auto *read = ValueMember(*readiness, "read");
  ASSERT_NE(read, nullptr);
  EXPECT_EQ(read->as_string(), "run_readiness");
  // No connection reached the ordinary lane.
  pollfd ordinary{control.get(), POLLIN, 0};
  EXPECT_EQ(::poll(&ordinary, 1, 0), 0);
}

// OD-470 (r) (E5): the `manager` element answers in arrival order. Before:
// `run_readiness` was served off the lane and a later memory read
// (`manager_status`) was answered first. After: every run-start read is
// served by the run-start worker in arrival order, so the later read waits
// for the earlier readiness answer.
TEST(ManagerDaemonProcess, TheManagerElementAnswersRunStartReadsInArrivalOrder) {
  using private_stream::Fd;
  DaemonDirectory directory;
  ManagerProcess manager(directory);
  manager.WaitReady(directory);
  const auto listen_at = [](const std::filesystem::path &path) {
    Fd listener(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const auto name = path.string();
    if (listener.get() < 0 || name.size() >= sizeof(address.sun_path))
      throw std::runtime_error("cannot create the host stand-in listener");
    std::copy(name.begin(), name.end(), address.sun_path);
    if (::bind(listener.get(), reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 ||
        ::chmod(path.c_str(), S_IRUSR | S_IWUSR) != 0 ||
        ::listen(listener.get(), 1) != 0)
      throw std::runtime_error("cannot open the host stand-in listener " + name);
    return listener;
  };
  const auto readable = [](const int fd) {
    pollfd poll_fd{fd, POLLIN, 0};
    return ::poll(&poll_fd, 1,
                  static_cast<int>(std::chrono::milliseconds(kLaneBound).count())) == 1 &&
           (poll_fd.revents & POLLIN) != 0;
  };
  const auto send = [](const int client, const std::string_view reply) {
    return ::send(client, reply.data(), reply.size(), MSG_NOSIGNAL);
  };
  const auto drain = [&](const int client) {
    ASSERT_TRUE(readable(client));
    static_cast<void>(ExecutionCommandReceived(client));
  };

  const auto component = listen_at(directory.execution_run_root() / "execution-component.sock");
  EngineOnManager engine(directory, ApplicationStartIdOf(directory));
  const auto readiness_id = engine.Send(
      "run_readiness", {}, {{"kind", CanonicalValue("manager")}});
  // The readiness read waits on the host's component model.
  ASSERT_TRUE(readable(component.get()));
  Fd model_client(::accept4(component.get(), nullptr, nullptr, SOCK_CLOEXEC));
  ASSERT_NO_FATAL_FAILURE(drain(model_client.get()));
  const auto status_id = engine.Send(
      "manager_status", {}, {{"kind", CanonicalValue("manager")}});
  // The readiness answer is held by the host stand-in: no answer, the later
  // memory read's included, reaches the engine before the host replies.
  EXPECT_TRUE(engine.NoResultWithin(std::chrono::milliseconds(300)))
      << "a run-start answer arrived before the host stand-in replied";

  const auto model_reply = ComponentModelReply();
  ASSERT_EQ(send(model_client.get(), model_reply),
            static_cast<ssize_t>(model_reply.size()));

  const auto first = engine.NextResult();
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first->request_id, readiness_id);
  EXPECT_TRUE(first->ok()) << RefusalText(*first);
  const auto second = engine.NextResult();
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(second->request_id, status_id);
  EXPECT_TRUE(second->ok()) << RefusalText(*second);
}

// OD-470 (bh) 113: the engine's manager-element reads are answered on the
// engine link thread. Before: a Headless one-shot run_readiness blocked on
// the host held up the engine's later memory read (one run-start queue).
// After: the engine's read is answered while Headless's read still waits.
TEST(ManagerDaemonProcess, AHeadlessReadinessReadDoesNotHoldUpTheEnginesManagerReads) {
  using private_stream::Fd;
  DaemonDirectory directory;
  ManagerProcess manager(directory);
  manager.WaitReady(directory);
  const auto component_path = directory.execution_run_root() / "execution-component.sock";
  Fd component(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  const auto name = component_path.string();
  ASSERT_GE(component.get(), 0);
  ASSERT_LT(name.size(), sizeof(address.sun_path));
  std::copy(name.begin(), name.end(), address.sun_path);
  ASSERT_EQ(::bind(component.get(), reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0);
  ASSERT_EQ(::chmod(component_path.c_str(), S_IRUSR | S_IWUSR), 0);
  ASSERT_EQ(::listen(component.get(), 1), 0);

  // Headless's readiness read reaches the host, which does not answer.
  const Fd headless(ConnectSeqpacket(directory.socket_path()));
  ASSERT_GE(headless.get(), 0);
  constexpr std::string_view readiness_request =
      R"({"api_version":"manyforge.manager_command.v6","command":"run_readiness"})";
  ASSERT_EQ(::send(headless.get(), readiness_request.data(), readiness_request.size(),
                   MSG_NOSIGNAL),
            static_cast<ssize_t>(readiness_request.size()));
  pollfd waiting{component.get(), POLLIN, 0};
  ASSERT_EQ(::poll(&waiting, 1,
                   static_cast<int>(std::chrono::milliseconds(kLaneBound).count())),
            1);
  Fd silent_host(::accept4(component.get(), nullptr, nullptr, SOCK_CLOEXEC));
  ASSERT_GE(silent_host.get(), 0);

  EngineOnManager engine(directory, ApplicationStartIdOf(directory));
  const auto id = engine.Send("manager_status", {}, {{"kind", CanonicalValue("manager")}});
  const auto answer = engine.NextResult();
  ASSERT_TRUE(answer.has_value()) << "the engine's read waited behind Headless's";
  EXPECT_EQ(answer->request_id, id);
  EXPECT_TRUE(answer->ok()) << RefusalText(*answer);
  // Headless's read still waits for the host.
  pollfd reply_ready{headless.get(), POLLIN, 0};
  EXPECT_EQ(::poll(&reply_ready, 1, 0), 0);
}

// V-M1, V-M2 (OD-470 (q), (ay)): a stop request while a run-start read waits
// on a host that does not answer, with a Headless one-shot run_readiness and
// a second engine read queued behind it. Before: the reads stayed unanswered
// (the host read had no stop fd and the queue was not answered after the
// lane stopped) until a second stop request. After: the abandon signal ends
// each host read with the typed `application_stopping`, every queued read is
// answered in arrival order, and the Manager exits after the one SIGTERM.
TEST(ManagerDaemonProcess, AStopAnswersAWaitingRunStartReadApplicationStopping) {
  using private_stream::Fd;
  DaemonDirectory directory;
  ManagerProcess manager(directory);
  manager.WaitReady(directory);
  const auto component_path = directory.execution_run_root() / "execution-component.sock";
  Fd component(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  const auto name = component_path.string();
  ASSERT_GE(component.get(), 0);
  ASSERT_LT(name.size(), sizeof(address.sun_path));
  std::copy(name.begin(), name.end(), address.sun_path);
  ASSERT_EQ(::bind(component.get(), reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0);
  ASSERT_EQ(::chmod(component_path.c_str(), S_IRUSR | S_IWUSR), 0);
  ASSERT_EQ(::listen(component.get(), 1), 0);

  EngineOnManager engine(directory, ApplicationStartIdOf(directory));
  const auto id = engine.Send("cell_latch", {}, {{"kind", CanonicalValue("manager")}});
  pollfd waiting{component.get(), POLLIN, 0};
  ASSERT_EQ(::poll(&waiting, 1,
                   static_cast<int>(std::chrono::milliseconds(kLaneBound).count())), 1);
  // The host accepts the read and never answers.
  Fd silent_host(::accept4(component.get(), nullptr, nullptr, SOCK_CLOEXEC));
  ASSERT_GE(silent_host.get(), 0);

  // Headless's one-shot run_readiness reads the host on the run-start
  // worker (113: not behind the engine's read) and waits too, then a second
  // one-shot read queues behind it on that worker.
  const Fd headless(ConnectSeqpacket(directory.socket_path()));
  ASSERT_GE(headless.get(), 0);
  constexpr std::string_view readiness_request =
      R"({"api_version":"manyforge.manager_command.v6","command":"run_readiness"})";
  ASSERT_EQ(::send(headless.get(), readiness_request.data(), readiness_request.size(),
                   MSG_NOSIGNAL),
            static_cast<ssize_t>(readiness_request.size()));
  const Fd second_headless(ConnectSeqpacket(directory.socket_path()));
  ASSERT_GE(second_headless.get(), 0);
  constexpr std::string_view status_request =
      R"({"api_version":"manyforge.manager_command.v6","command":"manager_status"})";
  ASSERT_EQ(::send(second_headless.get(), status_request.data(), status_request.size(),
                   MSG_NOSIGNAL),
            static_cast<ssize_t>(status_request.size()));
  // The lane takes the one-shot requests in its next turns (no observable
  // hand-over to wait on); nothing may be answered yet.
  EXPECT_TRUE(engine.NoResultWithin(std::chrono::milliseconds(300)));
  pollfd early{second_headless.get(), POLLIN, 0};
  EXPECT_EQ(::poll(&early, 1, 0), 0) << "the queued read overtook the blocked one";

  ASSERT_EQ(::kill(manager.pid(), SIGTERM), 0);
  const auto answer = engine.NextResult();
  ASSERT_TRUE(answer.has_value()) << "the stop left the run-start read unanswered";
  EXPECT_EQ(answer->request_id, id);
  EXPECT_EQ(RefusalCode(*answer), "application_stopping");
  pollfd second_ready{second_headless.get(), POLLIN, 0};
  ASSERT_EQ(::poll(&second_ready, 1,
                   static_cast<int>(std::chrono::milliseconds(kLaneBound).count())),
            1);
  std::string second(64U * 1024U, '\0');
  const auto second_count = ::recv(second_headless.get(), second.data(), second.size(), 0);
  ASSERT_GT(second_count, 0) << "the queued one-shot read got no answer";
  second.resize(static_cast<std::size_t>(second_count));
  EXPECT_NE(second.find("\"ok\":true"), std::string::npos) << second;

  pollfd reply_ready{headless.get(), POLLIN, 0};
  ASSERT_EQ(::poll(&reply_ready, 1,
                   static_cast<int>(std::chrono::milliseconds(kLaneBound).count())),
            1);
  std::string reply(64U * 1024U, '\0');
  const auto count = ::recv(headless.get(), reply.data(), reply.size(), 0);
  ASSERT_GT(count, 0) << "the one-shot run_readiness got no answer";
  reply.resize(static_cast<std::size_t>(count));
  EXPECT_NE(reply.find("\"ok\":false"), std::string::npos) << reply;
  EXPECT_NE(reply.find("application_stopping"), std::string::npos) << reply;

  // One SIGTERM is enough: the Manager exits by itself.
  const auto status = manager.Wait();
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0);
}

// The scene element on L2: the scene revision (F17) precedes the first
// answer; reads are the Manager's scene reads, answered as their value
// without the envelope; a commit the scene refuses (the canonical-empty cell
// has no authoring admission) is answered with its typed commit result
// carrying the typed error (OD-499 (47)) and changes no revision, so no F17
// follows it; a read after it is answered after it (R8).
TEST(ManagerDaemonProcess, TheEngineLinkServesTheSceneElementInArrivalOrder) {
  DaemonDirectory directory;
  ManagerProcess manager(directory);
  manager.WaitReady(directory);
  StatusSectionReader scene_source(directory, "logical_scene");
  const auto initial = scene_source.Read();
  ASSERT_TRUE(initial.has_value());
  const auto initial_revision = RequiredMember(
      RequiredMember(RequiredMember(RequiredMember(initial->payload, "access"),
                                    "active_projection"),
                     "scene_revision"),
      "revision_id").as_number();

  EngineOnManager engine(directory, ApplicationStartIdOf(directory));
  const auto first_read = engine.Send("scene_owner_read", {});
  const auto commit = engine.Send(
      "scene_commit", MembersOf(SceneAddRequest(*initial, "engine-lane.add", 1U)));
  const auto second_read = engine.Send("scene_owner_read", {});

  const auto fact = engine.Next();
  ASSERT_TRUE(fact.has_value());
  const auto *revision = std::get_if<l2::Fact>(&*fact);
  ASSERT_NE(revision, nullptr) << "F17 must precede the first answer";
  EXPECT_EQ(revision->fact, l2::kSceneRevision);
  EXPECT_TRUE(revision->subject.empty());
  EXPECT_EQ(FactValue(*revision, "scene_revision_id").as_number(), initial_revision);
  EXPECT_EQ(FactValue(*revision, "projection_revision"),
            RequiredMember(RequiredMember(initial->payload, "access"),
                           "active_projection"));

  std::vector<std::uint64_t> order;
  std::vector<l2::Result> results;
  for (int index = 0; index < 3; ++index) {
    const auto frame = engine.Next();
    ASSERT_TRUE(frame.has_value());
    const auto *result = std::get_if<l2::Result>(&*frame);
    ASSERT_NE(result, nullptr) << "an unchanged scene pushes no second F17";
    order.push_back(result->request_id);
    results.push_back(*result);
  }
  EXPECT_EQ(order, (std::vector<std::uint64_t>{first_read, commit, second_read}));
  ASSERT_TRUE(results[0].ok()) << RefusalCode(results[0]);
  EXPECT_NE(ValueMember(results[0], "logical_scene"), nullptr);
  EXPECT_NE(ValueMember(results[0], "projection_revision"), nullptr);
  EXPECT_EQ(ValueMember(results[0], "api_version"), nullptr);
  ASSERT_TRUE(results[1].ok()) << RefusalCode(results[1]);
  const auto *commit_error = ValueMember(results[1], "error");
  ASSERT_NE(commit_error, nullptr);
  EXPECT_EQ(RequiredMember(*commit_error, "code").as_string(), "authoring_not_ready");
  const auto *committed = ValueMember(results[1], "committed_projection_revision");
  EXPECT_TRUE(committed == nullptr || committed->is_null());
  EXPECT_TRUE(results[2].ok()) << RefusalCode(results[2]);
}

// The scene element serves only the scene element's commands. OD-470 (s):
// anything else has no schema row, so the engine cannot build it (was: each
// refused `invalid_request` naming the field); a frame that does not verify
// ends the link with the Manager's typed error frame, and the Manager keeps
// serving its command socket.
TEST(ManagerDaemonProcess, TheSceneElementRefusesWhatItDoesNotServe) {
  DaemonDirectory directory;
  ManagerProcess manager(directory);
  manager.WaitReady(directory);
  EngineOnManager engine(directory, ApplicationStartIdOf(directory));
  EXPECT_THROW(static_cast<void>(engine.Send("scene_owner_read", {},
                                             {{"kind", CanonicalValue("robot")}})),
               link::json_view::ViewError);
  EXPECT_THROW(static_cast<void>(engine.Send("apply", {})), link::json_view::ViewError);
  EXPECT_THROW(static_cast<void>(engine.Send("shutdown_runtime", {})),
               link::json_view::ViewError);
  EXPECT_THROW(static_cast<void>(engine.Send(
                   "scene_owner_read", {{"command", CanonicalValue("scene_owner_read")}})),
               link::json_view::ViewError);
  EXPECT_THROW(static_cast<void>(engine.Send("scene_owner_read",
                                             {{"unknown", CanonicalValue(true)}})),
               link::json_view::ViewError);

  engine.SendRaw(std::string("{\"api_version\":\"manyforge.engine_link.v2\",\"type\":\"request\"}"));
  std::optional<l2::Frame> frame;
  do {
    frame = engine.Next();
  } while (frame.has_value() && std::holds_alternative<l2::Fact>(*frame));
  ASSERT_TRUE(frame.has_value()) << "the Manager sent no error frame";
  const auto *error = std::get_if<l2::ErrorFrame>(&*frame);
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(error->error.code, "invalid_request");
  EXPECT_EQ(error->error.producer, "component_manager");

  const auto read = SendCommandWithin(directory.socket_path(),
                                      std::string(kSceneOwnerReadV5));
  ASSERT_TRUE(read.has_value()) << "a broken L2 frame must not stop the Manager";
  EXPECT_NE(read->find("\"ok\":true"), std::string::npos) << *read;
}

// OD-470 (z) W16: the scene element does not serve the cycle Reset's
// `close_run` (it held nothing run-scoped): L2 has no such row, so the
// engine cannot send it (OD-470 (s); was: refused `invalid_request`).
TEST(ManagerDaemonProcess, TheSceneElementDoesNotServeCloseRun) {
  DaemonDirectory directory;
  ManagerProcess manager(directory);
  manager.WaitReady(directory);
  EngineOnManager engine(directory, ApplicationStartIdOf(directory));
  EXPECT_THROW(static_cast<void>(
                   engine.Send("close_run", {{"program_run_id", CanonicalValue(1.0)}})),
               link::json_view::ViewError);
}

// manager_command v6: a v5 command is refused, and the removed
// run-only result lookup (O15) is an unknown command.
TEST(ManagerDaemonProcess, AnOlderManagerCommandAndTheRemovedLookupAreRefused) {
  DaemonDirectory directory;
  ManagerProcess manager(directory);
  manager.WaitReady(directory);
  for (const auto *request :
       {R"({"api_version":"manyforge.manager_command.v5","command":"scene_owner_read"})",
        R"({"api_version":"manyforge.manager_command.v6","command":"scene_transaction_status","transaction":{}})"}) {
    const auto refused = SendCommandWithin(directory.socket_path(), request);
    ASSERT_TRUE(refused.has_value());
    EXPECT_NE(refused->find("\"code\":\"invalid_request\""), std::string::npos)
        << request << ": " << *refused;
  }
}

// OD-507 (P7): the Manager command's identity members are
// `capacity: "identity"` (128 B, one bound with the links, OD-487 item 27); a
// longer id is refused typed at intake, before any command effect.
TEST(ManagerDaemonProcess, AnIdentityAboveItsCapacityIsRefusedAtIntake) {
  DaemonDirectory directory;
  ManagerProcess manager(directory);
  manager.WaitReady(directory);
  const std::string digest = "sha256:" + std::string(64U, 'a');
  const auto preview = [&](const std::size_t identity_bytes) {
    const auto request =
        std::string(R"({"api_version":"manyforge.manager_command.v6",)"
                    R"("candidate_graph_revision":"graph",)"
                    R"("candidate_retained_bundle_id":"bundle",)"
                    R"("command":"deployment_candidate_preview",)"
                    R"("deployment_revision":")") +
        digest +
        R"(","expected_admission_generation":1,"expected_current":)"
        R"({"graph_revision":"graph","retained_bundle_id":")" +
        std::string(identity_bytes, 'r') + R"("},"prepared_activation_id":")" +
        digest + R"("})";
    const auto answer = SendCommandWithin(directory.socket_path(), request);
    if (!answer.has_value())
      throw std::runtime_error("Manager gave no answer to the preview");
    return *answer;
  };
  const auto refused = preview(129U);
  EXPECT_NE(refused.find("\"code\":\"invalid_request\""), std::string::npos)
      << refused;
  // At the capacity the id passes intake (the preview is refused later, for
  // its unknown Deployment, not as an invalid request).
  const auto admitted = preview(128U);
  EXPECT_EQ(admitted.find("\"code\":\"invalid_request\""), std::string::npos)
      << admitted;
  EXPECT_NE(admitted.find("\"ok\":false"), std::string::npos) << admitted;
}

// DX-4322: once EndApplication() calls StopCommandLane(), manager-command.sock
// must close and unlink immediately so a supervised child (Headless) that makes
// a Manager RPC during shutdown fails fast instead of blocking forever in
// ReceiveManagerReply() against an unserviced listen backlog.
TEST(ManagerDaemonProcess, CommandSocketClosesImmediatelyWhenApplicationStopBegins) {
  DaemonDirectory directory;
  const auto ready = directory.manager_root() / "child-ready";
  const auto termed = directory.manager_root() / "child-termed";
  const auto release = directory.manager_root() / "child-release";
  std::ofstream(directory.application_processes())
      << R"({"api_version":"manyforge.application_processes.v1","processes":[)"
      << R"({"role":"headless","argv":["/bin/sh","-c","trap ': > )"
      << termed.string() << R"(; while [ ! -f )" << release.string()
      << R"( ]; do sleep 0.02; done; exit 0' TERM; : > )" << ready.string()
      << R"(; while :; do sleep 0.05; done"],"environment":{},"start":"immediate"}]})";
  ManagerProcess manager(directory);
  manager.WaitReady(directory);
  const auto wait_for = [](const std::filesystem::path &path) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!std::filesystem::exists(path) &&
           std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return std::filesystem::exists(path);
  };
  ASSERT_TRUE(wait_for(ready));
  ASSERT_EQ(::kill(manager.pid(), SIGTERM), 0);
  ASSERT_TRUE(wait_for(termed));

  // Manager is now inside EndApplication() after StopCommandLane() while the
  // supervised child is still exiting. A command RPC must fail fast (never hang).
  EXPECT_FALSE(std::filesystem::exists(directory.socket_path()));
  EXPECT_THROW(
      static_cast<void>(SendCommand(
          directory.socket_path(),
          R"({"api_version":"manyforge.manager_command.v6","command":"scene_owner_read"})")),
      std::runtime_error);

  std::ofstream(release) << "ok\n";
  const int status = manager.Wait();
  EXPECT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0);
}

#if defined(MANYFORGE_HEADLESS_TEST_ROS_EXECUTION_HOST)
// --- E5 element table: the Manager's logical scene on L2 --------------------
//
// One case per (state, request) pair for the logical scene, driven on
// the real Manager's L2 (`manager-engine.sock`) as the engine holds it
// (EngineOnManager). The Manager, its scene owner and the execution host are
// the real processes; the commit's transaction is the shape the Manager's
// own strict decoder takes (SceneAddRequest, decoded by
// DecodeCanonicalSceneTransactionRequest), its revision the latest pushed
// F17 and its admission generation the Kernel's, as the engine's scene nodes
// send them (node_actions.cpp SceneAction).
//
// The authoring admission opens only while the Program engine answers its
// liveness (P3), from the Manager's P2 state (OD-470 (ay)). The real engine
// would hold L2 itself (one link per Manager lifetime), so the engine's own
// P1, P2 and P3 code answers in process instead (EngineProgramSurfaces; C13:
// the producer's own code, no hand-written replies).
//
// Outcomes are written as the engine sees them on L2, in arrival order:
//   "F17"              a `scene_revision` fact
//   "result:ok"        a request's result
//   "refused:<code>"   its typed refusal
// joined with " | ". A row the contract leaves open is a TODO naming why.

/// One Manager with an open authoring admission and the engine's L2.
class SceneElementBench final {
public:
  SceneElementBench() : fixture_(ReadManagerApplyFixtureMetadata()) {
    std::filesystem::copy(MANYFORGE_HEADLESS_TEST_MANAGER_APPLY_PACKAGE_ROOT,
                          directory_.apply_package_root(),
                          std::filesystem::copy_options::recursive);
    const auto installed = PrepareManagerApplyInstalledTargets(directory_);
    ConfigureHostPeers(directory_);
    manager_.emplace(directory_, directory_.apply_package_root().string(),
                     fixture_.admission_filename, installed.string(),
                     directory_.program_runner_liveness_socket_path().string());
    manager_->WaitReady(directory_);
    liveness_.emplace(directory_, fixture_.cell_id);
    generation_ = WaitForAuthoringAdmission(directory_).admission_generation;
    const auto scene = StatusSectionReader(directory_, "logical_scene").Read();
    if (!scene.has_value()) throw std::runtime_error("no logical_scene section");
    cell_id_ = RequiredMember(RequiredMember(scene->payload, "snapshot"), "cell_id");
    engine_.emplace(directory_, ApplicationStartIdOf(directory_));
    // F17 precedes the first answer: the revision the first commit names.
    const auto first = engine_->Send("scene_owner_read", {});
    if (Pump({first}) != "F17 | result:ok")
      throw std::runtime_error("the Manager pushed no scene revision first");
  }

  /// The latest pushed F17 `projection_revision` (what a commit names).
  [[nodiscard]] const CanonicalValue &revision() const { return revision_; }
  [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }

  /// `scene_commit` adding `resource` at `projection` and `generation`.
  std::uint64_t Commit(const std::string &resource, const CanonicalValue &projection,
                       const std::uint64_t generation) {
    StatusSection at;
    at.payload = CanonicalValue(CanonicalValue::Object{
        {"access", CanonicalValue(CanonicalValue::Object{{"active_projection", projection}})},
        {"snapshot", CanonicalValue(CanonicalValue::Object{{"cell_id", cell_id_}})}});
    return engine_->Send("scene_commit",
                         MembersOf(SceneAddRequest(at, "scene-table." + resource,
                                                   generation, 0.1, resource)));
  }
  std::uint64_t Send(std::string command, CanonicalValue::Object members = {}) {
    return engine_->Send(std::move(command), std::move(members));
  }

  /// The frames up to the last of `ids`' results, in arrival order; keeps
  /// each pushed revision and each result.
  std::string Pump(const std::vector<std::uint64_t> &ids) {
    std::string seen;
    std::size_t open = ids.size();
    while (open > 0U) {
      auto frame = engine_->Next();
      if (!frame.has_value()) return seen + (seen.empty() ? "" : " | ") + "silent";
      std::string token;
      if (const auto *fact = std::get_if<l2::Fact>(&*frame)) {
        if (fact->fact != l2::kSceneRevision) continue;
        revision_ = FactValue(*fact, "projection_revision");
        token = "F17";
      } else if (const auto *result = std::get_if<l2::Result>(&*frame)) {
        if (std::find(ids.begin(), ids.end(), result->request_id) == ids.end()) continue;
        token = result->ok() ? "result:ok" : "refused:" + RefusalCode(*result);
        results_.insert_or_assign(result->request_id, *result);
        --open;
      } else {
        continue;
      }
      seen += (seen.empty() ? "" : " | ") + token;
    }
    return seen;
  }
  [[nodiscard]] const l2::Result &result(const std::uint64_t id) const { return results_.at(id); }

  /// The scene revision a read on L2 answers (its `projection_revision`).
  CanonicalValue ReadRevision() {
    const auto id = Send("scene_owner_read");
    if (Pump({id}) != "result:ok") return CanonicalValue();
    const auto *projection = ValueMember(result(id), "projection_revision");
    return projection != nullptr ? *projection : CanonicalValue();
  }

private:
  DaemonDirectory directory_;
  ManagerApplyFixtureMetadata fixture_;
  std::optional<ManagerProcess> manager_;
  std::optional<EngineProgramSurfaces> liveness_;
  std::optional<EngineOnManager> engine_;
  CanonicalValue cell_id_;
  CanonicalValue revision_;
  std::uint64_t generation_{};
  std::map<std::uint64_t, l2::Result> results_;
};

struct SceneCell {
  const char *state;
  const char *request;
  const char *cite;
  std::string expected;
  std::function<std::string(SceneElementBench &)> run;
};

// The committed revision a commit's result names, against the newest F17.
std::string NamesPushedRevision(SceneElementBench &b, const std::uint64_t id) {
  const auto *committed = ValueMember(b.result(id), "committed_projection_revision");
  return committed != nullptr && *committed == b.revision() ? "names F17"
                                                            : "names another revision";
}

// The scene revision id a commit's result names (0 when it names none).
double CommittedRevisionId(SceneElementBench &b, const std::uint64_t id) {
  const auto *committed = ValueMember(b.result(id), "committed_projection_revision");
  if (committed == nullptr || !committed->is_object()) return 0.0;
  const auto *scene = committed->find_object_member("scene_revision");
  const auto *revision =
      scene != nullptr && scene->is_object() ? scene->find_object_member("revision_id") : nullptr;
  return revision != nullptr && revision->is_number() ? revision->as_number() : 0.0;
}

// Contract §5.6, one cell per row (and one per half of the stale row). The
// cells run in order on one Manager (one Manager start with its host per
// table); each reads the current revision from the latest F17 and adds its
// own resource, so no cell depends on another's outcome.
TEST(ManagerSceneElementTable, EveryStateAndRequestOfContract56) {
  SceneElementBench bench;
  const std::vector<SceneCell> cells{
      {"Any", "scene_commit at the pushed revision",
       "§5.6 row 1: validated against the current scene when applied (OD-435), real result; F17 precedes it "
       "(R8)",
       "F17 | result:ok | names F17",
       [](SceneElementBench &b) {
         const auto id = b.Commit("table-row1", b.revision(), b.generation());
         const auto seen = b.Pump({id});
         return seen + " | " + NamesPushedRevision(b, id);
       }},
      // Two commits sent back to back: the second runs after the first (one
      // at a time, arrival order), so it commits on the first's revision and
      // its F17 follows the first's result.
      // OD-435: no compare-and-commit on the scene revision; the scene owner
      // compares only the Deployment and the Scene identity ("a request may
      // name any revision of this Scene", logical_scene_owner_transactions.cpp
      // ExpectedProjectionAdmitsActive; spec 210 SceneFrameResolutionContextDTO)
      // and validates each commit against the current scene, so the second
      // commit, sent at the first's predecessor revision, succeeds.
      {"Commit in flight", "scene_commit at the same revision",
       "§5.6 row 2: after it, in arrival order",
       "F17 | result:ok | F17 | result:ok | second after first",
       [](SceneElementBench &b) {
         const auto at = b.revision();
         const auto first = b.Commit("table-row2-a", at, b.generation());
         const auto second = b.Commit("table-row2-b", at, b.generation());
         const auto seen = b.Pump({first, second});
         return seen + (CommittedRevisionId(b, second) > CommittedRevisionId(b, first)
                            ? " | second after first"
                            : " | second not after first");
       }},
      {"Any", "Read after a commit",
       "§5.6 row 3; R8: at the owner, after every earlier commit on L2",
       "F17 | result:ok | result:ok | read sees the commit",
       [](SceneElementBench &b) {
         const auto commit = b.Commit("table-row3", b.revision(), b.generation());
         const auto read = b.Send("scene_owner_read");
         auto seen = b.Pump({commit, read});
         const auto *committed =
             ValueMember(b.result(commit), "committed_projection_revision");
         const auto *answered = ValueMember(b.result(read), "projection_revision");
         return seen + (committed != nullptr && answered != nullptr && *committed == *answered
                            ? " | read sees the commit"
                            : " | read misses the commit");
       }},
      // TODO(contract §5.6 row 4): "Projection gate closed | Read". The gate
      // closes only for an uncertain native result, an unresolved intent at
      // reload or a maintenance initialization (OD-385 (1)); none can be held
      // closed in a process test without a new product hook (the reply would
      // be `active_native_projection_initialization_pending`, which
      // test_scene_admission_reconciliation.cpp covers at the owner).
      // §5.6 row 5: the Manager carries no Stop (H1; Stops go to the host),
      // and L2 has no cancel: the commit sent keeps its real result.
      // CHANGED-BY C7 (l2.fbs:1513 `union L2Request` has no Stop arm): a
      // Stop-kind request on the scene element can no longer be sent, so
      // its former "refused:invalid_request" answer cannot occur; the row
      // checks that the schema has no such request instead.
      {"Any", "Stop (stop_program_run on the scene element)",
       "§5.6 row 5: never cancels a sent commit",
       "F17 | result:ok | no L2 Stop request",
       [](SceneElementBench &b) {
         const auto commit = b.Commit("table-row5", b.revision(), b.generation());
         std::string stop;
         try {
           static_cast<void>(b.Send("stop_program_run"));
           stop = " | an L2 Stop request was sent";
         } catch (const link::json_view::ViewError &) {
           stop = " | no L2 Stop request";
         }
         return b.Pump({commit}) + stop;
       }},
      // §5.6 row 6 (OD-435): a stale admission generation or scene revision
      // is no refusal. The Kernel never compares a claim's expected admission
      // generation ("claim evidence only", kernel_cell_admission_owner.cpp
      // AcquireCellAdmissionClaim), and the scene owner does not compare the
      // revision (above): the commit is validated against the current scene
      // and applied (F17, revision changed).
      {"Admission generation stale", "scene_commit",
       "§5.6 row 6 (OD-435): applied, validated against the current scene",
       "F17 | result:ok | changed",
       [](SceneElementBench &b) {
         const auto before = b.revision();
         const auto id = b.Commit("table-row6-generation", before, b.generation() + 1U);
         const auto seen = b.Pump({id});
         return seen + (b.ReadRevision() == before ? " | unchanged" : " | changed");
       }},
      {"Scene revision stale", "scene_commit",
       "§5.6 row 6 (OD-435): applied, validated against the current scene",
       "F17 | result:ok | F17 | result:ok | changed",
       [](SceneElementBench &b) {
         const auto stale = b.revision();
         const auto moved = b.Commit("table-row6-revision-a", stale, b.generation());
         auto seen = b.Pump({moved});
         const auto current = b.revision();
         const auto id = b.Commit("table-row6-revision-b", stale, b.generation());
         seen += " | " + b.Pump({id});
         return seen + (b.ReadRevision() == current ? " | unchanged" : " | changed");
       }},
  };
  for (const auto &cell : cells) {
    SCOPED_TRACE(std::string(cell.state) + " | " + cell.request + " (" + cell.cite + ")");
    EXPECT_EQ(cell.run(bench), cell.expected);
  }
}
#endif


} // namespace
} // namespace manyforge::headless

#if defined(MANYFORGE_HEADLESS_TEST_ROS_EXECUTION_HOST)
int main(int argc, char **argv) {
  if (argc == 5 && std::string_view(argv[1]) == "--urgent-peer" &&
      std::string_view(argv[3]) == "--application-start-id") {
    // The supervisor hands this process one endpoint and ends it with
    // SIGTERM. The product link owns the Hello, verification and reader.
    const auto *fd = std::getenv("MANYFORGE_URGENT_FD");
    if (!fd) return EXIT_FAILURE;
    const auto producer = std::string_view(argv[2]) == "headless"
                              ? manyforge::link::UrgentProducer::headless
                              : manyforge::link::UrgentProducer::engine;
    sigset_t stop;
    ::sigemptyset(&stop);
    ::sigaddset(&stop, SIGTERM);
    if (::pthread_sigmask(SIG_BLOCK, &stop, nullptr) != 0) return EXIT_FAILURE;
    manyforge::headless::gateway::UrgentLink link(std::stoi(fd), static_cast<std::uint8_t>(producer));
    int signal = 0;
    return ::sigwait(&stop, &signal) == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
  }
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
#endif
