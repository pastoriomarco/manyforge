// S2.8: reference tests ported after their slices (PHASE0-TEST-INVENTORY.md,
// area "Blackboard, keys and values"): the rest of
// manyforge_program_runner/tests/test_persistent_cleanup.py. Stored values
// follow the Manager's committed Scenario Applies; none ever revives. Each
// keeps its reference's expected result. Mechanism words drop: a run start
// is what it does to the values (RunStart below: the register reconciled
// with the committed activation, its values restored into the run's store);
// the start's wiring (the cycle owner and the run starter) is tested where
// it lives, and the run's audit of a drop is the register's notice.

#include "ref_register_support.hpp"

#include <set>

namespace manyforge::program_engine::test {
namespace {

const std::string kProject = "/projects/cell-pick.scenario";

std::shared_ptr<const ProgramValues> Pallet() {
  return Program({Persistent("pallet_index", "int64", Int(0)), Persistent("layer", "int64", Int(0))});
}
std::shared_ptr<const ProgramValues> WithoutPallet() { return Program({Persistent("layer", "int64", Int(0))}); }

class Manager {
 public:
  explicit Manager(std::string history = "manager-state.1") : history_(std::move(history)) {}
  CommittedActivation Apply(std::shared_ptr<const ProgramValues> program) {
    ++applies_;
    return CommittedActivation{"sha256:" + history_ + "." + std::to_string(applies_), kProject, std::move(program),
                               applies_};
  }

 private:
  std::string history_;
  std::uint64_t applies_{0U};
};

/// One run's values at its start.
struct Started {
  std::unique_ptr<PersistentValues> binding;
  std::unique_ptr<ValueStore> store;
  Reconciliation reconciliation;
  std::vector<PersistentNotice> notices;
};

class PersistentCleanupReference : public RegisterDirectory {
 protected:
  static Started RunStart(PersistentRegister &registry, const CommittedActivation &activation, const RunId run) {
    Started started;
    started.reconciliation = registry.Reconcile(activation);
    started.binding = registry.Bind(kProject, run);
    started.store = OpenStore(activation.program, nullptr, nullptr, started.binding.get(),
                              registry.Restore(kProject, *activation.program), run);
    started.notices = registry.TakeNotices();
    for (const auto &notice : started.reconciliation.dropped)
      started.notices.push_back(notice);
    return started;
  }
  static void NodeWrites(ValueStore &store, const std::string &key, const std::int64_t value) {
    auto prepared = store.PrepareResultWrite({KeyWrite{key, Int(value)}}, NodeOrigin("set_" + key));
    ASSERT_TRUE(std::holds_alternative<PreparedWrite>(prepared));
    ASSERT_FALSE(store.CommitAtResult(std::get<PreparedWrite>(std::move(prepared))));
  }
  static std::int64_t Read(const ValueStore &store, const std::string &key) {
    return static_cast<std::int64_t>(std::get<CanonicalValue>(store.Read(key)).as_number());
  }
  /// `_store_pallet_nine`: pallet_index is declared and holds 9 (layer 4);
  /// the engine saw that Apply.
  void StorePalletNine(Manager &manager) {
    auto registry = Open();
    auto run = RunStart(*registry, manager.Apply(Pallet()), RunId{1});
    NodeWrites(*run.store, "pallet_index", 9);
    NodeWrites(*run.store, "layer", 4);
  }
  [[nodiscard]] std::map<std::string, CanonicalValue> StoredOnDisk() const { return OnDisk(kProject); }
};

// KEEP-AS-REFERENCE test_persistent_cleanup.py::test_a_delete_apply_the_runner_never_activated_has_no_effect
TEST_F(PersistentCleanupReference, ADeleteApplyTheRunnerNeverActivatedHasNoEffect) {
  Manager manager;
  StorePalletNine(manager);
  static_cast<void>(manager.Apply(WithoutPallet()));  // committed; superseded before any wake
  const auto readded = manager.Apply(Pallet());       // pallet_index re-added with initial: 0
  auto registry = Open();
  auto run = RunStart(*registry, readded, RunId{1});
  // Values follow the Program the engine activates: the value stays.
  EXPECT_EQ(Read(*run.store, "pallet_index"), 9);
  EXPECT_TRUE(run.notices.empty());
}

// KEEP-AS-REFERENCE test_persistent_cleanup.py::test_values_survive_a_workbench_restart_when_the_program_still_declares_them
TEST_F(PersistentCleanupReference, ValuesSurviveAWorkbenchRestartWhenTheProgramStillDeclaresThem) {
  Manager first;
  StorePalletNine(first);
  // stop/start: the Manager starts a new history and applies the saved
  // Scenario; a new application start.
  Manager restarted("manager-state.2");
  const auto activation = restarted.Apply(WithoutPallet());
  {
    auto registry = Open(kStartB);
    const Reconciliation reconciled = registry->Reconcile(activation);
    const std::vector<PersistentNotice> expected{
        PersistentNotice{kProject, std::string("pallet_index"), std::string(kReasonNotDeclared), std::nullopt}};
    EXPECT_EQ(reconciled.dropped, expected);
    auto run = RunStart(*registry, activation, RunId{1});
    // The value the saved Program still declares survived stop/start.
    EXPECT_EQ(Read(*run.store, "layer"), 4);
  }
  EXPECT_EQ(StoredOnDisk(), (std::map<std::string, CanonicalValue>{{"layer", Int(4)}}));
}

// KEEP-AS-REFERENCE test_persistent_cleanup.py::test_a_notified_delete_apply_drops_only_the_removed_key
TEST_F(PersistentCleanupReference, ANotifiedDeleteApplyDropsOnlyTheRemovedKey) {
  Manager manager;
  StorePalletNine(manager);
  const auto without = manager.Apply(WithoutPallet());
  {
    auto notified = Open();
    const std::vector<PersistentNotice> expected{
        PersistentNotice{kProject, std::string("pallet_index"), std::string(kReasonNotDeclared), std::nullopt}};
    EXPECT_EQ(notified->Reconcile(without).dropped, expected);
    // Delivered twice: nothing more happens.
    EXPECT_EQ(notified->Reconcile(without).outcome, ReconcileOutcome::kDuplicate);
  }
  const auto readded = manager.Apply(Pallet());
  auto registry = Open();
  auto run = RunStart(*registry, readded, RunId{2});
  EXPECT_EQ(Read(*run.store, "pallet_index"), 0);
  EXPECT_EQ(registry->Values(kProject).at("layer").value, Int(4));
  EXPECT_TRUE(run.notices.empty());
}

// KEEP-AS-REFERENCE test_persistent_cleanup.py::test_a_program_without_persistent_keys_drops_its_scenarios_rows_at_run_start
TEST_F(PersistentCleanupReference, AProgramWithoutPersistentKeysDropsItsScenariosRowsAtRunStart) {
  Manager manager;
  StorePalletNine(manager);
  const auto zero = manager.Apply(Program({Key("scratch", "int64")}));
  std::set<std::pair<std::string, std::string>> dropped;
  {
    auto registry = Open();
    auto run = RunStart(*registry, zero, RunId{2});
    for (const auto &notice : run.notices)
      dropped.emplace(notice.key.value_or(""), notice.reason);
  }
  EXPECT_TRUE(StoredOnDisk().empty());
  EXPECT_EQ(dropped, (std::set<std::pair<std::string, std::string>>{
                         {"layer", std::string(kReasonNotDeclared)},
                         {"pallet_index", std::string(kReasonNotDeclared)}}));
}

// KEEP-AS-REFERENCE test_persistent_cleanup.py::test_a_cleanup_whose_file_write_fails_is_made_and_written_later
TEST_F(PersistentCleanupReference, ACleanupWhoseFileWriteFailsIsMadeAndWrittenLater) {
  Manager manager;
  StorePalletNine(manager);
  const auto without = manager.Apply(WithoutPallet());
  {
    auto registry = Open();
    FailWrites();
    // Memory is the authority: the cleanup follows the Apply and the disk
    // refuses nothing.
    const std::vector<PersistentNotice> expected{
        PersistentNotice{kProject, std::string("pallet_index"), std::string(kReasonNotDeclared), std::nullopt}};
    EXPECT_EQ(registry->Reconcile(without).dropped, expected);
    EXPECT_EQ(registry->Values(kProject).at("layer").value, Int(4));
    auto run = RunStart(*registry, without, RunId{2});
    EXPECT_EQ(Read(*run.store, "layer"), 4);
    EXPECT_TRUE(log_.WaitForErrors(1U));
    AllowWrites();
  }
  // The close wrote the latest state.
  EXPECT_EQ(StoredOnDisk(), (std::map<std::string, CanonicalValue>{{"layer", Int(4)}}));
}

// KEEP-AS-REFERENCE test_persistent_cleanup.py::test_another_register_version_refuses_the_runner_by_name
// (the engine's start opens the register; its refusal is the start's).
TEST_F(PersistentCleanupReference, AnotherRegisterVersionRefusesTheEngineByName) {
  const std::string v1 = R"({"schema_version": "manyforge.persistent_key_register.v1"})";
  WriteFile(v1);
  auto opened = PersistentRegister::Open(directory_, std::string(kStartA), log_);
  ASSERT_TRUE(std::holds_alternative<TypedError>(opened));
  EXPECT_EQ(std::get<TypedError>(opened).code(), codes::kPersistentKeyRegisterVersionUnsupported);
  EXPECT_EQ(ReadFile(), v1);
}

}  // namespace
}  // namespace manyforge::program_engine::test
