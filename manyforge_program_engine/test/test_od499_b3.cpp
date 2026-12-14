// OD-499 (62) B3: `logic.wait_for_value` on the active-TCP (`tcp_entry`) key
// is allowed (OD-422 (2)): evaluated on the F7 mirror the owner writes into
// the store, == and != only. `logic.check_value` keeps refusing the type.

#include "node_action_test_support.hpp"
#include "typed_values_support.hpp"

namespace manyforge::program_engine::test {
namespace {

/// One schema table built from its canonical JSON (the test-only json_view).
class EntryTable {
 public:
  explicit EntryTable(const CanonicalValue &json) {
    namespace jv = link::json_view;
    builder_.Finish(jv::FromJson(builder_, jv::TableIndex("TcpEntryReference"), json));
  }
  [[nodiscard]] const link::TcpEntryReference *get() const {
    return flatbuffers::GetRoot<link::TcpEntryReference>(builder_.GetBufferPointer());
  }

 private:
  flatbuffers::FlatBufferBuilder builder_;
};

/// The F7 entry {target, frame} of tool `tool`.
CanonicalValue Entry(const std::string &tool) {
  return Obj({{"target", Target()}, {"frame", Obj({{"component_id", Text(tool)}, {"frame_id", Text("tcp")}})}});
}
/// The same entry, its members in the other order (an authored literal).
CanonicalValue EntryReordered(const std::string &tool) {
  return Obj({{"frame", Obj({{"frame_id", Text("tcp")}, {"component_id", Text(tool)}})}, {"target", Target()}});
}

std::string Why(const LeafStep &step) {
  return step.failure().has_value() ? ErrorJson(*step.failure()) : std::string();
}

TEST(Od499B3, AWaitOnTheActiveTcpKeyMatchesTheMirroredEntryInAnyMemberOrder) {
  const std::string key = ActiveTcpKey("arm", "tcp");
  Rig rig({Key(key, "tcp_entry", KeyAccess::kRead, Entry("flange"))});
  auto action =
      rig.Make("logic.wait_for_value", {{"key", Text(key)}, {"operator", Text("==")}, {"value", EntryReordered("gripper")}});
  auto context = rig.Context();
  const LeafStep entered = action->Enter(context);
  ASSERT_TRUE(entered.running()) << Why(entered);
  EXPECT_TRUE(context.sent.empty());  // the store's watch: no request
  EXPECT_TRUE(rig.events.Met().empty());
  bool declared = false;
  const EntryTable gripper(Entry("gripper"));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.store->WriteActiveTcp("arm", "tcp", gripper.get(), declared)));
  const auto met = rig.events.Met();
  ASSERT_EQ(met.size(), 1U);
  EXPECT_TRUE(JudgeAct(*action, context, met[0]).succeeded());
}

TEST(Od499B3, ANotEqualWaitOnTheActiveTcpKeyIsMetWhenTheEntryChanges) {
  const std::string key = ActiveTcpKey("arm", "tcp");
  Rig rig({Key(key, "tcp_entry", KeyAccess::kRead, Entry("flange"))});
  auto action =
      rig.Make("logic.wait_for_value", {{"key", Text(key)}, {"operator", Text("!=")}, {"value", Entry("flange")}});
  auto context = rig.Context();
  const LeafStep entered = action->Enter(context);
  ASSERT_TRUE(entered.running()) << Why(entered);
  EXPECT_TRUE(rig.events.Met().empty());  // still the flange
  bool declared = false;
  const EntryTable gripper(Entry("gripper"));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(rig.store->WriteActiveTcp("arm", "tcp", gripper.get(), declared)));
  const auto met = rig.events.Met();
  ASSERT_EQ(met.size(), 1U);
  EXPECT_TRUE(JudgeAct(*action, context, met[0]).succeeded());
}

TEST(Od499B3, AnOrderingOperatorOnTheActiveTcpKeyIsRefused) {
  const std::string key = ActiveTcpKey("arm", "tcp");
  Rig rig({Key(key, "tcp_entry", KeyAccess::kRead, Entry("flange"))});
  auto action =
      rig.Make("logic.wait_for_value", {{"key", Text(key)}, {"operator", Text("<")}, {"value", Entry("flange")}});
  auto context = rig.Context();
  const LeafStep entered = action->Enter(context);
  ASSERT_TRUE(entered.failed()) << "expected a refusal";
  EXPECT_EQ(entered.failure()->code(), "program_node_failed");
  EXPECT_EQ(entered.failure()->reason(), std::optional<ErrorReason>(ErrorReason::comparison_failed));
  const auto details = PresentedDetails(*entered.failure());
  EXPECT_EQ(Member(details, "key"), Text(key));
  const auto &problem = Member(details, "problem").as_object();
  EXPECT_EQ(Member(problem, "problem"), Text("not_allowed"));
  EXPECT_NE(Member(problem, "path").as_string().find(".parameters.operator"), std::string::npos) << Why(entered);
}

TEST(Od499B3, CheckValueStillRefusesTheActiveTcpKey) {
  const std::string key = ActiveTcpKey("arm", "tcp");
  Rig rig({Key(key, "tcp_entry", KeyAccess::kRead, Entry("flange"))});
  auto action =
      rig.Make("logic.check_value", {{"key", Text(key)}, {"operator", Text("==")}, {"value", Entry("flange")}});
  auto context = rig.Context();
  const LeafStep entered = action->Enter(context);
  ASSERT_TRUE(entered.failed());
  EXPECT_EQ(entered.failure()->code(), "program_node_failed");
  EXPECT_EQ(entered.failure()->reason(), std::optional<ErrorReason>(ErrorReason::comparison_failed));
  const auto details = PresentedDetails(*entered.failure());
  EXPECT_EQ(Member(details, "key"), Text(key));
  const auto &problem = Member(details, "problem").as_object();
  EXPECT_EQ(Member(problem, "problem"), Text("not_allowed"));
  EXPECT_NE(Member(problem, "path").as_string().find(".parameters.value"), std::string::npos) << Why(entered);
}

}  // namespace
}  // namespace manyforge::program_engine::test
