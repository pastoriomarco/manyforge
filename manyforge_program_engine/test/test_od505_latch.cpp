// OD-505 (72): the latches' capacities and the one error shape of results.
//
// - (72) A, C16, amended by OD-510 (6): the host sends its RuntimeCapacities
//   in its `cell` fact, once per Apply (CellValue.capacities, shared.fbs
//   HostRuntimeCapacities); the factory reserves each branch's refusal and
//   publication-result latches from them at run open. Cause: the bounds needed the Deployment's
//   io_signals and participant resources, which no run-open message carried
//   (latch_bounds were 0, so latching a refusal allocated on the judge path).
// - (72) C, C19: StopResult, ResetResult and SimulationResult carry the
//   bounded LinkError; ErrorBody (an unbounded dynamic map) is deleted.
//
// The global operator new is replaced in this binary and counted on the
// test's thread (as test_run_allocations.cpp).

#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/shared_generated.h>

#include "owner_rig_support.hpp"
#include "real_producer_fixtures.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <new>

namespace {

std::atomic<std::size_t> g_allocations{0U};
thread_local bool g_counting = false;

}  // namespace

// Out of line as well: inlined, GCC pairs this `new` with the caller's sized
// delete (-Wmismatched-new-delete).
[[gnu::noinline]] void *operator new(const std::size_t size) {
  if (g_counting)
    g_allocations.fetch_add(1U, std::memory_order_relaxed);
  if (void *block = std::malloc(size == 0U ? 1U : size))
    return block;
  throw std::bad_alloc();
}
void *operator new[](const std::size_t size) { return operator new(size); }
[[gnu::noinline]] void operator delete(void *block) noexcept { std::free(block); }
[[gnu::noinline]] void operator delete[](void *block) noexcept { std::free(block); }
[[gnu::noinline]] void operator delete(void *block, std::size_t) noexcept { std::free(block); }
[[gnu::noinline]] void operator delete[](void *block, std::size_t) noexcept { std::free(block); }
// The nothrow forms too: the library takes its temporary buffers with them, and a
// block must be freed by the allocator that gave it.
[[gnu::noinline]] void *operator new(const std::size_t size, const std::nothrow_t &) noexcept {
  try {
    return operator new(size);
  } catch (const std::bad_alloc &) {
    return nullptr;
  }
}
[[gnu::noinline]] void *operator new[](const std::size_t size, const std::nothrow_t &tag) noexcept {
  return operator new(size, tag);
}
[[gnu::noinline]] void operator delete(void *block, const std::nothrow_t &) noexcept { operator delete(block); }
[[gnu::noinline]] void operator delete[](void *block, const std::nothrow_t &) noexcept { operator delete(block); }

namespace manyforge::program_engine::test {
namespace {

namespace cat = link::catalog;

class Counting {
 public:
  Counting() : start_(g_allocations.load()) { g_counting = true; }
  ~Counting() { g_counting = false; }
  [[nodiscard]] std::size_t made() const { return g_allocations.load() - start_; }

 private:
  std::size_t start_;
};

// (72) C: every result's error is the bounded ExecutionError.
static_assert(!cat::kStopResultMaxWireBytesUnbounded);
static_assert(!cat::kResetResultMaxWireBytesUnbounded);
static_assert(!cat::kSimulationResultMaxWireBytesUnbounded);
// (72) A: the publication reply a node latches is bounded.
static_assert(!cat::kPublishProgramBbkeysReplyMaxWireBytesUnbounded);
// §8.4: the planning job result a pick node latches is bounded (shared.fbs
// PickPlacePlanningResult reports, stages and identities).
static_assert(!cat::kPlanningJobResultMaxWireBytesUnbounded);
// §8.4: the targets reply the run start reads is bounded (shared.fbs
// TargetCommand: typed descriptors and Stop response).
static_assert(!cat::kTargetsReplyMaxWireBytesUnbounded);

TEST(OD505Item72, TheHostsCapacitiesAreReadIntoTheRunsCapacities) {
  flatbuffers::FlatBufferBuilder fbb;
  link::HostRuntimeCapacitiesBuilder host(fbb);
  host.add_components(3U);
  host.add_participants(3U);
  host.add_participant_resources(7U);
  host.add_io_signals(16U);
  host.add_rules(4U);
  host.add_target_joints(7U);
  host.add_target_tcps(2U);
  host.add_tcp_contact_bodies(3U);
  host.add_target_providers(2U);
  host.add_gripper_frames(5U);
  host.add_gripper_followers(4U);
  host.add_gripper_presets(6U);
  host.add_preset_coordinates(5U);
  host.add_gripper_description_bytes(300U);
  fbb.Finish(host.Finish());
  const auto *read = flatbuffers::GetRoot<link::HostRuntimeCapacities>(fbb.GetBufferPointer());
  cat::RuntimeCapacities capacities{};
  capacities.stored_keys = 5U;  // the run image's: left as it is
  cat::FillHostRuntimeCapacities(capacities, *read);
  EXPECT_EQ(capacities.components, 3U);
  EXPECT_EQ(capacities.participants, 3U);
  EXPECT_EQ(capacities.participant_resources, 7U);
  EXPECT_EQ(capacities.io_signals, 16U);
  EXPECT_EQ(capacities.rules, 4U);
  EXPECT_EQ(capacities.target_joints, 7U);
  EXPECT_EQ(capacities.target_tcps, 2U);
  EXPECT_EQ(capacities.tcp_contact_bodies, 3U);
  EXPECT_EQ(capacities.target_providers, 2U);
  EXPECT_EQ(capacities.gripper_frames, 5U);
  EXPECT_EQ(capacities.gripper_followers, 4U);
  EXPECT_EQ(capacities.gripper_presets, 6U);
  EXPECT_EQ(capacities.preset_coordinates, 5U);
  EXPECT_EQ(capacities.gripper_description_bytes, 300U);
  EXPECT_EQ(capacities.stored_keys, 5U);
}

[[nodiscard]] CanonicalValue::Object MoveParameters() {
  return {{"target", Target()},
          {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
          {"goal", Pose()},
          {"velocity_scale", Num(1.0)},
          {"acceleration_scale", Num(1.0)},
          {"joint_position_tol_rad", Num(0.05)},
          {"translation_tol_m", Num(0.005)},
          {"rotation_tol_rad", Num(0.05)},
          {"planning_timeout_s", Num(2.0)},
          {"execution_timeout_s", Num(10.0)},
          {"cache_mode", Text("default")},
          {"automatic_retries", Num(0.0)},
          {"automatic_retry_delay_s", Num(1.0)},
          {"preempted_result", Text("failure")}};
}

// (72) A: the refusal latch is reserved at run open from the run's
// capacities, so judging a refusal allocates nothing (C2). Before: reserved
// 0 bytes, the first refusal's copy allocated on the judge path.
TEST(OD505Item72, JudgingARefusalAllocatesNothingOnceTheCapacitiesReservedItsLatch) {
  Rig rig({Key(NodeOutcomeKey("n1"), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)))});
  rig.services.capacities.components = 2U;
  rig.services.capacities.participants = 2U;
  rig.services.capacities.participant_resources = 6U;
  rig.services.capacities.io_signals = 8U;
  auto action = rig.Make("motion.move_to_pose", MoveParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const HeldEvent refusal_frame = RefusalOf(context.LastRef(), "planning_failed");
  RunEvent refusal = refusal_frame.event();
  std::size_t made = 0U;
  {
    const Counting counting;
    EXPECT_TRUE(action->JudgeOwned(context, std::move(refusal)));
    made = counting.made();
  }
  EXPECT_EQ(made, 0U);
  const LeafStep failed = action->Act(context);
  ASSERT_TRUE(failed.failed());
  // An admission refusal is the runner's owner_request_failed, read from the
  // latched refusal (the host's code is not a member).
  EXPECT_EQ(failed.failure()->code(), "owner_request_failed");
}

// (72) C: a Reset's failed end carries the Kernel's typed LinkError,
// read into the node's failure with its details.
TEST(OD505Item72, AResetsTypedLinkErrorIsTheNodesFailure) {
  Rig rig;
  auto action = rig.Make("kernel.reset_operation", {{"target", Target("ur5_robot", "arm")}});
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const LeafStep failed =
      JudgeAct(*action, context,
               ResultOf(context, context.LastRef(),
                        {{"outcome", Text("failed")},
                         {"error", Obj({{"code", Text("operation_reset_failed")},
                                        {"details", Obj({})},
                                        {"producer", Text("kernel")}})}}));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "operation_reset_failed");
  EXPECT_EQ(failed.failure()->producer(), "kernel");
}


// ===========================================================================
// OD-510 (2): a row past the run's declared capacities is a peer link-rule
// breach, refused at admission (EventLoop::Admit).
// ===========================================================================

/// `n` bytes of identity text.
[[nodiscard]] CanonicalValue Long(const std::size_t n, const char c = 'i') { return Text(std::string(n, c)); }
/// A 64-bit integer as decimal text at its capacity (20 bytes).
[[nodiscard]] CanonicalValue Decimal() { return Text("18446744073709551615"); }

[[nodiscard]] CanonicalValue Registration() {
  return Obj({{"catalog_generation", Decimal()},
              {"policy_id", Long(128)},
              {"registration_id", Decimal()},
              {"scope", Obj({{"command_target_id", Long(128)},
                             {"controllable_component_id", Long(128)},
                             {"controller_goal_id", Obj({{"generation", Int(1)}, {"operation_id", Int(1)}, {"ordinal", Int(1)}})},
                             {"kind", Text("operation")},
                             {"motion_interrupt_scope_id", Long(128)},
                             {"operation_id", Int(1)},
                             {"operation_revision", Int(2)},
                             {"participant_id", Obj({{"operation_id", Int(1)}, {"ordinal", Int(1)}})},
                             {"preparation_id", Decimal()},
                             {"prepared_contract_digest", Long(128)}})}});
}

[[nodiscard]] CanonicalValue Cursor() {
  return Obj({{"catalog_generation", Decimal()}, {"source_id", Long(128)}, {"record_sequence", Decimal()}});
}

[[nodiscard]] CanonicalValue Error(const std::string &code) {
  // The external text at its capacity stands for the bytes the former
  // message took.
  return Obj({{"code", Text(code)},
              {"details", Obj({})},
              {"producer", Long(128)},
              {"external_text", Obj({{"text", Long(1024, 't')}, {"cut", CanonicalValue(true)}})}});
}

/// A rule row's error (ErrorCodeReason) at its capacities: the code at the
/// identity bound. A code the error catalog does not list carries no reason
/// (the generated Copy refuses a reason its code does not allow,
/// ErrorReasonAllowed; the reason is a typed enum: its width does not vary).
[[nodiscard]] CanonicalValue CodeReason(const std::string &code) {
  return Obj({{"code", Text(code)}});
}

/// A rule row with every member the digest keeps at its capacity, and the
/// members it drops present (`sources` losses, cursors); `error` its error.
[[nodiscard]] CanonicalValue WidestRuleRow(const std::size_t sources,
                                           CanonicalValue error = CodeReason(std::string(128, 'c'))) {
  CanonicalValue::Array losses;
  CanonicalValue::Array cursors;
  for (std::size_t n = 0U; n < sources; ++n) {
    losses.push_back(Obj({{"cursor", Cursor()},
                          {"evaluated_at_ns", Decimal()},
                          {"kind", Text("stale")},
                          {"registration", Registration()},
                          {"source_epoch", Long(128)},
                          {"source_id", Long(128)}}));
    cursors.push_back(Cursor());
  }
  return Obj({{"arbitration_disposition", Text("suppressed_by_active_mask")},
              {"error", std::move(error)},
              {"evidence",
               Obj({{"evaluation_error", CodeReason(std::string(128, 'e'))},
                    {"source_losses", Arr(std::move(losses))},
                    {"state", Text("retired")},
                    {"trip", Obj({{"evaluated_at_ns", Decimal()},
                                  {"matched_samples", Arr({})},
                                  {"registration", Registration()},
                                  {"source_cursors", Arr(std::move(cursors))},
                                  {"triggering_acquisition", Obj({{"source_id", Long(128)},
                                                                  {"source_epoch", Long(128)},
                                                                  {"source_sequence", Decimal()},
                                                                  {"source_cursor", Cursor()}})}})}})},
              {"registration", Registration()},
              {"stop_event_id", Int(7)},
              {"stop_result", Text("stopped_escalated")},
              {"terminal_cause", Text("signal_trip")}});
}

/// F4 of operation 1 (the host's row, its producer's fixture): `participants`
/// arm participants, each carrying `rows`.
[[nodiscard]] CanonicalValue::Object F4With(CanonicalValue::Array rows, const std::size_t participants = 1U) {
  CanonicalValue::Object participant{
      {"capability_id", Text("execution.trajectory.execute")},
      {"capability_provider_binding_id", CanonicalValue()},
      {"capability_provider_binding_revision", CanonicalValue()},
      {"command_target_id", Text("tcp")},
      {"controllable_component_id", Text("arm")},
      {"control_binding_id", Text("arm_binding")},
      {"control_binding_revision", Text("1")},
      {"control_domain_id", Text("arm_domain")},
      {"control_domain_revision", Text("1")},
      {"command_id", Obj({{"generation", Int(1)}, {"operation_id", Int(1)}, {"ordinal", Int(1)}})},
      {"participant_id", Obj({{"operation_id", Int(1)}, {"ordinal", Int(1)}})},
      {"payload_kind", Text("motion")},
      {"resources", Arr({Text("arm"), Text("tool")})},
      {"state", Text("stopped")},
      {"progress", Num(0.5)},
      {"terminal_error", Error("motion_stopped")}};
  if (!rows.empty())
    participant.emplace_back("io_rule_outcomes", Arr(std::move(rows)));
  return test_fixtures::L1FixtureValue(
      "operation_assessment_pending",
      {{"operation_id", Int(1)},
       {"resident", Flag(true)},
       {"operation", Obj({{"operation_id", Int(1)},
                          {"operation_revision", Int(2)},
                          {"participants", Arr(CanonicalValue::Array(participants, Obj(participant)))},
                          {"program_binding_id", Text("binding-1")},
                          {"program_run_id", Int(3)},
                          {"state", Text("stopped")},
                          {"stop_event_id", Int(7)}})},
       {"recovery_assessment", CanonicalValue()},
       {"recovery_participants", Arr({})}});
}

[[nodiscard]] const CanonicalValue *AttemptOf(const std::vector<CanonicalValue> &attempts, const std::string &node) {
  for (const auto &attempt : attempts)
    if (const auto *id = attempt.find_object_member("node_instance_id"); id != nullptr && *id == Text(node))
      return &attempt;
  return nullptr;
}

// OD-510 (2): an F4 row past the run's declared capacities (32 wide
// participants, none declared: past the bytes their generated maximum gives;
// the copy's bound is bytes, so a count past them that fits is kept whole) breaks the link's rule at its admission, before anything
// copies it; the link port then sends one typed error frame and closes the
// link (engine_link_port.cpp Violation, kViolation), and the motion waiting
// for its result settles `unknown` with the link's code (OD-405) through the
// existing LinkClosed path, the error frame its cause (C18). A row within
// them is admitted, copied once.
TEST(OD510Admission, AnF4RowPastTheRunsCapacitiesClosesTheLinkAndTheMotionIsUnknown) {
  OwnerRigOptions options;
  options.history = true;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  // The run's declared capacities: none of each (the copy bound is the
  // generated maximum's bytes at them).
  rig.owner->ReserveRows(RigCapacities(0U));
  const std::uint64_t submit = rig.Submit("arm_move");
  ASSERT_NE(submit, 0U);
  rig.Accept(submit);
  const RequestRef ref{LinkId::kExecutionHost, submit};
  const HeldEvent within = FactOf(ref, "operation_assessment", Completed("OperationAssessmentValue", F4With({}, 0U)));
  std::size_t made = 0U;
  {
    const Counting counting;
    EXPECT_EQ(rig.engine.loop.Admit(within.frame()), std::nullopt);
    made = counting.made();
  }
  EXPECT_EQ(made, 0U);  // copied into storage reserved at run open (C2)
  const HeldEvent past = FactOf(ref, "operation_assessment", Completed("OperationAssessmentValue", F4With({WidestRuleRow(1U)}, 32U)));
  const auto broken = rig.engine.loop.Admit(past.frame());
  ASSERT_TRUE(broken.has_value());
  EXPECT_EQ(*broken, (LinkBreach{"fact.operation_assessment", link::ProblemKind::too_large}));
  // EngineLinkPort::Violation with the broken rule.
  const auto error =
      el::CodeError("execution_command_response_invalid", link::ErrorReason::link_rule_broken, "program_runner");
  rig.engine.loop.LinkClosed(LinkId::kExecutionHost,
                             el::LinkClosed{"execution_owner_connection_lost", el::CloseCause::kViolation,
                                            el::EncodeErrorFrame(el::Link::kL1, error).value_or(std::string())});
  rig.engine.Settle();
  const CanonicalValue *attempt = AttemptOf(rig.records.attempts, "arm_move");
  ASSERT_NE(attempt, nullptr);
  EXPECT_EQ(*attempt->find_object_member("outcome"), Text("failed"));
  const CanonicalValue *cause = attempt->find_object_member("error");
  ASSERT_NE(cause, nullptr);
  ASSERT_TRUE(cause->is_object());
  EXPECT_EQ(*cause->find_object_member("code"), Text("owner_request_failed"));
  // OD-517 E-5: one reason, `link_lost`; the outcome is unknown.
  EXPECT_EQ(*cause->find_object_member("reason"), Text("link_lost"));
  const CanonicalValue *details = cause->find_object_member("details");
  ASSERT_NE(details, nullptr);
  EXPECT_EQ(*details->find_object_member("outcome"), Text("unknown"));
  // C18, E-1: the link's error frame is the cause, typed.
  const CanonicalValue *link_error = cause->find_object_member("cause");
  ASSERT_NE(link_error, nullptr);
  EXPECT_EQ(*link_error->find_object_member("code"), Text("execution_command_response_invalid"));
  EXPECT_EQ(*link_error->find_object_member("reason"), Text("link_rule_broken"));
  EXPECT_EQ(*link_error->find_object_member("producer"), Text("program_runner"));
}

/// F4 of operation `operation`, executing: its one participant carrying
/// `rows` (completed to the strict shape by the caller).
[[nodiscard]] CanonicalValue::Object ExecutingF4(const std::int64_t operation, CanonicalValue::Array rows) {
  CanonicalValue::Object participant{{"command_target_id", Text("tcp")},
                                     {"controllable_component_id", Text("arm")},
                                     {"participant_id", Obj({{"operation_id", Int(operation)}, {"ordinal", Int(1)}})},
                                     {"resources", Arr({Text("arm")})},
                                     {"state", Text("executing")}};
  if (!rows.empty())
    participant.emplace_back("io_rule_outcomes", Arr(std::move(rows)));
  return {{"operation_id", Int(operation)},
          {"resident", Flag(true)},
          {"operation", Obj({{"operation_id", Int(operation)},
                             {"operation_revision", Int(1)},
                             {"participants", Arr({Obj(std::move(participant))})},
                             {"program_binding_id", Text("binding-1")},
                             {"program_run_id", Int(7)},
                             {"state", Text("executing")}})},
          {"recovery_assessment", CanonicalValue()},
          {"recovery_participants", Arr({})}};
}

/// The source losses of a kept F4 row's one rule row (0: none).
[[nodiscard]] std::size_t SourceLosses(const link::OperationAssessmentValue *row) {
  if (row == nullptr || row->operation()->participants()->size() != 1U)
    return 0U;
  const auto *rules = row->operation()->participants()->Get(0)->io_rule_outcomes();
  return rules == nullptr || rules->size() != 1U ? 0U : rules->Get(0)->evidence()->source_losses()->size();
}

// OD-511, OD-510 (2): each node's rows are reserved at its own bound
// (RunOwner::RowBoundOf), and a node's frame is copied at its admission into
// the admission set reserved as its rows, then swapped in (KeepRow): the set
// keeps its reservation. `arm_move` has no interrupt rule; `tool_move` reads
// 64 signals, so its F4 rows may carry 64 source losses and cursors, far past
// `arm_move`'s bound. Rows of the two alternate, small, large, small, large,
// through admission and delivery; each is kept whole. Before: one admission
// copy, swapped whole into the node's record, became the small node's
// storage after its row, and the next legal large row broke the link's rule.
TEST(OD511AdmissionRows, RowsOfNodesWithDifferentBoundsAlternateThroughAdmissionAndDelivery) {
  constexpr std::size_t kSignals = 64U;
  OwnerRigOptions options;
  options.tool_rule_signals = kSignals;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  const std::uint64_t arm = rig.Submit("arm_move");
  const std::uint64_t tool = rig.Submit("tool_move");
  ASSERT_NE(arm, 0U);
  ASSERT_NE(tool, 0U);
  rig.Accept(arm);
  rig.Accept(tool);
  const RequestRef arm_ref{LinkId::kExecutionHost, arm};
  const RequestRef tool_ref{LinkId::kExecutionHost, tool};
  for (int round = 0; round < 2; ++round) {
    SCOPED_TRACE(round);
    Deliver(rig.engine.loop,
            FactOf(arm_ref, "operation_assessment", Completed("OperationAssessmentValue", ExecutingF4(11, {}))));
    const RequestRows *arm_rows = rig.owner->RequestRowsOf("arm_move");
    ASSERT_NE(arm_rows, nullptr);
    ASSERT_NE(arm_rows->assessment.get(), nullptr);
    EXPECT_EQ(SourceLosses(arm_rows->assessment.get()), 0U);
    Deliver(rig.engine.loop,
            FactOf(tool_ref, "operation_assessment",
                   Completed("OperationAssessmentValue", ExecutingF4(12, {WidestRuleRow(kSignals)}))));
    const RequestRows *tool_rows = rig.owner->RequestRowsOf("tool_move");
    ASSERT_NE(tool_rows, nullptr);
    EXPECT_EQ(SourceLosses(tool_rows->assessment.get()), kSignals);
  }
  // The same large row is past `arm_move`'s own bound: refused at admission.
  const HeldEvent past = FactOf(arm_ref, "operation_assessment",
                                Completed("OperationAssessmentValue", ExecutingF4(11, {WidestRuleRow(kSignals)})));
  const auto broken = rig.engine.loop.Admit(past.frame());
  ASSERT_TRUE(broken.has_value());
  EXPECT_EQ(*broken, (LinkBreach{"fact.operation_assessment", link::ProblemKind::too_large}));
}

// OD-511 (SX-3472): a node's admission set is fixed at run open and kept
// across its attempts: each entry (RunOwner::OnLeafEntered) renews the node's
// record but not its set. Retry(2) over Sequence[arm_move, tool_move], two
// distinct bounds (`tool_move` reads 64 signals): pass 1's `tool_move` is
// refused, the Retry enters both again, and in pass 2 each node's F4 is
// admitted and kept at its own bound. Before d9fe82c every entered node's
// set was 0 (`arm_move`'s, the first reserved): `tool_move`'s large row broke
// the link's rule.
TEST(OD511AdmissionRows, ANodesAdmissionSetSurvivesItsEntryAndARetry) {
  constexpr std::size_t kSignals = 64U;
  OwnerRigOptions options;
  options.tree = OwnerRigOptions::Tree::kRetrySequence;  // root: Retry 2 {pass: Sequence {arm, tool}}
  options.tool_rule_signals = kSignals;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("succeeded")}});
  rig.Refuse(rig.Submit("tool_move"), "planning_no_feasible_plan");  // pass 1 fails: retried
  ASSERT_EQ(rig.Submits("arm_move"), 2U);
  const std::uint64_t arm = rig.Submit("arm_move");
  rig.Accept(arm);
  Deliver(rig.engine.loop, FactOf(RequestRef{LinkId::kExecutionHost, arm}, "operation_assessment",
                                  Completed("OperationAssessmentValue", ExecutingF4(21, {}))));
  const RequestRows *arm_rows = rig.owner->RequestRowsOf("arm_move");
  ASSERT_NE(arm_rows, nullptr);
  ASSERT_NE(arm_rows->assessment.get(), nullptr);
  EXPECT_EQ(SourceLosses(arm_rows->assessment.get()), 0U);
  rig.Result(arm, {{"outcome", Text("succeeded")}});
  ASSERT_EQ(rig.Submits("tool_move"), 2U);
  const std::uint64_t tool = rig.Submit("tool_move");
  rig.Accept(tool);
  Deliver(rig.engine.loop, FactOf(RequestRef{LinkId::kExecutionHost, tool}, "operation_assessment",
                                  Completed("OperationAssessmentValue", ExecutingF4(22, {WidestRuleRow(kSignals)}))));
  const RequestRows *tool_rows = rig.owner->RequestRowsOf("tool_move");
  ASSERT_NE(tool_rows, nullptr);
  EXPECT_EQ(SourceLosses(tool_rows->assessment.get()), kSignals);
}

// OD-510 (2), C19: an admission copy's refusal is the link rule it breaks,
// typed by the copy's own cause. A rule row whose error carries a reason its
// code does not allow (the catalog's error shape, ErrorReasonAllowed) is a
// mismatch, not too_large, though it is far within its node's bound; the same
// row with a code that allows the reason is admitted; a row past its node's
// bound stays too_large.
TEST(OD510Admission, ACopyRefusedForItsErrorShapeIsAMismatchNotTooLarge) {
  constexpr std::size_t kSignals = 64U;
  OwnerRigOptions options;
  options.tool_rule_signals = kSignals;
  OwnerRig rig(RecoveryPolicy::kFail, false, {}, false, options);
  const std::uint64_t arm = rig.Submit("arm_move");
  const std::uint64_t tool = rig.Submit("tool_move");
  ASSERT_NE(arm, 0U);
  ASSERT_NE(tool, 0U);
  rig.Accept(arm);
  rig.Accept(tool);
  const RequestRef tool_ref{LinkId::kExecutionHost, tool};
  const auto row = [](std::string code) {
    return WidestRuleRow(1U, Obj({{"code", Text(std::move(code))}, {"reason", Text("link_lost")}}));
  };
  // `link_lost` is no reason of an unlisted code.
  const HeldEvent refused = FactOf(
      tool_ref, "operation_assessment", Completed("OperationAssessmentValue", ExecutingF4(12, {row("rule_failed_x")})));
  const auto shape = rig.engine.loop.Admit(refused.frame());
  ASSERT_TRUE(shape.has_value());
  EXPECT_EQ(*shape, (LinkBreach{"fact.operation_assessment", link::ProblemKind::mismatch}));
  // `owner_request_failed` allows it: the same row is admitted.
  const HeldEvent allowed =
      FactOf(tool_ref, "operation_assessment",
             Completed("OperationAssessmentValue", ExecutingF4(12, {row("owner_request_failed")})));
  EXPECT_EQ(rig.engine.loop.Admit(allowed.frame()), std::nullopt);
  // Past `arm_move`'s own bound (no rule): too large.
  const HeldEvent past = FactOf(RequestRef{LinkId::kExecutionHost, arm}, "operation_assessment",
                                Completed("OperationAssessmentValue", ExecutingF4(11, {WidestRuleRow(kSignals)})));
  const auto size = rig.engine.loop.Admit(past.frame());
  ASSERT_TRUE(size.has_value());
  EXPECT_EQ(*size, (LinkBreach{"fact.operation_assessment", link::ProblemKind::too_large}));
}

}  // namespace
}  // namespace manyforge::program_engine::test
