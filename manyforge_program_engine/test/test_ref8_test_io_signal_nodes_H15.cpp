// S2.8 Round H (batch H15): reference cases of
// manyforge_behavior/tests/test_io_signal_nodes.py ported to the engine's
// I/O node actions (node_actions.cpp ReadInputAction, WaitForInputAction).
// The runner's pre-reads, per-tick quality, lost-reply and scope-release
// mechanics have no engine equivalent (the report says which and why); the
// cases here keep the expectation of the runner where the engine has one.

#include "node_action_test_support.hpp"

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] CanonicalValue Signal() {
  return Obj({{"component_id", Text("plc")}, {"signal_name", Text("di1")}});
}

[[nodiscard]] const CanonicalValue &M(const OutgoingRequest &request, const std::string_view name) {
  return Member(request.members, name);
}

/// The host's I/O observation for the query `request` sent: it echoes the
/// query (production_ports.py checks the echo) and carries the value.
[[nodiscard]] CanonicalValue::Object Observed(const OutgoingRequest &request, const CanonicalValue &value,
                                              const std::string &quality) {
  CanonicalValue::Object observation;
  for (const auto &[name, member] : Member(request.members, "query").as_object())
    observation.emplace_back(name, name == "schema_version" ? Text("manyforge.target_observation.v3") : member);
  observation.emplace_back("value", Obj({{"value", value}, {"quality", Text(quality)}}));
  return {{"target_observation", CanonicalValue(std::move(observation))}};
}

[[nodiscard]] CanonicalValue::Object WaitParameters() {
  return {{"signal", Signal()}, {"expected_value", Flag(true)}};
}

// --- get_input / check_input ---

// KEEP-AS-REFERENCE test_io_signal_nodes.py::test_fresh_get_input_returns_the_exact_boolean (both values):
// one query for the exact signal; a fresh boolean is written to its key as
// the exact value. The query's members are the reference's four, and only
// those.
TEST(IoSignalReferenceH15, FreshGetInputWritesTheExactBoolean) {
  for (const bool value : {true, false}) {
    Rig rig({Key("part", "bool")});
    auto action = rig.Make("io.get_input", {{"signal", Signal()}, {"output_key", Text("part")}});
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    const auto &query = M(context.Last(), "query").as_object();
    EXPECT_EQ(query.size(), 4U);
    EXPECT_EQ(Member(query, "schema_version"), Text("manyforge.target_observation_query.v3"));
    EXPECT_EQ(Member(query, "program_binding_id"), Text("binding-1"));
    EXPECT_EQ(Member(query, "kind"), Text("io_signal"));
    EXPECT_EQ(Member(query, "signal"), Signal());
    const LeafStep done =
        action->Resume(context, ResultOf(context.LastRef(), Observed(context.Last(), Flag(value), "fresh")));
    ASSERT_TRUE(done.succeeded()) << "value " << value;
    EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("part")), Flag(value));
    EXPECT_EQ(context.sent.size(), 1U);  // one read, never a second
  }
}

// KEEP-AS-REFERENCE test_io_signal_nodes.py::test_fresh_check_input_compares_once (the four
// combinations): one query; a matching fresh value succeeds, a mismatch
// fails io_input_not_matched; the comparison is never repeated.
TEST(IoSignalReferenceH15, FreshCheckInputComparesOnce) {
  struct Case {
    bool observed;
    bool expected;
    bool succeeded;
  };
  for (const Case c : {Case{true, true, true}, Case{false, false, true}, Case{true, false, false},
                       Case{false, true, false}}) {
    Rig rig;
    auto action = rig.Make("io.check_input", {{"signal", Signal()}, {"expected_value", Flag(c.expected)}});
    auto context = rig.Context();
    ASSERT_TRUE(action->Enter(context).running());
    ASSERT_EQ(context.sent.size(), 1U);
    const LeafStep step =
        action->Resume(context, ResultOf(context.LastRef(), Observed(context.Last(), Flag(c.observed), "fresh")));
    if (c.succeeded) {
      EXPECT_TRUE(step.succeeded()) << "observed " << c.observed << " expected " << c.expected;
    } else {
      ASSERT_TRUE(step.failed()) << "observed " << c.observed << " expected " << c.expected;
      EXPECT_EQ(step.failure()->code, "io_input_not_matched");
    }
    EXPECT_EQ(context.sent.size(), 1U);
  }
}

// --- The watch (io.wait_for_input): edge conditions ---

// DIVERGENCE test_io_signal_nodes.py::test_an_edge_wait_is_refused_at_run_preparation: the runner refuses
// `edge: rising` at bind (run preparation). The engine refuses it at attempt
// start with the same code (node_actions.cpp:813-815, `edge must be level or
// edge`), before any request is sent. The test keeps the reference's code and
// its "nothing registered" outcome; the timing is the engine's.
TEST(IoSignalReferenceH15, AnEdgeWaitIsRefusedBeforeAnyRequest) {
  Rig rig;
  CanonicalValue::Object parameters = WaitParameters();
  parameters.emplace_back("edge", Text("rising"));
  auto action = rig.Make("io.wait_for_input", std::move(parameters));
  auto context = rig.Context();
  const LeafStep refused = action->Enter(context);
  ASSERT_TRUE(refused.failed());
  EXPECT_EQ(refused.failure()->code, "io_watch_condition_unsupported");
  EXPECT_TRUE(context.sent.empty());
}

// DIVERGENCE test_io_signal_nodes.py::test_program_validation_refuses_edge_waits: the runner's Program
// validation refuses an edge wait by its catalog schema (`edge` offers only
// `level`). The engine has no parameter-schema check in the captured-program
// compile (captured_program.cpp:95-135 checks node kinds and timings only);
// the refusal is the wait's own (node_actions.cpp:813-815), with the same
// code, and nothing is sent.
TEST(IoSignalReferenceH15, AFallingEdgeWaitIsRefusedAndSendsNothing) {
  Rig rig;
  CanonicalValue::Object parameters = WaitParameters();
  parameters.emplace_back("edge", Text("falling"));
  auto action = rig.Make("io.wait_for_input", std::move(parameters));
  auto context = rig.Context();
  const LeafStep refused = action->Enter(context);
  ASSERT_TRUE(refused.failed());
  EXPECT_EQ(refused.failure()->code, "io_watch_condition_unsupported");
  EXPECT_TRUE(context.sent.empty());
  EXPECT_TRUE(rig.after.requests.empty());
}

}  // namespace
}  // namespace manyforge::program_engine::test
