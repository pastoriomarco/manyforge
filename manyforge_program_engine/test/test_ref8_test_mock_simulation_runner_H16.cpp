// S2.8 Round H, batch H16: ports of manyforge_behavior/tests/test_mock_simulation_runner.py
// (rows 165-176). Ported here: 166 (in part: the motion's script is not sent
// again once its parent ends the node; the END itself is host-owned) and 171
// and 172 (the refused pause: 171 is an engine divergence, its refused Resume
// is never sent again; 172 ports the "not retried" part, its unconfirmed
// report and log are an engine divergence). The lost-reply and unknown-reply
// cases (165, 170, 173, 174, 175, 176) and the host-owned END (167) have no
// engine counterpart and are classified in the report (S2.8-HANDOFF round H16).
// The runner's KernelClient wire, its uint64 codec and its Python port guard
// (169) do not exist in the engine.

#include "node_action_test_support.hpp"
#include "owner_rig_support.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] CanonicalValue Signal(const std::string &name = "ready") {
  return Obj({{"component_id", Text("io.1")}, {"signal_name", Text(name)}});
}

/// The reference's `_ROWS`: `ready` changes after 100 ms, `door` has no change.
[[nodiscard]] CanonicalValue Rows() {
  return Arr({Obj({{"signal", Signal("ready")},
                   {"start_value", Flag(false)},
                   {"change", Obj({{"after_ms", Int(100)}, {"value", Flag(true)}})}}),
              Obj({{"signal", Signal("door")}, {"start_value", Flag(true)}})});
}

[[nodiscard]] KeyDeclaration OutcomeKey() {
  return Key(NodeOutcomeKey("n1"), "string", KeyAccess::kRead, Text(std::string(kNodeOutcomeNone)));
}

/// test_ref_test_motion_automatic_retry.cpp `InterruptParameters` with the
/// reference's Mock rows (as in test_ref_test_mock_simulation_runner.cpp).
/// Move until signal has no automatic retry and no preempted_result
/// (node_parameters.fbs MotionMoveUntilSignalParameters).
[[nodiscard]] CanonicalValue::Object MotionParameters() {
  return {{"target", Target()},
          {"base_frame", Obj({{"component_id", Text("arm")}, {"frame_id", Text("base")}})},
          {"tcp_endpoint", Obj({{"kind", Text("default_of_target")}, {"target", Target()}})},
          {"goal", Pose()},
          {"velocity_scale", Num(1.0)},
          {"acceleration_scale", Num(1.0)},
          {"joint_position_tol_rad", Num(0.05)},
          {"translation_tol_m", Num(0.005)},
          {"rotation_tol_rad", Num(0.05)},
          {"planning_timeout_s", Num(2.0)},
          {"execution_timeout_s", Num(10.0)},
          {"cache_mode", Text("default")},
          {"stop_mode", Text("soft_on_path")},
          {"mock_simulation", Rows()}};
}

[[nodiscard]] const CanonicalValue *ScriptOf(const SentRequest &request) {
  for (const auto &[name, value] : request.members)
    if (name == "mock_simulation")
      return &value;
  return nullptr;
}

struct Pause {
  std::string run_revision;
  bool paused{false};
  std::vector<std::string> held;
  bool operator==(const Pause &) const = default;
};

/// The run's pause requests as the host received them, in order (the
/// reference's `set_mock_io_run_paused` envelopes).
[[nodiscard]] std::vector<Pause> Pauses(const OwnerRig &rig) {
  std::vector<Pause> pauses;
  for (const auto *request : rig.Sent("set_mock_io_run_paused")) {
    const auto &body = Member(request->members, "request").as_object();
    Pause pause{Member(body, "run_revision").as_string(), Member(body, "paused").as_bool(), {}};
    for (const auto &id : Member(body, "held_node_instance_ids").as_array())
      pause.held.push_back(id.as_string());
    pauses.push_back(std::move(pause));
  }
  return pauses;
}

[[nodiscard]] OwnerRig MockRig() {
  OwnerRigOptions options;
  options.mock_lane = true;
  options.claim_generation = 5U;
  return OwnerRig(RecoveryPolicy::kFail, false, {}, false, options);
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_parent_ending_a_waiting_node_stops_resends
// (the motion kind): once the parent ends a waiting node, its Mock script is
// never sent again. The END (`end_mock_io_node_simulation`) is not ported:
// the host ends a run's scripts itself (execution_host_engine_elements.cpp
// EndMock / EndRunMocks), so the engine sends no END.
TEST(MockSimulationRunnerH16, AWaitingMotionWhoseParentEndsSendsItsScriptOnce) {
  Rig rig({OutcomeKey()});
  rig.services.mock_lane = true;
  auto action = rig.Make("motion.move_until_signal", MotionParameters());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  ASSERT_NE(ScriptOf(context.Last()), nullptr);
  static_cast<void>(action->End(context));  // The parent ends the waiting node.
  std::size_t scripted = 0U;
  for (const auto &[ref, request] : context.sent) {
    static_cast<void>(ref);
    if (ScriptOf(request) != nullptr)
      ++scripted;
  }
  EXPECT_EQ(scripted, 1U);
}

// OD-470 (bd) H16 (replaces the runner's resend,
// test_mock_simulation_runner.py::test_a_refused_resume_is_resent_identically_without_a_new_revision):
// a refused Mock Resume is not sent again, and the run fails with the host's
// typed refusal (before: dropped silently, the Mock stayed halted).
TEST(MockSimulationRunnerH16, ARefusedResumeIsNotResentAndTheRunFailsWithTheHostsCode) {
  OwnerRig rig = MockRig();
  // OD-497 (29c): one pause in flight; each is answered before the next.
  rig.AnswerMockPauses();
  rig.Scope({}, {}, 2U, "halt");  // Halt: revision 2, paused.
  rig.AnswerMockPauses();
  rig.Scope({}, {}, 3U, "none");  // Resume: revision 3.
  const auto before = rig.Sent("set_mock_io_run_paused");
  ASSERT_EQ(before.size(), 3U);
  ASSERT_NE(before.back(), nullptr);
  rig.Refuse(before.back()->request_id, "stale_generation");
  rig.Scope({}, {}, 3U, "none");  // The same snapshot again: nothing is resent.
  EXPECT_EQ(Pauses(rig), (std::vector<Pause>{{"1", false, {}}, {"2", true, {}}, {"3", false, {}}}));
  // OD-520 (4): `reason_code` is set only when the outcome has no error;
  // the refusal is the status's `error`.
  EXPECT_EQ(Member(Member(rig.owner->StatusObject(), "error").as_object(), "code"), Text("stale_generation"));
  EXPECT_NE(rig.owner->state(), RunState::kRunning);
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_a_stale_pause_refusal_is_logged_and_not_retried
// (the "not retried" part). ENGINE DIVERGENCE, not ported here: the runner
// reports the refused pause as unconfirmed once and logs it ("stale"); the
// engine has no unconfirmed-pause report and no log of a refused pause
// (run_owner.cpp, `case Pending::For::kStopGroups: return;`).
TEST(MockSimulationRunnerH16, AStalePauseRefusalIsNotRetried) {
  OwnerRig rig = MockRig();  // The first pause (revision 1), sent with the first START.
  const auto sent = rig.Sent("set_mock_io_run_paused");
  ASSERT_EQ(sent.size(), 1U);
  ASSERT_NE(sent.front(), nullptr);
  rig.Refuse(sent.front()->request_id, "stale_generation");
  rig.Scope({}, {}, 2U, "none");  // An unchanged snapshot: nothing is sent again.
  EXPECT_EQ(Pauses(rig), (std::vector<Pause>{{"1", false, {}}}));
}

// OD-497 (29c): one Mock pause in flight; the snapshots that change while
// it is in flight are not sent, the latest goes at its answer (here the same
// as the one sent: nothing more), and the next change is sent at once.
TEST(MockSimulationRunnerH16, OnePauseInFlightAndTheLatestSnapshotGoesAtItsAnswer_OD497_29c) {
  OwnerRig rig = MockRig();  // The first pause (revision 1), in flight.
  ASSERT_EQ(rig.Sent("set_mock_io_run_paused").size(), 1U);
  rig.Scope({}, {}, 2U, "halt");
  rig.Scope({}, {}, 3U, "none");
  EXPECT_EQ(rig.Sent("set_mock_io_run_paused").size(), 1U);  // waiting for the answer
  rig.AnswerMockPauses();
  EXPECT_EQ(Pauses(rig), (std::vector<Pause>{{"1", false, {}}}));  // the latest is the one sent
  rig.Scope({}, {}, 4U, "halt");  // none in flight: sent at once
  rig.Scope({}, {}, 5U, "none");  // in flight again: due
  EXPECT_EQ(Pauses(rig), (std::vector<Pause>{{"1", false, {}}, {"2", true, {}}}));
  rig.AnswerMockPauses();
  EXPECT_EQ(Pauses(rig), (std::vector<Pause>{{"1", false, {}}, {"2", true, {}}, {"3", false, {}}}));
}

}  // namespace
}  // namespace manyforge::program_engine::test
