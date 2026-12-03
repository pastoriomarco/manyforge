// S2.8 Round H, batch H07: ports of manyforge_program_runner/tests/test_interrupt_state_mirror.py
// (rows 67-78). The runner polled the events command and parsed its
// baseline and catalog; the engine receives rule states as pushed F6 facts
// (D17), so the poll, the wire parsers and the gap handling have no engine
// counterpart (see S2.8-PASS4-H07 in the report). The rule-state store
// behaviour the references assert ports here on the node rig.

#include "node_action_test_support.hpp"

#include "manyforge_program_engine/value_publication.hpp"

namespace manyforge::program_engine::test {
namespace {

// KEEP-AS-REFERENCE test_interrupt_state_mirror.py::test_pending_is_unavailable_then_the_ready_baseline_installs:
// before the first rule state is known the key is unavailable (not a value),
// and the first state installs it.
TEST(InterruptStateMirrorReference, PendingStateIsUnavailableThenTheFirstStateInstalls) {
  const std::string key = InterruptStateKey("door");
  auto store = OpenStore(Program({Key(key, "string", KeyAccess::kRead)}));
  const auto pending = store->Read(key);
  ASSERT_TRUE(std::holds_alternative<ReadFailure>(pending));
  EXPECT_EQ(std::get<ReadFailure>(pending).problem, ReadProblem::kNoValue);
  bool declared = false;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInterruptState("door", std::string("tripped"), declared)));
  EXPECT_TRUE(declared);
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(key)), Text("tripped"));
}

// KEEP-AS-REFERENCE test_interrupt_state_mirror.py::test_null_baseline_means_no_catalog_never_clear:
// a known state followed by an absent one reads as unavailable, never as
// `clear`, and the key stays declared.
TEST(InterruptStateMirrorReference, AnAbsentStateReadsUnavailableNeverClear) {
  const std::string key = InterruptStateKey("door");
  auto store = OpenStore(Program({Key(key, "string", KeyAccess::kRead)}));
  bool declared = false;
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInterruptState("door", std::string("clear"), declared)));
  EXPECT_TRUE(declared);
  EXPECT_EQ(std::get<CanonicalValue>(store->Read(key)), Text("clear"));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInterruptState("door", std::nullopt, declared)));
  EXPECT_TRUE(declared);
  const auto absent = store->Read(key);
  ASSERT_TRUE(std::holds_alternative<ReadFailure>(absent));
  EXPECT_EQ(std::get<ReadFailure>(absent).problem, ReadProblem::kNoValue);
}

}  // namespace
}  // namespace manyforge::program_engine::test
