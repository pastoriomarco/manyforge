// S2.8: reference tests ported after their slices (reference test area
// "Blackboard, keys and values"):
// manyforge_program_runner/tests/test_persistent_values.py, operator edits
// of persistent values with and without a run, on the engine's stored-value
// commands (stored_value_commands.hpp) and the register. Each keeps its
// reference's expected result; mechanism words drop: the runner's
// `_runtime` and Headless fake become a command decided on an Applied
// Program read the test hands it (the `applied_selection` read and its
// parsing into AppliedValues are S2.7's builder); a live run's edit is the
// command's `ToRun`, applied to the run's store as the run owner applies it.
// The P1 listing (`read_persistent_values`, the cycle owner's) and the
// request-key replay (the cycle owner's in-memory dedup set, OD-498 (b)) are tested where they live.

#include "ref_register_support.hpp"
#include "typed_command_support.hpp"

#include "manyforge_program_engine/stored_value_commands.hpp"

#include <set>
#include <tuple>

// GCC 13 reports the std::string inside a defaulted
// std::optional<StoredValueCommand::LiveRun> argument as maybe uninitialized
// when the optional is destroyed (a known false positive under -Werror; the
// optional is always constructed). Test-only.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

const std::string kProject = "/projects/cell-pick.scenario";
const std::string kRevision = "sha256:" + std::string(64U, 'e');

std::string RequestKey(const int n) {
  std::string text = std::to_string(n);
  return std::string(32U - text.size(), '0') + text;
}

/// test_persistent_values.py `_DOCUMENT`.
std::shared_ptr<const ProgramValues> CellProgram() {
  return Program({Persistent("layer", "int64", Int(0)), Persistent("counted", "int64"),
                  Persistent("limit", "float64", CanonicalValue(0.5), KeyAccess::kRead),
                  Key("scratch", "int64")});
}

class NoRequests final : public OwnerRequests {
 public:
  std::variant<RequestRef, TypedError> Send(RunId, const OutgoingRequest &request,
                                            OwnerAnswerSink &) override {
    sent.push_back(request.frame.index());
    return RequestRef{request.link(), sent.size()};
  }
  std::vector<std::size_t> sent;
};

/// The Manager's committed Applies, as the command reads the current one.
class Manager final : public AppliedValueSource {
 public:
  explicit Manager(std::string history = "manager-state.1") : history_(std::move(history)) {
    Apply(CellProgram());
  }
  /// Commits one Apply; nothing tells the engine about it.
  std::string Apply(std::shared_ptr<const ProgramValues> program, std::string project = kProject,
                    std::string revision = kRevision) {
    ++applies_;
    current_.activation.record_digest = "sha256:" + history_ + "." + std::to_string(applies_);
    current_.activation.project_path = std::move(project);
    current_.activation.program = std::move(program);
    current_.activation.apply_id = applies_;
    current_.scenario_id = "cell-pick";
    current_.program_revision = std::move(revision);
    refusal.reset();
    return current_.activation.record_digest;
  }
  std::variant<AppliedValues, TypedError> FromApplied(const AppliedProgram &, const CatalogParameterRules *) override {
    if (refusal.has_value())
      return *refusal;
    return current_;
  }
  [[nodiscard]] const AppliedValues &current() const { return current_; }
  std::optional<TypedError> refusal;

 private:
  std::string history_;
  std::uint64_t applies_{0U};
  AppliedValues current_;
};

class PersistentValuesReference : public RegisterDirectory {
 protected:
  void SetUp() override {
    RegisterDirectory::SetUp();
    register_ = Open();
    // The operator page reads the values (reconciling them) before editing.
    ASSERT_TRUE(std::holds_alternative<Object>(Run(StoredValueCommand::Action::kReconcile, {})));
  }
  void TearDown() override {
    register_.reset();
    RegisterDirectory::TearDown();
  }

  StoredValueCommand::Outcome Run(const StoredValueCommand::Action action, Object members,
                                  std::optional<StoredValueCommand::LiveRun> live = std::nullopt) {
    StoredValueCommand command(requests_, register_.get(), manager_, action, TypedEdit(members),
                               std::move(live), [](StoredValueCommand::Outcome) {});
    return command.Decide({});
  }
  /// `_edit`: what the operator page sends.
  [[nodiscard]] Object Edit(const std::string &key, const int request, Object extra = {}) const {
    Object members{{"request_key", Text(RequestKey(request))},
                   {"source_label", Text("operator_ui")},
                   {"project_path", Text(kProject)},
                   {"key", Text(key)},
                   {"expected_program_revision", Text(kRevision)}};
    for (auto &member : extra) {
      bool replaced = false;
      for (auto &[name, value] : members)
        if (name == member.first) {
          value = member.second;
          replaced = true;
        }
      if (!replaced)
        members.push_back(std::move(member));
    }
    return members;
  }
  StoredValueCommand::Outcome Set(const std::string &key, const std::int64_t value, const int request,
                                  Object extra = {},
                                  std::optional<StoredValueCommand::LiveRun> live = std::nullopt) {
    extra.emplace_back("value", Int(value));
    return Run(StoredValueCommand::Action::kSet, Edit(key, request, std::move(extra)), std::move(live));
  }
  StoredValueCommand::Outcome Reset(const std::string &key, const int request, Object extra = {},
                                    std::optional<StoredValueCommand::LiveRun> live = std::nullopt) {
    return Run(StoredValueCommand::Action::kReset, Edit(key, request, std::move(extra)), std::move(live));
  }
  StoredValueCommand::Outcome Clear(const int request, Object extra = {},
                                    std::optional<StoredValueCommand::LiveRun> live = std::nullopt) {
    Object members{{"request_key", Text(RequestKey(request))},
                   {"source_label", Text("operator_ui")},
                   {"project_path", Text(kProject)}};
    for (auto &member : extra)
      members.push_back(std::move(member));
    return Run(StoredValueCommand::Action::kClear, std::move(members), std::move(live));
  }
  static std::string Code(const StoredValueCommand::Outcome &outcome) {
    const auto *error = std::get_if<TypedError>(&outcome);
    return error != nullptr ? std::string(error->code()) : std::string();
  }
  static const CanonicalValue &Field(const StoredValueCommand::Outcome &outcome, const std::string_view name) {
    static const CanonicalValue kMissing;
    const auto *object = std::get_if<Object>(&outcome);
    if (object == nullptr)
      return kMissing;
    for (const auto &[member, value] : *object)
      if (member == name)
        return value;
    return kMissing;
  }
  [[nodiscard]] std::map<std::string, CanonicalValue> Stored(const std::string &project = kProject) const {
    std::map<std::string, CanonicalValue> values;
    for (const auto &[key, stored] : register_->Values(project))
      values[key] = stored.value;
    return values;
  }
  void Reopen(const std::string_view start = kStartA) {
    register_.reset();
    register_ = Open(start);
  }

  NoRequests requests_;
  Manager manager_;
  std::unique_ptr<PersistentRegister> register_;
};

/// The run owner's application of a live-run edit (run_owner.cpp
/// `ApplyWrite` / `ApplyResetValue`): the run's store, origin
/// `runtime_control`, the edit's request key (its audit label `runtime_control`).
std::variant<InputWrite, TypedError> ApplyAsTheRunOwner(ValueStore &store, const StoredValueCommand::ToRun &edit,
                                                        const RunId run) {
  WriteOrigin origin;
  origin.value_source = "runtime_control";
  origin.program_run_id = run;
  // As RunOwner::ApplyWrite / ApplyResetValue: the edit through the live run
  // is the run's runtime control's, never the caller's label.
  if (const auto *write = std::get_if<BlackboardWriteRequest>(&edit.request)) {
    if (!write->request_key.empty())
      origin.request_key = write->request_key;
    return store.WriteInput(write->key, write->value, origin);
  }
  const auto &reset = std::get<ValueResetRequest>(edit.request);
  if (!reset.request_key.empty())
    origin.request_key = reset.request_key;
  return store.ResetToInitial(reset.key, origin);
}

// KEEP-AS-REFERENCE test_persistent_values.py::test_values_are_listed_set_reset_and_cleared_without_a_run
// (the edits; the listing is the cycle owner's `read_persistent_values`).
TEST_F(PersistentValuesReference, ValuesAreSetResetAndClearedWithoutARun) {
  const auto written = Set("layer", 3, 1);
  EXPECT_EQ(Field(written, "action"), Text("set"));
  EXPECT_EQ(Stored().at("layer"), Int(3));
  // In memory when success is reported; the writer stores it afterwards.
  Reopen();
  EXPECT_EQ(Stored().at("layer"), Int(3));

  ASSERT_TRUE(std::holds_alternative<Object>(Reset("layer", 2)));
  EXPECT_FALSE(Stored().contains("layer"));

  ASSERT_TRUE(std::holds_alternative<Object>(Set("layer", 4, 3)));
  ASSERT_TRUE(std::holds_alternative<Object>(Set("counted", 7, 4)));
  // A read key's stored value (the Program wrote it) is the Program's own.
  RegisterEditIdentity program_write;
  program_write.source_label = "program_node";
  ASSERT_FALSE(register_->Commit(kProject, *CellProgram()->Find("limit"), CanonicalValue(0.7), program_write));
  // Clear is one Reset per writable key: read keys keep their stored value.
  const auto cleared = Clear(5);
  EXPECT_EQ(Field(cleared, "removed").as_number(), 2.0);
  EXPECT_EQ(Stored(), (std::map<std::string, CanonicalValue>{{"limit", CanonicalValue(0.7)}}));
  // Every accepted edit is audited with its request, in commit order.
  std::vector<std::tuple<CanonicalValue, CanonicalValue, CanonicalValue>> audited;
  for (const auto &edit : register_->Edits(kProject)) {
    // Each change names the application start that wrote it.
    EXPECT_EQ(EditField(edit, "application_start_id"), Text(std::string(kStartA)));
    if (!EditField(edit, "request_key").is_null())
      audited.emplace_back(EditField(edit, "action"), EditField(edit, "key"), EditField(edit, "request_key"));
  }
  const std::vector<std::tuple<CanonicalValue, CanonicalValue, CanonicalValue>> expected{
      {Text("set"), Text("layer"), Text(RequestKey(1))},
      {Text("reset"), Text("layer"), Text(RequestKey(2))},
      {Text("set"), Text("layer"), Text(RequestKey(3))},
      {Text("set"), Text("counted"), Text(RequestKey(4))},
      {Text("clear"), CanonicalValue(), Text(RequestKey(5))},
  };
  EXPECT_EQ(audited, expected);
}

// KEEP-AS-REFERENCE test_persistent_values.py::test_a_value_written_under_an_earlier_start_keeps_that_start
TEST_F(PersistentValuesReference, AValueWrittenUnderAnEarlierStartKeepsThatStart) {
  ASSERT_TRUE(std::holds_alternative<Object>(Set("layer", 3, 1)));
  Reopen(kStartB);
  ASSERT_TRUE(std::holds_alternative<Object>(Run(StoredValueCommand::Action::kReconcile, {})));
  EXPECT_EQ(Stored().at("layer"), Int(3));
  const auto starts = [&] {
    std::vector<CanonicalValue> seen;
    for (const auto &edit : register_->Edits(kProject))
      if (EditField(edit, "action") == Text("set"))
        seen.push_back(EditField(edit, "application_start_id"));
    return seen;
  };
  EXPECT_EQ(starts(), std::vector<CanonicalValue>{Text(std::string(kStartA))});
  ASSERT_TRUE(std::holds_alternative<Object>(Set("layer", 4, 2)));
  EXPECT_EQ(starts(), (std::vector<CanonicalValue>{Text(std::string(kStartA)), Text(std::string(kStartB))}));
}

// KEEP-AS-REFERENCE test_persistent_values.py::test_edits_are_validated_like_a_run_write_and_refused_by_name
// (the value check of a run's write is the Applied Program's, S2.7's
// builder: its 1.5-for-int64 case is not asserted here).
TEST_F(PersistentValuesReference, EditsAreValidatedAndRefusedByName) {
  // Set and Reset are both operator value changes: a read key refuses both.
  EXPECT_EQ(Code(Set("limit", 1, 1)), codes::kPersistentKeyAccessConflict);
  EXPECT_EQ(Code(Reset("limit", 2)), codes::kPersistentKeyAccessConflict);
  EXPECT_EQ(Code(Set("scratch", 1, 3)), codes::kPersistentKeyNotFound);
  EXPECT_EQ(Code(Set("layer", 1, 4, {{"expected_program_revision", Text("sha256:" + std::string(64U, '0'))}})),
            codes::kPersistentKeyProgramStale);
  // An edit names the project folder the operator saw; another is refused.
  EXPECT_EQ(Code(Set("layer", 1, 5, {{"project_path", Text("/projects/other/cell-pick.scenario")}})),
            codes::kPersistentKeyScenarioConflict);

  manager_.Apply(CellProgram(), "/projects/other-scenario.scenario");
  // A read follows the Applied project; an edit made on the old one is refused.
  const auto reconciled = Run(StoredValueCommand::Action::kReconcile, {});
  EXPECT_EQ(Field(reconciled, "project_path"), Text("/projects/other-scenario.scenario"));
  EXPECT_EQ(Code(Set("layer", 1, 6)), codes::kPersistentKeyScenarioConflict);
  // Clear resets the Applied Program's writable keys, so it needs that Program.
  EXPECT_EQ(Code(Clear(7)), codes::kPersistentKeyScenarioConflict);
  manager_.refusal = TypedError::Make(codes::kPersistentKeyActivationUnavailable, ErrorReason::activation_refused);
  EXPECT_EQ(Code(Run(StoredValueCommand::Action::kReconcile, {})), codes::kPersistentKeyActivationUnavailable);
  // A Scenario applied without a Program declares no keys to edit.
  manager_.Apply(nullptr);
  EXPECT_EQ(Code(Run(StoredValueCommand::Action::kReconcile, {})), codes::kPersistentKeyProgramUnavailable);
  Reopen();
  EXPECT_TRUE(Stored().empty());
}

// KEEP-AS-REFERENCE test_persistent_values.py::test_a_live_run_owns_the_values_and_serializes_operator_edits
// (the run's own refusal while halted is the run owner's; the runtime
// controls' audit is S2.7's status builder).
TEST_F(PersistentValuesReference, ALiveRunOwnsTheValuesAndSerializesOperatorEdits) {
  const auto program = CellProgram();
  RegisterEditIdentity before;
  before.source_label = "program_node";
  ASSERT_FALSE(register_->Commit(kProject, *program->Find("layer"), Int(4), before));
  auto binding = register_->Bind(kProject, RunId{1});
  auto store = OpenStore(program, nullptr, nullptr, binding.get(), register_->Restore(kProject, *program), RunId{1});
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("layer")), Int(4));
  const StoredValueCommand::LiveRun live{1U, 1U, manager_.current().activation.record_digest};
  std::uint64_t revision = 1U;
  const auto through_run = [&](StoredValueCommand::Outcome outcome) {
    ASSERT_TRUE(std::holds_alternative<StoredValueCommand::ToRun>(outcome)) << Code(outcome);
    ASSERT_TRUE(std::holds_alternative<InputWrite>(
        ApplyAsTheRunOwner(*store, std::get<StoredValueCommand::ToRun>(outcome), RunId{1})));
    ++revision;
  };
  const auto fence = [&] {
    return Object{{"program_run_id", Int(1)}, {"expected_run_revision", Int(static_cast<std::int64_t>(revision))}};
  };

  const auto written = Set("layer", 5, 1, fence(), StoredValueCommand::LiveRun{1U, revision, live.applied_record_digest});
  ASSERT_TRUE(std::holds_alternative<StoredValueCommand::ToRun>(written));
  EXPECT_EQ(std::get<BlackboardWriteRequest>(std::get<StoredValueCommand::ToRun>(written).request).value, Int(5));
  through_run(written);
  // The run's own store took the write: visible value and register agree.
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("layer")), Int(5));
  EXPECT_EQ(Stored().at("layer"), Int(5));

  through_run(Reset("layer", 2, fence(), StoredValueCommand::LiveRun{1U, revision, live.applied_record_digest}));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("layer")), Int(0));
  EXPECT_EQ(store->Record("layer")->origin.value_source, "initial");
  EXPECT_FALSE(Stored().contains("layer"));
  through_run(Set("counted", 2, 3, fence(), StoredValueCommand::LiveRun{1U, revision, live.applied_record_digest}));
  through_run(Reset("counted", 4, fence(), StoredValueCommand::LiveRun{1U, revision, live.applied_record_digest}));
  // A key without `initial:` is empty again after Reset.
  EXPECT_EQ(std::get<ReadFailure>(store->Read("counted")).problem, ReadProblem::kNoValue);
  // Clearing would bypass the live store; the run must end first.
  EXPECT_EQ(Code(Clear(5, {}, StoredValueCommand::LiveRun{1U, revision, live.applied_record_digest})),
            codes::kPersistentKeyRunConflict);

  // Edits through the run are attributed to it and keep their request.
  std::vector<std::tuple<CanonicalValue, CanonicalValue, CanonicalValue, CanonicalValue, CanonicalValue>> audited;
  for (const auto &edit : register_->Edits(kProject))
    if (!EditField(edit, "request_key").is_null())
      audited.emplace_back(EditField(edit, "action"), EditField(edit, "key"), EditField(edit, "request_key"),
                           EditField(edit, "source_label"), EditField(edit, "program_run_id"));
  const std::vector<std::tuple<CanonicalValue, CanonicalValue, CanonicalValue, CanonicalValue, CanonicalValue>>
      expected{
          {Text("set"), Text("layer"), Text(RequestKey(1)), Text("runtime_control"), Int(1)},
          {Text("reset"), Text("layer"), Text(RequestKey(2)), Text("runtime_control"), Int(1)},
          {Text("set"), Text("counted"), Text(RequestKey(3)), Text("runtime_control"), Int(1)},
          {Text("reset"), Text("counted"), Text(RequestKey(4)), Text("runtime_control"), Int(1)},
      };
  EXPECT_EQ(audited, expected);
}

// KEEP-AS-REFERENCE test_persistent_values.py::test_a_failed_reset_leaves_the_stored_and_visible_value
TEST_F(PersistentValuesReference, AFailedResetLeavesTheStoredAndVisibleValue) {
  /// The register's side whose removal fails.
  class RefusingForget final : public PersistentValues {
   public:
    explicit RefusingForget(PersistentValues &inner) : inner_(inner) {}
    std::optional<TypedError> CheckStorable(const KeyDeclaration &declaration,
                                            const CanonicalValue &value) const override {
      return inner_.CheckStorable(declaration, value);
    }
    std::optional<TypedError> Commit(const KeyDeclaration &declaration, const CanonicalValue &value,
                                     const WriteOrigin &origin) override {
      return inner_.Commit(declaration, value, origin);
    }
    std::optional<TypedError> Forget(const KeyDeclaration &, const WriteOrigin &) override {
      return TypedError::Make(codes::kPersistentKeyStorageUnavailable);
    }
    std::optional<TypedError> CheckBatch(std::span<const PersistentValueEdit> edits) const override {
      return inner_.CheckBatch(edits);
    }
    std::optional<TypedError> CommitBatch(std::span<const PersistentValueEdit> edits,
                                          const WriteOrigin &origin) override {
      return inner_.CommitBatch(edits, origin);
    }
    void Drop(const KeyDeclaration &declaration, const std::string_view reason, const TypedError &error) override {
      inner_.Drop(declaration, reason, error);
    }

   private:
    PersistentValues &inner_;
  };
  auto binding = register_->Bind(kProject, RunId{1});
  RefusingForget refusing(*binding);
  auto store = OpenStore(CellProgram(), nullptr, nullptr, &refusing, {}, RunId{1});
  ASSERT_TRUE(std::holds_alternative<InputWrite>(store->WriteInput("layer", Int(6), OperatorOrigin())));
  const auto refused = store->ResetToInitial("layer", OperatorOrigin());
  ASSERT_TRUE(std::holds_alternative<TypedError>(refused));
  EXPECT_EQ(std::get<TypedError>(refused).code(), codes::kPersistentKeyStorageUnavailable);
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("layer")), Int(6));
  EXPECT_EQ(Stored().at("layer"), Int(6));
  const auto run_key = store->ResetToInitial("scratch", OperatorOrigin());
  ASSERT_TRUE(std::holds_alternative<TypedError>(run_key));
  EXPECT_EQ(std::get<TypedError>(run_key).code(), codes::kBlackboardWriteFailed);
  EXPECT_EQ(std::get<TypedError>(run_key).reason(), std::optional<ErrorReason>(ErrorReason::key_not_persistent));
  const auto *write = std::get<TypedError>(run_key).error().details_as_blackboard();
  ASSERT_NE(write, nullptr);
  ASSERT_NE(write->key(), nullptr);
  EXPECT_EQ(write->key()->string_view(), "scratch");
}

// KEEP-AS-REFERENCE test_persistent_values.py::test_without_a_run_the_last_edit_wins_and_a_resend_never_applies
// (the resend's refusal by its request key and the in-flight refusal are
// the cycle owner (OD-498 (b): no cycle journal): CycleHistory.AStoredValueEditIsARowThatReadsTheAppliedProgramAndIsAppliedOnce).
TEST_F(PersistentValuesReference, WithoutARunTheLastEditWins) {
  ASSERT_TRUE(std::holds_alternative<Object>(Set("layer", 3, 1)));
  // Two different requests in sequence: the later one wins.
  ASSERT_TRUE(std::holds_alternative<Object>(Set("layer", 8, 2)));
  EXPECT_EQ(Stored().at("layer"), Int(8));
  // A Reset brings no earlier state back.
  ASSERT_TRUE(std::holds_alternative<Object>(Reset("layer", 3)));
  EXPECT_FALSE(Stored().contains("layer"));
  // A Clear after another edit is admitted.
  ASSERT_TRUE(std::holds_alternative<Object>(Set("counted", 1, 4)));
  EXPECT_EQ(Field(Clear(5), "removed").as_number(), 1.0);
  ASSERT_TRUE(std::holds_alternative<Object>(Set("counted", 2, 6)));
  EXPECT_EQ(Stored().at("counted"), Int(2));

  // A live run also fences on its revision.
  const StoredValueCommand::LiveRun live{1U, 4U, manager_.current().activation.record_digest};
  EXPECT_TRUE(std::holds_alternative<StoredValueCommand::ToRun>(
      Set("layer", 5, 7, {{"program_run_id", Int(1)}, {"expected_run_revision", Int(4)}}, live)));
  // A new edit made on an older view of the run is stale.
  EXPECT_EQ(Code(Set("layer", 7, 8, {{"program_run_id", Int(1)}, {"expected_run_revision", Int(3)}}, live)),
            codes::kPersistentKeyValuesStale);
  // An edit must name the live run that holds the values.
  EXPECT_EQ(Code(Set("layer", 7, 9, {}, live)), codes::kPersistentKeyValuesStale);
}

// KEEP-AS-REFERENCE test_persistent_values.py::test_without_a_run_a_value_is_written_only_when_it_changes
TEST_F(PersistentValuesReference, WithoutARunAValueIsWrittenOnlyWhenItChanges) {
  // No stored row is never equal to `initial:`: setting it stores a row.
  ASSERT_TRUE(std::holds_alternative<Object>(Set("layer", 0, 1)));
  EXPECT_EQ(Stored().at("layer"), Int(0));
  const std::uint64_t sequence = register_->sequence();
  const std::size_t edits = register_->Edits(kProject).size();

  // The same value again completes without rewriting the register.
  ASSERT_TRUE(std::holds_alternative<Object>(Set("layer", 0, 2)));
  EXPECT_EQ(register_->sequence(), sequence);
  EXPECT_EQ(register_->Edits(kProject).size(), edits);
  EXPECT_EQ(EditField(register_->Edits(kProject).back(), "request_key"), Text(RequestKey(1)));

  // A changed value is written.
  ASSERT_TRUE(std::holds_alternative<Object>(Set("layer", 1, 3)));
  EXPECT_EQ(Stored().at("layer"), Int(1));
  EXPECT_EQ(register_->sequence(), sequence + 1U);
  EXPECT_EQ(EditField(register_->Edits(kProject).back(), "request_key"), Text(RequestKey(3)));
}

// KEEP-AS-REFERENCE test_persistent_values.py::test_a_resend_stays_refused_after_many_node_writes
// (the refusal of the resend itself is the cycle owner's dedup set (OD-498 (b)): its completed
// requests are kept apart from the register's bounded edit history).
TEST_F(PersistentValuesReference, ManyNodeWritesPushTheOperatorEditsOutOfTheBoundedHistory) {
  ASSERT_TRUE(std::holds_alternative<Object>(Set("layer", 3, 1)));
  ASSERT_TRUE(std::holds_alternative<Object>(Set("layer", 8, 2)));
  // A run's node writes carry no request: more of them than the register's
  // edit history holds.
  const auto program = CellProgram();
  auto binding = register_->Bind(kProject, RunId{1});
  auto store = OpenStore(program, nullptr, nullptr, binding.get(), register_->Restore(kProject, *program), RunId{1});
  for (std::int64_t value = 100; value < 400; ++value) {
    auto prepared = store->PrepareResultWrite({KeyWrite{"layer", Int(value)}}, NodeOrigin("set_layer"));
    ASSERT_TRUE(std::holds_alternative<PreparedWrite>(prepared));
    ASSERT_FALSE(store->CommitAtResult(std::get<PreparedWrite>(std::move(prepared))));
  }
  const auto edits = register_->Edits(kProject);
  EXPECT_EQ(edits.size(), kMaximumRegisterEdits);
  for (const auto &edit : edits)
    EXPECT_NE(EditField(edit, "request_key"), Text(RequestKey(1)));
  EXPECT_EQ(Stored().at("layer"), Int(399));
  store.reset();
  binding.reset();
  Reopen();
  EXPECT_EQ(Stored().at("layer"), Int(399));
}

// KEEP-AS-REFERENCE test_persistent_values.py::test_a_program_without_persistent_keys_still_drops_the_scenarios_rows
TEST_F(PersistentValuesReference, AProgramWithoutPersistentKeysStillDropsTheScenariosRows) {
  ASSERT_TRUE(std::holds_alternative<Object>(Set("layer", 9, 1)));
  manager_.Apply(Program({Key("scratch", "int64")}));

  const auto reconciled = Run(StoredValueCommand::Action::kReconcile, {});

  EXPECT_EQ(Field(reconciled, "outcome"), Text("reconciled"));
  EXPECT_EQ(Field(reconciled, "dropped"),
            CanonicalValue(CanonicalValue::Array{CanonicalValue(Object{
                {"project_path", Text(kProject)}, {"key", Text("layer")}, {"reason", Text("key_not_declared_persistent")}})}));
  EXPECT_TRUE(Stored().empty());
  // Re-declaring the key later never brings the dropped value back.
  manager_.Apply(CellProgram());
  ASSERT_TRUE(std::holds_alternative<Object>(Run(StoredValueCommand::Action::kReconcile, {})));
  EXPECT_TRUE(register_->Restore(kProject, *CellProgram()).empty());
}

// KEEP-AS-REFERENCE test_persistent_values.py::test_the_activation_is_validated_before_reconciliation
// (each defect's detection is the Applied Program parser's, S2.7's; kept:
// a refused activation is refused before the register is touched).
TEST_F(PersistentValuesReference, ARefusedActivationIsRefusedBeforeReconciliation) {
  ASSERT_TRUE(std::holds_alternative<Object>(Set("layer", 9, 1)));
  const std::uint64_t sequence = register_->sequence();
  const auto activation = register_->activation();
  manager_.Apply(Program({Key("scratch", "int64")}));
  manager_.refusal = TypedError::Make(codes::kPersistentKeyActivationUnavailable, ErrorReason::activation_refused);
  EXPECT_EQ(Code(Run(StoredValueCommand::Action::kReconcile, {})), codes::kPersistentKeyActivationUnavailable);
  EXPECT_EQ(register_->sequence(), sequence);
  EXPECT_EQ(register_->activation(), activation);
  EXPECT_EQ(Stored().at("layer"), Int(9));
}

// KEEP-AS-REFERENCE test_persistent_values.py::test_unreadable_scenario_program_keeps_precedence_over_stale_record
TEST_F(PersistentValuesReference, UnreadableScenarioProgramKeepsPrecedence) {
  const std::uint64_t sequence = register_->sequence();
  manager_.Apply(nullptr);
  EXPECT_EQ(Code(Run(StoredValueCommand::Action::kReconcile, {})), codes::kPersistentKeyProgramUnavailable);
  EXPECT_EQ(Code(Set("layer", 1, 1)), codes::kPersistentKeyProgramUnavailable);
  EXPECT_EQ(register_->sequence(), sequence);
}

// KEEP-AS-REFERENCE test_persistent_values.py::test_many_applies_keep_execute_admission_and_values
// (both parameters: woken for each Apply or not).
TEST_F(PersistentValuesReference, ManyAppliesKeepTheValues) {
  for (const bool woken : {true, false}) {
    SCOPED_TRACE(woken);
    ASSERT_TRUE(std::holds_alternative<Object>(Set("layer", 9, woken ? 1 : 2)));
    for (int i = 0; i < 300; ++i) {
      manager_.Apply(CellProgram());
      if (woken) {
        EXPECT_EQ(Field(Run(StoredValueCommand::Action::kReconcile, {}), "outcome"), Text("reconciled"));
      }
    }
    const auto result = Run(StoredValueCommand::Action::kReconcile, {});
    EXPECT_EQ(Field(result, "outcome"), Text(woken ? "duplicate" : "reconciled"));
    std::set<std::string> members;
    for (const auto &[name, value] : std::get<Object>(result)) {
      static_cast<void>(value);
      members.insert(name);
    }
    EXPECT_EQ(members, (std::set<std::string>{"schema_version", "outcome", "record_digest", "project_path", "dropped"}));
    EXPECT_EQ(Stored().at("layer"), Int(9));
    EXPECT_EQ(register_->Restore(kProject, *CellProgram()).at("layer"), Int(9));
  }
}

// KEEP-AS-REFERENCE test_persistent_values.py::test_an_interleaved_older_read_never_moves_the_values_back
TEST_F(PersistentValuesReference, AnInterleavedOlderReadNeverMovesTheValuesBack) {
  const AppliedValues older = manager_.current();  // X reads N-1
  const auto wider = Program({Persistent("layer", "int64", Int(0)), Persistent("counted", "int64"),
                              Persistent("limit", "float64", CanonicalValue(0.5), KeyAccess::kRead),
                              Key("scratch", "int64"), Persistent("extra", "int64")});
  const std::string newer = manager_.Apply(wider);
  ASSERT_EQ(Field(Run(StoredValueCommand::Action::kReconcile, {}), "outcome"), Text("reconciled"));  // Y reconciles N
  ASSERT_FALSE(register_->Commit(kProject, *wider->Find("extra"), Int(5), Operator()));

  EXPECT_EQ(register_->Reconcile(older.activation).outcome, ReconcileOutcome::kStale);  // then X
  EXPECT_EQ(register_->activation()->record_digest, newer);
  EXPECT_EQ(Stored().at("extra"), Int(5));
}

// KEEP-AS-REFERENCE test_persistent_values.py::test_distinct_scenario_b_keeps_a_values
TEST_F(PersistentValuesReference, DistinctScenarioBKeepsAValues) {
  ASSERT_TRUE(std::holds_alternative<Object>(Set("layer", 9, 1)));
  const std::string current = manager_.Apply(CellProgram(), "/projects/cell-other.scenario");
  const auto result = Run(StoredValueCommand::Action::kReconcile, {});
  EXPECT_EQ(Field(result, "project_path"), Text("/projects/cell-other.scenario"));
  EXPECT_EQ(Field(result, "record_digest"), Text(current));
  EXPECT_EQ(Field(result, "dropped"), CanonicalValue(CanonicalValue::Array{}));
  EXPECT_EQ(Stored().at("layer"), Int(9));
  EXPECT_EQ(register_->activation()->project_path, "/projects/cell-other.scenario");
  EXPECT_EQ(Code(Set("layer", 1, 2)), codes::kPersistentKeyScenarioConflict);
}

// KEEP-AS-REFERENCE test_persistent_values.py::test_same_named_projects_in_different_folders_keep_separate_values
TEST_F(PersistentValuesReference, SameNamedProjectsInDifferentFoldersKeepSeparateValues) {
  ASSERT_TRUE(std::holds_alternative<Object>(Set("layer", 9, 1)));
  // The same Scenario id applied from another folder is another project.
  const std::string elsewhere = "/site/line2/cell-pick.scenario";
  manager_.Apply(CellProgram(), elsewhere);
  ASSERT_TRUE(std::holds_alternative<Object>(Run(StoredValueCommand::Action::kReconcile, {})));
  EXPECT_TRUE(register_->Restore(elsewhere, *CellProgram()).empty());
  ASSERT_TRUE(std::holds_alternative<Object>(Set("layer", 2, 2, {{"project_path", Text(elsewhere)}})));
  // A moved or renamed folder starts with no stored values either.
  manager_.Apply(CellProgram(), "/site/line1/renamed.scenario");
  ASSERT_TRUE(std::holds_alternative<Object>(Run(StoredValueCommand::Action::kReconcile, {})));
  EXPECT_TRUE(register_->Restore("/site/line1/renamed.scenario", *CellProgram()).empty());
  // Back at the original folder, its own value is restored untouched.
  manager_.Apply(CellProgram());
  ASSERT_TRUE(std::holds_alternative<Object>(Run(StoredValueCommand::Action::kReconcile, {})));
  EXPECT_EQ(register_->Restore(kProject, *CellProgram()).at("layer"), Int(9));
  EXPECT_EQ(Stored(elsewhere).at("layer"), Int(2));
}

}  // namespace
}  // namespace manyforge::program_engine::test
