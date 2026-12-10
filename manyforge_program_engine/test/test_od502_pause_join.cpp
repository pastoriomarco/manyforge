// OD-502 (61): a failure that arrives in a later frame than the first failure
// hold joins that hold; the pause Stop it causes is sent only for the
// components (groups) the first pause Stop did not cover (E12: one record
// per Stop; no repeated Stop of what is already stopped).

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

/// Both motions of the Parallel `all` hold their failures, each result in its
/// own settled frame (the second joins the pause the first made).
std::unique_ptr<OwnerRig> TwoFailuresInTurn(const std::vector<std::string> &arm_scope,
                                            const std::vector<std::string> &tool_scope) {
  OwnerRigOptions options;
  options.arm_policy = RecoveryPolicy::kPauseForOperator;
  options.arm_stop_scope = arm_scope;
  options.tool_stop_scope = tool_scope;
  auto rig = std::make_unique<OwnerRig>(RecoveryPolicy::kPauseForOperator, false,
                                        std::map<std::string, std::string, std::less<>>{}, false, options);
  for (const auto &node : kBoth) {
    rig->Accept(rig->Submit(node));
    PostFailedAssessment(*rig, rig->Submit(node));
  }
  rig->engine.Settle();
  for (const auto &node : kBoth) {
    rig->Arrive(rig->Submit(node), Failed(node));
    rig->engine.Settle();
  }
  return rig;
}

std::vector<std::vector<std::string>> StopGroupsSent(const OwnerRig &rig) {
  std::vector<std::vector<std::string>> out;
  for (const auto *stop : rig.Sent("stop_program_selection")) {
    std::vector<std::string> groups;
    for (const auto &group : Member(Member(stop->members, "request").as_object(), "group_ids").as_array())
      groups.push_back(group.as_string());
    out.push_back(std::move(groups));
  }
  return out;
}

// OD-502 (61), E12: the later failure joins the hold; its pause Stop names only
// the groups the first Stop did not cover.
TEST(OD502Item61, ALaterFailureStopsOnlyTheGroupsTheFirstPauseStopDidNotCover) {
  const auto rig = TwoFailuresInTurn({"arm"}, {"tools"});
  for (const auto &node : kBoth)
    EXPECT_TRUE(rig->owner->HoldsResult(MotionLeaf(node))) << node;
  EXPECT_EQ(StopGroupsSent(*rig), (std::vector<std::vector<std::string>>{{"arm"}, {"tools"}}));
}

TEST(OD502Item61, ALaterFailureInAlreadyStoppedGroupsSendsNoSecondStop) {
  const auto rig = TwoFailuresInTurn({"arm"}, {"arm"});
  for (const auto &node : kBoth)
    EXPECT_TRUE(rig->owner->HoldsResult(MotionLeaf(node))) << node;
  EXPECT_EQ(StopGroupsSent(*rig), (std::vector<std::vector<std::string>>{{"arm"}}));
  EXPECT_EQ(rig->owner->state(), RunState::kInterventionRequired);
}

}  // namespace
}  // namespace manyforge::program_engine::test
