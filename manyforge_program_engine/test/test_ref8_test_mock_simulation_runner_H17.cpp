// S2.8 Round H, batch H17: ports of manyforge_behavior/tests/test_mock_simulation_runner.py
// (rows 177-185). Ported here: 179 (a Halt while the first pause is still
// unanswered is sent after it, in order). Covered elsewhere, see the report:
// 178 and 182 in part (TheInitialPauseStatePrecedesTheFirstStart), 185
// (PauseRevisionsOnlyGrowAndAnUnchangedSnapshotIsNotResent). The END cases
// (177, 180, 181, 183) and the lost or unknown replies (177, 181, 183, 184)
// have no engine counterpart: the host owns the END, and the engine link
// answers every request once (D10).

#include "node_action_test_support.hpp"
#include "owner_rig_support.hpp"

#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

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

/// The Mock lane's run: the first leaf's START sends the run's first pause
/// (revision 1, unanswered until the test answers it).
[[nodiscard]] OwnerRig MockRig() {
  OwnerRigOptions options;
  options.mock_lane = true;
  options.claim_generation = 5U;
  return OwnerRig(RecoveryPolicy::kFail, false, {}, false, options);
}

// KEEP-AS-REFERENCE test_mock_simulation_runner.py::test_a_halt_during_the_first_starts_pause_send_is_sent
// (the ordering part): a Halt while the first pause (revision 1, paused
// false) has no reply is sent after it, as revision 2, paused true; an
// unchanged snapshot is not sent again. The runner's sender-thread race is
// not modelled: the engine is one event loop; one pause is in flight, the
// latest snapshot sent at its answer (OD-497 (29c), run_owner.cpp SendMockPause).
TEST(MockSimulationRunnerH17, AHaltWhileTheFirstPauseIsUnansweredIsSentAfterIt) {
  OwnerRig rig = MockRig();
  rig.Scope({}, {}, 2U, "halt");  // Halt while revision 1 has no reply.
  // OD-497 (29c): one pause in flight; the Halt's goes at revision 1's answer.
  EXPECT_EQ(Pauses(rig), (std::vector<Pause>{{"1", false, {}}}));
  rig.AnswerMockPauses();
  EXPECT_EQ(Pauses(rig), (std::vector<Pause>{{"1", false, {}}, {"2", true, {}}}));
  rig.Scope({}, {}, 2U, "halt");  // The same snapshot: nothing sent again.
  EXPECT_EQ(Pauses(rig), (std::vector<Pause>{{"1", false, {}}, {"2", true, {}}}));
}

}  // namespace
}  // namespace manyforge::program_engine::test
