// S2.8: reference tests of manyforge_behavior/tests/test_recovery_nodes.py
// ported to the engine's node factory (S2.3; node_actions.cpp
// NodeActionFactory). The recovery-authoring nodes are no leaf kind of the
// engine: a captured node of such a kind is refused typed at its attempt,
// before any request, child or offer is touched. The reference's Python
// gate class (and its `recovery_node_unavailable` code) drop with the
// runtime half (RN5); the outcome stays.

#include "node_action_test_support.hpp"

namespace manyforge::program_engine::test {
namespace {

// KEEP-AS-REFERENCE test_recovery_nodes.py::test_recovery_nodes_fail_before_child_or_offer_access
// (FallbackOverrideNode, RecoverySkillNode).
TEST(RecoveryNodesReference, RecoveryNodesFailBeforeChildOrOfferAccess) {
  for (const std::string &node_id : std::vector<std::string>{"recovery.fallback_override", "recovery.skill"}) {
    EXPECT_FALSE(NodeActionFactory::ClassOf(node_id).has_value()) << node_id;
    // The kind is none of this build's node kinds (params::KindOf has none):
    // captured with no kind and no parameters.
    EXPECT_FALSE(params::KindOf(node_id).has_value()) << node_id;
    Rig rig;
    LeafCapture capture;
    capture.inputs.node_instance_id = "n1";
    capture.hold_scope = "root";
    rig.captures["n1"] = std::move(capture);
    NodeSpec leaf;
    leaf.node_instance_id = "n1";
    leaf.node_id = node_id;
    leaf.kind = NodeKind::kLeaf;
    NodeActionFactory &factory = rig.Root(std::move(leaf));
    NodeSpec spec;
    spec.node_instance_id = "n1";
    spec.node_id = node_id;
    auto made = factory.NewAttempt(spec, NodeAttempt{7U, "n1", 1U});
    ASSERT_TRUE(std::holds_alternative<NodeFailure>(made)) << node_id;
    const NodeFailure &refused = std::get<NodeFailure>(made);
    EXPECT_EQ(refused.code(), "program_capture_resolution_failed");
    EXPECT_TRUE(refused.has_reason(ErrorReason::node_kind_unsupported)) << node_id;
    ASSERT_EQ(refused.details_type(), link::ErrorDetails::program_node) << node_id;
    const auto *details = refused.error().details_as_program_node();
    ASSERT_NE(details, nullptr) << node_id;
    ASSERT_NE(details->problem(), nullptr) << node_id;
    EXPECT_EQ(details->problem()->path()->string_view(), "n1.kind") << node_id;
    EXPECT_EQ(details->problem()->problem(), link::ProblemKind::unsupported) << node_id;
    ASSERT_NE(details->node_instance_id(), nullptr) << node_id;
    ASSERT_NE(details->node_instance_id()->value(), nullptr) << node_id;
    EXPECT_EQ(details->node_instance_id()->value()->string_view(), "n1") << node_id;
    EXPECT_TRUE(rig.after.requests.empty());
    EXPECT_TRUE(rig.questions.open.empty());
  }
}

}  // namespace
}  // namespace manyforge::program_engine::test
