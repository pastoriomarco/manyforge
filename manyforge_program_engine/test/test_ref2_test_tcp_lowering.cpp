// S2.8 reference port: manyforge_behavior/tests/test_tcp_lowering.py. The
// TCP selector forms a motion lowers to its native wire: an entry and a
// default of a target pass through, `current` is the attempt's active TCP,
// and an unknown selector kind is refused. The planning-phase selector and
// the captured-target checks of the Python lowering are not ported here (see
// the S2.8 report).

#include "node_action_test_support.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

[[nodiscard]] KeyDeclaration OutcomeKey(const std::string &id = "n1") {
  return Key(NodeOutcomeKey(id), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)));
}

[[nodiscard]] CanonicalValue FrameOf(const std::string &component, const std::string &frame) {
  return Obj({{"component_id", Text(component)}, {"frame_id", Text(frame)}});
}

[[nodiscard]] CanonicalValue::Object MoveParameters(const CanonicalValue &tcp_endpoint) {
  return {{"target", Target("robot-1", "arm-target")},
          {"base_frame", Obj({{"kind", Text("target_frame")}})},
          {"tcp_endpoint", tcp_endpoint},
          {"goal", Pose()},
          {"velocity_scale", Num(1.0)},
          {"acceleration_scale", Num(1.0)},
          {"joint_position_tol_rad", Num(0.05)},
          {"translation_tol_m", Num(0.005)},
          {"rotation_tol_rad", Num(0.05)},
          {"planning_timeout_s", Num(2.0)},
          {"execution_timeout_s", Num(10.0)},
          {"cache_mode", Text("default")},
          {"automatic_retries", Num(3.0)},
          {"automatic_retry_delay_s", Num(1.0)},
          {"preempted_result", Text("failure")}};
}

/// The payload's `tcp_endpoint` of a motion's Start, or the refusal of its Enter.
[[nodiscard]] CanonicalValue TcpEndpointOf(Rig &rig, const CanonicalValue &selector,
                                           const std::optional<std::string> &active_tcp_key) {
  auto action = rig.Make("motion.move_to_pose", MoveParameters(selector), "n1", {}, active_tcp_key);
  auto context = rig.Context();
  const LeafStep entered = action->Enter(context);
  EXPECT_TRUE(entered.running());
  const auto &operation = Member(context.Last().members, "operation").as_object();
  const auto &payload =
      Member(Member(operation, "participants").as_array()[0].as_object(), "payload").as_object();
  return Member(payload, "tcp_endpoint");
}

// KEEP-AS-REFERENCE test_tcp_lowering.py::test_selector_forms_resolve_to_native_wire
TEST(TcpLowering, SelectorFormsResolveToNativeWire) {
  const CanonicalValue entry =
      Obj({{"kind", Text("entry")},
           {"target", Target("gripper-1", "gripper-target")},
           {"frame", FrameOf("gripper-1", "tip")}});
  const CanonicalValue default_of_target =
      Obj({{"kind", Text("default_of_target")}, {"target", Target("gripper-1", "gripper-target")}});

  // An entry passes through as the native wire.
  Rig entry_rig({OutcomeKey()});
  EXPECT_EQ(TcpEndpointOf(entry_rig, entry, std::nullopt), entry);

  // A default of a target passes through.
  Rig default_rig({OutcomeKey()});
  EXPECT_EQ(TcpEndpointOf(default_rig, default_of_target, std::nullopt), default_of_target);

  // `current` is the attempt's active TCP entry, lowered to the same entry.
  const std::string key = ActiveTcpKey("robot-1", "arm-target");
  Rig current_rig({OutcomeKey(), Key(key, "tcp_entry", KeyAccess::kRead)});
  bool declared = false;
  const CanonicalValue active =
      Obj({{"target", Target("gripper-1", "gripper-target")}, {"frame", FrameOf("gripper-1", "tip")}});
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      current_rig.store->WriteActiveTcp("robot-1", "arm-target", active, declared)));
  const CanonicalValue current = Obj({{"kind", Text("current")}});
  EXPECT_EQ(TcpEndpointOf(current_rig, current, key), entry);

  // An unknown selector kind is refused at the Enter.
  Rig unknown_rig({OutcomeKey()});
  auto action = unknown_rig.Make(
      "motion.move_to_pose",
      MoveParameters(Obj({{"kind", Text("default_of_role")}, {"role", Text("tool")}})));
  auto context = unknown_rig.Context();
  EXPECT_TRUE(action->Enter(context).failed());
  EXPECT_TRUE(context.sent.empty());
}

// KEEP-AS-REFERENCE test_tcp_lowering.py::test_current_without_active_tcp_names_direct_target_key
// (the attempt's snapshot refuses the derived key before the lowering: the
// missing input names the key).
TEST(TcpLowering, CurrentWithoutActiveTcpNamesTheDirectTargetKey) {
  class Catalog final : public NodeParameterRules {
   public:
    const std::vector<CatalogParameter> *Parameters(const std::string_view node_id) const override {
      return node_id == "motion.move_to_pose" ? &parameters_ : nullptr;
    }
    std::optional<Problem> Check(std::string_view, const Object &, const ValueStore &) const override {
      return std::nullopt;
    }

   private:
    std::vector<CatalogParameter> parameters_{CatalogParameter{"goal", true, std::nullopt}};
  } catalog;

  const std::string key = ActiveTcpKey("robot-1", "arm-target");
  auto store = OpenStore(Program({Key(key, "tcp_entry", KeyAccess::kRead)}));
  AttemptInputRequest request;
  request.node_id = "motion.move_to_pose";
  request.node_instance_id = "move";
  request.parameters = {{"goal", Pose()}};
  request.derived_active_tcp_key = key;
  auto resolved = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(resolved));
  const auto &failure = std::get<NodeFailure>(resolved);
  EXPECT_NE(failure.message.find(key), std::string::npos) << failure.message;
}

}  // namespace
}  // namespace manyforge::program_engine::test
