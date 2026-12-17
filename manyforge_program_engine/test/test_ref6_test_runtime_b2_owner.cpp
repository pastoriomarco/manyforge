// S2.8 pass 6 (batch B2): reference tests of
// manyforge_program_runner/tests/test_runtime.py on Engine + RunOwner +
// ValueStore (owner_rig_support.hpp). Kept apart from the cycle rig's file:
// the two rigs' helpers collide in one translation unit.

#include "owner_rig_support.hpp"
#include "typed_values_support.hpp"

#include <memory>
#include <optional>
#include <set>
#include <string>
#include <variant>

namespace manyforge::program_engine::test {
namespace {

/// The Deployment's grasp-lost subject of `component`'s `target`, declared
/// at configuration before any run opens (EventLoop::DeclareSubjects; an
/// undeclared subject's fact is not kept, B4).
[[nodiscard]] SubjectDeclaration GraspLost(const std::string &component, const std::string &target) {
  return {link::L1Fact::system_value, link::SystemValueSubject::grasp_lost, component, target, std::nullopt};
}

/// The host's `accepted` of the rig's request `request` (its arm's value
/// completed to the schema): the operation's F4 follows it (EventLoop::Admit).
void Accept(OwnerRig &rig, const std::uint64_t request) {
  const SentRequest *sent = rig.engine.host.Find(request);
  ASSERT_NE(sent, nullptr);
  const std::string arm = sent->arm;
  Deliver(rig.engine.loop,
          AcceptedOf(RequestRef{LinkId::kExecutionHost, request}, arm,
                     completion::Completed(completion::ArmTable(LinkPrefix(LinkId::kExecutionHost) + "Accepted", arm),
                                           {})));
  rig.engine.Settle();
}

/// The result `value` of the rig's request `request`, completed to its arm's
/// schema shape, delivered and settled.
void Answer(OwnerRig &rig, const std::uint64_t request, Object value) {
  const SentRequest *sent = rig.engine.host.Find(request);
  ASSERT_NE(sent, nullptr);
  rig.Result(request, completion::Completed(
                          completion::ArmTable(LinkPrefix(LinkId::kExecutionHost) + "Result", sent->arm),
                          std::move(value)));
}

/// The F4 of an operator-stopped operation as OwnerRig::Assessment posts it
/// ("stopped", `ordinary_operator_stop`, Stop event 3, cleanup ended), the
/// operation still bound (`resident`).
void StopAssessment(OwnerRig &rig, const std::uint64_t request) {
  const auto id = IntegerValue(static_cast<std::int64_t>(request));
  PostFact(rig.engine, "operation_assessment", {{"request_id", id}},
           {{"operation", Obj({{"state", Text("stopped")},
                               {"stop_event_id", IntegerValue(3)},
                               {"operation_id", id},
                               {"operation_revision", IntegerValue(2)},
                               {"participants", Arr({Obj({{"state", Text("stopped")},
                                                         {"resources", Arr({Text("arm")})},
                                                         {"terminal_fact",
                                                          Obj({{"kind", Text("preempted_by_addressed_stop")},
                                                               {"effect", Text("effect_settled")}})}})})}})},
            {"operation_id", id},
            {"recovery_assessment", Obj({{"recovery_class", Text("ordinary_operator_stop")},
                                         {"status", Text("action_required")},
                                         {"reason_code", Text("")},
                                         {"stop_event_id", IntegerValue(3)},
                                         {"assessment_revision", IntegerValue(2)},
                                         {"control_command_epoch", IntegerValue(1)},
                                         {"execution_id", IntegerValue(9)},
                                         {"execution_state", Text("Stopped")},
                                         {"allowed_actions", Arr({Text("replan_from_stopped_state")})}})},
            {"recovery_participants", Arr({})},
            {"resident", Flag(true)}});
  rig.engine.Settle();
}

/// An operator Stop of `nodes`, settled (OwnerRig::OperatorStop with the
/// submits accepted first and the results completed).
void OperatorStop(OwnerRig &rig, const std::set<std::string> &nodes, const std::uint64_t revision) {
  for (const auto &node : nodes)
    Accept(rig, rig.Submit(node));
  rig.Scope(nodes, nodes, revision);
  for (const auto &node : nodes)
    StopAssessment(rig, rig.Submit(node));
  for (const auto &node : nodes)
    Answer(rig, rig.Submit(node), {{"outcome", Text("interrupted")}});
  rig.Scope(nodes, {}, revision);
}

/// OwnerRig::HoldRecoverableFailure with the submit accepted first, the
/// operation bound (`resident`) and the failed result completed.
void HoldRecoverableFailure(OwnerRig &rig, const std::string &node, CanonicalValue::Array allowed) {
  const std::uint64_t submit = rig.Submit(node);
  Accept(rig, submit);
  const auto id = Int(static_cast<std::int64_t>(submit));
  PostFact(rig.engine, "operation_assessment", {{"request_id", id}},
           {{"operation", Obj({{"state", Text("failed")},
                               {"stop_event_id", Int(0)},
                               {"operation_id", id},
                               {"operation_revision", Int(2)},
                               {"participants", Arr({Obj({{"state", Text("failed")},
                                                         {"resources", Arr({Text("arm")})},
                                                         {"terminal_fact", Obj({{"kind", Text("local_failure")},
                                                                                {"effect", Text("no_effect")}})}})})}})},
            {"operation_id", id},
            {"recovery_assessment", Obj({{"recovery_class", Text("none")},
                                         {"status", Text("action_required")},
                                         {"execution_state", Text("Failed")},
                                         {"eligible_close", Flag(true)},
                                         {"assessment_revision", Int(4)},
                                         {"control_command_epoch", Int(1)},
                                         {"execution_id", Int(9)},
                                         {"allowed_actions", CanonicalValue(std::move(allowed))}})},
            {"recovery_participants", Arr({})},
            {"resident", Flag(true)}});
  rig.engine.Settle();
  Answer(rig, submit, {{"outcome", Text("failed")},
                       {"terminal_error", Obj({{"code", Text("planning_failed")},
                                               {"details", Obj({})}, {"producer", Text("kernel")}})}});
  for (const auto *stop : rig.Sent("stop_program_selection"))
    if (rig.answered.insert(stop->request_id).second)
      rig.engine.Answer(stop->request_id);
  rig.engine.Settle();
}

// KEEP-AS-REFERENCE test_runtime.py::test_old_attachment_loss_during_new_run_sets_current_key
// After a first run sees a grasp_lost event on an attachment and retires, starting a
// second run leaves the new store unaffected by the retained baseline fact while a new
// grasp_lost event on that same attachment sets only the current run's key.
TEST(RuntimeB2OwnerReference, OldAttachmentLossDuringNewRunSetsCurrentKey) {
  const auto program = Program({Key("part_lost", "bool", KeyAccess::kReadWrite, CanonicalValue(false))});
  auto old_run_store = OpenStore(program, nullptr, nullptr, nullptr, {}, RunId{1});
  auto current_run_store = OpenStore(program, nullptr, nullptr, nullptr, {}, RunId{2});

  Engine engine;
  engine.Declare({GraspLost("arm", "gripper")});
  LoopOwnerRequests requests(engine.loop);
  Progress progress;
  StateSink sink;
  RunnerKeyMinter keys;
  engine.leaves.scripts["a"] = Waits(LeafScript::Kind::kWaitCommand);

  OwnedLeaf leaf;
  leaf.node_id = "test.wait";

  RunOwnerSetup setup1;
  setup1.program_run_id = 1U;
  setup1.node_ids = {"a"};
  setup1.leaves = {{"a", leaf}};
  setup1.store = old_run_store.get();
  setup1.clock = &engine.clock;
  setup1.grasp_lost_keys = {{"arm/gripper", "part_lost"}};
  auto owner1 = std::make_unique<RunOwner>(std::move(setup1), requests, keys, progress, sink);
  owner1->ReserveRows(RigCapacities());
  RunSetup run1_setup;
  run1_setup.program_run_id = 1U;
  run1_setup.root = Leaf("a");
  run1_setup.leaves = &engine.leaves;
  run1_setup.observer = owner1.get();
  run1_setup.holds = owner1.get();
  auto opened1 = engine.loop.OpenRun(std::move(run1_setup));
  ASSERT_TRUE(std::holds_alternative<EngineRun *>(opened1));
  owner1->Attach(*std::get<EngineRun *>(opened1));
  engine.Settle();

  PostFact(engine, "system_value",
                  {{"kind", Text("grasp_lost")},
                   {"target", Obj({{"component_id", Text("arm")}, {"command_target_id", Text("gripper")}})}},
                  {{"object", Text("part")}, {"sequence", Text("1")}});
  engine.Settle();

  EXPECT_EQ(std::get<CanonicalValue>(old_run_store->Read("part_lost")), CanonicalValue(true));
  ASSERT_NE(old_run_store->Record("part_lost"), nullptr);
  EXPECT_EQ(old_run_store->Record("part_lost")->origin.value_source, "grasp_lost");
  EXPECT_EQ(old_run_store->Record("part_lost")->origin.program_run_id, std::optional<RunId>(1U));

  WriteOrigin reset_origin = OperatorOrigin();
  reset_origin.program_run_id = 1U;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      old_run_store->WriteInput("part_lost", CanonicalValue(false), std::move(reset_origin))));
  owner1->EndRun(std::nullopt);
  engine.Settle();
  engine.loop.CloseRun(1U);
  engine.loop.ForgetOwnerSink(*owner1);
  owner1.reset();

  RunOwnerSetup setup2;
  setup2.program_run_id = 2U;
  setup2.node_ids = {"a"};
  setup2.leaves = {{"a", leaf}};
  setup2.store = current_run_store.get();
  setup2.clock = &engine.clock;
  setup2.grasp_lost_keys = {{"arm/gripper", "part_lost"}};
  auto owner2 = std::make_unique<RunOwner>(std::move(setup2), requests, keys, progress, sink);
  owner2->ReserveRows(RigCapacities());
  RunSetup run2_setup;
  run2_setup.program_run_id = 2U;
  run2_setup.root = Leaf("a");
  run2_setup.leaves = &engine.leaves;
  run2_setup.observer = owner2.get();
  run2_setup.holds = owner2.get();
  auto opened2 = engine.loop.OpenRun(std::move(run2_setup));
  ASSERT_TRUE(std::holds_alternative<EngineRun *>(opened2));
  owner2->Attach(*std::get<EngineRun *>(opened2));
  engine.Settle();

  EXPECT_EQ(std::get<CanonicalValue>(current_run_store->Read("part_lost")), CanonicalValue(false));

  PostFact(engine, "system_value",
                  {{"kind", Text("grasp_lost")},
                   {"target", Obj({{"component_id", Text("arm")}, {"command_target_id", Text("gripper")}})}},
                  {{"object", Text("part")}, {"sequence", Text("2")}});
  engine.Settle();

  EXPECT_EQ(std::get<CanonicalValue>(old_run_store->Read("part_lost")), CanonicalValue(false));
  ASSERT_NE(old_run_store->Record("part_lost"), nullptr);
  EXPECT_EQ(old_run_store->Record("part_lost")->origin.value_source, "runtime_control");
  EXPECT_EQ(std::get<CanonicalValue>(current_run_store->Read("part_lost")), CanonicalValue(true));
  ASSERT_NE(current_run_store->Record("part_lost"), nullptr);
  EXPECT_EQ(current_run_store->Record("part_lost")->origin.value_source, "grasp_lost");
  EXPECT_EQ(current_run_store->Record("part_lost")->origin.program_run_id, std::optional<RunId>(2U));

  owner2->EndRun(std::nullopt);
  engine.Settle();
  engine.loop.CloseRun(2U);
  engine.loop.ForgetOwnerSink(*owner2);
  owner2.reset();
}

// KEEP-AS-REFERENCE test_carried_object_lost_invalid_key_is_logged_and_seen:
// grasp_lost targeting an undeclared, read-only, non-bool, or computed key
// leaves the store unchanged, marks the event seen (not re-logged on
// redelivery), and logs a warning once.
TEST(RuntimeB2OwnerReference, CarriedObjectLostInvalidKeyIsLoggedAndSeen) {
  struct Case {
    std::string key;
    std::vector<KeyDeclaration> decls;
  };
  const std::vector<Case> cases{
      {"missing_key", {}},
      {"ro_flag", {Key("ro_flag", "bool", KeyAccess::kRead, CanonicalValue(false))}},
      {"wrong_type", {Key("wrong_type", "int64", KeyAccess::kReadWrite, Int(0))}},
  };
  for (const auto &c : cases) {
    SCOPED_TRACE(c.key);
    RecordingEvents events;
    RecordingFrames frames;
    auto store = OpenStore(Program(c.decls), &events, &frames);
    Engine engine;
    engine.Declare({GraspLost("gripper", "tool")});
    LoopOwnerRequests requests(engine.loop);
    Progress progress;
    StateSink sink;
    RunnerKeyMinter keys;
    RunOwnerSetup setup;
    setup.program_run_id = 1U;
    setup.node_ids = {"a"};
    OwnedLeaf leaf;
    leaf.node_id = "test.wait";
    setup.leaves = {{"a", leaf}};
    setup.store = store.get();
    setup.log = &engine.log;
    setup.grasp_lost_keys = {{"gripper/tool", c.key}};
    RunOwner owner(std::move(setup), requests, keys, progress, sink);
    owner.ReserveRows(RigCapacities());
    engine.leaves.scripts["a"] = Waits(LeafScript::Kind::kWaitCommand);
    RunSetup run_setup;
    run_setup.program_run_id = 1U;
    run_setup.root = Leaf("a");
    run_setup.leaves = &engine.leaves;
    run_setup.observer = &owner;
    run_setup.holds = &owner;
    auto opened = engine.loop.OpenRun(std::move(run_setup));
    ASSERT_TRUE(std::holds_alternative<EngineRun *>(opened));
    owner.Attach(*std::get<EngineRun *>(opened));
    engine.Settle();

    auto post_loss = [&] {
      PostFact(engine, "system_value",
                      {{"kind", Text("grasp_lost")},
                       {"target", Obj({{"command_target_id", Text("tool")}, {"component_id", Text("gripper")}})}},
                      {{"object", Text("part")}, {"sequence", Text("1")}});
      engine.Settle();
    };
    post_loss();
    EXPECT_EQ(engine.log.lines.size(), 1U);
    // Same event sequence redelivered: already seen, not logged again.
    post_loss();
    EXPECT_EQ(engine.log.lines.size(), 1U);
    if (c.key == "ro_flag") {
      EXPECT_EQ(std::get<CanonicalValue>(store->Read("ro_flag")), CanonicalValue(false));
    }
    if (c.key == "wrong_type") {
      EXPECT_EQ(std::get<CanonicalValue>(store->Read("wrong_type")), Int(0));
    }

    owner.EndRun(std::nullopt);
    engine.Settle();
    engine.loop.CloseRun(1U);
    engine.loop.ForgetOwnerSink(owner);
  }
}

// KEEP-AS-REFERENCE test_carried_object_lost_failed_write_is_logged_seen_and_other_keys_continue:
// when writing one grasp_lost key fails in persistent storage, the failure is
// logged once, the event is marked seen (not retried), and another grasp_lost
// key still writes true.
TEST(RuntimeB2OwnerReference, CarriedObjectLostFailedWriteIsLoggedSeenAndOtherKeysContinue) {
  class FailingPersistent final : public PersistentValues {
   public:
    std::optional<TypedError> CheckStorable(const KeyDeclaration &, const CanonicalValue &) const override {
      return std::nullopt;
    }
    std::optional<TypedError> Commit(const KeyDeclaration &decl, const CanonicalValue &,
                                     const WriteOrigin &) override {
      if (fail_key == decl.key)
        return TypedError::Make("persistent_key_storage_unavailable");
      return std::nullopt;
    }
    std::optional<TypedError> Forget(const KeyDeclaration &, const WriteOrigin &) override { return std::nullopt; }
    std::optional<TypedError> CheckBatch(std::span<const PersistentValueEdit>) const override {
      return TypedError::Make("persistent_key_storage_unavailable");
    }
    std::optional<TypedError> CommitBatch(std::span<const PersistentValueEdit>, const WriteOrigin &) override {
      return TypedError::Make("persistent_key_storage_unavailable");
    }
    void Drop(const KeyDeclaration &, std::string_view, const TypedError &) override {}
    std::string fail_key{"part_lost"};
  };
  FailingPersistent persistent;
  RecordingEvents events;
  RecordingFrames frames;
  auto store = OpenStore(
      Program({Persistent("part_lost", "bool", CanonicalValue(false)),
               Key("other_lost", "bool", KeyAccess::kReadWrite, CanonicalValue(false))}),
      &events, &frames, &persistent);
  Engine engine;
  engine.Declare({GraspLost("g1", "tool"), GraspLost("g2", "tool")});
  LoopOwnerRequests requests(engine.loop);
  Progress progress;
  StateSink sink;
  RunnerKeyMinter keys;
  RunOwnerSetup setup;
  setup.program_run_id = 1U;
  setup.node_ids = {"a"};
  OwnedLeaf leaf;
  leaf.node_id = "test.wait";
  setup.leaves = {{"a", leaf}};
  setup.store = store.get();
  setup.log = &engine.log;
  setup.grasp_lost_keys = {{"g1/tool", "part_lost"}, {"g2/tool", "other_lost"}};
  RunOwner owner(std::move(setup), requests, keys, progress, sink);
  owner.ReserveRows(RigCapacities());
  engine.leaves.scripts["a"] = Waits(LeafScript::Kind::kWaitCommand);
  RunSetup run_setup;
  run_setup.program_run_id = 1U;
  run_setup.root = Leaf("a");
  run_setup.leaves = &engine.leaves;
  run_setup.observer = &owner;
  run_setup.holds = &owner;
  auto opened = engine.loop.OpenRun(std::move(run_setup));
  ASSERT_TRUE(std::holds_alternative<EngineRun *>(opened));
  owner.Attach(*std::get<EngineRun *>(opened));
  engine.Settle();

  PostFact(engine, "system_value",
                  {{"kind", Text("grasp_lost")},
                   {"target", Obj({{"command_target_id", Text("tool")}, {"component_id", Text("g1")}})}},
                  {{"object", Text("part")}, {"sequence", Text("1")}});
  engine.Settle();
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("part_lost")), CanonicalValue(false));
  EXPECT_EQ(engine.log.lines.size(), 1U);

  // Even after storage recovers, re-delivering sequence 1 does not retry it.
  persistent.fail_key.clear();
  PostFact(engine, "system_value",
                  {{"kind", Text("grasp_lost")},
                   {"target", Obj({{"command_target_id", Text("tool")}, {"component_id", Text("g1")}})}},
                  {{"object", Text("part")}, {"sequence", Text("1")}});
  engine.Settle();
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("part_lost")), CanonicalValue(false));
  EXPECT_EQ(engine.log.lines.size(), 1U);

  // Sibling grasp_lost key continues normally.
  PostFact(engine, "system_value",
                  {{"kind", Text("grasp_lost")},
                   {"target", Obj({{"command_target_id", Text("tool")}, {"component_id", Text("g2")}})}},
                  {{"object", Text("part")}, {"sequence", Text("2")}});
  engine.Settle();
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("other_lost")), CanonicalValue(true));

  owner.EndRun(std::nullopt);
  engine.Settle();
  engine.loop.CloseRun(1U);
  engine.loop.ForgetOwnerSink(owner);
}

// KEEP-AS-REFERENCE test_default_resume_routes_only_selected_nodes_and_preserves_partial_outcomes:
// replan_from_stopped_state on a held node routes through release_program_selection
// with request_key, does not audit cycle_recovery_action_applied if refused, and
// enriches program_motion_resume_incomplete with details.cleanup_accepted == true
// and details.recovery_offer. (The R2 unknown/reconciliation_required branch has no equivalent.)
TEST(RuntimeB2OwnerReference, DefaultResumeRoutesOnlySelectedNodesAndPreservesPartialOutcomes) {
  OwnerRig rig;
  const std::uint64_t submit = rig.Submit("arm_move");
  Accept(rig, submit);
  const CanonicalValue id = Int(static_cast<std::int64_t>(submit));
  rig.Scope({"arm_move"}, {"arm_move"}, 3U);
  PostFact(rig.engine,
      "operation_assessment", {{"request_id", id}},
      {{"operation", Obj({{"state", Text("stopped")},
                          {"stop_event_id", Int(1)},
                          {"operation_id", id},
                          {"operation_revision", Int(10)},
                          {"participants",
                           Arr({Obj({{"state", Text("stopped")},
                                     {"resources", Arr({Text("arm")})},
                                     {"terminal_fact",
                                      Obj({{"kind", Text("preempted_by_addressed_stop")}, {"effect", Text("effect_settled")}})}})})}})},
       {"operation_id", id},
       {"recovery_assessment",
        // The Kernel's assessment has no `acknowledged_non_moving` (the
        // owner's recovery answer's, run_owner.cpp OnRecoveryResult).
        Obj({{"allowed_actions", Arr({Text("replan_from_stopped_state"), Text("reset_cycle")})},
             {"assessment_revision", Int(7)},
             {"backend_stop_confirmed", Flag(true)},
             {"execution_state", Text("Stopped")},
             {"recovery_class", Text("ordinary_operator_stop")},
             {"retry_admissible", Flag(true)},
             {"status", Text("retry_ready")},
             {"stop_event_id", Int(1)}})},
       {"recovery_participants", Arr({})},
       {"resident", Flag(true)}});
  rig.engine.Settle();
  Answer(rig, submit, {{"outcome", Text("interrupted")}});
  rig.Scope({"arm_move"}, {}, 3U);
  const auto offers = rig.owner->Offers();
  ASSERT_EQ(offers.size(), 1U);
  const std::string key = "0123456789abcdef0123456789abcd88";
  rig.Command(1U, "apply_recovery_action",
              {{"request_key", Text(key)},
               {"offer_id", Text(offers[0].offer_id)},
               {"offer_revision", Int(static_cast<std::int64_t>(offers[0].offer_revision))},
               {"action_id", Text("replan_from_stopped_state")}});
  rig.AnswerAttention();
  const auto recoveries = rig.Sent("apply_operation_recovery");
  ASSERT_EQ(recoveries.size(), 1U);
  Answer(rig, recoveries[0]->request_id, {{"result", Obj({{"accepted", Flag(true)}})}});

  const auto releases = rig.Sent("release_program_selection");
  ASSERT_EQ(releases.size(), 1U);
  const Object &req = Member(releases[0]->members, "request").as_object();
  EXPECT_EQ(Member(Member(req, "request_context").as_object(), "request_key"), Text(key));
  EXPECT_EQ(Member(releases[0]->members, "expected_hold_revision"), Int(3));
  // Not audited yet while in flight.
  const Object pre_controls = Member(rig.owner->RuntimeControlsObject(), "runtime_controls").as_object();
  EXPECT_TRUE(Member(pre_controls, "audit").as_array().empty());

  rig.Refuse(releases[0]->request_id, "program_motion_resume_incomplete");
  ASSERT_TRUE(rig.progress.ended.contains(1U));
  ASSERT_TRUE(rig.progress.ended.at(1U).has_value());
  const TypedError &err = *rig.progress.ended.at(1U);
  EXPECT_EQ(err.code(), "program_motion_resume_incomplete");
  const Object details = PresentedDetails(err);
  EXPECT_EQ(Member(details, "cleanup_accepted"), Flag(true));
  // Runner runtime.py:5981-5991 + program_run_owner.py:2778-2782: accepted
  // cleanup consumed `arm_move`'s intervention before the release, so with no
  // other offer remaining `latest_offer` is None and `recovery_offer` is omitted.
  EXPECT_TRUE(rig.owner->Offers().empty());
  EXPECT_TRUE(std::none_of(details.begin(), details.end(),
                           [](const auto &kv) { return kv.first == "recovery_offer"; }));
  // Refused release did not emit cycle_recovery_action_applied.
  const Object post_controls = Member(rig.owner->RuntimeControlsObject(), "runtime_controls").as_object();
  EXPECT_TRUE(Member(post_controls, "audit").as_array().empty());

  // When another intervention offer still remains (`tool_move` failure-held),
  // the refused release does not attach that offer's reference (OD-521, D-E6:
  // a refusal carries only its producer's members; runtime.py:5985-5991 did).
  OwnerRig rig2(RecoveryPolicy::kPauseForOperator);
  HoldRecoverableFailure(
      rig2, "tool_move", CanonicalValue::Array{Text("retry_motion_from_current_state"), Text("reset_cycle")});
  OperatorStop(rig2, {"arm_move"}, 3U);
  const auto offers2 = rig2.owner->Offers();
  ASSERT_EQ(offers2.size(), 2U);
  const auto arm_it = std::find_if(offers2.begin(), offers2.end(),
                                   [](const RecoveryOffer &o) { return o.node_instance_id == "arm_move"; });
  ASSERT_NE(arm_it, offers2.end());
  rig2.Command(1U, "apply_recovery_action",
               {{"request_key", Text("0123456789abcdef0123456789abcd89")},
                {"offer_id", Text(arm_it->offer_id)},
                {"offer_revision", Int(static_cast<std::int64_t>(arm_it->offer_revision))},
                {"action_id", Text("replan_from_stopped_state")}});
  rig2.AnswerAttention();
  ASSERT_EQ(rig2.Sent("apply_operation_recovery").size(), 1U);
  Answer(rig2, rig2.Sent("apply_operation_recovery")[0]->request_id, {{"result", Obj({{"accepted", Flag(true)}})}});
  ASSERT_EQ(rig2.Sent("release_program_selection").size(), 1U);
  rig2.Refuse(rig2.Sent("release_program_selection")[0]->request_id, "program_motion_resume_incomplete");
  ASSERT_TRUE(rig2.progress.ended.contains(1U));
  ASSERT_TRUE(rig2.progress.ended.at(1U).has_value());
  const TypedError &err2 = *rig2.progress.ended.at(1U);
  EXPECT_EQ(err2.code(), "program_motion_resume_incomplete");
  const Object details2 = PresentedDetails(err2);
  EXPECT_EQ(Member(details2, "cleanup_accepted"), Flag(true));
  EXPECT_TRUE(std::none_of(details2.begin(), details2.end(),
                           [](const auto &kv) { return kv.first == "recovery_offer"; }));
}

}  // namespace
}  // namespace manyforge::program_engine::test
