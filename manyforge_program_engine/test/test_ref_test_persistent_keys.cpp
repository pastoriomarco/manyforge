// S2.8: reference tests ported after their slices (PHASE0-TEST-INVENTORY.md,
// area "Blackboard, keys and values"): the rest of
// manyforge_program_runner/tests/test_persistent_keys.py, on the
// stored-values register (persistent_register.hpp). Each keeps its
// reference's expected result; the mechanism words drop: the runner's
// `wait_written` and `write_failures` counter become the register's close
// (which writes the latest state) and its logged write failures.

#include "ref_register_support.hpp"

namespace manyforge::program_engine::test {
namespace {

const std::string kCellA = "/cells/a/cell.scenario";
const std::string kCellB = "/cells/b/cell.scenario";

std::shared_ptr<const ProgramValues> Keys(const std::vector<std::string> &keys) {
  std::vector<KeyDeclaration> declarations;
  for (const auto &key : keys)
    declarations.push_back(Persistent(key, "int64"));
  return Program(std::move(declarations));
}

/// The Manager's committed Applies of one publication history: each Apply
/// has its digest and its number in this start.
class Manager {
 public:
  explicit Manager(std::string history = "h") : history_(std::move(history)) {}
  CommittedActivation Apply(const std::string &project, std::shared_ptr<const ProgramValues> program) {
    ++applies_;
    return CommittedActivation{history_ + ".apply." + std::to_string(applies_), project, std::move(program),
                               applies_};
  }

 private:
  std::string history_;
  std::uint64_t applies_{0U};
};

class PersistentKeysReference : public RegisterDirectory {
 protected:
  static CommittedActivation Reconciled(PersistentRegister &registry, Manager &manager,
                                        const std::string &project,
                                        std::shared_ptr<const ProgramValues> program) {
    auto activation = manager.Apply(project, std::move(program));
    EXPECT_EQ(registry.Reconcile(activation).outcome, ReconcileOutcome::kReconciled);
    return activation;
  }
  static void Commit(PersistentRegister &registry, const std::string &project,
                     const ProgramValues &program, const std::string &key, const std::int64_t value) {
    ASSERT_FALSE(registry.Commit(project, *program.Find(key), Int(value), Operator()));
  }
};

// KEEP-AS-REFERENCE test_persistent_keys.py::test_an_observed_delete_apply_drops_the_value_for_good
TEST_F(PersistentKeysReference, AnObservedDeleteApplyDropsTheValueForGood) {
  auto registry = Open();
  Manager manager;
  const auto both = Keys({"pallet_index", "layer"});
  Reconciled(*registry, manager, kCellA, both);
  Commit(*registry, kCellA, *both, "pallet_index", 9);
  Commit(*registry, kCellA, *both, "layer", 2);

  const auto deleted = Reconciled(*registry, manager, kCellA, Keys({"layer"}));
  const auto readded = Reconciled(*registry, manager, kCellA, Keys({"pallet_index", "layer"}));

  EXPECT_EQ(registry->Restore(kCellA, *deleted.program), (KeyValues{{"layer", Int(2)}}));
  EXPECT_EQ(registry->Restore(kCellA, *readded.program), (KeyValues{{"layer", Int(2)}}));
}

// KEEP-AS-REFERENCE test_persistent_keys.py::test_an_apply_the_runner_never_activated_has_no_effect
TEST_F(PersistentKeysReference, AnApplyTheRunnerNeverActivatedHasNoEffect) {
  auto registry = Open();
  Manager manager;
  const auto both = Keys({"pallet_index", "layer"});
  Reconciled(*registry, manager, kCellA, both);
  Commit(*registry, kCellA, *both, "pallet_index", 9);
  Commit(*registry, kCellA, *both, "layer", 2);
  const std::size_t edits = registry->Edits(kCellA).size();

  static_cast<void>(manager.Apply(kCellA, Keys({"layer"})));  // never activated
  const auto readded = manager.Apply(kCellA, Keys({"pallet_index", "layer"}));
  const Reconciliation result = registry->Reconcile(readded);  // e.g. at Run start

  EXPECT_EQ(result.outcome, ReconcileOutcome::kReconciled);
  EXPECT_TRUE(result.dropped.empty());
  EXPECT_EQ(registry->Restore(kCellA, *readded.program),
            (KeyValues{{"layer", Int(2)}, {"pallet_index", Int(9)}}));
  EXPECT_EQ(registry->Edits(kCellA).size(), edits);  // nothing recorded
  // The current declarations still decide: a key it does not declare goes.
  const auto narrowed = manager.Apply(kCellA, Keys({"layer"}));
  const std::vector<PersistentNotice> expected{
      PersistentNotice{kCellA, std::string("pallet_index"), std::string(kReasonNotDeclared), std::nullopt}};
  EXPECT_EQ(registry->Reconcile(narrowed).dropped, expected);
}

// KEEP-AS-REFERENCE test_persistent_keys.py::test_the_current_activation_again_changes_nothing
TEST_F(PersistentKeysReference, TheCurrentActivationAgainChangesNothing) {
  auto registry = Open();
  Manager manager;
  const auto narrow = Reconciled(*registry, manager, kCellA, Keys({"x"}));
  EXPECT_EQ(registry->Reconcile(narrow).outcome, ReconcileOutcome::kDuplicate);
  const auto wide = Reconciled(*registry, manager, kCellA, Keys({"x", "y"}));
  Commit(*registry, kCellA, *wide.program, "y", 7);
  const std::uint64_t sequence = registry->sequence();

  // A repeated wake is a no-op ...
  EXPECT_EQ(registry->Reconcile(wide).outcome, ReconcileOutcome::kDuplicate);
  // ... and a late read of an older activation of this start never cleans
  // up against its outdated declarations.
  const CommittedActivation late{narrow.record_digest, kCellA, Keys({"x"}), narrow.apply_id};
  EXPECT_EQ(registry->Reconcile(late).outcome, ReconcileOutcome::kStale);
  EXPECT_EQ(registry->sequence(), sequence);
  EXPECT_EQ(registry->Restore(kCellA, *wide.program), (KeyValues{{"y", Int(7)}}));
}

// KEEP-AS-REFERENCE test_persistent_keys.py::test_a_new_start_keeps_rows_that_still_fit
TEST_F(PersistentKeysReference, ANewStartKeepsRowsThatStillFit) {
  {
    auto registry = Open(kStartA);
    Manager first("first");
    const auto count = Reconciled(*registry, first, kCellB, Keys({"count"}));
    Commit(*registry, kCellB, *count.program, "count", 1);
    const auto a = Reconciled(*registry, first, kCellA, Keys({"index", "gone"}));
    Commit(*registry, kCellA, *a.program, "index", 2);
    Commit(*registry, kCellA, *a.program, "gone", 3);
  }
  // A new application start: the Manager counts its Apply numbers from 1
  // again; the new start's activation is the later one.
  auto registry = Open(kStartB);
  const auto again = Manager("second").Apply(kCellA, Keys({"index"}));
  const Reconciliation result = registry->Reconcile(again);

  EXPECT_EQ(result.outcome, ReconcileOutcome::kReconciled);
  const std::vector<PersistentNotice> expected{
      PersistentNotice{kCellA, std::string("gone"), std::string(kReasonNotDeclared), std::nullopt}};
  EXPECT_EQ(result.dropped, expected);
  EXPECT_EQ(registry->Restore(kCellA, *again.program), (KeyValues{{"index", Int(2)}}));
  EXPECT_EQ(registry->Values(kCellB).at("count").value, Int(1));
}

// KEEP-AS-REFERENCE test_persistent_keys.py::test_many_applies_in_one_start_keep_the_values
TEST_F(PersistentKeysReference, ManyAppliesInOneStartKeepTheValues) {
  const auto index = Keys({"index"});
  {
    auto registry = Open();
    Manager manager;
    Reconciled(*registry, manager, kCellA, index);
    Commit(*registry, kCellA, *index, "index", 7);
    for (int i = 0; i < 300; ++i)
      Reconciled(*registry, manager, kCellA, index);
    EXPECT_EQ(registry->Restore(kCellA, *index), (KeyValues{{"index", Int(7)}}));
  }
  auto reopened = Open();
  EXPECT_EQ(reopened->Restore(kCellA, *index), (KeyValues{{"index", Int(7)}}));
}

// KEEP-AS-REFERENCE test_persistent_keys.py::test_a_cleanup_whose_file_write_fails_is_made_in_memory_and_written_later
TEST_F(PersistentKeysReference, ACleanupWhoseFileWriteFailsIsMadeInMemoryAndWrittenLater) {
  Manager manager;
  {
    auto registry = Open();
    const auto index = Reconciled(*registry, manager, kCellA, Keys({"index"}));
    Commit(*registry, kCellA, *index.program, "index", 5);
  }
  auto registry = Open();
  const auto removed = manager.Apply(kCellA, Keys({}));
  FailWrites();
  // Memory is the authority: the cleanup is made, the disk does not refuse it.
  EXPECT_EQ(registry->Reconcile(removed).outcome, ReconcileOutcome::kReconciled);
  EXPECT_TRUE(registry->Values(kCellA).empty());
  EXPECT_EQ(registry->activation()->record_digest, "h.apply.2");
  ASSERT_TRUE(log_.WaitForErrors(1U));
  EXPECT_EQ(registry->Reconcile(removed).outcome, ReconcileOutcome::kDuplicate);
  AllowWrites();
  // The close writes the latest state again.
  registry.reset();
  auto reopened = Open();
  EXPECT_TRUE(reopened->Values(kCellA).empty());
  EXPECT_EQ(reopened->activation()->record_digest, "h.apply.2");
  EXPECT_EQ(log_.Errors(), 1U);
}

// KEEP-AS-REFERENCE test_persistent_keys.py::test_drop_forgets_a_refused_restored_value_with_a_notice
TEST_F(PersistentKeysReference, DropForgetsARefusedRestoredValueWithANotice) {
  auto registry = Open();
  Manager manager;
  const auto pose = Reconciled(*registry, manager, kCellA, Keys({"pose"}));
  Commit(*registry, kCellA, *pose.program, "pose", 1);

  RegisterEditIdentity run_start;
  run_start.source_label = "run_start";
  run_start.program_run_id = RunId{1};  // kept as the integer it is
  const TypedError refusal = TypedError::Make("persistent_key_value_invalid");
  registry->Drop(kCellA, "pose", kReasonValueInvalid, refusal, run_start);

  EXPECT_TRUE(registry->Values(kCellA).empty());
  const std::vector<PersistentNotice> expected{PersistentNotice{
      kCellA, std::string("pose"), std::string(kReasonValueInvalid), refusal}};
  EXPECT_EQ(registry->TakeNotices(), expected);
  std::vector<CanonicalValue> dropped;
  for (const auto &edit : registry->Edits(kCellA))
    if (EditField(edit, "action") == Text("dropped"))
      dropped.push_back(edit);
  ASSERT_EQ(dropped.size(), 1U);
  EXPECT_EQ(EditField(dropped[0], "reason"), Text("value_invalid"));
  EXPECT_EQ(Member(EditField(dropped[0], "error").as_object(), "code"), Text("persistent_key_value_invalid"));
  EXPECT_EQ(EditField(dropped[0], "program_run_id"), Int(1));
  EXPECT_EQ(EditField(dropped[0], "source_label"), Text("run_start"));

  // A removal whose file write fails is made in memory with its notice.
  registry.reset();  // Every write so far is on disk.
  auto again = Open();
  FailWrites();
  Commit(*again, kCellA, *pose.program, "pose", 2);
  ASSERT_TRUE(log_.WaitForErrors(1U));
  again->Drop(kCellA, "pose", kReasonValueInvalid, TypedError::Make("persistent_key_value_invalid"), run_start);
  EXPECT_TRUE(again->Values(kCellA).empty());
  const auto notices = again->TakeNotices();
  ASSERT_EQ(notices.size(), 1U);
  EXPECT_EQ(notices[0].key, "pose");
  EXPECT_TRUE(log_.WaitForErrors(2U)) << log_.Text();
  AllowWrites();
}

// KEEP-AS-REFERENCE test_persistent_keys.py::test_a_failed_file_write_fails_no_change_and_is_counted_once_per_write
TEST_F(PersistentKeysReference, AFailedFileWriteFailsNoChangeAndIsCountedOncePerWrite) {
  const auto index = Keys({"index"});
  {
    auto registry = Open();
    Manager manager;
    Reconciled(*registry, manager, kCellA, index);
    Commit(*registry, kCellA, *index, "index", 1);
  }
  const std::string written = ReadFile();
  auto registry = Open();
  FailWrites();
  const RegisterEditIdentity edit = Operator();
  const auto &declaration = *index->Find("index");
  // Every kind of change is made and answers; each write that fails is
  // logged once.
  const std::vector<std::function<void()>> changes{
      [&] { ASSERT_FALSE(registry->Commit(kCellA, declaration, Int(2), edit)); },
      [&] { EXPECT_TRUE(registry->Remove(kCellA, "index", edit)); },
      [&] { ASSERT_FALSE(registry->Commit(kCellA, declaration, Int(3), NodeWrite())); },
      [&] { EXPECT_EQ(registry->Clear(kCellA, *index, edit), 1U); },
      [&] { ASSERT_FALSE(registry->Commit(kCellA, declaration, Int(4), NodeWrite())); },
      [&] { EXPECT_EQ(registry->ResetToInitial(kCellA, *index, edit).size(), 1U); },
  };
  std::size_t count = 0U;
  for (const auto &change : changes) {
    change();
    ++count;
    ASSERT_TRUE(log_.WaitForErrors(count)) << log_.Text();
    EXPECT_EQ(log_.Errors(), count);
  }
  EXPECT_TRUE(registry->Values(kCellA).empty());
  EXPECT_EQ(registry->sequence(), 8U);
  // The file still holds the last state written.
  EXPECT_EQ(ReadFile(), written);
}

// KEEP-AS-REFERENCE test_persistent_keys.py::test_an_older_file_beside_an_existing_register_logs_nothing
TEST_F(PersistentKeysReference, AnOlderFileBesideAnExistingRegisterLogsNothing) {
  {
    auto registry = Open();
    Manager manager;
    const auto index = Reconciled(*registry, manager, kCellA, Keys({"index"}));
    Commit(*registry, kCellA, *index.program, "index", 5);
  }
  {
    std::ofstream older(directory_ / "persistent-keys.json");
    older << "{}";
  }
  const std::size_t lines = log_.Lines();
  auto reopened = Open();
  EXPECT_EQ(reopened->Values(kCellA).at("index").value, Int(5));
  EXPECT_EQ(log_.Lines(), lines);
}

// KEEP-AS-REFERENCE test_persistent_keys.py::test_same_named_projects_in_different_folders_keep_separate_values
TEST_F(PersistentKeysReference, SameNamedProjectsInDifferentFoldersKeepSeparateValues) {
  const std::string first = "/site/line1/pick.scenario";
  const std::string second = "/site/line2/pick.scenario";
  {
    auto registry = Open();
    Manager manager;
    const auto one = Reconciled(*registry, manager, first, Keys({"index"}));
    Commit(*registry, first, *one.program, "index", 4);
    const auto two = Reconciled(*registry, manager, second, Keys({"index"}));
    EXPECT_TRUE(registry->Restore(second, *two.program).empty());
    Commit(*registry, second, *two.program, "index", 7);
    // The renamed or moved folder is another project: it starts empty.
    const auto moved = Reconciled(*registry, manager, "/site/line1/renamed.scenario", Keys({"index"}));
    EXPECT_TRUE(registry->Restore("/site/line1/renamed.scenario", *moved.program).empty());
  }
  auto reopened = Open();
  EXPECT_EQ(reopened->Values(first).at("index").value, Int(4));
  EXPECT_EQ(reopened->Values(second).at("index").value, Int(7));
}

// KEEP-AS-REFERENCE test_persistent_keys.py::test_a_project_path_is_bounded_to_4096_bytes
TEST_F(PersistentKeysReference, AProjectPathIsBoundedTo4096Bytes) {
  auto registry = Open();
  const std::string longest = "/" + std::string(4095U, 'p');
  Manager manager;
  const auto index = Reconciled(*registry, manager, longest, Keys({"index"}));
  ASSERT_FALSE(registry->Commit(longest, *index.program->Find("index"), Int(1), Operator()));
  const auto refused = registry->Commit(longest + "p", *index.program->Find("index"), Int(1), Operator());
  ASSERT_TRUE(refused.has_value());
  EXPECT_EQ(refused->code(), codes::kPersistentKeyStorageUnavailable);
  EXPECT_EQ(refused->reason(), std::optional<ErrorReason>(ErrorReason::project_path_invalid));
  const auto *limit = refused->error().details_as_size_limit();
  ASSERT_NE(limit, nullptr);
  EXPECT_EQ(limit->limit(), std::optional<std::int64_t>(4096));
}

// KEEP-AS-REFERENCE test_persistent_keys.py::test_a_v4_register_is_refused_by_name_and_left_untouched
TEST_F(PersistentKeysReference, AV4RegisterIsRefusedByNameAndLeftUntouched) {
  const std::string earlier =
      R"({"schema_version": "manyforge.persistent_key_register.v4", "sequence": 1, "rows": [)"
      R"({"project_path": "/cells/a/cell.scenario", "key": "index", "fingerprint": "x", "value": 3, "sequence": 1}],)"
      R"( "edits": [], "activation": null, "reconciled_applies": [], "unobserved_applies": []})";
  WriteFile(earlier);
  auto opened = PersistentRegister::Open(directory_, std::string(kStartA), log_);
  ASSERT_TRUE(std::holds_alternative<TypedError>(opened));
  EXPECT_EQ(std::get<TypedError>(opened).code(), codes::kPersistentKeyRegisterVersionUnsupported);
  EXPECT_EQ(ReadFile(), earlier);
}

}  // namespace
}  // namespace manyforge::program_engine::test
