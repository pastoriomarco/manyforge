// S2.8: reference tests ported after their slices (PHASE0-TEST-INVENTORY.md,
// area "Blackboard, keys and values"): the rest of
// manyforge_behavior/tests/test_active_tcp_values.py, the value store's
// system-owned Active TCP key and the attempt inputs that read it. Each keeps
// its reference's expected result. The derivation of a node's active TCP key
// from its bound target (`_derived_active_tcp_key`) is the captured node's
// (S2.7, LeafCapture); here the key is given.

#include "value_test_support.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

const std::string kKey = ActiveTcpKey("robot", "arm");

CanonicalValue Entry(const std::string &frame_id = "tcp") {
  return CanonicalValue(Object{
      {"target", CanonicalValue(Object{{"component_id", Text("tool")}, {"command_target_id", Text("gripper")}})},
      {"frame", CanonicalValue(Object{{"component_id", Text("tool")}, {"frame_id", Text(frame_id)}})},
  });
}

CanonicalValue TargetValue() {
  return CanonicalValue(Object{{"component_id", Text("robot")}, {"command_target_id", Text("arm")}});
}

/// Set TCP's catalog parameters; every check passes.
class SetTcpCatalog final : public NodeParameterRules {
 public:
  const std::vector<CatalogParameter> *Parameters(const std::string_view node_id) const override {
    return node_id == "motion.set_tcp" ? &parameters_ : nullptr;
  }
  std::optional<Problem> Check(std::string_view, const Object &, const ValueStore &) const override {
    return std::nullopt;
  }

 private:
  std::vector<CatalogParameter> parameters_{CatalogParameter{"target", true, std::nullopt},
                                            CatalogParameter{"tcp", true, std::nullopt}};
};

std::unique_ptr<ValueStore> ActiveTcpStore() { return OpenStore(Program({Key(kKey, "tcp_entry", KeyAccess::kRead)})); }

// KEEP-AS-REFERENCE test_active_tcp_values.py::test_active_tcp_is_read_only_copied_and_retained_across_run_reset
// (the retention across a run reset is the active TCP mirror's seeding of a
// new run's store, S2.4's mirror wiring: not asserted here).
TEST(ActiveTcpValuesReference, ActiveTcpIsReadOnlyAndCopied) {
  auto store = ActiveTcpStore();
  bool declared = true;
  CanonicalValue entry = Entry();
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteActiveTcp("robot", "other", entry, declared)));
  EXPECT_FALSE(declared);
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteActiveTcp("robot", "arm", entry, declared)));
  EXPECT_TRUE(declared);
  // The store keeps its own copy: changing the written value changes nothing.
  entry = Entry("changed");
  CanonicalValue actual = std::get<CanonicalValue>(store->Read(kKey));
  EXPECT_EQ(actual, Entry("tcp"));
  // An operator or node write of the system-owned key is refused.
  EXPECT_TRUE(std::holds_alternative<TypedError>(store->WriteInput(kKey, Entry("changed_again"), OperatorOrigin())));
  EXPECT_TRUE(std::holds_alternative<NodeFailure>(
      store->PrepareResultWrite({KeyWrite{kKey, Entry("changed_again")}}, NodeOrigin("set"))));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(kKey)), Entry("tcp"));
}

// KEEP-AS-REFERENCE test_active_tcp_values.py::test_set_tcp_current_captures_the_bound_target_value
TEST(ActiveTcpValuesReference, SetTcpCurrentCapturesTheBoundTargetValue) {
  auto store = ActiveTcpStore();
  const SetTcpCatalog catalog;
  AttemptInputRequest request;
  request.node_id = "motion.set_tcp";
  request.node_instance_id = "choose_tcp";
  request.parameters = {{"target", TargetValue()}, {"tcp", CanonicalValue(Object{{"kind", Text("current")}})}};
  request.derived_active_tcp_key = kKey;
  auto missing = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(missing));
  EXPECT_EQ(Member(std::get<NodeFailure>(missing).details, "source_reference"), Text(kKey));
  bool declared = false;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteActiveTcp("robot", "arm", Entry(), declared)));
  auto resolved = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<AttemptInputs>(resolved));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteActiveTcp("robot", "arm", Entry("tip"), declared)));
  // The attempt keeps the value it captured.
  EXPECT_EQ(std::get<AttemptInputs>(resolved).blackboard.at("active_tcp"), Entry());
}

// KEEP-AS-REFERENCE test_active_tcp_values.py::test_set_tcp_accepts_a_tcp_entry_from_a_blackboard_key
TEST(ActiveTcpValuesReference, SetTcpAcceptsATcpEntryFromABlackboardKey) {
  auto store = ActiveTcpStore();
  const SetTcpCatalog catalog;
  bool declared = false;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteActiveTcp("robot", "arm", Entry(), declared)));
  AttemptInputRequest request;
  request.node_id = "motion.set_tcp";
  request.node_instance_id = "choose_tcp";
  request.parameters = {{"target", TargetValue()}};
  request.value_sources.emplace_back("tcp", ValueSourceSpec{"blackboard_key", kKey, std::nullopt, std::nullopt});
  auto resolved = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<AttemptInputs>(resolved));
  EXPECT_EQ(Member(std::get<AttemptInputs>(resolved).parameters, "tcp"), Entry());
}

}  // namespace
}  // namespace manyforge::program_engine::test
