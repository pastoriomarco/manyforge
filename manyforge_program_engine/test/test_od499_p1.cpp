// OD-499 (60) P1: P1 `node_availability` reads the Applied selection first and
// checks that it names the request's identities. Before the fix the reads
// started at the artifacts with the Manager's identities only, so
// ProgramRunStarter::NodeAvailability found no selection and every request
// was refused `program_node_availability_incompatible` ("... the catalog is
// missing"); the assistant projection was not read at all.

#include "cycle_rig_support.hpp"
#include "real_producer_fixtures.hpp"

#include "manyforge_program_engine/run_starter.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

namespace manyforge::program_engine::test {
namespace {

namespace codes = core::error_codes;

[[nodiscard]] CanonicalValue O(Object object) { return CanonicalValue(std::move(object)); }
[[nodiscard]] CanonicalValue A(CanonicalValue::Array array) { return CanonicalValue(std::move(array)); }

[[nodiscard]] CanonicalValue Row(const char *node_id) {
  return O({{"node_id", Text(node_id)}, {"engine_id", Text("program_engine")},
            {"implementation_id", Text(std::string(node_id) + "_v1")},
            {"executable_package_id", Text("manyforge_builtin")},
            {"adapter_build_qualified", CanonicalValue(true)},
            {"reason_codes", A({Text("program_binding_unselected")})}});
}

[[nodiscard]] CanonicalValue Environment() {
  return O({{"graph_revision", Text("graph")},
            {"retained_bundle_id", Text("bundle")},
            {"environment_digest", Text("sha256:environment")},
            {"installed_environment_digest", Text("sha256:environment")},
            {"availability", O({{"implementations", A({Row("logic.set_value"), Row("sequence")})},
                                {"reason_codes", A({Text("program_binding_unselected")})}})}});
}

[[nodiscard]] CanonicalValue ProgramDocument() {
  const auto node = [](const char *id, const char *kind, CanonicalValue::Array children) {
    return O({{"node_id", Text(kind)}, {"instance_id", Text(id)}, {"parameters", O({})},
              {"children", A(std::move(children))}});
  };
  return O({{"api_version", Text("manyforge.program.v5")},
            {"program_revision", Text("p1")},
            {"catalog", O({{"api_version", Text("manyforge.node_catalog.v4")}, {"content_version", Text("5.2.0")}})},
            {"tree", node("root", "sequence", {node("mark", "logic.set_value", {})})}});
}

/// The identities the Manager names: CycleRig::Selection's.
[[nodiscard]] Object Identities(const char *program_revision = "p1") {
  return {{"graph_revision", Text("graph")},
          {"node_environment_digest", Text("sha256:environment")},
          {"program_binding_id", Text("binding")},
          {"program_revision", Text(program_revision)},
          {"retained_bundle_id", Text("bundle")},
          {"scenario_id", Text("s")},
          {"source", O({{"record_digest", Text("sha256:applied")}})}};
}

struct Rig {
  Rig() : requests(engine.loop), owner(engine.clock, engine.loop, requests, starter, replies, frames, scenes) {
    frames.Attach(owner);
    engine.loop.AttachLink(LinkId::kManager, manager);
  }
  void Manager(const char *read, Object value) {
    ASSERT_FALSE(manager.sent.empty());
    const SentRequest &sent = manager.sent.back();
    Deliver(engine.loop, ResultFrame(LinkId::kManager, sent.request_id, sent.arm,
                                     cycle_rig::CompletedResult(LinkId::kManager, sent.arm,
                                                                {{"read", Text(read)}, {"value", O(std::move(value))}})));
    engine.Settle();
  }
  void Ask(Object identities) {
    // The real producer's request (P1 fixture) naming `identities`.
    engine.loop.OperatorCommandArrived(
        TypedCommand(9U, "node_availability",
                     test_fixtures::P1FixtureMembers("node_availability", {{"applied", O(std::move(identities))}})));
    engine.Settle();
  }

  Engine engine;
  LoopOwnerRequests requests;
  ProgramRunStarter starter{RunStarterConfig{"3f9a00000000002a", nullptr}};
  Replies replies;
  Frames frames;
  NoScene scenes;
  FakeSender manager;
  CycleOwner owner;
};

TEST(Od499P1, NodeAvailabilityReadsTheSelectionItNamesAndAnswers) {
  Rig rig;
  rig.Ask(Identities());
  ASSERT_FALSE(rig.manager.sent.empty());
  EXPECT_EQ(rig.manager.sent.back().command, "applied_selection");
  rig.Manager("applied_selection", CycleRig::Selection());
  EXPECT_EQ(rig.manager.sent.back().command, "applied_program");
  rig.Manager("applied_program", {{"program_revision", Text("p1")}, {"program", ProgramDocument()}});
  rig.Manager("applied_binding", Member(CycleRig::BindingArtifact(), "value").as_object());
  rig.Manager("program_frame_facts", Member(CycleRig::FrameFacts(), "value").as_object());
  rig.Manager("node_environment", Environment().as_object());
  EXPECT_EQ(rig.manager.sent.back().command, "manager_graph");
  rig.Manager("manager_graph", Member(CycleRig::ManagerGraph(), "value").as_object());
  ASSERT_FALSE(rig.engine.host.sent.empty());
  EXPECT_EQ(rig.engine.host.sent.back().command, "targets");
  const SentRequest &targets = rig.engine.host.sent.back();
  Deliver(rig.engine.loop,
          ResultFrame(LinkId::kExecutionHost, targets.request_id, targets.arm,
                      cycle_rig::CompletedResult(LinkId::kExecutionHost, targets.arm, CycleRig::TargetsOf(false, 5, false))));
  rig.engine.Settle();
  for (const auto &[reply, refusal] : rig.replies.refused)
    ADD_FAILURE() << "refused " << reply << ": " << refusal.code() << " " << refusal.message();
  ASSERT_EQ(rig.replies.answered.size(), 1U);
  const CanonicalValue &value = rig.replies.answered.back().second;
  const CanonicalValue *availability = value.find_object_member("availability");
  ASSERT_NE(availability, nullptr);
  const CanonicalValue *available = availability->find_object_member("execution_available");
  ASSERT_NE(available, nullptr);
  EXPECT_EQ(*available, CanonicalValue(true));
}

TEST(Od499P1, ASelectionThatNoLongerNamesTheRequestsIdentitiesIsStale) {
  Rig rig;
  rig.Ask(Identities("p0"));  // the Manager checked an earlier Program
  ASSERT_FALSE(rig.manager.sent.empty());
  EXPECT_EQ(rig.manager.sent.back().command, "applied_selection");
  const std::size_t reads = rig.manager.sent.size();
  rig.Manager("applied_selection", CycleRig::Selection());
  EXPECT_EQ(rig.manager.sent.size(), reads);  // no artifact of another Program is read
  EXPECT_TRUE(rig.replies.answered.empty());
  ASSERT_EQ(rig.replies.refused.size(), 1U);
  EXPECT_EQ(rig.replies.refused.back().second.code(), codes::kProgramRunAppliedSelectionStale);
}

}  // namespace
}  // namespace manyforge::program_engine::test
