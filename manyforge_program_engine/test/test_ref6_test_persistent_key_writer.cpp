// S2.8 pass 6: remaining reference tests of
// manyforge_program_runner/tests/test_persistent_key_writer.py on
// PersistentRegister (ref_register_support.hpp). Mechanism words drop:
// `os.replace` stall becomes the FIFO stall of RegisterDirectory::StallWrites;
// quiet-moment flush waits on the register file reaching its committed sequence
// rather than sleeping.

#include "ref_register_support.hpp"

#include <chrono>
#include <filesystem>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

const std::string kScenario = "/cells/a/cell.scenario";

class PersistentKeyWriterRef6 : public RegisterDirectory {};

// KEEP-AS-REFERENCE test_persistent_key_writer.py::test_a_change_never_waits_for_a_write_in_progress
// While the writer is stalled on its disk write, subsequent commits,
// reconcile and remove return immediately, memory holds the latest state, and
// once released the pending changes fold into one rewrite on disk.
TEST_F(PersistentKeyWriterRef6, AChangeNeverWaitsForAWriteInProgress) {
  const auto program = Program({Persistent("index", "int64"), Persistent("layer", "int64")});
  const auto &index = *program->Find("index");
  const auto &layer = *program->Find("layer");
  StallWrites();
  auto registry = Open();
  ASSERT_NE(registry, nullptr);
  ASSERT_FALSE(registry->Commit(kScenario, index, Int(1), NodeWrite(1U)));

  std::thread second([&] {
    ASSERT_FALSE(registry->Commit(kScenario, index, Int(2), NodeWrite(2U)));
    ASSERT_FALSE(registry->Commit(kScenario, layer, Int(5), Operator()));
    EXPECT_EQ(registry->Reconcile(Activation(program, 1U, "h.apply.1", kScenario)).outcome,
              ReconcileOutcome::kReconciled);
    EXPECT_TRUE(registry->Remove(kScenario, "layer", Operator()));
  });
  second.join();

  std::map<std::string, CanonicalValue> in_memory;
  for (const auto &[key, stored] : registry->Values(kScenario))
    in_memory[key] = stored.value;
  EXPECT_EQ(in_memory, (std::map<std::string, CanonicalValue>{{"index", Int(2)}}));
  EXPECT_FALSE(std::filesystem::exists(File()));

  ReleaseStalledWrite();
  std::vector<CanonicalValue> actions;
  for (const auto &edit : registry->Edits(kScenario))
    actions.push_back(EditField(edit, "action"));
  EXPECT_EQ(actions, (std::vector<CanonicalValue>{Text("set"), Text("set"), Text("set"), Text("reset")}));
  const std::uint64_t sequence = registry->sequence();
  EXPECT_EQ(sequence, 5U);

  registry.reset();
  StopDrain();
  // Several pending changes fold into a rewrite of the latest state.
  EXPECT_EQ(OnDisk(kScenario), (std::map<std::string, CanonicalValue>{{"index", Int(2)}}));
  auto reopened = Open();
  ASSERT_NE(reopened, nullptr);
  EXPECT_EQ(reopened->sequence(), sequence);
}

// KEEP-AS-REFERENCE test_persistent_key_writer.py::test_the_latest_values_are_on_disk_after_a_quiet_moment_and_after_close
// Fifty commits flush to disk in the background, then fifty more commits flush
// at close and survive reopen with the exact sequence.
TEST_F(PersistentKeyWriterRef6, TheLatestValuesAreOnDiskAfterAQuietMomentAndAfterClose) {
  const auto program = Program({Persistent("index", "int64"), Persistent("count", "int64")});
  const auto &index = *program->Find("index");
  const auto &count = *program->Find("count");
  auto registry = Open();
  ASSERT_NE(registry, nullptr);
  for (std::int64_t value = 1; value <= 50; ++value)
    ASSERT_FALSE(registry->Commit(kScenario, index, Int(value), NodeWrite(static_cast<std::uint64_t>(value))));

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  bool flushed = false;
  while (std::chrono::steady_clock::now() < deadline) {
    if (std::filesystem::exists(File())) {
      auto parsed = json_text::Parse(ReadFile(), kMaximumRegisterFileBytes);
      if (const auto *document = std::get_if<CanonicalValue>(&parsed)) {
        const CanonicalValue *seq = document->find_object_member("sequence");
        if (seq != nullptr && *seq == Int(50)) {
          flushed = true;
          break;
        }
      }
    }
    std::this_thread::yield();
  }
  ASSERT_TRUE(flushed);
  EXPECT_EQ(OnDisk(kScenario), (std::map<std::string, CanonicalValue>{{"index", Int(50)}}));

  for (std::int64_t value = 51; value <= 100; ++value)
    ASSERT_FALSE(registry->Commit(kScenario, count, Int(value), NodeWrite(static_cast<std::uint64_t>(value))));
  const std::uint64_t sequence = registry->sequence();
  registry.reset();

  auto reopened = Open();
  ASSERT_NE(reopened, nullptr);
  std::map<std::string, CanonicalValue> restored;
  for (const auto &[key, stored] : reopened->Values(kScenario))
    restored[key] = stored.value;
  EXPECT_EQ(restored, (std::map<std::string, CanonicalValue>{{"index", Int(50)}, {"count", Int(100)}}));
  EXPECT_EQ(reopened->sequence(), sequence);
  EXPECT_EQ(sequence, 100U);
}

}  // namespace
}  // namespace manyforge::program_engine::test
