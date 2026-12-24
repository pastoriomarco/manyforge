// S2.8 Round H (batch H19): reference cases 195 and 196 of
// manyforge_behavior/tests/test_program_run_owner.py, ported on the engine's
// run owner with OwnerRig (two motion nodes in groups arm and tools). Expected
// results kept; the runner's owner calls, reads and tick are re-expressed as
// the pushed scope facts and host answers. The lost-reply and key-resend
// cases of this file are "no equivalent" (the engine link answers every
// request once; see the batch report).

#include "owner_rig_support.hpp"

#include <cstdint>
#include <set>
#include <string>

namespace manyforge::program_engine::test {
namespace {

const std::set<std::string> kBoth{"arm_move", "tool_move"};

}  // namespace

// KEEP-AS-REFERENCE test_late_stop_reply_preserves_a_completed_run_projection:
// a Program Stop whose scope arrives after the run completed changes nothing:
// the run stays succeeded at its revision, with its completed end and no
// active operation. (Omitted: the Stop's own reply carrying the projection;
// the engine has no Stop reply, its projection is the pushed run state.)
TEST(ProgramRunOwnerRef8, ALateStopAfterCompletionKeepsTheCompletedProjection) {
  OwnerRig rig;
  rig.Result(rig.Submit("arm_move"), {{"outcome", Text("succeeded")}});
  rig.Result(rig.Submit("tool_move"), {{"outcome", Text("succeeded")}});
  ASSERT_EQ(rig.owner->state(), RunState::kSucceeded);
  const std::uint64_t completed = rig.owner->revision();

  rig.Scope(kBoth, {}, 2U, "program_end");  // the late Stop's pushed scope

  EXPECT_EQ(rig.owner->state(), RunState::kSucceeded);
  EXPECT_EQ(rig.owner->revision(), completed);
  EXPECT_TRUE(rig.Sent("cancel").empty());
  const Object status = rig.owner->StatusObject();
  EXPECT_EQ(Member(status, "active_operation_count"), IntegerValue(0));
  EXPECT_EQ(Member(status, "run_end"), Obj({{"end_reason", Text("completed")}, {"details", Obj({})}}));
}

// KEEP-AS-REFERENCE test_a_run_for_all_groups_while_they_run_succeeds_and_one_group_stays_gated:
// a resume of all groups, or a start of both, while they run succeeds and
// releases nothing; a resume of one running group alone is refused as not held.
TEST(ProgramRunOwnerRef8, ARunForAllGroupsWhileTheyRunSucceedsAndOneGroupStaysGated) {
  OwnerRig rig;
  rig.Scope({}, {}, 1U);  // both groups run: nothing is held

  rig.Command(1U, "resume_motion", {{"group_id", Text("all")}, {"expected_hold_revision", IntegerValue(1)}});
  ASSERT_EQ(rig.progress.ended.count(1U), 1U);
  EXPECT_FALSE(rig.progress.ended[1U].has_value());  // success

  rig.Command(2U, "start_motion",
              {{"group_ids", Arr({Text("arm"), Text("tools")})}, {"expected_hold_revision", IntegerValue(1)}});
  ASSERT_EQ(rig.progress.ended.count(2U), 1U);
  EXPECT_FALSE(rig.progress.ended[2U].has_value());  // success
  EXPECT_TRUE(rig.Sent("release_program_selection").empty());  // nothing released

  rig.Command(3U, "resume_motion", {{"group_id", Text("arm")}, {"expected_hold_revision", IntegerValue(1)}});
  ASSERT_TRUE(rig.progress.ended[3U].has_value());
  EXPECT_EQ(rig.progress.ended[3U]->code(), "selection_not_held");
  EXPECT_TRUE(rig.Sent("release_program_selection").empty());
}

}  // namespace manyforge::program_engine::test
