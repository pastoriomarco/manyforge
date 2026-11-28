// S2.8 pass 4: reference tests of manyforge_program_runner/tests/test_failure_release_revision.py
// ported on the cycle owner's run with two failure-paused holds (the rig's
// Fallback of `a` then `b`, as test_ref_test_failure_release_revision.cpp).
// The runner's manual `run.apply` calls become the engine's Apply command
// with the offer the run pushed; the expectations are kept. Omitted from the
// replayed-release case: the same request key sent again (the runner's first
// parametrization), which the engine answers from its request-key table, not
// by the offer check; only a new key for the released hold is exercised here.

#include "cycle_rig_support.hpp"

#include <string>

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] CanonicalValue Policy(const std::string &node) {
  return CanonicalValue(Object{{"instance_id", Text(node)},
                               {"recovery_policy", CanonicalValue(Object{{"allow_intervention", CanonicalValue(true)},
                                                                        {"max_retries", IntegerValue(3)}})}});
}

/// Two leaves `a` then `b` under a Fallback, each failing once; the policy
/// pauses for the operator (as PausedCycle in test_ref_test_failure_release_revision.cpp).
struct TwoHolds {
  TwoHolds() {
    rig.starter.policy = RecoveryPolicy::kPauseForOperator;
    rig.starter.two_leaves = true;
    rig.starter.capture = {{"node_policies", CanonicalValue(CanonicalValue::Array{Policy("a"), Policy("b")})}};
    LeafScript script;
    script.kind = LeafScript::Kind::kWaitRequest;
    rig.engine.leaves.scripts["a"] = script;
    rig.engine.leaves.scripts["b"] = script;
    rig.Start();
    FailTheLeaf();
  }
  /// The host pushes the running leaf's failed operation facts, then refuses it.
  void FailTheLeaf() {
    const std::uint64_t request = rig.Last("test_command")->request_id;
    Object participant{{"state", Text("failed")},
                       {"resources", CanonicalValue(CanonicalValue::Array{Text("robot.arm")})},
                       {"terminal_fact", CanonicalValue(Object{{"kind", Text("local_failure")},
                                                               {"effect", Text("no_effect")}})}};
    rig.engine.PostFact(std::string(el::kFactOperationAssessment),
                        {{"request_id", IntegerValue(static_cast<std::int64_t>(request))}},
                        {{"operation", CanonicalValue(Object{
                                           {"state", Text("failed")},
                                           {"operation_id", IntegerValue(static_cast<std::int64_t>(request))},
                                           {"operation_revision", IntegerValue(1)},
                                           {"participants", CanonicalValue(CanonicalValue::Array{
                                                                CanonicalValue(std::move(participant))})}})},
                         {"operation_id", IntegerValue(static_cast<std::int64_t>(request))},
                         {"recovery_assessment", CanonicalValue(Object{{"recovery_class", Text("failed_validation")},
                                                                       {"status", Text("action_required")},
                                                                       {"eligible_close", CanonicalValue(true)},
                                                                       {"acknowledged_non_moving", CanonicalValue(true)},
                                                                       {"assessment_revision", IntegerValue(1)}})},
                         {"recovery_participants", CanonicalValue(CanonicalValue::Array{})}});
    rig.engine.Settle();
    el::Result result;
    result.seq = ++rig.engine.seq;
    result.request_id = request;
    result.outcome = el::LinkError{"planning_failed", "original failure", {}, "kernel"};
    rig.engine.inbox.PostFrame(LinkId::kExecutionHost, result);
    rig.engine.Settle();
  }
  [[nodiscard]] std::uint64_t Revision() const { return rig.journal.cycle().execution_control_revision; }
  [[nodiscard]] RunOwner &Run() { return *rig.owner.run_owner(); }
  /// The offer of the node `node`, as it is now.
  [[nodiscard]] RecoveryOffer OfferOf(const std::string &node) {
    for (auto &offer : Run().Offers())
      if (offer.node_instance_id == node)
        return offer;
    ADD_FAILURE() << "no offer for " << node;
    return {};
  }
  CycleRig rig;
};

// KEEP-AS-REFERENCE test_replayed_or_duplicate_release_does_not_advance_again
// (a new command for the already released hold): after `a`'s Continue, a
// second Continue of `a`'s old offer, under a new key, is refused as stale;
// the revision stays where the release left it, and `b` stays held.
TEST(FailureReleaseRevisionReference, ANewReleaseOfAnAlreadyReleasedHoldDoesNotAdvanceAgain) {
  TwoHolds holds;
  ASSERT_EQ(holds.Run().state(), RunState::kInterventionRequired);
  const RecoveryOffer released = holds.OfferOf("a");
  const std::uint64_t before = holds.Revision();
  holds.rig.Post(2U, "apply_recovery_action",
                 {{"request_key", Text("0123456789abcdef0123456789abcd41")},
                  {"source_label", Text("test")},
                  {"offer_id", Text(released.offer_id)},
                  {"offer_revision", IntegerValue(static_cast<std::int64_t>(released.offer_revision))},
                  {"action_id", Text("continue_with_failure")}},
                 "0123456789abcdef0123456789abcd41");
  EXPECT_EQ(holds.Revision(), before);
  holds.rig.AnswerHost("apply_operation_recovery", {{"result", CanonicalValue(Object{{"accepted", CanonicalValue(true)}})}});
  ASSERT_TRUE(holds.rig.replies.refused.empty());
  const std::uint64_t after_release = holds.Revision();
  ASSERT_EQ(after_release, before + 1U);
  // `b`, entered after `a` failed (the Fallback), fails and is held.
  holds.FailTheLeaf();
  ASSERT_EQ(holds.Run().state(), RunState::kInterventionRequired);
  // The same offer of `a` again, under a new key.
  holds.rig.Post(3U, "apply_recovery_action",
                 {{"request_key", Text("0123456789abcdef0123456789abcd42")},
                  {"source_label", Text("test")},
                  {"offer_id", Text(released.offer_id)},
                  {"offer_revision", IntegerValue(static_cast<std::int64_t>(released.offer_revision))},
                  {"action_id", Text("continue_with_failure")}},
                 "0123456789abcdef0123456789abcd42");
  ASSERT_FALSE(holds.rig.replies.refused.empty());
  EXPECT_EQ(holds.rig.replies.refused.back().second.code, "cycle_recovery_offer_stale");
  EXPECT_EQ(holds.Revision(), after_release);
  ASSERT_EQ(holds.Run().Offers().size(), 1U);
  EXPECT_EQ(holds.Run().Offers().at(0).node_instance_id, "b");
  EXPECT_EQ(holds.Run().state(), RunState::kInterventionRequired);
}

}  // namespace
}  // namespace manyforge::program_engine::test
