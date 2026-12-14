// S2.8: reference tests ported after their slices (PHASE0-TEST-INVENTORY.md,
// area "Blackboard, keys and values"): the rest of
// manyforge_behavior/tests/test_active_tcp_values.py, the value store's
// system-owned Active TCP key and the attempt inputs that read it. Each keeps
// its reference's expected result. The derivation of a node's active TCP key
// from its bound target (`_derived_active_tcp_key`) is the captured node's
// (S2.7, LeafCapture); here the key is given.

#include "link_frame_support.hpp"
#include "value_test_support.hpp"

#include "manyforge_program_engine/attempt_inputs.hpp"

#include <manyforge_deployment/program_value_path.hpp>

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

/// OD-493: the rules are the build's own catalog; the parameters are typed:
/// the catalog defaults, then `literals`, as the captured Program reads them.
AttemptInputRequest Request(const std::string &node_id, std::string instance, Object literals = {}) {
  AttemptInputRequest request;
  request.kind = params::KindOf(node_id).value_or(link::NodeParameters::NONE);
  request.node_instance_id = std::move(instance);
  if (const auto problem =
          params::FromCanonicalValue(request.kind, CanonicalValue(std::move(literals)), request.parameters))
    ADD_FAILURE() << node_id << " parameters refused at `" << problem->member << "`";
  return request;
}

/// A `blackboard_key` value source of `request`, its path compiled as at
/// capture (CaptureAttemptInputs) with the key's declared type.
SourcedParameter FromKey(const AttemptInputRequest &request, const std::string &path, std::string key,
                         const std::optional<link::ProgramValueType> type = std::nullopt) {
  const auto segments = deployment::parse_value_path(path);
  SourcedParameter source;
  source.path = path;
  if (auto compiled = CompileValuePath(request.kind, segments))
    source.target = std::move(*compiled);
  else
    ADD_FAILURE() << "the path " << path << " names no parameter member";
  source.parameter = ParameterIndex(request.kind, std::get<std::string>(segments.front())).value_or(0U);
  source.kind = SourceKind::kBlackboardKey;
  source.reference = std::move(key);
  source.value_type = type;
  return source;
}

/// The Active TCP mirror's write of `entry` (F7 carries it typed).
std::variant<InputWrite, TypedError> WriteEntry(ValueStore &store, const std::string_view component,
                                                const std::string_view target, const CanonicalValue &entry,
                                                bool &declared) {
  const OwnedTable typed("TcpEntryReference", entry);
  return store.WriteActiveTcp(component, target, typed.as<link::TcpEntryReference>(), declared);
}

std::unique_ptr<ValueStore> ActiveTcpStore() { return OpenStore(Program({Key(kKey, "tcp_entry", KeyAccess::kRead)})); }

// KEEP-AS-REFERENCE test_active_tcp_values.py::test_active_tcp_is_read_only_copied_and_retained_across_run_reset
// (the retention across a run reset is the active TCP mirror's seeding of a
// new run's store, S2.4's mirror wiring: not asserted here).
TEST(ActiveTcpValuesReference, ActiveTcpIsReadOnlyAndCopied) {
  auto store = ActiveTcpStore();
  bool declared = true;
  CanonicalValue entry = Entry();
  ASSERT_TRUE(std::holds_alternative<InputWrite>(WriteEntry(*store, "robot", "other", entry, declared)));
  EXPECT_FALSE(declared);
  ASSERT_TRUE(std::holds_alternative<InputWrite>(WriteEntry(*store, "robot", "arm", entry, declared)));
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
  const CatalogParameterRules &catalog = CatalogParameterRules::Build();
  AttemptInputRequest request = Request("motion.set_tcp", "choose_tcp",
                                        {{"target", TargetValue()}, {"tcp", CanonicalValue(Object{{"kind", Text("current")}})}});
  request.derived_active_tcp_key = kKey;
  auto missing = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<NodeFailure>(missing));
  const auto *details = std::get<NodeFailure>(missing).error().details_as_program_node();
  ASSERT_NE(details, nullptr);
  ASSERT_NE(details->source_reference(), nullptr);
  EXPECT_EQ(details->source_reference()->value()->string_view(), kKey);
  bool declared = false;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(WriteEntry(*store, "robot", "arm", Entry(), declared)));
  auto resolved = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<AttemptInputs>(resolved));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(WriteEntry(*store, "robot", "arm", Entry("tip"), declared)));
  // The attempt keeps the value it captured.
  EXPECT_EQ(std::get<AttemptInputs>(resolved).blackboard.at("active_tcp"), Entry());
}

// KEEP-AS-REFERENCE test_active_tcp_values.py::test_set_tcp_accepts_a_tcp_entry_from_a_blackboard_key
TEST(ActiveTcpValuesReference, SetTcpAcceptsATcpEntryFromABlackboardKey) {
  auto store = ActiveTcpStore();
  const CatalogParameterRules &catalog = CatalogParameterRules::Build();
  bool declared = false;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(WriteEntry(*store, "robot", "arm", Entry(), declared)));
  AttemptInputRequest request = Request("motion.set_tcp", "choose_tcp", {{"target", TargetValue()}});
  request.value_sources.push_back(FromKey(request, "tcp", kKey, link::ProgramValueType::tcp_entry));
  auto resolved = ResolveAttemptInputs(*store, catalog, request);
  ASSERT_TRUE(std::holds_alternative<AttemptInputs>(resolved))
      << ErrorJson(std::get<NodeFailure>(resolved));
  // OD-499 (62) B4: the entry converts typed to the selector's `kind: entry`.
  Object selector = Entry().as_object();
  selector.emplace_back("kind", Text("entry"));
  EXPECT_EQ(Member(params::ToCanonicalValue(std::get<AttemptInputs>(resolved).parameters).as_object(), "tcp"),
            CanonicalValue(std::move(selector)));
}

}  // namespace
}  // namespace manyforge::program_engine::test
