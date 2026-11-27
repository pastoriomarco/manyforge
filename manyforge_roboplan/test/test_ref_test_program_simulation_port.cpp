// OD-427: reference tests of manyforge_ros/tests/test_program_simulation_port.py
// and test_simulation_control.py, the host's half: the simulator element
// serves a `simulation_*` request on the Scenario's simulator component's
// clients (ISimulationRequests) with the runner's simulator port's results,
// codes and texts. The clients are a fake; their ROS half is
// test_ros_simulation_control.cpp.

#include "execution_host_simulation_requests.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend::host_detail::engine_elements {
namespace {

using Object = CanonicalValue::Object;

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

[[nodiscard]] const CanonicalValue *Find(const Object &object, const std::string_view name) {
  for (const auto &[key, value] : object)
    if (key == name) return &value;
  return nullptr;
}

[[nodiscard]] Object Value(const Answer &answer) {
  EXPECT_TRUE(std::holds_alternative<Object>(answer));
  return std::holds_alternative<Object>(answer) ? std::get<Object>(answer) : Object{};
}

[[nodiscard]] std::string Outcome(const Answer &answer) {
  const auto value = Value(answer);
  const auto *outcome = Find(value, "outcome");
  return outcome != nullptr && outcome->is_string() ? outcome->as_string() : std::string();
}

[[nodiscard]] std::pair<std::string, std::string> Error(const Answer &answer) {
  const auto value = Value(answer);
  const auto *error = Find(value, "terminal_error");
  if (error == nullptr || !error->is_object()) return {};
  return {error->find_object_member("code")->as_string(),
          error->find_object_member("message")->as_string()};
}

[[nodiscard]] CanonicalValue Numbers(std::vector<double> values) {
  CanonicalValue::Array rows;
  for (const double value : values) rows.emplace_back(value);
  return CanonicalValue(std::move(rows));
}

[[nodiscard]] Object EntityPose(Object pose) {
  return {{"entity", CanonicalValue("/World/Box")}, {"pose", CanonicalValue(std::move(pose))}};
}

// KEEP-AS-REFERENCE test_program_simulation_port.py::test_program_tasks_translate_all_four_nodes_without_blocking_ticks
TEST(ProgramSimulationPort, EachRequestReachesItsClientAndSucceeds) {
  FakeRequests requests;
  const std::stop_token none;
  EXPECT_EQ(Outcome(ServeSimulationRequest(&requests, "simulation_reset", {}, none)), "succeeded");
  EXPECT_EQ(Outcome(ServeSimulationRequest(&requests, "simulation_set_state",
                                           {{"state", CanonicalValue("play")}}, none)),
            "succeeded");
  EXPECT_EQ(Outcome(ServeSimulationRequest(&requests, "simulation_set_state",
                                           {{"state", CanonicalValue("pause")}}, none)),
            "succeeded");
  EXPECT_EQ(Outcome(ServeSimulationRequest(&requests, "simulation_step",
                                           {{"steps", CanonicalValue(3.0)}}, none)),
            "succeeded");
  EXPECT_EQ(Outcome(ServeSimulationRequest(
                &requests, "simulation_set_entity_pose",
                EntityPose({{"frame_id", CanonicalValue("world")},
                            {"position_m", Numbers({1.0, 0.0, 0.0})},
                            {"orientation_xyzw", Numbers({0.0, 0.0, 0.0, 1.0})}}),
                none)),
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
    const auto answer = ServeSimulationRequest(&requests, "simulation_reset", {}, {});
    EXPECT_EQ(Outcome(answer), "failed");
    EXPECT_EQ(Error(answer), (std::pair<std::string, std::string>{"simulation_control_failed", text}));
  }
  requests.answer = {false, ""};
  EXPECT_EQ(Error(ServeSimulationRequest(&requests, "simulation_reset", {}, {})).second,
            "simulator owner rejected the request");
}

// KEEP-AS-REFERENCE test_program_simulation_port.py::test_cancel_fences_late_results_and_context_cleanup_waits_for_settlement
// A cancel never withdraws the call: it settles, then its result is fenced.
TEST(ProgramSimulationPort, ACancelLetsTheCallSettleThenReportsInterrupted) {
  FakeRequests requests;
  std::stop_source cancel;
  requests.cancel_during_call = &cancel;
  const auto answer = ServeSimulationRequest(&requests, "simulation_reset", {}, cancel.get_token());
  EXPECT_EQ(requests.calls, std::vector<std::string>{"reset"});
  EXPECT_EQ(Outcome(answer), "interrupted");
  EXPECT_EQ(Error(answer), (std::pair<std::string, std::string>{
                               "simulation_request_cancelled",
                               "request result was fenced after Program cancellation"}));
}

// KEEP-AS-REFERENCE test_simulation_control.py::test_simulation_state_normalization
TEST(ProgramSimulationPort, TheTargetStateIsNormalized) {
  FakeRequests requests;
  for (const char *raw : {"STOPPED", " play ", "PLAYING", "pause"})
    EXPECT_EQ(Outcome(ServeSimulationRequest(&requests, "simulation_set_state",
                                             {{"state", CanonicalValue(raw)}}, {})),
              "succeeded");
  EXPECT_EQ(requests.calls, (std::vector<std::string>{"stopped", "playing", "playing", "paused"}));
}

// KEEP-AS-REFERENCE test_simulation_control.py::test_step_count_is_exact_and_bounded
TEST(ProgramSimulationPort, AStepCountOutsideItsBoundIsTheClientsRefusal) {
  FakeRequests requests;
  for (const CanonicalValue &steps : {CanonicalValue(false), CanonicalValue(0.0), CanonicalValue(-1.0),
                                      CanonicalValue(1'000'001.0), CanonicalValue(1.5), CanonicalValue("1")}) {
    const auto answer = ServeSimulationRequest(&requests, "simulation_step", {{"steps", steps}}, {});
    EXPECT_EQ(Error(answer), (std::pair<std::string, std::string>{
                                 "simulation_control_exception",
                                 "StepSimulation steps must be in [1, 1000000]"}));
  }
  EXPECT_TRUE(requests.calls.empty());
}

// KEEP-AS-REFERENCE test_simulation_control.py::test_reset_scope_and_entity_pose_normalization
TEST(ProgramSimulationPort, AnEntityPoseIsNormalized) {
  FakeRequests requests;
  ASSERT_EQ(Outcome(ServeSimulationRequest(
                &requests, "simulation_set_entity_pose",
                EntityPose({{"frame_id", CanonicalValue(" world ")},
                            {"position_m", Numbers({1.0, 2.5, 3.0})},
                            {"orientation_rpy_deg", Numbers({0.0, 0.0, 90.0})}}),
                {})),
            "succeeded");
  ASSERT_TRUE(requests.entity.has_value());
  EXPECT_EQ(requests.entity->frame_id, "world");
  EXPECT_EQ(requests.entity->position, (std::array<double, 3>{1.0, 2.5, 3.0}));
  EXPECT_NEAR(requests.entity->orientation_xyzw[2], std::sqrt(0.5), 1e-12);
  EXPECT_NEAR(requests.entity->orientation_xyzw[3], std::sqrt(0.5), 1e-12);
  ASSERT_EQ(Outcome(ServeSimulationRequest(
                &requests, "simulation_set_entity_pose",
                EntityPose({{"frame_id", CanonicalValue("world")},
                            {"position_m", Numbers({0.0, 0.0, 0.0})},
                            {"orientation_xyzw", Numbers({0.0, 0.0, 0.0, 2.0})}}),
                {})),
            "succeeded");
  EXPECT_EQ(requests.entity->orientation_xyzw, (std::array<double, 4>{0.0, 0.0, 0.0, 1.0}));
}

// KEEP-AS-REFERENCE test_simulation_control.py::test_entity_pose_normalization_rejects_invalid_values
TEST(ProgramSimulationPort, AnInvalidEntityPoseIsTheClientsRefusal) {
  const auto refused = [](Object pose) {
    FakeRequests requests;
    const auto answer =
        ServeSimulationRequest(&requests, "simulation_set_entity_pose", EntityPose(std::move(pose)), {});
    EXPECT_TRUE(requests.calls.empty());
    const auto [code, message] = Error(answer);
    EXPECT_EQ(code, "simulation_control_exception");
    return message;
  };
  EXPECT_EQ(refused({}), "SetEntityState pose.frame_id is required");
  EXPECT_EQ(refused({{"frame_id", CanonicalValue("world")}, {"position_m", Numbers({1.0, 2.0})}}),
            "SetEntityState pose.position_m must have length 3");
  EXPECT_EQ(refused({{"frame_id", CanonicalValue("world")}, {"position_m", Numbers({1.0, 2.0, 3.0})}}),
            "SetEntityState pose must include orientation_xyzw or orientation_rpy_deg");
  CanonicalValue::Array flagged{CanonicalValue(true), CanonicalValue(0.0), CanonicalValue(0.0)};
  EXPECT_EQ(refused({{"frame_id", CanonicalValue("world")},
                     {"position_m", CanonicalValue(std::move(flagged))},
                     {"orientation_xyzw", Numbers({0.0, 0.0, 0.0, 1.0})}}),
            "SetEntityState pose.position_m[0] must be a numeric value, not text or boolean");
  EXPECT_EQ(refused({{"frame_id", CanonicalValue("world")},
                     {"position_m", Numbers({0.0, 0.0, 0.0})},
                     {"orientation_xyzw", Numbers({0.0, 0.0, 0.0, 0.0})}}),
            "orientation quaternion must have finite nonzero norm");
}

// OD-427: a Scenario without a simulator component has no clients; the
// engine refuses such a run at start, so this answer is a typed refusal.
TEST(ProgramSimulationPort, NoSimulatorComponentIsARefusal) {
  const auto answer = ServeSimulationRequest(nullptr, "simulation_reset", {}, {});
  ASSERT_TRUE(std::holds_alternative<LinkError>(answer));
  EXPECT_EQ(std::get<LinkError>(answer).code, "program_runtime_owner_unavailable");
}

}  // namespace
}  // namespace manyforge::roboplan_backend::host_detail::engine_elements
