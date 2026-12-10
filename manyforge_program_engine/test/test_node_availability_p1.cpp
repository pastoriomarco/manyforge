// S2.7: P1 `node_availability` end to end, with the run starter's join
// (runtime.py `node_availability`; owner facts decided 2026-11-26): the
// artifacts read by identity, the Manager graph, the host's `targets`, then
// `manyforge.program_node_availability.v2`.

#include "cycle_rig_support.hpp"
#include "real_producer_fixtures.hpp"

#include "manyforge_program_engine/run_starter.hpp"

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] CanonicalValue O(Object object) { return CanonicalValue(std::move(object)); }
[[nodiscard]] CanonicalValue A(CanonicalValue::Array array) { return CanonicalValue(std::move(array)); }

[[nodiscard]] CanonicalValue Row(const char *node_id) {
  return O({{"node_id", Text(node_id)}, {"engine_id", Text("program_engine")},
            {"implementation_id", Text(std::string(node_id) + "_v1")},
            {"executable_package_id", Text("manyforge_builtin")},
            {"adapter_build_qualified", CanonicalValue(true)},
            {"reason_codes", A({Text("program_binding_unselected")})}});
}

/// The Manager's node environment (NodeEnvironmentProjection; S9b: the
/// catalog is the engine's own, CatalogParameterRules, no longer a member).
[[nodiscard]] CanonicalValue Environment() {
  return O({{"graph_revision", Text("graph")},
            {"retained_bundle_id", Text("bundle")},
            {"environment_digest", Text("sha256:env")},
            {"installed_environment_digest", Text("sha256:env")},
            {"availability", O({{"implementations", A({Row("logic.set_value"), Row("motion.move_to_pose"),
                                                       Row("sequence")})},
                                {"reason_codes", A({Text("program_binding_unselected")})}})}});
}

[[nodiscard]] CanonicalValue AppliedProgramDocument() {
  const auto node = [](const char *id, const char *kind, CanonicalValue::Array children) {
    return O({{"node_id", Text(kind)}, {"instance_id", Text(id)}, {"parameters", O({})},
              {"children", A(std::move(children))}});
  };
  return O({{"api_version", Text("manyforge.program.v5")},
            {"program_revision", Text("p1")},
            {"catalog", O({{"api_version", Text("manyforge.node_catalog.v4")}, {"content_version", Text("5.2.0")}})},
            {"tree", node("root", "sequence", {node("mark", "logic.set_value", {}), node("move", "motion.move_to_pose", {})})}});
}

/// The cycle owner with the real run starter.
struct AvailabilityRig {
  AvailabilityRig() : requests(engine.loop), owner(engine.clock, engine.loop, requests, starter, replies, frames, scenes) {
    frames.Attach(owner);
    engine.loop.AttachLink(LinkId::kManager, manager);
  }
  /// The result of the last Manager request: `{read, value}`, completed.
  void Manager(const char *read, CanonicalValue value) {
    ASSERT_FALSE(manager.sent.empty());
    const SentRequest &sent = manager.sent.back();
    Deliver(engine.loop, ResultFrame(LinkId::kManager, sent.request_id, sent.arm,
                                     cycle_rig::CompletedResult(LinkId::kManager, sent.arm,
                                                                {{"read", Text(read)}, {"value", std::move(value)}})));
    engine.Settle();
  }
  /// The host's answer to its last request: a result value (completed) or
  /// a refusal (`code`).
  void Host(std::variant<Object, std::string> outcome) {
    ASSERT_FALSE(engine.host.sent.empty());
    const SentRequest &sent = engine.host.sent.back();
    if (auto *value = std::get_if<Object>(&outcome))
      Deliver(engine.loop, ResultFrame(LinkId::kExecutionHost, sent.request_id, sent.arm,
                                       cycle_rig::CompletedResult(LinkId::kExecutionHost, sent.arm,
                                                                  std::move(*value))));
    else
      Deliver(engine.loop, RefusalFrame(LinkId::kExecutionHost, sent.request_id, std::get<std::string>(outcome)));
    engine.Settle();
  }
  /// P1 `node_availability` through the reads; the host answers `host`.
  CanonicalValue Read(std::variant<Object, std::string> host) {
    const Object identities{{"graph_revision", Text("graph")},
                            {"node_environment_digest", Text("sha256:env")},
                            {"program_binding_id", Text("binding")},
                            {"program_revision", Text("p1")},
                            {"retained_bundle_id", Text("bundle")},
                            {"scenario_id", Text("s")},
                            {"source", O({{"record_digest", Text("sha256:applied")}})}};
    const std::size_t answered = replies.answered.size();
    // The real producer's request (P1 fixture) naming these identities.
    engine.loop.OperatorCommandArrived(TypedCommand(
        9U, "node_availability", test_fixtures::P1FixtureMembers("node_availability", {{"applied", O(identities)}})));
    engine.Settle();
    // OD-499 (60) P1: the selection is read first and must name the
    // request's identities (its environment digest is the request's here).
    EXPECT_EQ(manager.sent.back().command, "applied_selection");
    Object selection = CycleRig::Selection();
    for (auto &[name, member] : selection)
      if (name == "node_environment_digest")
        member = Text("sha256:env");
    Manager("applied_selection", O(std::move(selection)));
    EXPECT_EQ(manager.sent.back().command, "applied_program");
    Manager("applied_program", O({{"program_revision", Text("p1")}, {"program", AppliedProgramDocument()}}));
    Manager("applied_binding", Member(CycleRig::BindingArtifact(), "value"));
    Manager("program_frame_facts", Member(CycleRig::FrameFacts(), "value"));
    Manager("node_environment", Environment());
    EXPECT_EQ(manager.sent.back().command, "manager_graph");
    Manager("manager_graph", Member(CycleRig::ManagerGraph(), "value"));
    EXPECT_EQ(engine.host.sent.back().command, "targets");
    Host(std::move(host));
    EXPECT_EQ(replies.answered.size(), answered + 1U);
    for (const auto &[reply, refusal] : replies.refused)
      ADD_FAILURE() << "refused " << reply << ": " << refusal.code() << " " << refusal.message();
    return replies.answered.empty() ? CanonicalValue() : replies.answered.back().second;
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

/// The member `name` (null when `value` is no object or has none: a
/// missing answer fails the test's expectations, never the binary).
[[nodiscard]] const CanonicalValue &At(const CanonicalValue &value, const char *name) {
  static const CanonicalValue missing;
  const CanonicalValue *member = value.is_object() ? value.find_object_member(name) : nullptr;
  return member != nullptr ? *member : missing;
}

TEST(NodeAvailabilityP1, AHostServingTheAppliedDeploymentMakesTheProgramExecutable) {
  AvailabilityRig rig;
  const auto value = rig.Read(CycleRig::TargetsOf(false, 5, false));
  EXPECT_EQ(At(value, "schema_version"), Text("manyforge.program_node_availability.v2"));
  const auto &availability = At(value, "availability");
  EXPECT_EQ(At(availability, "execution_available"), CanonicalValue(true));
  EXPECT_EQ(At(availability, "required_node_ids"),
            A({Text("logic.set_value"), Text("motion.move_to_pose"), Text("sequence")}));
}

TEST(NodeAvailabilityP1, AHostThatDoesNotAnswerMakesItsPortsUnavailable) {
  AvailabilityRig rig;
  const auto value = rig.Read(std::string("execution_owner_connection_lost"));
  const auto &availability = At(value, "availability");
  EXPECT_EQ(At(availability, "execution_available"), CanonicalValue(false));
  EXPECT_EQ(At(availability, "reason_codes"), A({Text("program_execution_owner_unavailable")}));
  const CanonicalValue &rows = At(availability, "implementations");
  ASSERT_TRUE(rows.is_array());
  for (const auto &row : rows.as_array())
    if (At(row, "node_id") == Text("logic.set_value")) {
      EXPECT_EQ(At(row, "execution_available"), CanonicalValue(true));  // owner neutral
    }
}

}  // namespace
}  // namespace manyforge::program_engine::test