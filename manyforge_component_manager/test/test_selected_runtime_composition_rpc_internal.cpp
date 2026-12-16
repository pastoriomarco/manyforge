#include <gtest/gtest.h>

#include <manyforge_component_manager/selected_runtime_composition.hpp>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/error_code.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <limits>
#include <utility>
#include <string>
#include <string_view>
#include <variant>

#include "selected_runtime_composition_rpc_internal.hpp"

namespace manyforge::component_manager::detail {
namespace {

using namespace manyforge::core;

constexpr std::string_view kDigestOne =
    "sha256:1111111111111111111111111111111111111111111111111111111111111111";
constexpr std::string_view kDigestTwo =
    "sha256:2222222222222222222222222222222222222222222222222222222222222222";
constexpr std::string_view kDigestThree =
    "sha256:3333333333333333333333333333333333333333333333333333333333333333";

[[nodiscard]] ManagerComponentProcessInventoryRequestDTO
InstalledInventoryRequest() {
  return {ProjectionRevisionDTO{
              RetainedBundleId("bundle-0"),
              GraphRevision("graph-0"),
              SceneRevision{SceneId(std::string(kDigestOne)), 3U,
                            ContentDigest(std::string(kDigestOne))},
          },
          ActiveBundlePublicationGeneration(5U),
          ContentDigest(std::string(kDigestOne)),
          RuntimeUnitId("runtime.kernel"),
          RuntimeEpoch("runtime-epoch-1")};
}

[[nodiscard]] HostApplyRequest HostRequest() {
  return {NamedApplyPublicationTransactionDTO{ApplyId(1U), ApplyGeneration(2U)},
          RetainedBundleId("bundle-1"),
          GraphRevision("graph-1"),
          {ControllableComponentId("arm.1"), ControllableComponentId("gripper.1"),
           ControllableComponentId("io.1")},
          {ControllableComponentId("arm.1")},
          {ControllableComponentId("camera.1")},
          {ControlDomainId("camera.domain")},
          HostApplyProgramSelection{ProgramRevision(std::string(kDigestTwo)),
                                    ProgramBindingId(std::string(kDigestThree))}};
}

TEST(SelectedRuntimeCompositionRpcInternal, HostApplyRequestRoundTripsThroughTheRequestVariant) {
  const auto request = HostRequest();
  ASSERT_TRUE(request.valid());
  const auto encoded = EncodeSelectedRuntimeCompositionRpcRequest(request);
  EXPECT_TRUE(IsSelectedRuntimeCompositionRpcPacket(encoded));
  EXPECT_EQ(encoded.substr(0U, 8U), std::string("MFNSRC8\0", 8U));
  const auto decoded = DecodeSelectedRuntimeCompositionRpcRequestVariant(encoded);
  ASSERT_TRUE(std::holds_alternative<HostApplyRequest>(decoded));
  EXPECT_EQ(std::get<HostApplyRequest>(decoded), request);
  // Empty sets (an Apply of the empty cell over an empty cell) are valid.
  auto empty = request;
  empty.components.clear();
  empty.retained_components.clear();
  empty.removed_components.clear();
  empty.removed_domains.clear();
  ASSERT_TRUE(empty.valid());
  EXPECT_EQ(std::get<HostApplyRequest>(DecodeSelectedRuntimeCompositionRpcRequestVariant(
                EncodeSelectedRuntimeCompositionRpcRequest(empty))),
            empty);
  auto trailing = encoded;
  trailing.push_back('\0');
  EXPECT_THROW((void)DecodeSelectedRuntimeCompositionRpcRequestVariant(trailing),
               std::invalid_argument);
  for (const char version : {'4', '6', '7'}) {
    auto old_version = encoded;
    old_version[6] = version;
    EXPECT_FALSE(IsSelectedRuntimeCompositionRpcPacket(old_version));
    EXPECT_THROW((void)DecodeSelectedRuntimeCompositionRpcRequestVariant(old_version),
                 std::invalid_argument);
  }
}

TEST(SelectedRuntimeCompositionRpcInternal, HostApplyRequestCarriesItsBoundProgramOrNone) {
  const auto bound = HostRequest();
  ASSERT_TRUE(bound.program.has_value());
  const auto decoded = std::get<HostApplyRequest>(
      DecodeSelectedRuntimeCompositionRpcRequestVariant(
          EncodeSelectedRuntimeCompositionRpcRequest(bound)));
  ASSERT_TRUE(decoded.program.has_value());
  EXPECT_EQ(*decoded.program, *bound.program);
  auto unbound = bound;
  unbound.program.reset();
  ASSERT_TRUE(unbound.valid());
  const auto encoded = EncodeSelectedRuntimeCompositionRpcRequest(unbound);
  EXPECT_EQ(std::get<HostApplyRequest>(
                DecodeSelectedRuntimeCompositionRpcRequestVariant(encoded)),
            unbound);
  // The previous shape ended at the removed domains, without the Program member.
  auto previous_shape = encoded;
  previous_shape.pop_back();
  EXPECT_THROW((void)DecodeSelectedRuntimeCompositionRpcRequestVariant(previous_shape),
               std::invalid_argument);
  auto truncated_program = EncodeSelectedRuntimeCompositionRpcRequest(bound);
  truncated_program.resize(truncated_program.size() - 1U);
  EXPECT_THROW((void)DecodeSelectedRuntimeCompositionRpcRequestVariant(truncated_program),
               std::invalid_argument);
  for (auto field : {0, 1}) {
    auto empty = bound;
    if (field == 0) empty.program->program_revision = ProgramRevision("");
    if (field == 1) empty.program->program_binding_id = ProgramBindingId("");
    EXPECT_FALSE(empty.valid());
    EXPECT_THROW((void)EncodeSelectedRuntimeCompositionRpcRequest(empty),
                 std::invalid_argument);
  }
}

TEST(SelectedRuntimeCompositionRpcInternal, HostApplyRequestRefusesNoncanonicalSets) {
  const auto refused = [](const HostApplyRequest &request) {
    EXPECT_FALSE(request.valid());
    EXPECT_THROW((void)EncodeSelectedRuntimeCompositionRpcRequest(request),
                 std::invalid_argument);
  };
  auto unsorted = HostRequest();
  std::swap(unsorted.components.front(), unsorted.components.back());
  refused(unsorted);
  auto duplicate = HostRequest();
  duplicate.components.insert(duplicate.components.begin(), duplicate.components.front());
  refused(duplicate);
  auto retained_outside = HostRequest();
  retained_outside.retained_components = {ControllableComponentId("other.1")};
  refused(retained_outside);
  auto removed_inside = HostRequest();
  removed_inside.removed_components = {ControllableComponentId("gripper.1")};
  refused(removed_inside);
  auto empty_id = HostRequest();
  empty_id.removed_domains = {ControlDomainId("")};
  refused(empty_id);
  auto no_apply = HostRequest();
  no_apply.apply = NamedApplyPublicationTransactionDTO{ApplyId(0U), ApplyGeneration(2U)};
  refused(no_apply);
  auto zero_generation = HostRequest();
  zero_generation.apply.apply_generation = ApplyGeneration(0U);
  refused(zero_generation);
  auto no_bundle = HostRequest();
  no_bundle.candidate_retained_bundle_id = RetainedBundleId("");
  refused(no_bundle);
}

TEST(SelectedRuntimeCompositionRpcInternal, HostApplyResultRoundTripsBothOutcomes) {
  const HostApplyResult succeeded{HostApplyOutcome::kSucceeded, std::nullopt};
  const HostApplyResult failed{
      HostApplyOutcome::kFailed,
      [] {
        link::ErrorDetailsApplyT details;
        details.component_id = "arm.1";
        return core::MakeError("apply_requires_inactive_component",
                               std::move(details));
      }()};
  for (const auto &result : {succeeded, failed}) {
    ASSERT_TRUE(result.valid());
    const auto bytes = EncodeSelectedRuntimeCompositionRpcResponse(result);
    EXPECT_TRUE(IsSelectedRuntimeCompositionRpcPacket(bytes));
    const auto decoded = DecodeSelectedRuntimeCompositionRpcResponse(bytes);
    ASSERT_TRUE(std::holds_alternative<HostApplyResult>(decoded));
    EXPECT_EQ(std::get<HostApplyResult>(decoded), result);
  }
  const HostApplyResult succeeded_with_error{HostApplyOutcome::kSucceeded, failed.error};
  const HostApplyResult failed_without_error{HostApplyOutcome::kFailed, std::nullopt};
  const HostApplyResult failed_with_empty_error{HostApplyOutcome::kFailed, ErrorDTO{}};
  for (const auto &invalid : {succeeded_with_error, failed_without_error, failed_with_empty_error}) {
    EXPECT_FALSE(invalid.valid());
    EXPECT_THROW((void)EncodeSelectedRuntimeCompositionRpcResponse(invalid),
                 std::invalid_argument);
  }
  auto unknown_outcome = EncodeSelectedRuntimeCompositionRpcResponse(succeeded);
  unknown_outcome[9] = 2;  // magic (8) + tag (1), then the outcome byte
  EXPECT_THROW((void)DecodeSelectedRuntimeCompositionRpcResponse(unknown_outcome),
               std::invalid_argument);
}

// A component whose launch processes are all drained process
// groups (cleanup-proven) is gone and is removed or replaced without a clean
// Disable. No occurrence, an exited-but-not-drained leader, a live member or a
// local owner is not gone.
TEST(SelectedRuntimeCompositionRpcInternal, ComponentLaunchProcessesDrainedOnlyForDrainedLaunchGroups) {
  const ControllableComponentId arm("arm");
  const auto occurrence = [](std::string component, ProcessPresenceState presence,
                             ControllerLaunchCleanupState cleanup) {
    return ManagerComponentProcessOccurrenceDTO{
        ControllableComponentId(std::move(component)), "launch", 42, presence, cleanup};
  };
  const auto drained = occurrence("arm", ProcessPresenceState::kAbsent, ControllerLaunchCleanupState::kDrained);
  // Other components' rows are ignored.
  EXPECT_TRUE(ComponentLaunchProcessesDrained(
      arm, {drained, occurrence("gripper", ProcessPresenceState::kPresent,
                                ControllerLaunchCleanupState::kNotRequested)}));
  auto second = drained;
  second.launch_identity = "launch.2";
  EXPECT_TRUE(ComponentLaunchProcessesDrained(arm, {drained, second}));
  // No launch occurrence of this component.
  EXPECT_FALSE(ComponentLaunchProcessesDrained(arm, {}));
  EXPECT_FALSE(ComponentLaunchProcessesDrained(
      arm, {occurrence("gripper", ProcessPresenceState::kAbsent, ControllerLaunchCleanupState::kDrained)}));
  // An exited leader is not a drained group: a member may still be alive.
  EXPECT_FALSE(ComponentLaunchProcessesDrained(
      arm, {occurrence("arm", ProcessPresenceState::kAbsent, ControllerLaunchCleanupState::kNotRequested)}));
  EXPECT_FALSE(ComponentLaunchProcessesDrained(
      arm, {occurrence("arm", ProcessPresenceState::kAbsent, ControllerLaunchCleanupState::kPending)}));
  EXPECT_FALSE(ComponentLaunchProcessesDrained(
      arm, {drained, occurrence("arm", ProcessPresenceState::kPresent,
                                ControllerLaunchCleanupState::kNotRequested)}));
  // A local no-output owner is live, never gone.
  auto local = drained;
  local.process_owner_kind = ManagerComponentProcessOwnerKindDTO::kPneumaticNoneLocal;
  EXPECT_FALSE(ComponentLaunchProcessesDrained(arm, {local}));
}

// An Apply that replaces or removes an Active component with a live launch
// process is refused; a simulator (OD-427) never is: an Apply leaves it as it
// is, and its `enabled` is the simulation playing (it has no launch process).
TEST(SelectedRuntimeCompositionRpcInternal, LeavingActiveComponentRefusesApplyExceptASimulator) {
  const auto component = [](std::string id, std::string type) {
    return ControllableComponentDTO{ControllableComponentId(std::move(id)),
                                    ComponentTypeId(std::move(type)),
                                    ComponentTypeRevision(std::string(kDigestOne)),
                                    {}, {}, std::nullopt};
  };
  const auto arm = component("arm", "ufactory.lite6");
  const auto simulator = component("isaac_sim", "manyforge.simulator.0123abcd");
  const ManagerComponentProcessOccurrenceDTO live{
      arm.controllable_component_id, "launch", 42, ProcessPresenceState::kPresent,
      ControllerLaunchCleanupState::kNotRequested};
  EXPECT_TRUE(LeavingComponentRefusesApply(arm, ComponentLifecycleStateDTO::kActive, {live}));
  EXPECT_FALSE(LeavingComponentRefusesApply(arm, ComponentLifecycleStateDTO::kDisabled, {live}));
  EXPECT_FALSE(LeavingComponentRefusesApply(arm, ComponentLifecycleStateDTO::kFaulted, {live}));
  EXPECT_FALSE(LeavingComponentRefusesApply(simulator, ComponentLifecycleStateDTO::kActive, {live}));
  EXPECT_FALSE(LeavingComponentRefusesApply(simulator, ComponentLifecycleStateDTO::kActive, {}));
  // Only the derived simulator type prefix makes a simulator.
  EXPECT_TRUE(LeavingComponentRefusesApply(component("arm", "manyforge.sensor.0123abcd"),
                                           ComponentLifecycleStateDTO::kActive, {live}));
}

// Exact multiline identities captured from the mock controller launch producer.
TEST(SelectedRuntimeCompositionRpcInternal, ActualMockLaunchIdentitiesRoundtripInventory) {
  const std::string launches[]{
      "mock\nlite6_robot\nlite6_lite_gripper\n/manyforge/lite6_robot\nlite6_traj_controller\nlite_gripper_controller\n\nsha256:948e121935a4e7d66ca927d1945438e48332cce2bd820f60488fc049bb18d4b1\nsha256:61f01507a85d3a8d6539b8488d9a525dbaf115dca33338dc0d1702168d3b34a4\n",
      "mock\nur5e_robot\nur5e_robotiq_2f_85\n/manyforge/ur5e_robot\njoint_trajectory_controller\nrobotiq_gripper_controller\n\nsha256:02e2b9e7733647dc75eea1a518dda0289aa07603d668d07e16dc87c79ab970fc\nsha256:d5e2658bd13c5f16c8f23c699c70fc200a4e4b904e995571c3eda1718faffec6\n"};
  EXPECT_EQ(launches[0].size(), 250U);
  EXPECT_EQ(launches[1].size(), 257U);
  for (std::size_t i = 0U; i < 2U; ++i) {
    const auto &launch = launches[i];
    const std::string component = i == 0U ? "lite6_robot" : "ur5e_robot";
    ManagerComponentProcessInventoryResultDTO inventory{InstalledInventoryRequest(),
        {{ControllableComponentId(component), launch, 42, ProcessPresenceState::kAbsent,
          ControllerLaunchCleanupState::kDrained,
          ControllerLaunchGroupDrainReceipt{42, component, launch, "2026-10-13T19:02:00Z"},
          std::nullopt}}};
    ASSERT_TRUE(inventory.valid());
    EXPECT_EQ(std::get<ManagerComponentProcessInventoryResultDTO>(DecodeSelectedRuntimeCompositionRpcResponse(
        EncodeSelectedRuntimeCompositionRpcResponse(inventory))), inventory);
    inventory.process_occurrences[0].receipt->launch_identity += "foreign";
    EXPECT_FALSE(inventory.valid());
    // Field ceiling does not remove whole-packet overhead.
    const std::string longest(kMaximumSelectedRuntimeCompositionRpcPacketBytes, 'x');
    inventory.process_occurrences[0].launch_identity = longest;
    inventory.process_occurrences[0].receipt->launch_identity = longest;
    ASSERT_TRUE(inventory.valid());
    EXPECT_THROW(EncodeSelectedRuntimeCompositionRpcResponse(inventory), std::invalid_argument);
    inventory.process_occurrences[0].launch_identity.push_back('x');
    EXPECT_FALSE(inventory.valid());
  }
}

TEST(SelectedRuntimeCompositionRpcInternal,
     RoundTripsFailureAndRejectsMalformedOrOversizedPackets) {
  link::ErrorDetailsApplyT details;
  details.component_id = "arm.1";
  const SelectedRuntimeCompositionRpcFailure failure{
      core::MakeError(kScenarioCompositionRefusedCode, std::move(details))};
  const auto decoded = DecodeSelectedRuntimeCompositionRpcResponse(
      EncodeSelectedRuntimeCompositionRpcResponse(failure));
  const auto *round_trip =
      std::get_if<SelectedRuntimeCompositionRpcFailure>(&decoded);
  ASSERT_NE(round_trip, nullptr);
  EXPECT_EQ(round_trip->error, failure.error);

  auto request = EncodeSelectedRuntimeCompositionRpcRequest(HostRequest());
  request.push_back('\0');
  EXPECT_THROW(
      static_cast<void>(DecodeSelectedRuntimeCompositionRpcRequestVariant(request)),
      std::invalid_argument);
  EXPECT_THROW(
      static_cast<void>(DecodeSelectedRuntimeCompositionRpcRequestVariant(std::string(
          kMaximumSelectedRuntimeCompositionRpcPacketBytes + 1U, 'x'))),
      std::invalid_argument);
}

TEST(SelectedRuntimeCompositionRpcInternal,
     InstalledInventoryKeepsKnownLaunchesAndExactScope) {
  const auto request = InstalledInventoryRequest();
  ASSERT_TRUE(request.valid());
  const auto decoded = DecodeSelectedRuntimeCompositionRpcRequestVariant(
      EncodeSelectedRuntimeCompositionRpcRequest(request));
  ASSERT_TRUE(
      std::holds_alternative<ManagerComponentProcessInventoryRequestDTO>(
          decoded));
  EXPECT_EQ(std::get<ManagerComponentProcessInventoryRequestDTO>(decoded),
            request);
  ManagerComponentProcessInventoryResultDTO result{
      request,
      {{ControllableComponentId("component-1"), "launch-old", 101,
        ProcessPresenceState::kAbsent, ControllerLaunchCleanupState::kDrained,
        ControllerLaunchGroupDrainReceipt{101, "component-1", "launch-old",
                                          "2026-10-13T12:00:00Z"},
        ContentDigest(std::string(kDigestOne))},
       {ControllableComponentId("component-1"), "launch-target", 102,
        ProcessPresenceState::kPresent,
        ControllerLaunchCleanupState::kNotRequested, std::nullopt,
        ContentDigest(std::string(kDigestTwo))},
       {ControllableComponentId("removed-component"), "failed-launch", 103,
        ProcessPresenceState::kAbsent, ControllerLaunchCleanupState::kUnknown,
        std::nullopt, ContentDigest(std::string(kDigestThree))}}};
  ASSERT_TRUE(result.valid());
  const auto roundtrip = DecodeSelectedRuntimeCompositionRpcResponse(
      EncodeSelectedRuntimeCompositionRpcResponse(result));
  ASSERT_TRUE(std::holds_alternative<ManagerComponentProcessInventoryResultDTO>(
      roundtrip));
  EXPECT_EQ(std::get<ManagerComponentProcessInventoryResultDTO>(roundtrip),
            result);
  auto closed = EncodeSelectedRuntimeCompositionRpcRequest(request);
  closed.push_back('x');
  EXPECT_THROW(DecodeSelectedRuntimeCompositionRpcRequestVariant(closed),
               std::invalid_argument);
  auto foreign = request;
  foreign.runtime_epoch = RuntimeEpoch("another-host");
  EXPECT_NE(std::get<ManagerComponentProcessInventoryRequestDTO>(
                DecodeSelectedRuntimeCompositionRpcRequestVariant(
                    EncodeSelectedRuntimeCompositionRpcRequest(foreign))),
            request);
}

TEST(SelectedRuntimeCompositionRpcInternal,
     InstalledInventoryPreservesCurrentOwnerFailureAndDoesNotInventDrain) {
  const ManagerComponentProcessInventoryResultDTO result{
      InstalledInventoryRequest(),
      {{ControllableComponentId("component-1"), "exact-launch", 105,
        ProcessPresenceState::kUnknown,
        ControllerLaunchCleanupState::kUnknown}},
      core::MakeError("process_inventory_owner_changing")};
  ASSERT_TRUE(result.valid());
  EXPECT_EQ(std::get<ManagerComponentProcessInventoryResultDTO>(
                DecodeSelectedRuntimeCompositionRpcResponse(
                    EncodeSelectedRuntimeCompositionRpcResponse(result))),
            result);
  EXPECT_FALSE(result.process_occurrences.front().receipt.has_value());
  // A stable empty known union is successful. It makes no assertion about
  // unobserved external processes or a previous host's launches.
  const ManagerComponentProcessInventoryResultDTO empty{
      InstalledInventoryRequest(), {}, std::nullopt};
  ASSERT_TRUE(empty.valid());
  EXPECT_EQ(std::get<ManagerComponentProcessInventoryResultDTO>(
                DecodeSelectedRuntimeCompositionRpcResponse(
                    EncodeSelectedRuntimeCompositionRpcResponse(empty))),
            empty);
}

TEST(SelectedRuntimeCompositionRpcInternal,
     InstalledInventoryRejectsForeignDrainDuplicateAndTruncation) {
  ManagerComponentProcessInventoryResultDTO result{
      InstalledInventoryRequest(),
      {{ControllableComponentId("component-1"), "launch-old", 101,
        ProcessPresenceState::kAbsent, ControllerLaunchCleanupState::kDrained,
        ControllerLaunchGroupDrainReceipt{101, "component-1", "launch-old",
                                          "2026-10-13T12:00:00Z"}}}};
  ASSERT_TRUE(result.valid());
  const auto exact = result;
  result.process_occurrences.front().process_presence =
      ProcessPresenceState::kPresent;
  EXPECT_THROW(EncodeSelectedRuntimeCompositionRpcResponse(result),
               std::invalid_argument);
  result = exact;
  result.process_occurrences.front().receipt->leader_pid = 999;
  EXPECT_THROW(EncodeSelectedRuntimeCompositionRpcResponse(result),
               std::invalid_argument);
  result = exact;
  result.process_occurrences.front().receipt->launch_identity =
      "foreign-launch";
  EXPECT_THROW(EncodeSelectedRuntimeCompositionRpcResponse(result),
               std::invalid_argument);
  result = exact;
  result.process_occurrences.front().cleanup_state =
      ControllerLaunchCleanupState::kUnknown;
  EXPECT_THROW(EncodeSelectedRuntimeCompositionRpcResponse(result),
               std::invalid_argument);
  result = exact;
  result.process_occurrences.push_back(result.process_occurrences.front());
  EXPECT_THROW(EncodeSelectedRuntimeCompositionRpcResponse(result),
               std::invalid_argument);
  result = exact;
  result.process_occurrences.assign(kMaximumComponentProcessInventoryEntries +
                                        1U,
                                    exact.process_occurrences.front());
  EXPECT_THROW(EncodeSelectedRuntimeCompositionRpcResponse(result),
               std::invalid_argument);
}

[[nodiscard]] ManagerPneumaticNoneProcessOwnerDTO NoneProcessOwnerProof() {
  return {CommandTargetId("gripper.target"), ControlBindingId("gripper.binding"),
          ControlBindingRevision("gripper.binding.revision")};
}

[[nodiscard]] ManagerComponentProcessOccurrenceDTO NoneInventoryRow(
    std::string component = "gripper.1") {
  return {ControllableComponentId(std::move(component)), "", 0,
          ProcessPresenceState::kAbsent, ControllerLaunchCleanupState::kNotRequested,
          std::nullopt, ContentDigest(std::string(kDigestTwo)),
          ManagerComponentProcessOwnerKindDTO::kPneumaticNoneLocal, NoneProcessOwnerProof()};
}

TEST(SelectedRuntimeCompositionRpcInternal, PhysicalInventoryDefaultPreservesExactLegacyBytes) {
  ManagerComponentProcessInventoryResultDTO result{InstalledInventoryRequest(),
      {{ControllableComponentId("component-1"), "exact-launch", 105,
        ProcessPresenceState::kUnknown, ControllerLaunchCleanupState::kUnknown}}};
  // Version 8: the wire carries a typed failure as its LinkError table
  // (OD-516 (3.2)); the physical branch bytes are unchanged.
  const std::string golden(
      "\x4d\x46\x4e\x53\x52\x43\x38\x00\x11\x00\x00\x00\x08\x62\x75\x6e"
      "\x64\x6c\x65\x2d\x30\x00\x00\x00\x07\x67\x72\x61\x70\x68\x2d\x30"
      "\x00\x00\x00\x47\x73\x68\x61\x32\x35\x36\x3a\x31\x31\x31\x31\x31"
      "\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31"
      "\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31"
      "\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31"
      "\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x00\x00\x00\x00\x00"
      "\x00\x00\x03\x00\x00\x00\x47\x73\x68\x61\x32\x35\x36\x3a\x31\x31"
      "\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31"
      "\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31"
      "\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31"
      "\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x00\x00"
      "\x00\x00\x00\x00\x00\x05\x00\x00\x00\x47\x73\x68\x61\x32\x35\x36"
      "\x3a\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31"
      "\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31"
      "\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31"
      "\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31\x31"
      "\x31\x00\x00\x00\x0e\x72\x75\x6e\x74\x69\x6d\x65\x2e\x6b\x65\x72"
      "\x6e\x65\x6c\x00\x00\x00\x0f\x72\x75\x6e\x74\x69\x6d\x65\x2d\x65"
      "\x70\x6f\x63\x68\x2d\x31\x00\x00\x00\x01\x00\x00\x00"
      "\x0b\x63\x6f\x6d\x70\x6f\x6e\x65\x6e\x74\x2d\x31\x00\x00\x00\x0c"
      "\x65\x78\x61\x63\x74\x2d\x6c\x61\x75\x6e\x63\x68\x00\x00\x00\x69"
      "\x00\x02\x00\x00\x00",
      354U);
  EXPECT_EQ(EncodeSelectedRuntimeCompositionRpcResponse(result), golden);
  const auto decoded = std::get<ManagerComponentProcessInventoryResultDTO>(
      DecodeSelectedRuntimeCompositionRpcResponse(golden));
  EXPECT_EQ(decoded, result);
  EXPECT_EQ(decoded.process_occurrences[0].process_owner_kind,
            ManagerComponentProcessOwnerKindDTO::kControllerLaunch);
  EXPECT_FALSE(decoded.process_occurrences[0].pneumatic_none_owner);
  // Explicit default is the same old physical branch, without a new tail.
  result.process_occurrences[0].process_owner_kind =
      ManagerComponentProcessOwnerKindDTO::kControllerLaunch;
  EXPECT_EQ(EncodeSelectedRuntimeCompositionRpcResponse(result), golden);
  result.process_occurrences[0].leader_pid = 0;
  EXPECT_FALSE(result.valid());
}

TEST(SelectedRuntimeCompositionRpcInternal, NoneInventoryRoundTripsActualOwnerWithoutProcessOrDrain) {
  const ManagerComponentProcessInventoryResultDTO result{InstalledInventoryRequest(),
      {{ControllableComponentId("arm.1"), "actual-arm-launch", 101,
        ProcessPresenceState::kPresent, ControllerLaunchCleanupState::kNotRequested},
       NoneInventoryRow(),
       {ControllableComponentId("retired.1"), "retired-launch", 102,
        ProcessPresenceState::kAbsent, ControllerLaunchCleanupState::kDrained,
        ControllerLaunchGroupDrainReceipt{102, "retired.1", "retired-launch", "observed"}}}};
  ASSERT_TRUE(result.valid());
  const auto bytes = EncodeSelectedRuntimeCompositionRpcResponse(result);
  EXPECT_EQ(std::get<ManagerComponentProcessInventoryResultDTO>(
                DecodeSelectedRuntimeCompositionRpcResponse(bytes)), result);
  const auto &none = result.process_occurrences[1];
  EXPECT_TRUE(none.launch_identity.empty());
  EXPECT_EQ(none.leader_pid, 0);
  EXPECT_EQ(none.process_presence, ProcessPresenceState::kAbsent);
  EXPECT_EQ(none.cleanup_state, ControllerLaunchCleanupState::kNotRequested);
  EXPECT_FALSE(none.receipt);
  // Valid shape is observation only: foreign scope and owner identity remain
  // distinct values for the independent Manager predecessor/installed join.
  auto foreign = result;
  foreign.request.runtime_epoch = RuntimeEpoch("foreign-host");
  foreign.process_occurrences[1].installed_runtime_identity = ContentDigest(std::string(kDigestThree));
  EXPECT_NE(std::get<ManagerComponentProcessInventoryResultDTO>(DecodeSelectedRuntimeCompositionRpcResponse(
      EncodeSelectedRuntimeCompositionRpcResponse(foreign))), result);
}

TEST(SelectedRuntimeCompositionRpcInternal, NoneRowsRejectPhysicalFactsForeignKindsAndIncompleteProof) {
  const auto original = NoneInventoryRow();
  ASSERT_TRUE(original.valid());
  for (int mutation = 0; mutation < 16; ++mutation) {
    auto row = original;
    switch (mutation) {
      case 0: row.process_owner_kind = static_cast<ManagerComponentProcessOwnerKindDTO>(255); break;
      case 1: row.process_owner_kind = ManagerComponentProcessOwnerKindDTO::kControllerLaunch; break;
      case 2: row.launch_identity = "fake-launch"; break;
      case 3: row.leader_pid = 123; break;
      case 4: row.process_presence = ProcessPresenceState::kPresent; break;
      case 5: row.process_presence = ProcessPresenceState::kUnknown; break;
      case 6: row.cleanup_state = ControllerLaunchCleanupState::kDrained; break;
      case 7: row.cleanup_state = ControllerLaunchCleanupState::kPending; break;
      case 8: row.receipt = ControllerLaunchGroupDrainReceipt{123, "gripper.1", "fake", "now"}; break;
      case 9: row.installed_runtime_identity.reset(); break;
      case 10: row.installed_runtime_identity = ContentDigest("not-a-digest"); break;
      case 11: row.pneumatic_none_owner.reset(); break;
      case 12: row.pneumatic_none_owner->command_target_id = CommandTargetId(""); break;
      case 13: row.pneumatic_none_owner->control_binding_id = ControlBindingId(""); break;
      case 14: row.pneumatic_none_owner->control_binding_revision = ControlBindingRevision(std::string(kMaxLifecycleIdentityBytes + 1, 'x')); break;
      case 15: row.pneumatic_none_owner->command_target_id = CommandTargetId(std::string("target\0foreign", 14)); break;
    }
    EXPECT_FALSE(row.valid()) << mutation;
    EXPECT_THROW((void)EncodeSelectedRuntimeCompositionRpcResponse(
        ManagerComponentProcessInventoryResultDTO{InstalledInventoryRequest(), {row}}),
        std::invalid_argument) << mutation;
  }
  auto duplicate = ManagerComponentProcessInventoryResultDTO{InstalledInventoryRequest(), {original, original}};
  EXPECT_FALSE(duplicate.valid());
  EXPECT_THROW((void)EncodeSelectedRuntimeCompositionRpcResponse(duplicate), std::invalid_argument);
  auto physical = original;
  physical.process_owner_kind = ManagerComponentProcessOwnerKindDTO::kControllerLaunch;
  physical.launch_identity = "actual-launch";
  physical.leader_pid = 42;
  physical.process_presence = ProcessPresenceState::kPresent;
  EXPECT_FALSE(physical.valid()); // None proof cannot accompany physical mode.
  physical.pneumatic_none_owner.reset();
  EXPECT_TRUE(physical.valid());
}

TEST(SelectedRuntimeCompositionRpcInternal, NoneOwnerTailsAreClosedIndexedAndResultDirectionOnly) {
  constexpr std::string_view installed_magic = "MFNSRC4-INSTALLED-PNEUMATIC-NONE-V1";
  const ManagerComponentProcessInventoryResultDTO result{InstalledInventoryRequest(),
      {NoneInventoryRow("gripper.1"), NoneInventoryRow("gripper.2")}};
  const auto bytes = EncodeSelectedRuntimeCompositionRpcResponse(result);
  const auto magic_at = bytes.find(installed_magic);
  ASSERT_NE(magic_at, std::string::npos);
  const auto tail_at = magic_at - 5U;
  const auto count_at = magic_at + installed_magic.size();
  const auto first_index = count_at + 4U;
  const auto kind_at = first_index + 4U;
  const auto proof = *result.process_occurrences[0].pneumatic_none_owner;
  const auto second_index = kind_at + 1U + 12U + proof.command_target_id.value().size() +
      proof.control_binding_id.value().size() + proof.control_binding_revision.value().size();
  const auto set_u32 = [](std::string &data, const std::size_t at, std::uint32_t value) {
    for (int i = 3; i >= 0; --i) { data[at + i] = static_cast<char>(value & 255U); value >>= 8U; }
  };
  const auto rejects = [](const std::string &data) {
    EXPECT_THROW((void)DecodeSelectedRuntimeCompositionRpcResponse(data), std::invalid_argument);
  };
  for (auto cut = tail_at; cut < bytes.size(); ++cut) rejects(bytes.substr(0U, cut));
  auto bad = bytes;
  bad[kind_at] = static_cast<char>(255); rejects(bad);
  bad[kind_at] = 0; rejects(bad); // A redundant physical tail is not canonical.
  bad = bytes; set_u32(bad, count_at, 0); rejects(bad);
  bad = bytes; set_u32(bad, count_at, kMaximumComponentProcessInventoryEntries + 1U); rejects(bad);
  bad = bytes; set_u32(bad, first_index, 2); rejects(bad);
  bad = bytes; set_u32(bad, second_index, 0); rejects(bad);
  bad = bytes; set_u32(bad, first_index, 1); set_u32(bad, second_index, 0); rejects(bad);
  bad = bytes; bad[tail_at] = 5; rejects(bad);
  bad = bytes; bad[magic_at] = 'X'; rejects(bad);
  bad = bytes; bad[bad.find("gripper.target")] = '\0'; rejects(bad);
  rejects(bytes + bytes.substr(tail_at));
  const auto request = EncodeSelectedRuntimeCompositionRpcRequest(result.request);
  EXPECT_THROW((void)DecodeSelectedRuntimeCompositionRpcRequestVariant(request + bytes.substr(tail_at)), std::invalid_argument);
}

TEST(SelectedRuntimeCompositionRpcInternal, NoneOwnerProofAndPacketBoundsRemainStrict) {
  auto proof = NoneProcessOwnerProof();
  proof.command_target_id = CommandTargetId(std::string(kMaxLifecycleIdentityBytes, 't'));
  proof.control_binding_id = ControlBindingId(std::string(kMaxLifecycleIdentityBytes, 'b'));
  proof.control_binding_revision = ControlBindingRevision(std::string(kMaxLifecycleIdentityBytes, 'r'));
  EXPECT_TRUE(proof.valid());
  proof.control_binding_id = ControlBindingId(std::string(kMaxLifecycleIdentityBytes + 1U, 'b'));
  EXPECT_FALSE(proof.valid());
  auto row = NoneInventoryRow();
  row.controllable_component_id = ControllableComponentId(std::string(kMaxLifecycleIdentityBytes + 1U, 'c'));
  EXPECT_FALSE(row.valid());
  ManagerComponentProcessInventoryResultDTO inventory{InstalledInventoryRequest(), {NoneInventoryRow()}};
  inventory.process_occurrences.resize(kMaximumComponentProcessInventoryEntries + 1U, NoneInventoryRow());
  EXPECT_FALSE(inventory.valid());
  EXPECT_THROW((void)EncodeSelectedRuntimeCompositionRpcResponse(inventory), std::invalid_argument);
  inventory.process_occurrences.clear();
  for (std::size_t index = 0; index < kMaximumComponentProcessInventoryEntries; ++index) {
    inventory.process_occurrences.push_back(NoneInventoryRow("component-" + std::to_string(10000U + index)));
  }
  ASSERT_TRUE(inventory.valid());
  EXPECT_THROW((void)EncodeSelectedRuntimeCompositionRpcResponse(inventory), std::invalid_argument);
  std::string oversized(kMaximumSelectedRuntimeCompositionRpcPacketBytes + 1U, 'x');
  EXPECT_THROW((void)DecodeSelectedRuntimeCompositionRpcResponse(oversized), std::invalid_argument);
}

TEST(SelectedRuntimeCompositionRpcInternal,
     InstalledLifecycleFactsRoundTripAndRejectAmbiguity) {
  ManagerComponentProcessInventoryResultDTO result{
      InstalledInventoryRequest(),
      {},
      std::nullopt,
      {{ControllableComponentId("component-1"),
        ComponentLifecycleGeneration(3U),
        ComponentLifecycleStateDTO::kActive}}};
  result.request.include_component_lifecycles = true;
  ASSERT_TRUE(result.valid());
  EXPECT_EQ(
      std::get<ManagerComponentProcessInventoryRequestDTO>(
          DecodeSelectedRuntimeCompositionRpcRequestVariant(
              EncodeSelectedRuntimeCompositionRpcRequest(result.request))),
      result.request);
  EXPECT_EQ(std::get<ManagerComponentProcessInventoryResultDTO>(
                DecodeSelectedRuntimeCompositionRpcResponse(
                    EncodeSelectedRuntimeCompositionRpcResponse(result))),
            result);
  auto invalid = result;
  invalid.component_lifecycles.push_back(invalid.component_lifecycles.front());
  EXPECT_FALSE(invalid.valid());
  invalid = result;
  invalid.component_lifecycles.front().state =
      static_cast<ComponentLifecycleStateDTO>(255U);
  EXPECT_FALSE(invalid.valid());
  EXPECT_THROW(EncodeSelectedRuntimeCompositionRpcResponse(invalid),
               std::invalid_argument);
  result.component_lifecycles.clear();
  result.request.include_component_lifecycles = false;
  const auto old_bytes = EncodeSelectedRuntimeCompositionRpcResponse(result);
  EXPECT_EQ(EncodeSelectedRuntimeCompositionRpcResponse(
                std::get<ManagerComponentProcessInventoryResultDTO>(
                    DecodeSelectedRuntimeCompositionRpcResponse(old_bytes))),
            old_bytes);
}

TEST(SelectedRuntimeCompositionRpcInternal,
     TypedFailureCarriesItsExternalTextByteForByte) {
  auto failure_error = core::MakeError("scenario_composition_refused");
  failure_error.producer = "component_manager";
  auto cause = core::MakeError("execution_host_candidate_inconsistent");
  cause.producer = "component_manager";
  core::SetCause(failure_error, std::move(cause));
  // A controller's text is not NFC: the blob carries the exact bytes together
  // with its cut flag, and the error its reference (C19, OD-547 (1)).
  // Set directly: SetExternalText would NFC-normalize it at entry (OD-552);
  // the wire itself keeps whatever bytes it is given.
  failure_error.external_text = std::make_unique<core::ExternalText>();
  failure_error.external_text->text = "e\xCC\x81";
  ASSERT_NE(failure_error.external_text, nullptr);
  failure_error.external_text->cut = true;
  {
    manyforge::core::ErrorReference reference;
    reference.writer_epoch = 0x30ULL;
    reference.sequence = 3U;
    manyforge::core::SetReference(failure_error, reference);
  }
  const auto encoded = EncodeSelectedRuntimeCompositionRpcResponse(
      SelectedRuntimeCompositionRpcFailure{failure_error});
  const auto decoded = DecodeSelectedRuntimeCompositionRpcResponse(encoded);
  const auto *failure =
      std::get_if<SelectedRuntimeCompositionRpcFailure>(&decoded);
  ASSERT_NE(failure, nullptr);
  ASSERT_NE(failure->error.external_text, nullptr);
  EXPECT_EQ(failure->error.external_text->text, "e\xCC\x81");
  EXPECT_TRUE(failure->error.external_text->cut);
  ASSERT_NE(failure->error.reference, nullptr);
  EXPECT_EQ(failure->error.reference->sequence, 3U);
  EXPECT_EQ(failure->error, failure_error);
}

} // namespace
} // namespace manyforge::component_manager::detail
