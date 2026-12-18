// OD-427: reference tests of manyforge_ros/tests/test_program_simulation_port.py
// and test_simulation_control.py, the host's half: the simulator element
// serves a `simulation_*` request on the Scenario's simulator component's
// clients (ISimulationRequests) with the runner's simulator port's results,
// codes and texts. The clients are a fake; their ROS half is
// test_ros_simulation_control.cpp.

#include "execution_host_simulation_requests.hpp"

#include <flatbuffers/flatbuffers.h>
#include <gtest/gtest.h>
#include <manyforge_link_schema/l1_generated.h>
#include <manyforge_link_schema/l1_values_generated.h>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <array>
#include <cmath>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::roboplan_backend::host_detail::engine_elements {
namespace {

using Fbb = flatbuffers::FlatBufferBuilder;
using flatbuffers::Offset;
using Row = link::L1Request;
using Answer = std::variant<SimulationEnd, core::ErrorDTO>;

class FakeRequests final : public ISimulationRequests {
 public:
  SimulationRequestResult RequestReset() override {
    calls.emplace_back("reset");
    return Settle();
  }
  SimulationRequestResult RequestState(const SimulationState state) override {
    calls.emplace_back(state == SimulationState::kPlaying ? "playing"
                       : state == SimulationState::kPaused ? "paused"
                                                            : "stopped");
    return Settle();
  }
  SimulationRequestResult RequestStep(const std::uint64_t steps) override {
    calls.emplace_back("step " + std::to_string(steps));
    return Settle();
  }
  SimulationRequestResult RequestEntityState(const SimulationEntityState &state) override {
    calls.emplace_back("entity " + state.entity);
    entity = state;
    return Settle();
  }

  SimulationRequestResult answer{true, {}};
  std::vector<std::string> calls;
  std::optional<SimulationEntityState> entity;
  /// Requested while the call runs (a cancel that arrives mid-call).
  std::stop_source *cancel_during_call{nullptr};

 private:
  SimulationRequestResult Settle() {
    if (cancel_during_call != nullptr) cancel_during_call->request_stop();
    return answer;
  }
};

/// One simulator request of row `row`, its typed body as the engine sends
/// it (l1_values.fbs `Simulation*Members`), served on `requests`.
Answer Serve(ISimulationRequests *requests, const Row row, const std::function<Offset<void>(Fbb &)> &body = {},
             const std::stop_token &cancel = {}) {
  Fbb b;
  b.Finish(body ? body(b) : Offset<void>(b.EndTable(b.StartTable())));
  return ServeSimulationRequest(requests, row, flatbuffers::GetRoot<flatbuffers::Table>(b.GetBufferPointer()),
                                cancel);
}
std::function<Offset<void>(Fbb &)> State(const link::SimulationStateRequest state) {
  return [state](Fbb &b) { return link::CreateSimulationSetStateMembers(b, state).Union(); };
}
std::function<Offset<void>(Fbb &)> Steps(const std::uint64_t steps) {
  return [steps](Fbb &b) { return link::CreateSimulationStepMembers(b, steps).Union(); };
}

/// The pose members (absent orientation vectors stay absent).
struct Pose {
  std::string frame_id;
  std::vector<double> position_m;
  std::optional<std::vector<double>> orientation_xyzw;
  std::optional<std::vector<double>> orientation_rpy_deg;
};
std::function<Offset<void>(Fbb &)> EntityPose(Pose pose) {
  return [pose = std::move(pose)](Fbb &b) {
    const auto entity = b.CreateString("/World/Box");
    const auto frame = b.CreateString(pose.frame_id);
    const auto position = b.CreateVector(pose.position_m);
    const auto xyzw = pose.orientation_xyzw ? b.CreateVector(*pose.orientation_xyzw) : 0;
    const auto rpy = pose.orientation_rpy_deg ? b.CreateVector(*pose.orientation_rpy_deg) : 0;
    const auto written = link::CreateSimulatorPose(b, frame, position, xyzw, rpy);
    return link::CreateSimulationSetEntityPoseMembers(b, entity, written).Union();
  };
}

[[nodiscard]] const SimulationEnd *End(const Answer &answer) {
  EXPECT_TRUE(std::holds_alternative<SimulationEnd>(answer));
  return std::get_if<SimulationEnd>(&answer);
}

[[nodiscard]] std::string Outcome(const Answer &answer) {
  const auto *end = End(answer);
  return end != nullptr ? std::string(link::EnumNameSimulationOutcome(end->outcome)) : std::string();
}

/// The terminal error, typed: its code, its reason's name and its outside
/// text (each empty when absent).
using Terminal = std::tuple<std::string, std::string, std::string>;
[[nodiscard]] Terminal Error(const Answer &answer) {
  const auto *end = End(answer);
  if (end == nullptr || !end->terminal_error) return {};
  const auto &error = *end->terminal_error;
  return {error.code,
          error.reason ? std::string(link::EnumNameErrorReason(*error.reason)) : std::string(),
          error.external_text ? error.external_text->text : std::string()};
}

// KEEP-AS-REFERENCE test_program_simulation_port.py::test_program_tasks_translate_all_four_nodes_without_blocking_ticks
TEST(ProgramSimulationPort, EachRequestReachesItsClientAndSucceeds) {
  FakeRequests requests;
  EXPECT_EQ(Outcome(Serve(&requests, Row::simulator_simulation_reset)), "succeeded");
  EXPECT_EQ(Outcome(Serve(&requests, Row::simulator_simulation_set_state, State(link::SimulationStateRequest::play))),
            "succeeded");
  EXPECT_EQ(Outcome(Serve(&requests, Row::simulator_simulation_set_state, State(link::SimulationStateRequest::pause))),
            "succeeded");
  EXPECT_EQ(Outcome(Serve(&requests, Row::simulator_simulation_step, Steps(3U))), "succeeded");
  EXPECT_EQ(Outcome(Serve(&requests, Row::simulator_simulation_set_entity_pose,
                          EntityPose({"world", {1.0, 0.0, 0.0}, std::vector<double>{0.0, 0.0, 0.0, 1.0}, {}}))),
            "succeeded");
  EXPECT_EQ(requests.calls, (std::vector<std::string>{"reset", "playing", "paused", "step 3",
                                                      "entity /World/Box"}));
}

// KEEP-AS-REFERENCE test_simulation_control.py::test_simulation_control_surfaces_typed_owner_failure
// The client's text is the node's message, `simulation_control_failed`.
TEST(ProgramSimulationPort, AClientFailureIsSimulationControlFailedWithItsText) {
  FakeRequests requests;
  for (const std::string &text : {std::string("4: reset rejected"),
                                 std::string("ResetSimulation service not available"),
                                 std::string("simulation_interfaces response timed out")}) {
    requests.answer = {false, text};
    const auto answer = Serve(&requests, Row::simulator_simulation_reset);
    EXPECT_EQ(Outcome(answer), "failed");
    EXPECT_EQ(Error(answer), (Terminal{"simulation_control_failed", "", text}));
  }
  requests.answer = {false, ""};
  EXPECT_EQ(Error(Serve(&requests, Row::simulator_simulation_reset)),
            (Terminal{"simulation_control_failed", "simulator_owner_rejected_without_text", ""}));
}

// A ManyForge typed error the request failed on (the graph watch's
// ros_graph_watch_failed) is the refusal's typed cause (C18), not text.
TEST(ProgramSimulationPort, ATypedClientFailureIsSimulationControlFailedWithItsCause) {
  FakeRequests requests;
  auto cause = core::MakeError(core::error_codes::kRosGraphWatchFailed);
  cause.producer = "kernel";
  requests.answer = {false, {}, std::move(cause)};
  const auto answer = Serve(&requests, Row::simulator_simulation_reset);
  EXPECT_EQ(Outcome(answer), "failed");
  EXPECT_EQ(Error(answer), (Terminal{"simulation_control_failed", "", ""}));
  const auto *end = End(answer);
  ASSERT_NE(end, nullptr);
  ASSERT_TRUE(end->terminal_error.has_value());
  ASSERT_NE(end->terminal_error->cause, nullptr);
  EXPECT_EQ(end->terminal_error->cause->code, "ros_graph_watch_failed");
  EXPECT_EQ(end->terminal_error->cause->producer, "kernel");
}

// KEEP-AS-REFERENCE test_program_simulation_port.py::test_cancel_fences_late_results_and_context_cleanup_waits_for_settlement
// A cancel never withdraws the call: it settles, then its result is fenced.
TEST(ProgramSimulationPort, ACancelLetsTheCallSettleThenReportsInterrupted) {
  FakeRequests requests;
  std::stop_source cancel;
  requests.cancel_during_call = &cancel;
  const auto answer = Serve(&requests, Row::simulator_simulation_reset, {}, cancel.get_token());
  EXPECT_EQ(requests.calls, std::vector<std::string>{"reset"});
  EXPECT_EQ(Outcome(answer), "interrupted");
  EXPECT_EQ(Error(answer), (Terminal{"simulation_request_cancelled", "", ""}));
}

// CHANGED-BY C7 (shared.fbs:2466 `enum SimulationStateRequest : ubyte { play, pause }`)
// test_simulation_control.py::test_simulation_state_normalization: the text
// cases "STOPPED", " play " and "PLAYING" are inexpressible (no text state on
// the typed L1; no stop state in the enum); "pause" is kept as the typed
// pause. The target state is typed (shared.fbs SimulationStateRequest: play | pause;
// the engine writes nothing else), so the text normalization of 0.4.0 is the
// schema's: each typed state reaches its client as its state.
TEST(ProgramSimulationPort, TheTargetStateIsNormalized) {
  FakeRequests requests;
  for (const auto state : {link::SimulationStateRequest::play, link::SimulationStateRequest::pause,
                           link::SimulationStateRequest::play})
    EXPECT_EQ(Outcome(Serve(&requests, Row::simulator_simulation_set_state, State(state))), "succeeded");
  EXPECT_EQ(requests.calls, (std::vector<std::string>{"playing", "paused", "playing"}));
}

// CHANGED-BY C7 (l1_values.fbs:238-240 `SimulationStepMembers.steps:ulong`)
// test_simulation_control.py::test_step_count_is_exact_and_bounded: the cases
// false, -1, 1.5 and "1" are inexpressible as a `ulong`; 0 and 1000001 are
// kept, and the bounds 1 and 1000000 are added as served. The count is a typed `ulong` (l1_values.fbs SimulationStepMembers): what is
// left to refuse is a count outside [1, 1000000].
TEST(ProgramSimulationPort, AStepCountOutsideItsBoundIsTheClientsRefusal) {
  FakeRequests requests;
  for (const std::uint64_t steps : {std::uint64_t{0U}, std::uint64_t{1'000'001U}}) {
    const auto answer = Serve(&requests, Row::simulator_simulation_step, Steps(steps));
    EXPECT_EQ(Outcome(answer), "failed");
    EXPECT_EQ(Error(answer), (Terminal{"simulation_control_exception",
                                       "simulation_steps_out_of_range", ""}));
  }
  EXPECT_TRUE(requests.calls.empty());
  // The bounds themselves are served.
  EXPECT_EQ(Outcome(Serve(&requests, Row::simulator_simulation_step, Steps(1U))), "succeeded");
  EXPECT_EQ(Outcome(Serve(&requests, Row::simulator_simulation_step, Steps(1'000'000U))), "succeeded");
  EXPECT_EQ(requests.calls, (std::vector<std::string>{"step 1", "step 1000000"}));
}

// KEEP-AS-REFERENCE test_simulation_control.py::test_reset_scope_and_entity_pose_normalization
TEST(ProgramSimulationPort, AnEntityPoseIsNormalized) {
  FakeRequests requests;
  ASSERT_EQ(Outcome(Serve(&requests, Row::simulator_simulation_set_entity_pose,
                          EntityPose({" world ", {1.0, 2.5, 3.0}, {}, std::vector<double>{0.0, 0.0, 90.0}}))),
            "succeeded");
  ASSERT_TRUE(requests.entity.has_value());
  EXPECT_EQ(requests.entity->frame_id, "world");
  EXPECT_EQ(requests.entity->position, (std::array<double, 3>{1.0, 2.5, 3.0}));
  EXPECT_NEAR(requests.entity->orientation_xyzw[2], std::sqrt(0.5), 1e-12);
  EXPECT_NEAR(requests.entity->orientation_xyzw[3], std::sqrt(0.5), 1e-12);
  ASSERT_EQ(Outcome(Serve(&requests, Row::simulator_simulation_set_entity_pose,
                          EntityPose({"world", {0.0, 0.0, 0.0}, std::vector<double>{0.0, 0.0, 0.0, 2.0}, {}}))),
            "succeeded");
  EXPECT_EQ(requests.entity->orientation_xyzw, (std::array<double, 4>{0.0, 0.0, 0.0, 1.0}));
}

// CHANGED-BY C7 (l1_values.fbs:248 `SimulatorPose.position_m:[double]`)
// test_simulation_control.py::test_entity_pose_normalization_rejects_invalid_values:
// the case position_m [true, 0, 0] ("must be a numeric value, not text or
// boolean") is inexpressible; the other four cases are kept.
// (a position given as text or boolean is no typed `[double]`: the schema
// refuses it before the host.)
TEST(ProgramSimulationPort, AnInvalidEntityPoseIsTheClientsRefusal) {
  const auto refused = [](Pose pose) {
    FakeRequests requests;
    const auto answer = Serve(&requests, Row::simulator_simulation_set_entity_pose, EntityPose(std::move(pose)));
    EXPECT_TRUE(requests.calls.empty());
    EXPECT_EQ(Outcome(answer), "failed");
    const auto [code, reason, text] = Error(answer);
    EXPECT_EQ(code, "simulation_control_exception");
    EXPECT_EQ(text, "");
    return reason;
  };
  EXPECT_EQ(refused({"", {}, {}, {}}), "simulation_frame_id_missing");
  EXPECT_EQ(refused({"world", {1.0, 2.0}, {}, {}}), "simulation_position_length_invalid");
  EXPECT_EQ(refused({"world", {1.0, 2.0, 3.0}, {}, {}}), "simulation_orientation_missing");
  EXPECT_EQ(refused({"world", {0.0, 0.0, 0.0}, std::vector<double>{0.0, 0.0, 0.0, 0.0}, {}}),
            "simulation_quaternion_invalid");
}

// OD-427: a Scenario without a simulator component has no clients; the
// engine refuses such a run at start, so this answer is a typed refusal.
TEST(ProgramSimulationPort, NoSimulatorComponentIsARefusal) {
  const auto answer = Serve(nullptr, Row::simulator_simulation_reset);
  ASSERT_TRUE(std::holds_alternative<core::ErrorDTO>(answer));
  EXPECT_EQ(std::get<core::ErrorDTO>(answer).code, "program_runtime_owner_unavailable");
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail::engine_elements
