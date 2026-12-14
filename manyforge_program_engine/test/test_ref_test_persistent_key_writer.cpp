// S2.8: reference tests ported after their slices (PHASE0-TEST-INVENTORY.md,
// area "Blackboard, keys and values"): the rest of
// manyforge_program_runner/tests/test_persistent_key_writer.py. Every
// stored-value change is made in memory and reaches the disk afterwards,
// written by the register's writer thread, never on the changing thread.
// Mechanism words drop: the runner patched `os.replace`/`os.fsync`; here the
// writer stalls on a FIFO or fails on a directory where its temporary file
// goes (ref_register_support.hpp), and its `write_failures` counter is its
// logged write failures.

#include "ref_register_support.hpp"

namespace manyforge::program_engine::test {
namespace {

const std::string kScenario = "/cells/a/cell.scenario";
const std::string kProject = "/projects/cell-pick.scenario";

std::shared_ptr<const ProgramValues> IndexProgram() { return Program({Persistent("index", "int64")}); }

/// test_persistent_values.py `_DOCUMENT`.
std::shared_ptr<const ProgramValues> ValuesProgram() {
  return Program({Persistent("layer", "int64", Int(0)), Persistent("counted", "int64"),
                  Persistent("limit", "float64", CanonicalValue(0.5), KeyAccess::kRead),
                  Key("scratch", "int64")});
}

WriteOrigin RuntimeControl(std::string request_key) {
  WriteOrigin origin;
  origin.value_source = "runtime_control";
  origin.program_run_id = RunId{1};
  origin.request_key = std::move(request_key);
  return origin;
}

WriteOrigin GraspLost() {
  WriteOrigin origin;
  origin.value_source = "grasp_lost";
  origin.program_run_id = RunId{1};
  return origin;
}

void NodeWrites(ValueStore &store, const std::string &key, CanonicalValue value, const std::uint64_t attempt = 1U) {
  auto prepared = store.PrepareResultWrite({KeyWrite{key, std::move(value)}}, NodeOrigin("set_" + key, attempt));
  ASSERT_TRUE(std::holds_alternative<PreparedWrite>(prepared));
  ASSERT_FALSE(store.CommitAtResult(std::get<PreparedWrite>(std::move(prepared))));
}

class PersistentKeyWriterReference : public RegisterDirectory {};

// KEEP-AS-REFERENCE test_persistent_key_writer.py::test_no_change_touches_the_disk_on_the_changing_thread
// (every parameter): with the writer stalled in its disk write, each kind
// of change returns at once (it would block here if the changing thread
// touched the disk), memory has it, and the file then holds it.
TEST_F(PersistentKeyWriterReference, NoChangeTouchesTheDiskOnTheChangingThread) {
  const auto program = IndexProgram();
  const auto &index = *program->Find("index");
  RegisterEditIdentity grasp_lost;
  grasp_lost.source_label = "grasp_lost";
  grasp_lost.program_run_id = RunId{1};
  RegisterEditIdentity run_start;
  run_start.source_label = "run_start";
  run_start.program_run_id = RunId{1};
  const std::vector<std::pair<std::string, std::function<void(PersistentRegister &)>>> changes{
      {"grasp_lost_copy", [&](PersistentRegister &r) { ASSERT_FALSE(r.Commit(kScenario, index, Int(2), grasp_lost)); }},
      {"node_write", [&](PersistentRegister &r) { ASSERT_FALSE(r.Commit(kScenario, index, Int(2), NodeWrite())); }},
      {"operator_clear", [&](PersistentRegister &r) { EXPECT_EQ(r.Clear(kScenario, *program, Operator()), 1U); }},
      {"operator_reset", [&](PersistentRegister &r) { EXPECT_TRUE(r.Remove(kScenario, "index", Operator())); }},
      {"operator_set", [&](PersistentRegister &r) { ASSERT_FALSE(r.Commit(kScenario, index, Int(2), Operator())); }},
      {"reconcile",
       [&](PersistentRegister &r) {
         // An Apply notification that drops the stored value.
         EXPECT_EQ(r.Reconcile(Activation(Program({}), 2U, "h.apply.2", kScenario)).outcome,
                   ReconcileOutcome::kReconciled);
       }},
      {"reset_to_initial",
       [&](PersistentRegister &r) { EXPECT_EQ(r.ResetToInitial(kScenario, *program, Operator()).size(), 1U); }},
      {"run_start_drop",
       [&](PersistentRegister &r) {
         r.Drop(kScenario, "index", kReasonValueInvalid, TypedError::Make("persistent_key_value_invalid"), run_start);
       }},
  };
  for (const auto &[name, change] : changes) {
    SCOPED_TRACE(name);
    std::filesystem::remove(File());
    {
      auto registry = Open();
      ASSERT_EQ(registry->Reconcile(Activation(program, 1U, "h.apply.1", kScenario)).outcome,
                ReconcileOutcome::kReconciled);
      ASSERT_FALSE(registry->Commit(kScenario, index, Int(1), Operator()));
    }  // Written and the writer joined.
    const std::size_t errors = log_.Errors();
    auto registry = Open();
    const std::uint64_t sequence = registry->sequence();
    StallWrites();
    change(*registry);
    // Memory has the change at once, as every reader reads it.
    EXPECT_EQ(registry->sequence(), sequence + 1U);
    std::map<std::string, CanonicalValue> expected;
    if (!registry->Values(kScenario).empty())
      expected["index"] = Int(2);
    std::map<std::string, CanonicalValue> in_memory;
    for (const auto &[key, stored] : registry->Values(kScenario))
      in_memory[key] = stored.value;
    EXPECT_EQ(in_memory, expected);
    ReleaseStalledWrite(errors + 1U);
    registry.reset();  // The writer writes the latest state.
    StopDrain();
    EXPECT_EQ(OnDisk(kScenario), expected);
  }
}

// KEEP-AS-REFERENCE test_persistent_key_writer.py::test_an_operator_set_during_a_blocked_write_returns_and_is_read_from_memory
TEST_F(PersistentKeyWriterReference, AnOperatorSetDuringABlockedWriteReturnsAndIsReadFromMemory) {
  const auto program = ValuesProgram();
  StallWrites();
  auto registry = Open();
  ASSERT_EQ(registry->Reconcile(Activation(program, 1U, "h.apply.1", kProject)).outcome,
            ReconcileOutcome::kReconciled);  // The writer stalls on this state.
  auto binding = registry->Bind(kProject, RunId{1});
  auto store = OpenStore(program, nullptr, nullptr, binding.get(), registry->Restore(kProject, *program), RunId{1});
  NodeWrites(*store, "layer", Int(4));

  // The operator's Set through the run's value store, as a live-run edit.
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInput("counted", Int(9), RuntimeControl(std::string(31U, '0') + "1"))));
  // Memory is the authority: a node and the next run read the new value.
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("counted")), Int(9));
  EXPECT_EQ(registry->Restore(kProject, *program), (KeyValues{{"counted", Int(9)}, {"layer", Int(4)}}));
  EXPECT_FALSE(std::filesystem::exists(File()));

  ReleaseStalledWrite();
  store.reset();
  binding.reset();
  registry.reset();
  EXPECT_EQ(OnDisk(kProject), (std::map<std::string, CanonicalValue>{{"counted", Int(9)}, {"layer", Int(4)}}));
}

// KEEP-AS-REFERENCE test_persistent_key_writer.py::test_a_failed_background_write_is_counted_and_the_next_change_writes_again
TEST_F(PersistentKeyWriterReference, AFailedBackgroundWriteIsCountedAndTheNextChangeWritesAgain) {
  const auto program = IndexProgram();
  auto registry = Open();
  FailWrites();
  ASSERT_FALSE(registry->Commit(kScenario, *program->Find("index"), Int(1), NodeWrite(1U)));
  ASSERT_TRUE(log_.WaitForErrors(1U));
  EXPECT_NE(log_.Text().find("could not be written"), std::string::npos);
  EXPECT_FALSE(std::filesystem::exists(File()));
  EXPECT_EQ(registry->Values(kScenario).at("index").value, Int(1));

  AllowWrites();
  ASSERT_FALSE(registry->Commit(kScenario, *program->Find("index"), Int(2), NodeWrite(2U)));
  registry.reset();
  EXPECT_EQ(OnDisk(kScenario), (std::map<std::string, CanonicalValue>{{"index", Int(2)}}));
  // The change wrote: no further failure, and the close had nothing left.
  EXPECT_EQ(log_.Errors(), 1U);
}

// KEEP-AS-REFERENCE test_persistent_key_writer.py::test_a_store_node_write_does_not_fail_when_the_disk_does
TEST_F(PersistentKeyWriterReference, AStoreNodeWriteDoesNotFailWhenTheDiskDoes) {
  const auto program = ValuesProgram();
  auto registry = Open();
  auto binding = registry->Bind(kProject, RunId{1});
  auto store = OpenStore(program, nullptr, nullptr, binding.get(), {}, RunId{1});
  FailWrites();
  NodeWrites(*store, "layer", Int(4));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("layer")), Int(4));
  EXPECT_TRUE(log_.WaitForErrors(1U));
  AllowWrites();
}

// KEEP-AS-REFERENCE test_persistent_key_writer.py::test_the_tick_never_waits_for_a_blocked_write
// Reads and writes of a node, the grasp-lost copy and an operator Set and
// Reset all return while the writer is blocked in its disk write.
TEST_F(PersistentKeyWriterReference, TheTickNeverWaitsForABlockedWrite) {
  const auto program = Program({Persistent("layer", "int64", Int(0)), Persistent("lost", "bool")});
  StallWrites();
  auto registry = Open();
  auto binding = registry->Bind(kProject, RunId{1});
  auto store = OpenStore(program, nullptr, nullptr, binding.get(), {}, RunId{1});
  NodeWrites(*store, "layer", Int(1));  // The writer stalls on this state.

  // The grasp-lost copy.
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInput("lost", CanonicalValue(true), GraspLost())));
  // A live-run operator Set.
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->WriteInput("layer", Int(7), RuntimeControl(std::string(31U, '0') + "2"))));
  // A node's read and write.
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("layer")), Int(7));
  NodeWrites(*store, "layer", Int(8), 2U);
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->ResetToInitial("lost", RuntimeControl(std::string(31U, '0') + "3"))));
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInput("lost", CanonicalValue(true), GraspLost())));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("layer")), Int(8));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("lost")), CanonicalValue(true));
  EXPECT_FALSE(std::filesystem::exists(File()));

  ReleaseStalledWrite();
  const std::uint64_t sequence = registry->sequence();
  store.reset();
  binding.reset();
  registry.reset();
  // The file holds the latest state of every change made meanwhile.
  EXPECT_EQ(OnDisk(kProject), (std::map<std::string, CanonicalValue>{{"layer", Int(8)}, {"lost", CanonicalValue(true)}}));
  const CanonicalValue document = Document();
  EXPECT_EQ(*document.find_object_member("sequence"), Int(6));
  EXPECT_EQ(sequence, 6U);
  EXPECT_EQ(document.find_object_member("edits")->as_array().size(), 6U);
}

}  // namespace
}  // namespace manyforge::program_engine::test
