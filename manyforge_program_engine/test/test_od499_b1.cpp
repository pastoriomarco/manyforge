// OD-499 (61) (S9b row B1): while the tree is stopped by a failure hold, the
// branches already holding a judged result still step, so every failure that
// arrived is held at once (E1: timing never changes meaning; E11). Before
// the fix Run::Advance returned at once while the tree was not scheduled, so
// a failure that came in a later frame than the first one (each frame is one
// step since OD-470 (aw), also within one turn) stayed queued, unheld, until
// the first hold was resolved.

#include "owner_rig_support.hpp"
#include "real_producer_fixtures.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

const std::vector<std::string> kBoth{"arm_move", "tool_move"};

/// The failed operation's F4 row (closable): the host's F4 row (its
/// producer's fixture) with the failed operation and its assessment.
void PostFailedAssessment(OwnerRig &rig, const std::uint64_t request) {
  const auto id = IntegerValue(static_cast<std::int64_t>(request));
  PostFact(rig.engine, "operation_assessment", {{"request_id", id}},
           test_fixtures::L1FixtureValue("operation_assessment_pending",
           {{"operation", Obj({{"state", Text("failed")}, {"stop_event_id", IntegerValue(0)}, {"operation_id", id},
                               {"operation_revision", IntegerValue(2)},
                               {"participants", Arr({Obj({{"state", Text("failed")},
                                                          {"resources", Arr({Text("arm")})},
                                                          {"terminal_fact", Obj({{"kind", Text("local_failure")},
                                                                                 {"effect", Text("no_effect")}})}})})}})},
            {"operation_id", id},
            {"recovery_assessment", Obj({{"recovery_class", Text("none")},
                                         {"status", Text("action_required")},
                                         {"execution_state", Text("Failed")},
                                         {"eligible_close", CanonicalValue(true)},
                                         {"assessment_revision", IntegerValue(4)},
                                         {"control_command_epoch", IntegerValue(1)},
                                         {"execution_id", IntegerValue(9)},
                                         {"allowed_actions", Arr({})}})},
            {"recovery_participants", Arr({})},
            {"resident", CanonicalValue(true)}}));
}

Object Failed(const std::string &node) {
  return {{"outcome", Text("failed")},
          {"terminal_error", Obj({{"code", Text("planning_failed")},
                                  {"message", Text("no path for " + node)},
                                  {"details", Obj({})}})}};
}

/// Both motions of the Parallel `all` hold their failures; `one_frame`
/// delivers both results before the loop settles, otherwise each settled.
std::unique_ptr<OwnerRig> TwoFailures(const bool one_frame) {
  OwnerRigOptions options;
  options.arm_policy = RecoveryPolicy::kPauseForOperator;
  options.arm_stop_scope = std::vector<std::string>{"arm"};
  options.tool_stop_scope = std::vector<std::string>{"tools"};
  auto rig = std::make_unique<OwnerRig>(RecoveryPolicy::kPauseForOperator, false,
                                        std::map<std::string, std::string, std::less<>>{}, false, options);
  for (const auto &node : kBoth) {
    rig->Accept(rig->Submit(node));
    PostFailedAssessment(*rig, rig->Submit(node));
  }
  rig->engine.Settle();
  for (const auto &node : kBoth) {
    rig->Arrive(rig->Submit(node), Failed(node));
    if (!one_frame)
      rig->engine.Settle();  // the next failure comes after the first is held
  }
  rig->engine.Settle();
  return rig;
}

TEST(OD499Item61, EveryArrivedFailureIsHeldAtOnceWhateverFrameItCameIn) {
  for (const bool one_frame : {true, false}) {
    const auto rig = TwoFailures(one_frame);
    EXPECT_EQ(rig->owner->state(), RunState::kInterventionRequired) << one_frame;
    for (const auto &node : kBoth)
      EXPECT_TRUE(rig->owner->HoldsResult(MotionLeaf(node))) << node << " one_frame=" << one_frame;
    // Each hold's pause Stop: its groups are stopped (the second's with it).
    std::set<std::string> stopped;
    for (const auto *stop : rig->Sent("stop_program_selection"))
      for (const auto &group : Member(Member(stop->members, "request").as_object(), "group_ids").as_array())
        stopped.insert(group.as_string());
    EXPECT_TRUE(stopped.contains("arm")) << one_frame;
    EXPECT_TRUE(stopped.contains("tools")) << one_frame;
    for (const auto *stop : rig->Sent("stop_program_selection"))
      rig->engine.Answer(stop->request_id);
    rig->engine.Settle();
    rig->Scope({"arm_move", "tool_move"}, {}, 3U);
    EXPECT_EQ(rig->owner->Offers().size(), 2U) << one_frame;
  }
}

}  // namespace
}  // namespace manyforge::program_engine::test
