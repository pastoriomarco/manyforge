// OD-433: the Composer backend snapshot fixtures of `program_cycle`
// (manyforge_composer/frontend/src/testFixtures/backendSnapshots), written
// by the real producers: the engine's cycle owner on the cycle-owner rig
// publishes its state on P2 (StatusStream, the real encoder), and the
// Manager's Program status (manager_program_state_internal.cpp
// ProgramStatus) holds that P2 snapshot and answers `cycle_status` with the
// `program_cycle` the Composer reads (OD-470 (w): the Manager makes the
// `program_cycle` JSON from P2; OD-499 (62) B9: the generator lives beside
// generate_program_history_fixtures). One line per fixture on stdout:
// `<fixture name>\t<program_cycle text>`;
// manyforge_composer/tests/backend_snapshot_fixtures.py writes and checks the
// files from it.

#include "cycle_rig_support.hpp"
#include "real_producer_fixtures.hpp"

#include "manager_program_state_internal.hpp"

#include "manyforge_program_engine/status_stream.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_link_schema/p1_generated.h>
#include <manyforge_link_schema/p1_reply_generated.h>
#include <manyforge_link_schema/schema_json.hpp>

#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

/// The `cycle_status` read (P1Request, no members).
[[nodiscard]] std::string CycleStatusRead() {
  flatbuffers::FlatBufferBuilder fbb;
  const auto body = link::CreateP1NoMembers(fbb).Union();
  link::P1RequestFrameBuilder frame(fbb);
  frame.add_request_type(link::P1Command::cycle_status);
  frame.add_request(body);
  const auto built = frame.Finish();
  fbb.Finish(link::CreateP1Request(fbb, link::P1RequestMessage::request, built.Union()), link::P1RequestIdentifier());
  return {reinterpret_cast<const char *>(fbb.GetBufferPointer()), fbb.GetSize()};
}

/// The owner's state as the Manager shows it: the real P2 snapshot of it,
/// held by the Manager's Program status, which answers `cycle_status`.
void Emit(const std::string_view name, const CycleOwner &owner) {
  namespace hd = headless::detail;
  StatusStream stream;
  const auto snapshot = stream.Snapshot(owner);
  const std::string p2(reinterpret_cast<const char *>(snapshot.data()), snapshot.size());
  const link::P2Frame *frame = hd::VerifiedP2Frame(p2);
  hd::ProgramStatus status;
  status.Opened("0123456789abcdef");
  if (frame == nullptr || !status.Apply(*frame))
    throw std::logic_error("the Manager did not take the P2 snapshot");
  const std::string read = CycleStatusRead();
  const link::P1Request *request = hd::VerifiedP1Request(read);
  const std::string answer = status.Answer(*request->message_as_request());
  const link::P1Reply *reply = hd::VerifiedP1Reply(answer);
  const link::P1ReplyFrame *replied = reply != nullptr ? reply->message_as_reply() : nullptr;
  const link::P2ProgramCycle *cycle =
      replied != nullptr && replied->ok() ? replied->value_as_program_cycle() : nullptr;
  if (cycle == nullptr)
    throw std::logic_error("the Manager answered no program_cycle");
  namespace sj = link::schema_json;
  std::cout << name << '\t'
            << content_identity::canonical_json(sj::ToCanonicalValue(
                   reinterpret_cast<const flatbuffers::Table *>(cycle), sj::TableIndex("P2ProgramCycle")))
            << '\n';
}

/// The host's real F19 (the native host's L1 producer sample: its fact,
/// subject and value).
void Capability(CycleRig &rig, const std::string_view sample) {
  const Object fact = test_fixtures::LoadFixtureObject("l1", sample);
  rig.PostFact(Member(fact, "fact").as_string(), Member(fact, "subject").as_object(),
               Member(fact, "value").as_object());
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

/// `object` with `members` replaced.
[[nodiscard]] Object With(Object object, const Object &members) {
  for (const auto &[name, value] : members)
    PutMember(object, name, value);
  return object;
}
/// `read`'s `value` with `members` replaced.
[[nodiscard]] Object ReadWith(const Object &read, const Object &members) {
  return With(read, {{"value", Obj(With(Member(read, "value").as_object(), members))}});
}

/// The Applied selection naming the fixture's identities (complete).
[[nodiscard]] Object AppliedValue() {
  return With(CycleRig::Selection(kAppliedRecord),
              {{"graph_revision", Text(kGraph)},
               {"scenario_id", Text("ur5-pick-place")},
               {"source_document_digest", Text(kSourceDocument)},
               {"program", Text(kProgramRevision)},
               {"program_revision", Text(kProgramRevision)},
               {"program_binding", Text(kBinding)},
               {"program_binding_id", Text(kBinding)},
               {"baseline_program_binding_id", Text(kBinding)},
               {"node_environment_digest", Text(kNodeEnvironment)},
               {"retained_bundle_id", Text(kBundle)},
               {"program_frame_facts",
                Obj({{"identities", Obj({{"graph_revision", Text(kGraph)}, {"program_binding_id", Text(kBinding)},
                                         {"program_revision", Text(kProgramRevision)},
                                         {"record_digest", Text(kAppliedRecord)},
                                         {"retained_bundle_id", Text(kBundle)}})}})}});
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
          // OwnerIdentityRole is closed (shared.fbs:1998): the selection's
          // `manager` and the engine's `program_runner` (before the typed P2:
          // `kernel_operations`, which no role names).
          {"owner_identities",
           CanonicalValue(CanonicalValue::Array{identity("manager"), identity("program_runner")})}};
}

/// The Applied selection, then the two artifacts and the frame facts it names
/// (AppliedReads), as the Manager answers them.
void AnswerApplied(CycleRig &rig) {
  rig.AnswerManager(CycleRig::Read("applied_selection", AppliedValue()));
  rig.AnswerManager(ReadWith(CycleRig::ProgramArtifact(), {{"program_revision", Text(kProgramRevision)}}));
  rig.AnswerManager(ReadWith(CycleRig::BindingArtifact(), {{"program_binding_id", Text(kBinding)}}));
  rig.AnswerManager(ReadWith(CycleRig::FrameFacts(),
                             {{"applied_record_digest", Text(kAppliedRecord)}, {"program_binding_id", Text(kBinding)},
                              {"program_revision", Text(kProgramRevision)}, {"retained_bundle_id", Text(kBundle)},
                              {"graph_revision", Text(kGraph)}}));
}

/// The run start through its open (CycleRig::Start with the fixture's identities).
void Start(CycleRig &rig) {
  // OD-650 round 4: the run is described with F8's rule catalog, installed
  // for the fixture's Applied selection (CatalogNames: its bundle, graph and
  // binding; the rig's own F8 names the rig's "bundle"/"graph"/"binding").
  rig.PostFact("cell", {},
               {{"admission_generation", IntegerValue(41)},
                {"authoring_allowed", CanonicalValue(true)},
                {"publication_generation", IntegerValue(CycleRig::kRigPublication)},
                {"rule_catalog", Obj({{"retained_bundle_id", Text(kBundle)},
                                      {"graph_revision", Text(kGraph)},
                                      {"program_binding_id", Text(kBinding)},
                                      {"rule_ids", CanonicalValue(CanonicalValue::Array{})},
                                      {"read_keys", CanonicalValue(CanonicalValue::Array{})}})}});
  rig.Post(1U, "start_run",
           {{"request_key", Text(kStartKey)},
            {"expected_applied_record_digest", Text(kAppliedRecord)},
            {"scenario_id", Text("ur5-pick-place")},
            {"source_document_digest", Text(kSourceDocument)},
            {"draft_program_revision", Text(kProgramRevision)}},
           kStartKey);
  AnswerApplied(rig);
  rig.AnswerManager(ReadWith(CycleRig::ManagerGraph(), {{"graph_revision", Text(kGraph)},
                                                        {"retained_bundle_id", Text(kBundle)}}));
  rig.AnswerManager(CycleRig::Environment(kGraph, kBundle, kNodeEnvironment));
  rig.AnswerManager(CycleRig::Readiness(true));
  Object targets = CycleRig::Targets(true);
  test_fixtures::ReplaceFixtureMember(targets, "identity",
                                      Obj({{"active_publication_generation", IntegerValue(5)},
                                           {"application_start_id", Text("0123456789abcdef")},
                                           {"retained_bundle_id", Text(kBundle)},
                                           {"graph_revision", Text(kGraph)}}));
  rig.AnswerHost("targets", std::move(targets));
  rig.AnswerHost("cell_admission_acquire", rig.StartClaim());
  rig.AnswerManager(CycleRig::Read("applied_selection", AppliedValue()));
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
  // OD-499 (63) R1: each leaf's motion is a complete target_submit on its
  // target (its F4 may follow its result), as a motion node's.
  LeafScript script;
  script.kind = LeafScript::Kind::kWaitSubmit;
  script.owner_refusal = true;
  script.submit_target = {"ur5_robot", "arm"};
  rig.engine.leaves.scripts["a"] = script;
  script.submit_target = {"ur5_robot", "gripper"};
  rig.engine.leaves.scripts["b"] = script;
  Start(rig);
  const auto commands = rig.Sent("submit");
  if (commands.size() != 2U)
    throw std::logic_error("the two leaves did not start");
  // no_feasible_candidate's typed details require the pick's `sequence_id`
  // (error_details.fbs HistErrorDetailsNoFeasibleCandidate).
  rig.FailOperations({commands[0]->request_id, commands[1]->request_id}, "no_feasible_candidate", false,
                     {{"sequence_id", Text("pick-sequence-1")}});
  // The host accepts each pause's Stop of its own group, then pushes the
  // run's scope with both nodes held (its L1 sample, for this run).
  for (const auto *stop : rig.Sent("stop_program_selection"))
    rig.engine.Answer(stop->request_id);
  rig.engine.Settle();
  const Object scope = test_fixtures::LoadFixtureObject("l1", "run_scope_settled");
  Object facts = Member(scope, "value").as_object();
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
  rig.PostFact(Member(scope, "fact").as_string(), {{"program_run_id", IntegerValue(1)}}, facts);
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
  // This single-process fixture owns one deterministic writer epoch before any error is made.
  auto *source = &manyforge::program_engine::EngineErrorReferences();
  std::destroy_at(source);
  std::construct_at(source, 7U);
  using namespace manyforge::program_engine::test;
  Idle();
  HeldFailures();
  ResettingScene();
  // A rig expectation that failed (ADD_FAILURE / EXPECT_*): no fixture.
  if (testing::UnitTest::GetInstance()->ad_hoc_test_result().Failed())
    return 1;
  return 0;
}
