#include "node_action_test_support.hpp"

namespace manyforge::program_engine::test {
namespace {

std::unique_ptr<LeafAction> Exchange(Rig &rig, const bool cancellable) {
  constexpr char kNodeId[] = "n1";
  constexpr char kKind[] = "data.exchange";
  rig.Register(kKind,
               {{"target", Text("camera")}, {"operation", Text("inspect")},
                {"inputs", Obj({{"trigger", Flag(true)}})},
                {"outputs", Obj({{"judgment", Text("judgment")}, {"position", Text("position")}})}}, kNodeId);
  auto &capture = rig.captures.at(kNodeId).data_exchange.emplace();
  capture.component_id = "camera";
  capture.operation = "inspect";
  capture.operation_index = 2U;
  capture.max_fields = 4U;
  capture.max_text_bytes = 16U;
  capture.cancellable = cancellable;
  capture.inputs = {{"trigger", 3U, link::ProgramValueType::bool_}};
  capture.outputs = {{"judgment", 0U, link::ProgramValueType::string_},
                     {"position", 1U, link::ProgramValueType::int64}};
  NodeSpec leaf;
  leaf.node_id = kKind;
  leaf.node_instance_id = kNodeId;
  leaf.kind = NodeKind::kLeaf;
  rig.Root(std::move(leaf));
  return rig.Again(kNodeId);
}

CanonicalValue::Object Answer(const char *outcome, CanonicalValue::Array outputs = {},
                              const bool stop_requested = false) {
  return {{"outcome", Text(outcome)}, {"outputs", Arr(std::move(outputs))},
          {"stop_requested", Flag(stop_requested)}};
}

std::vector<KeyDeclaration> Keys() {
  return {Key("judgment", "string", KeyAccess::kReadWrite, Text("OK")),
          Key("position", "int64", KeyAccess::kReadWrite, Int(11))};
}

TEST(DataExchangeNode, WritesAllMappedOutputsAndClearsAnAbsentOutputAtCompletion) {
  Rig rig(Keys());
  auto action = Exchange(rig, false);
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  ASSERT_EQ(context.sent.size(), 1U);
  EXPECT_EQ(context.Last().command, "exchange");
  EXPECT_EQ(Member(context.Last().element, "component_id"), Text("camera"));
  EXPECT_EQ(Member(context.Last().members, "operation"), Int(2));
  EXPECT_EQ(Member(context.Last().members, "inputs"), Arr({Obj({{"index", Int(3)}, {"bool_value", Flag(true)}})}));
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("position")), Int(11));
  // Once sent, the operation settles with the device's outcome even after End.
  const RequestRef exchange = context.LastRef();
  EXPECT_FALSE(action->End(context).ended());
  ASSERT_EQ(context.sent.size(), 1U);
  const auto answer = Answer("completed", {Obj({{"index", Int(0)}, {"string_value", Obj({{"value", Text("KO")}})}})});
  EXPECT_TRUE(JudgeAct(*action, context, ResultOf(context, exchange, answer)).succeeded());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("judgment")), Text("KO"));
  EXPECT_TRUE(std::holds_alternative<ReadFailure>(rig.store->Read("position")));
}

TEST(DataExchangeNode, CancellableExchangeWaitsForItsResultAfterSendingCancel) {
  Rig rig(Keys());
  auto action = Exchange(rig, true);
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef exchange = context.LastRef();
  EXPECT_FALSE(action->End(context).ended());
  ASSERT_EQ(context.sent.size(), 2U);
  EXPECT_EQ(context.Last().command, "cancel");
  EXPECT_EQ(Member(context.Last().members, "target_request_id"), Int(static_cast<std::int64_t>(exchange.request_id)));
  EXPECT_TRUE(JudgeAct(*action, context,
                       ResultOf(context, exchange, Answer("cancelled", {}, true))).interrupted());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("position")), Int(11));
}

TEST(DataExchangeNode, CompletionCanWinTheCancelAndStillWriteItsResult) {
  Rig rig(Keys());
  auto action = Exchange(rig, true);
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  const RequestRef exchange = context.LastRef();
  EXPECT_FALSE(action->End(context).ended());
  ASSERT_EQ(context.sent.size(), 2U);
  const RequestRef cancel = context.LastRef();
  EXPECT_TRUE(JudgeAct(*action, context, ResultOf(context, cancel, {{"outcome", Text("cancelling")}})).running());
  auto outputs = CanonicalValue::Array{Obj({{"index", Int(0)}, {"string_value", Obj({{"value", Text("KO")}})}})};
  EXPECT_TRUE(JudgeAct(*action, context, ResultOf(context, exchange, Answer("completed", std::move(outputs))))
                  .succeeded());
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("judgment")), Text("KO"));
}

TEST(DataExchangeNode, CancellationByDeviceIsFailureAndDoesNotWriteOutputs) {
  Rig rig(Keys());
  auto action = Exchange(rig, true);
  auto context = rig.Context();
  ASSERT_TRUE(action->Enter(context).running());
  auto answer = Answer("cancelled");
  answer.emplace_back("error",
                      Obj({{"code", Text("data_exchange_adapter_error")}, {"producer", Text("execution_host")},
                           {"details", Obj({{"adapter_code", Text("device_cancelled")}})}}));
  const auto step = JudgeAct(*action, context, ResultOf(context, context.LastRef(), std::move(answer)));
  ASSERT_TRUE(step.failed());
  EXPECT_EQ(step.failure()->code(), "data_exchange_failed");
  EXPECT_TRUE(step.failure()->has_reason(ErrorReason::data_exchange_cancelled));
  ASSERT_NE(step.failure()->cause(), nullptr);
  EXPECT_EQ(step.failure()->cause()->code()->string_view(), "data_exchange_adapter_error");
  EXPECT_EQ(std::get<CanonicalValue>(rig.store->Read("position")), Int(11));
}

}  // namespace
}  // namespace manyforge::program_engine::test
