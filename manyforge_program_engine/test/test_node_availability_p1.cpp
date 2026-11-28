// S2.7: P1 `node_availability` end to end, with the run starter's join
// (runtime.py `node_availability`; owner facts decided 2026-11-26): the
// artifacts read by identity, the Manager graph, the host's `targets`, then
// `manyforge.program_node_availability.v2`.

#include "cycle_rig_support.hpp"

#include "manyforge_program_engine/run_starter.hpp"

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] CanonicalValue O(Object object) { return CanonicalValue(std::move(object)); }
[[nodiscard]] CanonicalValue A(CanonicalValue::Array array) { return CanonicalValue(std::move(array)); }

[[nodiscard]] CanonicalValue Entry(const char *id, const char *owner_api, bool timing = false) {
  Object execution{{"awaits_result", CanonicalValue(true)}, {"cancellable", CanonicalValue(false)},
                   {"owner_api", Text(owner_api)}};
  if (timing)
    execution.emplace_back("timing", O({{"accepted", A({Text("blocking"), Text("in_flow")})}, {"default", Text("in_flow")}}));
  return O({{"id", Text(id)}, {"parameters", A({})}, {"execution", O(std::move(execution))}});
}

[[nodiscard]] CanonicalValue Row(const char *node_id) {
  return O({{"node_id", Text(node_id)}, {"engine_id", Text("program_engine")},
            {"implementation_id", Text(std::string(node_id) + "_v1")},
            {"executable_package_id", Text("manyforge_builtin")},
            {"adapter_build_qualified", CanonicalValue(true)},
            {"reason_codes", A({Text("program_binding_unselected")})}});
}

[[nodiscard]] CanonicalValue Environment() {
  return O({{"environment_digest", Text("sha256:env")},
            {"catalog", O({{"api_version", Text("manyforge.node_catalog.v4")},
                           {"entries", A({Entry("sequence", "orchestration.control_flow"),
                                          Entry("motion.move_to_pose", "kernel.operation"),
                                          Entry("logic.set_value", "orchestration.blackboard", true)})}})},
            {"availability", O({{"implementations", A({Row("logic.set_value"), Row("motion.move_to_pose"),
                                                       Row("sequence")})}})}});
}

[[nodiscard]] CanonicalValue AppliedProgram() {
  const auto node = [](const char *id, const char *kind, CanonicalValue::Array children) {
    return O({{"node_id", Text(kind)}, {"instance_id", Text(id)}, {"parameters", O({})},
              {"children", A(std::move(children))}});
  };
  return O({{"api_version", Text("manyforge.program.v5")},
            {"program_revision", Text("p1")},
            {"catalog", O({{"api_version", Text("manyforge.node_catalog.v4")}, {"content_version", Text("5.1.0")}})},
            {"tree", node("root", "sequence", {node("mark", "logic.set_value", {}), node("move", "motion.move_to_pose", {})})}});
}

/// The cycle owner with the real run starter.
struct AvailabilityRig {
  AvailabilityRig() : requests(engine.loop), journal(file, engine.log),
                      owner(engine.clock, engine.loop, requests, starter, replies, frames, journal, scenes) {
    engine.loop.AttachLink(LinkId::kManager, manager);
  }
  ~AvailabilityRig() { journal.Close(); }
  void Manager(const char *read, CanonicalValue value) {
    el::Result result;
    result.seq = ++engine.seq;
    result.request_id = manager.sent.back().request_id;
    result.outcome = Object{{"read", Text(read)}, {"value", std::move(value)}};
    engine.inbox.PostFrame(LinkId::kManager, result);
    engine.Settle();
  }
  void Host(std::variant<Object, el::LinkError> outcome) {
    el::Result result;
    result.seq = ++engine.seq;
    result.request_id = engine.host.sent.back().request_id;
    if (auto *value = std::get_if<Object>(&outcome))
      result.outcome = std::move(*value);
    else
      result.outcome = std::get<el::LinkError>(outcome);
    engine.inbox.PostFrame(LinkId::kExecutionHost, result);
    engine.Settle();
  }
  /// P1 `node_availability` through the reads; the host answers `host`.
  CanonicalValue Read(std::variant<Object, el::LinkError> host) {
    const Object identities{{"graph_revision", Text("graph")},
                            {"node_environment_digest", Text("sha256:env")},
                            {"program_binding_id", Text("binding")},
                            {"program_revision", Text("p1")},
                            {"retained_bundle_id", Text("bundle")},
                            {"scenario_id", Text("s")},
                            {"source", O({{"record_digest", Text("sha256:applied")}})}};
    const std::size_t answered = replies.answered.size();
    OperatorCommand command;
    command.reply_id = 9U;
    command.kind = "node_availability";
    command.members = {{"applied", O(identities)}};
    engine.inbox.PostOperatorCommand(std::move(command));
    engine.Settle();
    EXPECT_EQ(manager.sent.back().command, "applied_program");
    Manager("applied_program", O({{"program", AppliedProgram()}}));
    Manager("applied_binding", O({{"program_binding", O({{"program_binding_id", Text("binding")}})}}));
    Manager("retained_model_map", O({}));
    Manager("node_environment", Environment());
    EXPECT_EQ(manager.sent.back().command, "manager_graph");
    Manager("manager_graph", O({}));
    EXPECT_EQ(engine.host.sent.back().command, "targets");
    Host(std::move(host));
    EXPECT_EQ(replies.answered.size(), answered + 1U);
    return replies.answered.empty() ? CanonicalValue() : replies.answered.back().second;
  }

  Engine engine;
  LoopOwnerRequests requests;
  ProgramRunStarter starter{RunStarterConfig{"3f9a00000000002a", nullptr}};
  Replies replies;
  Frames frames;
  MemoryJournal file;
  CycleJournal journal;
  NoScene scenes;
  FakeSender manager;
  CycleOwner owner;
};

[[nodiscard]] const CanonicalValue &At(const CanonicalValue &value, const char *name) {
  return *value.find_object_member(name);
}

TEST(NodeAvailabilityP1, AHostServingTheAppliedDeploymentMakesTheProgramExecutable) {
  AvailabilityRig rig;
  const auto value = rig.Read(Object{{"identity", O({{"graph_revision", Text("graph")},
                                                    {"retained_bundle_id", Text("bundle")}})}});
  EXPECT_EQ(At(value, "schema_version"), Text("manyforge.program_node_availability.v2"));
  const auto &availability = At(value, "availability");
  EXPECT_EQ(At(availability, "execution_available"), CanonicalValue(true));
  EXPECT_EQ(At(availability, "required_node_ids"),
            A({Text("logic.set_value"), Text("motion.move_to_pose"), Text("sequence")}));
}

TEST(NodeAvailabilityP1, AHostThatDoesNotAnswerMakesItsPortsUnavailable) {
  AvailabilityRig rig;
  const auto value = rig.Read(el::LinkError{"execution_owner_connection_lost", "lost", {}, "execution_host"});
  const auto &availability = At(value, "availability");
  EXPECT_EQ(At(availability, "execution_available"), CanonicalValue(false));
  EXPECT_EQ(At(availability, "reason_codes"), A({Text("program_execution_owner_unavailable")}));
  for (const auto &row : At(availability, "implementations").as_array())
    if (At(row, "node_id") == Text("logic.set_value")) {
      EXPECT_EQ(At(row, "execution_available"), CanonicalValue(true));  // owner neutral
}

}  // namespace
}  // namespace manyforge::program_engine::test

    }