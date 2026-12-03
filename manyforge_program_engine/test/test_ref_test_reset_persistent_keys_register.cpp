// S2.8: the register half of manyforge_program_runner/tests/test_reset_persistent_keys.py
// (the cycle half is test_ref_test_reset_persistent_keys.cpp, on the cycle
// rig): the stored-value register's Reset to initial values, on a real
// register directory (ref_register_support.hpp). Mechanism words drop: the
// runner patched `os.replace`; here the writer fails on a directory where
// its temporary file goes, and its `write_failures` are its logged errors.

#include "ref_register_support.hpp"

namespace manyforge::program_engine::test {
namespace {

const std::string kProject = "/projects/cell-pick.scenario";

/// test_reset_persistent_keys.py `_declarations`.
std::shared_ptr<const ProgramValues> ResetProgram() {
  return Program({Persistent("layer", "int64", Int(0)), Persistent("counted", "int64"),
                  Persistent("limit", "float64", CanonicalValue(0.5), KeyAccess::kRead)});
}

class ResetPersistentKeysRegisterReference : public RegisterDirectory {};

// KEEP-AS-REFERENCE test_reset_persistent_keys.py::test_register_reset_whose_file_write_fails_is_made_in_memory:
// a Reset to initial values whose file write fails is made in memory (the
// forgotten values returned, one change), the failure is counted, and the
// file keeps the last state written.
TEST_F(ResetPersistentKeysRegisterReference, ARegisterResetWhoseFileWriteFailsIsMadeInMemory) {
  const auto program = ResetProgram();
  {
    auto registry = Open();
    ASSERT_NE(registry, nullptr);
    ASSERT_EQ(registry->Reconcile(Activation(program, 1U, "h.apply.1", kProject)).outcome,
              ReconcileOutcome::kReconciled);
    ASSERT_FALSE(registry->Commit(kProject, *program->Find("counted"), Int(7), Operator()));
    ASSERT_FALSE(registry->Commit(kProject, *program->Find("layer"), Int(3), Operator()));
    ASSERT_FALSE(registry->Commit(kProject, *program->Find("limit"), CanonicalValue(0.7), Operator()));
  }  // the writer writes the latest state
  const std::string original = ReadFile();
  ASSERT_EQ(OnDisk(kProject).size(), 3U);
  auto registry = Open();
  ASSERT_NE(registry, nullptr);
  ASSERT_EQ(registry->Values(kProject).size(), 3U);
  const std::uint64_t sequence = registry->sequence();
  FailWrites();
  EXPECT_EQ(registry->ResetToInitial(kProject, *program, Operator()),
            (KeyValues{{"counted", Int(7)}, {"layer", Int(3)}, {"limit", CanonicalValue(0.7)}}));
  EXPECT_TRUE(registry->Values(kProject).empty());
  EXPECT_EQ(registry->sequence(), sequence + 1U);
  ASSERT_TRUE(log_.WaitForErrors(1U));
  EXPECT_EQ(ReadFile(), original);
}

}  // namespace
}  // namespace manyforge::program_engine::test
