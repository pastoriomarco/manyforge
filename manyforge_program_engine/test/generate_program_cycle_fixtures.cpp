// OD-433: the Composer backend snapshot fixtures of `program_cycle`
// (manyforge_composer/frontend/src/testFixtures/backendSnapshots), written
// by the real producer: the cycle owner on the cycle-owner rig, its frame
// encoded by the real P2 status publication (the bytes the Manager relays
// to Headless and the Composer unchanged). One line per fixture on stdout:
// `<fixture name>\t<P2 program_cycle text>`;
// manyforge_composer/tests/backend_snapshot_fixtures.py writes and checks the
// files from it.

#include "cycle_rig_support.hpp"
#include "real_producer_fixtures.hpp"

#include "manyforge_program_engine/engine_surface.hpp"

#include <iostream>
#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

class CapturedOutlet final : public StatusOutlet {
 public:
  void Publish(std::string program_cycle, bool) override { text = std::move(program_cycle); }
  std::string text;
};

/// The owner's frame as P2 publishes it now.
void Emit(const std::string_view name, const CycleOwner &owner) {
  CapturedOutlet outlet;
  SurfaceState surface(1U);
  StatusPublication publication(outlet, surface);
  const auto frame = std::make_shared<const CycleFrame>(owner.Frame());
  publication.Update(frame);
  publication.Send(frame);
  if (!publication.WritePending() || outlet.text.empty())
    throw std::logic_error("the frame was not published");
  std::cout << name << '\t' << outlet.text << '\n';
}

/// The host's real F19 (the native host's L1 producer sample).
void Capability(CycleRig &rig, const std::string_view sample) {
  const auto fact = std::get<el::Fact>(test_fixtures::LoadL1Frame(sample));
  rig.engine.PostFact(fact.fact, fact.subject, fact.value);
  rig.engine.Settle();
}

[[nodiscard]] std::string Digest(const char fill) { return "sha256:" + std::string(64U, fill); }

const std::string kStartKey = "bc804447d8bab347227e7dc8013e393a";
const std::string kAppliedRecord = Digest('1');
const std::string kSourceDocument = Digest('2');
const std::string kProgramRevision = Digest('3');
const std::string kBinding = Digest('4');
const std::string kBundle = Digest('5');
const std::string kGraph = Digest('6');
const std::string kNodeEnvironment = Digest('7');
const std::string kNodePolicies = Digest('8');

[[nodiscard]] Object AppliedValue() {
  return {{"source", CanonicalValue(Object{{"record_digest", Text(kAppliedRecord)},
                                           {"source_generation", IntegerValue(7)}})},
          {"graph_revision", Text(kGraph)},
          {"scenario_id", Text("ur5-pick-place")},
          {"source_document_digest", Text(kSourceDocument)},
          {"program_revision", Text(kProgramRevision)},
          {"program_binding_id", Text(kBinding)},
          {"retained_bundle_id", Text(kBundle)}};
}

[[nodiscard]] CanonicalValue Policy(const std::string &node) {
  return CanonicalValue(Object{{"instance_id", Text(node)},
                               {"operator_stop_policy", Text("inherit")},
                               {"recovery_policy", CanonicalValue(Object{
                                                       {"allow_intervention", CanonicalValue(true)},
                                                       {"intervention_stop_scope", Text("own_groups")},
                                                       {"max_retries", IntegerValue(2)}})}});
}

[[nodiscard]] Object Capture() {
  const auto identity = [](const std::string &role) {
    return CanonicalValue(Object{{"application_start_id", Text("0123456789abcdef")}, {"role", Text(role)}});
  };
  return {{"schema_version", Text("manyforge.program_run_capture.v3")},
          {"program_run_id", IntegerValue(1)},
          {"scenario_id", Text("ur5-pick-place")},
          {"applied_record_digest", Text(kAppliedRecord)},
          {"source_document_digest", Text(kSourceDocument)},
          {"program_revision", Text(kProgramRevision)},
          {"program_binding_id", Text(kBinding)},
          {"retained_bundle_id", Text(kBundle)},
          {"graph_revision", Text(kGraph)},
          {"node_environment_digest", Text(kNodeEnvironment)},
          {"node_policies", CanonicalValue(CanonicalValue::Array{Policy("a"), Policy("b")})},
          {"node_policy_digest", Text(kNodePolicies)},
          {"owner_identities",
           CanonicalValue(CanonicalValue::Array{identity("kernel_operations"), identity("program_runner")})}};
}

/// The Applied selection, then the two artifacts and the model map it names
/// (AppliedReads), as the Manager answers them.
void AnswerApplied(CycleRig &rig) {
  rig.AnswerManager({{"read", Text("applied_selection")}, {"value", CanonicalValue(AppliedValue())}});
  rig.AnswerManager({{"read", Text("applied_program")}, {"value", CanonicalValue(Object{{"program", Text("artifact")}})}});
  rig.AnswerManager({{"read", Text("applied_binding")},
                     {"value", CanonicalValue(Object{{"program_binding", Text("artifact")}})}});
  rig.AnswerManager({{"read", Text("retained_model_map")},
                     {"value", CanonicalValue(Object{{"retained_bundle_id", Text(kBundle)}})}});
}

/// The run start through its open (CycleRig::Start with the fixture's identities).
void Start(CycleRig &rig) {
  rig.Post(1U, "start_run",
           {{"request_key", Text(kStartKey)},
            {"expected_applied_record_digest", Text(kAppliedRecord)},
            {"scenario_id", Text("ur5-pick-place")},
            {"source_document_digest", Text(kSourceDocument)},
            {"draft_program_revision", Text(kProgramRevision)}},
           kStartKey);
  AnswerApplied(rig);
  rig.AnswerManager({{"read", Text("manager_graph")}, {"value", CanonicalValue(Object{})}});
  rig.AnswerManager({{"read", Text("node_environment")}, {"value", CanonicalValue(Object{})}});
  rig.AnswerManager({{"read", Text("run_readiness")},
                     {"value", CanonicalValue(Object{{"can_execute", CanonicalValue(true)}})}});
  Object targets = CycleRig::Targets(true);
  test_fixtures::ReplaceFixtureMember(targets, "identity",
                                      CanonicalValue(Object{{"active_publication_generation", IntegerValue(5)},
                                                            {"retained_bundle_id", Text(kBundle)},
                                                            {"graph_revision", Text(kGraph)}}));
  rig.AnswerHost("targets", std::move(targets));
  rig.AnswerHost("cell_admission_acquire", rig.StartClaim());
  rig.AnswerManager({{"read", Text("applied_selection")}, {"value", CanonicalValue(AppliedValue())}});
  rig.AnswerHost("open_run", {});
}

/// Before any run: the cycle idle after its reset.
void Idle() {
  CycleRig rig;
  Capability(rig, "reset_position_capability_retired");
  if (rig.owner.state() != CycleState::kIdleAfterReset)
    throw std::logic_error("the cycle is not idle");
  Emit("program-cycle.idle.json", rig.owner);
}

/// A running cycle whose run holds two failed nodes at once (a Parallel
/// `all`), each in its own motion group with the `own_groups` Stop scope:
/// the run, its runtime controls, the focused recovery offer and each
/// hold's offer.
void HeldFailures() {
  CycleRig rig;
  Capability(rig, "reset_position_capability_pending");
  rig.starter.policy = RecoveryPolicy::kPauseForOperator;
  rig.starter.parallel_leaves = true;
  rig.starter.groups = {{"a", {"arm"}}, {"b", {"tools"}}};
  rig.starter.capture = Capture();
  // Two motion leaves of a captured Program, owned by the Kernel's
  // operations, each on its own robot target.
  rig.starter.owner_api = "kernel.operation";
  rig.starter.motion_targets = {{"a", {"ur5_robot", "arm"}}, {"b", {"ur5_robot", "gripper"}}};
  const auto target_row = [](const std::string &command_target) {
    return CanonicalValue(Object{{"target", CanonicalValue(Object{{"component_id", Text("ur5_robot")},
                                                                  {"command_target_id", Text(command_target)}})}});
  };
  rig.starter.target_bindings = {target_row("arm"), target_row("gripper")};
  LeafScript script;
  script.kind = LeafScript::Kind::kWaitRequest;
  script.owner_refusal = true;
  rig.engine.leaves.scripts["a"] = script;
  rig.engine.leaves.scripts["b"] = script;
  Start(rig);
  const auto commands = rig.Sent("test_command");
  if (commands.size() != 2U)
    throw std::logic_error("the two leaves did not start");
  rig.FailOperations({commands[0]->request_id, commands[1]->request_id}, "no_feasible_candidate");
  // The host accepts each pause's Stop of its own group, then pushes the
  // run's scope with both nodes held (its L1 sample, for this run).
  for (const auto *stop : rig.Sent("stop_program_selection"))
    rig.engine.Answer(stop->request_id);
  rig.engine.Settle();
  auto scope = std::get<el::Fact>(test_fixtures::LoadL1Frame("run_scope_settled"));
  Object &facts = scope.value;
  Object hold = Member(facts, "program_run_hold").as_object();
  Object held = Member(facts, "scope").as_object();
  test_fixtures::ReplaceFixtureMember(hold, "program_run_id", IntegerValue(1));
  test_fixtures::ReplaceFixtureMember(hold, "hold_revision", IntegerValue(1));
  test_fixtures::ReplaceFixtureMember(held, "program_run_id", IntegerValue(1));
  test_fixtures::ReplaceFixtureMember(held, "hold_revision", IntegerValue(1));
  test_fixtures::ReplaceFixtureMember(held, "held_node_indices",
                                      CanonicalValue(CanonicalValue::Array{IntegerValue(0), IntegerValue(1)}));
  test_fixtures::ReplaceFixtureMember(held, "ready_node_indices", CanonicalValue(CanonicalValue::Array{}));
  test_fixtures::ReplaceFixtureMember(held, "program_held_nodes", CanonicalValue(CanonicalValue::Array{}));
  test_fixtures::ReplaceFixtureMember(held, "stopped_by", CanonicalValue());
  test_fixtures::ReplaceFixtureMember(held, "rule_id", CanonicalValue());
  test_fixtures::ReplaceFixtureMember(facts, "program_run_hold", CanonicalValue(std::move(hold)));
  test_fixtures::ReplaceFixtureMember(facts, "scope", CanonicalValue(std::move(held)));
  rig.engine.PostFact(scope.fact, {{"program_run_id", IntegerValue(1)}}, facts);
  rig.engine.Settle();
  if (rig.owner.state() != CycleState::kRunning || rig.owner.run_owner() == nullptr ||
      rig.owner.run_owner()->state() != RunState::kInterventionRequired)
    throw std::logic_error("the run does not hold its failures");
  Emit("program-cycle.held-failures.json", rig.owner);
}

/// A Reset with `reload_initial_scene` after the run's end, while the
/// Applied scene is restored: the Reset row stays in `restoring_scene`.
void ResettingScene() {
  CycleRig rig;
  Capability(rig, "reset_position_capability_retired");
  rig.starter.capture = Capture();
  Start(rig);
  rig.Post(2U, "reset_cycle", {{"reload_initial_scene", CanonicalValue(true)}},
           "5e7a1c0d9b3f42e8a6d1c4b7e0f39a25");
  rig.ProgramEnd();
  rig.AnswerHost("close_run", {});  // settling: the run closes on the host first
  if (rig.owner.state() != CycleState::kResetting || rig.manager.sent.empty() ||
      rig.manager.sent.back().command != "applied_selection")
    throw std::logic_error("the Reset is not restoring the scene");
  Emit("program-cycle.resetting-scene.json", rig.owner);
}

}  // namespace
}  // namespace manyforge::program_engine::test

int main() {
  using namespace manyforge::program_engine::test;
  Idle();
  HeldFailures();
  ResettingScene();
  // A rig expectation that failed (ADD_FAILURE / EXPECT_*): no fixture.
  if (testing::UnitTest::GetInstance()->ad_hoc_test_result().Failed())
    return 1;
  return 0;
}
