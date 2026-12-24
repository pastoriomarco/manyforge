// S2.8 pass 4: the two reference tests of manyforge_behavior/tests/test_run_sender.py
// that the earlier ports did not carry (the io.set_output write, held or ended
// while its request is in flight). The sender is gone (D9, D10): the write
// leaves at the node's entry, and a Stop while it is in flight waits for the
// real result. The reference's expected results are kept as they are.

#include "ref_request_tree_support.hpp"
#include "typed_values_support.hpp"

namespace manyforge::program_engine::test {
namespace {

[[nodiscard]] CanonicalValue::Object Write(const bool value = true) {
  return {{"signal", RefOutputSignal()}, {"value", Flag(value)}};
}

[[nodiscard]] CanonicalValue::Object Failed(const std::string &code) {
  return {{"result", Obj({{"outcome", Text("failed")},
                          {"error", Obj({{"code", Text(code)}, {"details", Obj({})}, {"producer", Text("kernel")}})}})}};
}

[[nodiscard]] CanonicalValue::Object Succeeded() {
  return {{"result", Obj({{"outcome", Text("succeeded")}})}};
}

/// The result of host request `request_id` with `value` completed to its
/// arm's shape (typed_values_support.hpp), as RequestTree::Answer posts it.
void Answer(RequestTree &tree, const std::uint64_t request_id, CanonicalValue::Object value) {
  Deliver(tree.engine.loop, CompleteResultFrame(LinkId::kExecutionHost, request_id, tree.ArmOf(request_id),
                                                std::move(value)));
  tree.engine.Settle();
}

}  // namespace

// KEEP-AS-REFERENCE test_run_sender.py::test_held_after_the_write_was_sent_it_ends_with_the_real_result:
// a Stop that holds the node while its write is in flight does not replace
// the write: the node is still running with its task, and ends with the real
// result; the write is sent once.
TEST(RunSenderRef4, HeldAfterTheWriteWasSentEndsWithItsRealResult) {
  RequestTree tree;
  tree.Open(tree.Node("w", "io.set_output", Write()));
  ASSERT_EQ(tree.Commands(), (std::vector<std::string>{"set_io_output"}));
  tree.holds.held = {"w"};
  tree.run->HoldsChanged();
  tree.engine.Settle();
  EXPECT_EQ(tree.FinishedOf("w"), nullptr);
  Answer(tree, tree.IdOf("set_io_output"), Succeeded());
  ASSERT_NE(tree.FinishedOf("w"), nullptr);
  EXPECT_EQ(tree.FinishedOf("w")->end, LeafEnd::kSucceeded);
  EXPECT_EQ(tree.Commands().size(), 1U);
}

// KEEP-AS-REFERENCE test_run_sender.py::test_forced_end_after_the_write_was_sent_returns_the_real_result:
// ended after the write was sent, the node's result is the write's real
// failure with its code, and nothing is resent.
TEST(RunSenderRef4, ForcedEndAfterTheWriteWasSentReturnsItsRealResult) {
  Rig rig;
  auto action = rig.Make("io.set_output", Write());
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef write = context.LastRef();
  ASSERT_FALSE(action->End(context).ended());
  ASSERT_EQ(context.sent.size(), 1U);
  const LeafStep failed = JudgeAct(*action, context, ResultOf(context, write, Failed("io_output_write_failed")));
  ASSERT_TRUE(failed.failed());
  EXPECT_EQ(failed.failure()->code(), "io_output_write_failed");
  EXPECT_EQ(context.sent.size(), 1U);
}

}  // namespace manyforge::program_engine::test
