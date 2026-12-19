// S2.5: the operator's stored-value commands (runtime.py `_persistent_edit`,
// `_edit_persistent_value`, `clear_persistent_values`,
// `reconcile_persistent_values`). Reference (kept): the runtime half of
// manyforge_program_runner/tests/test_persistent_values.py and
// test_persistent_keys.py's edit cases; the run-store half (an edit while a
// run holds the values) is routed to the run owner and tested there.
// The commands' decision is driven directly on the test thread.

#include "typed_command_support.hpp"
#include "value_test_support.hpp"

#include "manyforge_program_engine/persistent_register.hpp"
#include "manyforge_program_engine/stored_value_commands.hpp"

#include <manyforge_link_schema/link_catalog.generated.hpp>

#include <unistd.h>

#include <atomic>
#include <filesystem>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

constexpr std::string_view kStart = "3f9a00000000002a";
const std::string kRevision = "sha256:" + std::string(64U, 'e');
const std::string kKey = "0123456789abcdef0123456789abcdef";

class QuietLog final : public LogSink {
 public:
  void Line(core::LogSeverity, std::string_view, std::string) noexcept override {}
};

class NoRequests final : public OwnerRequests {
 public:
  std::variant<RequestRef, TypedError> Send(RunId, const OutgoingRequest &request, OwnerAnswerSink &) override {
    // The wire command of the request's union arm (catalog row).
    const auto *l2 = std::get_if<OutgoingRequest::L2>(&request.frame);
    const auto index = l2 != nullptr ? static_cast<std::size_t>(l2->body.type) : 0U;
    sent.emplace_back(index >= 1U && index <= link::catalog::kL2Rows.size()
                          ? std::string(link::catalog::kL2Rows[index - 1U].command)
                          : std::string());
    return RequestRef{request.link(), sent.size()};
  }
  std::vector<std::string> sent;
};

class Applied final : public AppliedValueSource {
 public:
  std::variant<AppliedValues, TypedError> FromApplied(const AppliedProgram &, const CatalogParameterRules *) override {
    if (refusal.has_value())
      return *refusal;
    AppliedValues values;
    values.activation.record_digest = "sha256:applied";
    values.activation.project_path = "/projects/cell";
    values.activation.program = program;
    values.activation.apply_id = 1U;
    values.scenario_id = "cell";
    values.program_revision = kRevision;
    values.check = [this](const KeyDeclaration &, const CanonicalValue &value)
        -> std::optional<TypedError> {
      if (value == Text("refused-by-the-program")) {
        link::ValidationProblemIn problem;
        problem.path = "blackboard key count";
        problem.problem = link::ProblemKind::wrong_type;
        link::ErrorDetailsPersistentKeyIn details;
        details.problem = &problem;
        return TypedError::Encode("persistent_key_value_invalid", details);
      }
      ++checks;
      return std::nullopt;
    };
    return values;
  }
  std::shared_ptr<const ProgramValues> program =
      Program({Persistent("count", "int64", Int(0)),
               Persistent("limit", "int64", Int(5), KeyAccess::kRead),
               Key("scratch", "int64")});
  std::optional<TypedError> refusal;
  int checks{0};
};

class StoredValuesTest : public ::testing::Test {
 protected:
  void SetUp() override {
    static std::atomic<int> counter{0};
    directory_ = std::filesystem::temp_directory_path() /
                 ("program-engine-stored-values-" + std::to_string(::getpid()) + "-" +
                  std::to_string(counter++));
    std::filesystem::remove_all(directory_);
    std::filesystem::create_directories(directory_);
    auto opened = PersistentRegister::Open(directory_, std::string(kStart), log_);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<PersistentRegister>>(opened));
    register_ = std::get<std::unique_ptr<PersistentRegister>>(std::move(opened));
  }
  void TearDown() override {
    register_.reset();
    std::filesystem::remove_all(directory_);
  }

  StoredValueCommand::Outcome Run(const StoredValueCommand::Action action, Object members,
                                  std::optional<StoredValueCommand::LiveRun> live = std::nullopt) {
    StoredValueCommand command(requests_, register_.get(), applied_, action, TypedEdit(members),
                               std::move(live), [](StoredValueCommand::Outcome) {});
    return command.Decide(AppliedProgram{});
  }
  static Object Edit(Object extra = {}) {
    Object members{{"request_key", Text(kKey)},
                   {"source_label", Text("operator_ui")},
                   {"project_path", Text("/projects/cell")},
                   {"key", Text("count")},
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
  static std::string Code(const StoredValueCommand::Outcome &outcome) {
    const auto *error = std::get_if<TypedError>(&outcome);
    return error != nullptr ? std::string(error->code()) : std::string();
  }

  std::filesystem::path directory_;
  QuietLog log_;
  NoRequests requests_;
  Applied applied_;
  std::unique_ptr<PersistentRegister> register_;
};

TEST_F(StoredValuesTest, ACommandReadsTheAppliedProgramFromTheManagerFirst) {
  StoredValueCommand command(requests_, register_.get(), applied_, StoredValueCommand::Action::kSet,
                             TypedEdit(Edit({{"value", Int(3)}})), std::nullopt,
                             [](StoredValueCommand::Outcome) {});
  command.Start();
  EXPECT_EQ(requests_.sent, std::vector<std::string>{"applied_selection"});
  // Without a register the command is refused, typed, before any read.
  std::optional<StoredValueCommand::Outcome> ended;
  StoredValueCommand without(requests_, nullptr, applied_, StoredValueCommand::Action::kSet,
                             TypedEdit(Edit()), std::nullopt,
                             [&ended](StoredValueCommand::Outcome outcome) { ended = std::move(outcome); });
  without.Start();
  ASSERT_TRUE(ended.has_value());
  EXPECT_EQ(Code(*ended), "persistent_key_register_unavailable");
}

TEST_F(StoredValuesTest, ASetWithoutARunCommitsTheValueAuditedWithItsRequest) {
  const auto outcome = Run(StoredValueCommand::Action::kSet, Edit({{"value", Int(3)}}));
  ASSERT_TRUE(std::holds_alternative<Object>(outcome));
  const auto values = register_->Values("/projects/cell");
  ASSERT_TRUE(values.contains("count"));
  EXPECT_EQ(values.at("count").value, Int(3));
  EXPECT_EQ(applied_.checks, 1);
  const auto edits = register_->Edits("/projects/cell");
  ASSERT_FALSE(edits.empty());
  EXPECT_EQ(*edits.back().find_object_member("request_key"), Text(kKey));
  // Reset forgets it: the key starts again from `initial:`.
  ASSERT_TRUE(std::holds_alternative<Object>(Run(StoredValueCommand::Action::kReset, Edit())));
  EXPECT_FALSE(register_->Values("/projects/cell").contains("count"));
}

TEST_F(StoredValuesTest, AnEditIsFencedByTheProgramTheKeyAndTheProjectItNames) {
  EXPECT_EQ(Code(Run(StoredValueCommand::Action::kSet,
                     Edit({{"value", Int(3)}, {"expected_program_revision", Text("sha256:x")}}))),
            "persistent_key_program_stale");
  EXPECT_EQ(Code(Run(StoredValueCommand::Action::kSet, Edit({{"value", Int(3)}, {"key", Text("nope")}}))),
            "persistent_key_not_found");
  EXPECT_EQ(Code(Run(StoredValueCommand::Action::kSet, Edit({{"value", Int(3)}, {"key", Text("scratch")}}))),
            "persistent_key_not_found");  // a run key is not stored
  EXPECT_EQ(Code(Run(StoredValueCommand::Action::kSet, Edit({{"value", Int(3)}, {"key", Text("limit")}}))),
            "persistent_key_access_conflict");
  EXPECT_EQ(Code(Run(StoredValueCommand::Action::kSet,
                     Edit({{"value", Int(3)}, {"project_path", Text("/projects/other")}}))),
            "persistent_key_scenario_conflict");
  EXPECT_EQ(Code(Run(StoredValueCommand::Action::kSet, Edit({{"value", Text("refused-by-the-program")}}))),
            "persistent_key_value_invalid");
  applied_.refusal = TypedError::Make("persistent_key_program_unavailable", ErrorReason::program_missing);
  EXPECT_EQ(Code(Run(StoredValueCommand::Action::kSet, Edit({{"value", Int(3)}}))),
            "persistent_key_program_unavailable");
  EXPECT_TRUE(register_->Values("/projects/cell").empty());
}

TEST_F(StoredValuesTest, AnEditWhileARunHoldsTheValuesIsFencedAndGoesToThatRun) {
  const StoredValueCommand::LiveRun live{7U, 12U, "sha256:applied"};
  // Made on a view without the run, or at another revision: stale.
  EXPECT_EQ(Code(Run(StoredValueCommand::Action::kSet, Edit({{"value", Int(3)}}), live)),
            "persistent_key_values_stale");
  EXPECT_EQ(Code(Run(StoredValueCommand::Action::kSet,
                     Edit({{"value", Int(3)}, {"program_run_id", Int(7)}, {"expected_run_revision", Int(11)}}),
                     live)),
            "persistent_key_values_stale");
  const auto routed = Run(StoredValueCommand::Action::kSet,
                          Edit({{"value", Int(3)}, {"program_run_id", Int(7)}, {"expected_run_revision", Int(12)}}),
                          live);
  ASSERT_TRUE(std::holds_alternative<StoredValueCommand::ToRun>(routed));
  const auto &to_run = std::get<StoredValueCommand::ToRun>(routed);
  EXPECT_EQ(to_run.kind, RunCommandKind::kWriteRuntimeBlackboard);
  // The register is not written here: the run's store keeps it persistent.
  EXPECT_TRUE(register_->Values("/projects/cell").empty());
  const auto reset = Run(StoredValueCommand::Action::kReset,
                         Edit({{"program_run_id", Int(7)}, {"expected_run_revision", Int(12)}}), live);
  ASSERT_TRUE(std::holds_alternative<StoredValueCommand::ToRun>(reset));
  EXPECT_EQ(std::get<StoredValueCommand::ToRun>(reset).kind, RunCommandKind::kResetRuntimeBlackboard);
  // A run of another activation holds no values of this one.
  const StoredValueCommand::LiveRun other{8U, 1U, "sha256:other"};
  EXPECT_TRUE(std::holds_alternative<Object>(
      Run(StoredValueCommand::Action::kSet, Edit({{"value", Int(4)}}), other)));
}

TEST_F(StoredValuesTest, ClearForgetsEveryWritableKeyAndIsRefusedWhileARunHoldsThem) {
  ASSERT_TRUE(std::holds_alternative<Object>(Run(StoredValueCommand::Action::kSet, Edit({{"value", Int(3)}}))));
  const StoredValueCommand::LiveRun live{7U, 12U, "sha256:applied"};
  EXPECT_EQ(Code(Run(StoredValueCommand::Action::kClear, Edit(), live)), "persistent_key_run_conflict");
  const auto cleared = Run(StoredValueCommand::Action::kClear, Edit());
  ASSERT_TRUE(std::holds_alternative<Object>(cleared));
  const Object &result = std::get<Object>(cleared);
  EXPECT_EQ(CanonicalValue(result).find_object_member("removed")->as_number(), 1.0);
  EXPECT_TRUE(register_->Values("/projects/cell").empty());
}

TEST_F(StoredValuesTest, AReconciliationFollowsTheCommittedApplyAndNamesItsOutcome) {
  const auto first = Run(StoredValueCommand::Action::kReconcile, {});
  ASSERT_TRUE(std::holds_alternative<Object>(first));
  const CanonicalValue result(std::get<Object>(first));
  EXPECT_EQ(*result.find_object_member("schema_version"),
            Text("manyforge.persistent_key_reconciliation.v2"));
  EXPECT_EQ(*result.find_object_member("record_digest"), Text("sha256:applied"));
  // A repeated notice is a named no-op.
  const CanonicalValue again(std::get<Object>(Run(StoredValueCommand::Action::kReconcile, {})));
  EXPECT_EQ(*again.find_object_member("outcome"), Text("duplicate"));
}

}  // namespace
}  // namespace manyforge::program_engine::test
