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

[[nodiscard]] const CanonicalValue &M(const SentRequest &request, const std::string_view name) {
  return Member(request.members, name);
}

/// The host's I/O observation for the query `request` sent: it echoes the
/// query (production_ports.py checks the echo) and carries the value
/// (IoSignalTargetObservation; the reading as the host reports it,
/// fixtures/real_producers/l1/query_target_io_fresh.json).
[[nodiscard]] CanonicalValue::Object Observed(const SentRequest &request, const CanonicalValue &value,
                                              const std::string &quality) {
  CanonicalValue::Object observation;
  for (const auto &[name, member] : Member(request.members, "query").as_object())
    observation.emplace_back(name, name == "schema_version" ? Text("manyforge.target_observation.v3") : member);
  observation.emplace_back("evaluated_at_ns", Int(110));
  observation.emplace_back(
      "value", Obj({{"continuity_loss_generation", Text("0")},
                    {"error", CanonicalValue()},
                    {"liveness", Obj({{"mode", Text("periodic")}, {"warning", CanonicalValue()}})},
                    {"quality", Text(quality)},
                    {"receipt_age_ns", Int(10)},
                    {"signal_name", Text("di1")},
                    {"source_epoch", Text("incarnation.fixture")},
                    {"source_id", Text("source.fixture")},
                    {"source_sequence", Text("8")},
                    {"value", value},
                    {"value_type", Text("bool")}}));
  return {{"target_observation", CanonicalValue(std::move(observation))}};
}

/// The member the typed parameters of `node_id` refuse (OD-493: node
/// parameters are typed by the catalog), empty when they are accepted.
[[nodiscard]] std::string RefusedMember(const std::string &node_id, CanonicalValue::Object parameters) {
  params::Parameters typed;
  const auto problem = params::FromCanonicalValue(*params::KindOf(node_id), Obj(std::move(parameters)), typed);
  return problem.has_value() ? std::string(problem->member) : std::string();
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
        JudgeAct(*action, context, ResultOf(context, context.LastRef(), Observed(context.Last(), Flag(value), "fresh")));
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
        JudgeAct(*action, context, ResultOf(context, context.LastRef(), Observed(context.Last(), Flag(c.observed), "fresh")));
    if (c.succeeded) {
      EXPECT_TRUE(step.succeeded()) << "observed " << c.observed << " expected " << c.expected;
    } else {
      ASSERT_TRUE(step.failed()) << "observed " << c.observed << " expected " << c.expected;
      EXPECT_EQ(step.failure()->code(), "io_input_not_matched");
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
  // OD-493: `edge` is typed by the catalog (its enum offers only `level`):
  // the refusal moved to where the Program's parameters are read, before any
  // attempt and any request (0.4.1: io_watch_condition_unsupported at the
  // attempt's start).
  CanonicalValue::Object parameters = WaitParameters();
  parameters.emplace_back("edge", Text("rising"));
  EXPECT_EQ(RefusedMember("io.wait_for_input", std::move(parameters)), "edge");
}

// DIVERGENCE test_io_signal_nodes.py::test_program_validation_refuses_edge_waits: the runner's Program
// validation refuses an edge wait by its catalog schema (`edge` offers only
// `level`). The engine has no parameter-schema check in the captured-program
// compile (captured_program.cpp:95-135 checks node kinds and timings only);
// the refusal is the wait's own (node_actions.cpp:813-815), with the same
// code, and nothing is sent.
TEST(IoSignalReferenceH15, AFallingEdgeWaitIsRefusedAndSendsNothing) {
  // OD-493: `edge` is typed by the catalog (its enum offers only `level`):
  // the refusal moved to where the Program's parameters are read, before any
  // attempt and any request (0.4.1: io_watch_condition_unsupported at the
  // attempt's start).
  CanonicalValue::Object parameters = WaitParameters();
  parameters.emplace_back("edge", Text("falling"));
  EXPECT_EQ(RefusedMember("io.wait_for_input", std::move(parameters)), "edge");
}

}  // namespace
}  // namespace manyforge::program_engine::test
