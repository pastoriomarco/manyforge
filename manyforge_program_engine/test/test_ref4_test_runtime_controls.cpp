// S2.8 pass 4: reference tests of manyforge_program_runner/tests/test_runtime_controls.py
// (the retry budget of a captured node's policy: `max_retries`), ported on the
// cycle owner's run with the failure-paused rig of test_ref_test_failure_release_revision.cpp.
// The runner's direct calls (`retry_permitted`, `require_retry_capacity`,
// `note_retry`) become the engine's pushed offers and the Apply command; the
// expectations are kept. Omitted from the first case: the second node's own
// count (`move.2`), which needs a second failing hold the runner's case
// does not build here; the engine's count is per node (RunOwner::RetryPermitted).

#include "cycle_rig_support.hpp"

#include <cstdint>
#include <cstdio>
#include <string>

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] CanonicalValue RetryPolicy(const std::string &node, const std::int64_t max_retries) {
  return CanonicalValue(Object{{"instance_id", Text(node)},
                               {"recovery_policy", CanonicalValue(Object{{"allow_intervention", CanonicalValue(true)},
                                                                        {"max_retries", IntegerValue(max_retries)}})}});
}

/// A 32-digit hex request key for the n-th command of a test.
[[nodiscard]] std::string KeyOf(const int n) {
  char digits[16];
  std::snprintf(digits, sizeof digits, "%03d", n);
  return "0123456789abcdef0123456789abc" + std::string(digits);
}

/// The row of `action` in an offer's actions, or nullptr.
[[nodiscard]] const Object *ActionRow(const RecoveryOffer &offer, const std::string &action) {
  const CanonicalValue &actions = Member(offer.wire, "actions");
  if (!actions.is_array())
    return nullptr;
  for (const auto &item : actions.as_array())
    if (item.is_object() && Member(item.as_object(), "action_id") == Text(action))
      return &item.as_object();
  return nullptr;
}

/// One held leaf (`a`) whose operation fails each time it runs, under the
/// pause-for-operator policy; its captured retry budget is `max_retries`.
struct RetryCycle {
  explicit RetryCycle(const std::int64_t max_retries) {
    rig.starter.policy = RecoveryPolicy::kPauseForOperator;
    rig.starter.capture = {{"node_policies", CanonicalValue(CanonicalValue::Array{RetryPolicy("a", max_retries)})}};
    LeafScript script;
    script.kind = LeafScript::Kind::kWaitRequest;
    rig.engine.leaves.scripts["a"] = script;
    rig.Start();
    FailTheLeaf();
  }
  /// The host pushes the failed operation's facts, then refuses the leaf's
  /// request: the failure pause (as PausedCycle in test_ref_test_failure_release_revision.cpp).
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
  [[nodiscard]] RunOwner &Run() { return *rig.owner.run_owner(); }
  /// The single held node's offer, as it is now.
  [[nodiscard]] RecoveryOffer Offer() { return Run().Offers().at(0); }
  /// Applies `retry_runtime_step` to the current offer under `reply` and `key`.
  void Retry(const std::uint64_t reply, const int key_number) {
    const RecoveryOffer offer = Offer();
    rig.Post(reply, "apply_recovery_action",
             {{"request_key", Text(KeyOf(key_number))},
              {"source_label", Text("test")},
              {"offer_id", Text(offer.offer_id)},
              {"offer_revision", IntegerValue(static_cast<std::int64_t>(offer.offer_revision))},
              {"action_id", Text("retry_runtime_step")}},
             KeyOf(key_number));
  }
  CycleRig rig;
};

[[nodiscard]] std::uint64_t RetriesUsed(const RecoveryOffer &offer) {
  return static_cast<std::uint64_t>(Member(offer.wire, "retries_used").as_number());
}

// KEEP-AS-REFERENCE test_positive_budget_is_exhausted_explicitly_for_offer_and_command:
// with max_retries 2, each Retry counts once and keeps its retry action
// enabled until two are used; then the offer carries no retry action. (The
// Python case's `require_retry_capacity` refusal is the controls' own unit
// call; on the command path the runner checks the offer row first, so a
// further Retry is `cycle_recovery_offer_stale`, runtime.py 6061-6072.)
TEST(RuntimeControlsReference, PositiveBudgetIsExhaustedExplicitlyForOfferAndCommand) {
  RetryCycle cycle(2);
  ASSERT_EQ(cycle.Run().state(), RunState::kInterventionRequired);
  int key = 1;
  for (std::uint64_t used = 0; used < 2; ++used) {
    const RecoveryOffer offer = cycle.Offer();
    EXPECT_EQ(RetriesUsed(offer), used);
    const Object *retry = ActionRow(offer, "retry_runtime_step");
    ASSERT_NE(retry, nullptr) << used;
    EXPECT_EQ(Member(*retry, "enabled"), CanonicalValue(true)) << used;
    cycle.Retry(static_cast<std::uint64_t>(2 + key), key);
    ASSERT_TRUE(cycle.rig.replies.refused.empty()) << used;
    ++key;
    cycle.FailTheLeaf();
    ASSERT_EQ(cycle.Run().state(), RunState::kInterventionRequired) << used;
  }
  const RecoveryOffer exhausted = cycle.Offer();
  EXPECT_EQ(RetriesUsed(exhausted), 2U);
  EXPECT_EQ(ActionRow(exhausted, "retry_runtime_step"), nullptr);
  const std::size_t refusals = cycle.rig.replies.refused.size();
  cycle.Retry(static_cast<std::uint64_t>(2 + key), key);
  ASSERT_EQ(cycle.rig.replies.refused.size(), refusals + 1U);
  EXPECT_EQ(cycle.rig.replies.refused.back().second.code, "cycle_recovery_offer_stale");
  EXPECT_EQ(RetriesUsed(cycle.Offer()), 2U);
}

// KEEP-AS-REFERENCE test_zero_budget_is_unlimited_beyond_255: max_retries 0 is
// unlimited: 300 Retries are each accepted and counted, and the offer keeps
// offering the retry action after the 255th. (The Python case's last part,
// a forbidden intervention refused as `program_runtime_retry_forbidden_by_policy`,
// is the offer of a policy with allow_intervention false: not built here.)
TEST(RuntimeControlsReference, ZeroBudgetIsUnlimitedBeyond255) {
  RetryCycle cycle(0);
  ASSERT_EQ(cycle.Run().state(), RunState::kInterventionRequired);
  for (int key = 1; key <= 300; ++key) {
    const RecoveryOffer offer = cycle.Offer();
    const Object *retry = ActionRow(offer, "retry_runtime_step");
    ASSERT_NE(retry, nullptr) << key;
    ASSERT_EQ(Member(*retry, "enabled"), CanonicalValue(true)) << key;
    cycle.Retry(static_cast<std::uint64_t>(1000 + key), key);
    ASSERT_TRUE(cycle.rig.replies.refused.empty()) << key;
    cycle.FailTheLeaf();
    ASSERT_EQ(cycle.Run().state(), RunState::kInterventionRequired) << key;
  }
  EXPECT_EQ(RetriesUsed(cycle.Offer()), 300U);
  EXPECT_NE(ActionRow(cycle.Offer(), "retry_runtime_step"), nullptr);
}

}  // namespace
}  // namespace manyforge::program_engine::test
