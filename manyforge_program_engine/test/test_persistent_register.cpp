// S2.2: the stored-values register (R14; format v6, typed edits, OD-517 E-3;
// OD-118, OD-151, OD-208; MR-101, MR-104). Reference: test_persistent_keys.py,
// test_persistent_key_writer.py, test_persistent_values.py,
// test_persistent_cleanup.py, test_reset_persistent_keys.py (KEEP).
//
// The writer is exercised on a real directory; the one stall (a FIFO where
// the writer's temporary file goes) is released by the test itself.

#include "history_capture_support.hpp"
#include "value_test_support.hpp"

#include "manyforge_program_engine/json_text.hpp"
#include "manyforge_program_engine/persistent_register.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <span>
#include <sstream>
#include <thread>

namespace manyforge::program_engine::test {
namespace {

constexpr std::string_view kStart = "0123456789abcdef";
constexpr std::string_view kLaterStart = "fedcba9876543210";
const std::string kProject = "/projects/cell_a";

class SafeLog final : public LogSink {
 public:
  void Line(core::LogSeverity, const std::string_view code,
            std::string text) noexcept override {
    const std::lock_guard lock(mutex);
    lines.emplace_back(std::string(code), std::move(text));
  }
  std::mutex mutex;
  std::vector<std::pair<std::string, std::string>> lines;
};

class RegisterTest : public ::testing::Test {
 protected:
  void SetUp() override {
    static std::atomic<int> counter{0};
    directory_ = std::filesystem::temp_directory_path() /
                 ("program-engine-register-" + std::to_string(::getpid()) + "-" +
                  std::to_string(counter++));
    std::filesystem::remove_all(directory_);
    std::filesystem::create_directories(directory_);
  }
  void TearDown() override { std::filesystem::remove_all(directory_); }

  std::unique_ptr<PersistentRegister> Open(const std::string_view start = kStart) {
    auto opened = PersistentRegister::Open(directory_, std::string(start), log_);
    if (auto *refused = std::get_if<TypedError>(&opened)) {
      ADD_FAILURE() << ErrorJson(*refused);
      return nullptr;
    }
    return std::get<std::unique_ptr<PersistentRegister>>(std::move(opened));
  }

  [[nodiscard]] std::filesystem::path File() const {
    return directory_ / std::string(kRegisterFileName);
  }

  [[nodiscard]] std::string ReadFile() const {
    std::ifstream file(File(), std::ios::binary);
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
  }

  void WriteFile(const std::string &text) const {
    std::ofstream file(File(), std::ios::binary | std::ios::trunc);
    file << text;
  }

  static CommittedActivation Activation(std::shared_ptr<const ProgramValues> program,
                                        const std::uint64_t apply = 1U,
                                        std::string digest = "sha256:apply-1",
                                        std::string project = kProject) {
    return CommittedActivation{std::move(digest), std::move(project), std::move(program),
                               apply};
  }

  static RegisterEditIdentity Operator() {
    RegisterEditIdentity edit;
    edit.request_key = std::string(32U, 'b');
    edit.source_label = "operator";
    return edit;
  }

  std::filesystem::path directory_;
  SafeLog log_;
};

std::shared_ptr<const ProgramValues> CountProgram() {
  return Program({Persistent("count", "int64", Int(0)), Persistent("name", "string"),
                  Persistent("fixed", "int64", Int(9), KeyAccess::kRead),
                  Key("run_only", "int64")});
}

TEST_F(RegisterTest, TheRegisterFileIsNamedByItsFormatVersion) {
  EXPECT_EQ(kRegisterFileName, "persistent-keys.v6.json");
  auto registry = Open();
  EXPECT_EQ(registry->path(), File());
}

TEST_F(RegisterTest, ValuesSurviveANewRegisterAndStayScopedToTheirScenario) {
  const auto program = CountProgram();
  {
    auto registry = Open();
    [[maybe_unused]] const auto reconciled = registry->Reconcile(Activation(program));
    ASSERT_FALSE(registry->Commit(kProject, *program->Find("count"), Int(4), Operator()));
    ASSERT_FALSE(registry->Commit("/projects/cell_b", *program->Find("count"), Int(8),
                                  Operator()));
  }
  auto registry = Open(kLaterStart);
  const KeyValues restored = registry->Restore(kProject, *program);
  ASSERT_EQ(restored.size(), 1U);
  EXPECT_EQ(restored.at("count"), Int(4));
  EXPECT_TRUE(registry->Restore("/projects/cell_b", *program).empty());  // Not reconciled.
}

TEST_F(RegisterTest, NothingIsRestoredBeforeTheScenarioIsReconciled) {
  const auto program = CountProgram();
  auto registry = Open();
  ASSERT_FALSE(registry->Commit(kProject, *program->Find("count"), Int(4), Operator()));
  EXPECT_TRUE(registry->Restore(kProject, *program).empty());
  [[maybe_unused]] const auto reconciled = registry->Reconcile(Activation(program));
  EXPECT_EQ(registry->Restore(kProject, *program).size(), 1U);
}

TEST_F(RegisterTest, ACommittedApplyDropsRemovedAndRestructuredKeysWithNotices) {
  auto registry = Open();
  const auto first = CountProgram();
  [[maybe_unused]] const auto initial = registry->Reconcile(Activation(first));
  ASSERT_FALSE(registry->Commit(kProject, *first->Find("count"), Int(4), Operator()));
  ASSERT_FALSE(registry->Commit(kProject, *first->Find("name"), Text("a"), Operator()));
  // The next Apply: `count` becomes a float, `name` is no longer declared.
  const auto second = Program({Persistent("count", "float64")});
  const Reconciliation outcome =
      registry->Reconcile(Activation(second, 2U, "sha256:apply-2"));
  EXPECT_EQ(outcome.outcome, ReconcileOutcome::kReconciled);
  ASSERT_EQ(outcome.dropped.size(), 2U);
  EXPECT_EQ(outcome.dropped[0].key, "count");
  EXPECT_EQ(outcome.dropped[0].reason, kReasonDeclarationChanged);
  EXPECT_EQ(outcome.dropped[1].key, "name");
  EXPECT_EQ(outcome.dropped[1].reason, kReasonNotDeclared);
  EXPECT_TRUE(registry->Values(kProject).empty());
  // The same activation again, or an older one of this start, changes nothing.
  EXPECT_EQ(registry->Reconcile(Activation(second, 2U, "sha256:apply-2")).outcome,
            ReconcileOutcome::kDuplicate);
  EXPECT_EQ(registry->Reconcile(Activation(first, 1U, "sha256:apply-1")).outcome,
            ReconcileOutcome::kStale);
}

TEST_F(RegisterTest, StructureCompatibilityIncludesFieldsAndMatchesTheRunnersFingerprint) {
  KeyDeclaration plain = Persistent("n", "int64");
  EXPECT_EQ(DeclarationFingerprint(plain),
            "sha256:995dc6b705d1b6034a130afedf7f0c76436b69b217dadadb5498467291880d19");
  KeyDeclaration record = Persistent("r", "pick_result");
  record.fields = {KeyField{"ok", "bool"}, KeyField{"zähler", "int64"}};
  // Python: json.dumps({"type": ..., "fields": ...}, sort_keys=True,
  // separators=(",", ":")) with its \u escapes.
  EXPECT_EQ(DeclarationFingerprint(record),
            "sha256:5bc0beeb2662d89519f7b904cfd0b02c1a78dde36a8a2c9e03be9c097e88ebf9");
  KeyDeclaration other = record;
  other.fields[0].type = "int64";
  EXPECT_NE(DeclarationFingerprint(other), DeclarationFingerprint(record));
}

TEST_F(RegisterTest, AnUnchangedValueIsNotWrittenAgain) {
  const auto program = CountProgram();
  auto registry = Open();
  ASSERT_FALSE(registry->Commit(kProject, *program->Find("count"), Int(4), Operator()));
  const std::uint64_t sequence = registry->sequence();
  ASSERT_FALSE(registry->Commit(kProject, *program->Find("count"), Int(4), Operator()));
  EXPECT_EQ(registry->sequence(), sequence);
  EXPECT_EQ(registry->Edits(kProject).size(), 1U);
}

TEST_F(RegisterTest, BoundsAndNonPersistentWritesAreRefusedByName) {
  const auto program = CountProgram();
  auto registry = Open();
  const auto large = registry->Commit(kProject, *program->Find("name"),
                                      Text(std::string(70'000U, 'x')), Operator());
  ASSERT_TRUE(large.has_value());
  EXPECT_EQ(large->code(), codes::kPersistentKeyStorageUnavailable);
  EXPECT_TRUE(registry->Commit(kProject, *program->Find("run_only"), Int(1), Operator())
                  .has_value());
  EXPECT_TRUE(registry->Commit(std::string(5000U, 'p'), *program->Find("count"), Int(1),
                               Operator())
                  .has_value());
  EXPECT_TRUE(registry->Values(kProject).empty());
}

TEST_F(RegisterTest, RemoveAndClearForgetOnlyTheNamedScenarioAndClearKeepsReadKeys) {
  const auto program = CountProgram();
  auto registry = Open();
  for (const std::string &project : {kProject, std::string("/projects/cell_b")}) {
    ASSERT_FALSE(registry->Commit(project, *program->Find("count"), Int(1), Operator()));
    ASSERT_FALSE(registry->Commit(project, *program->Find("fixed"), Int(2), Operator()));
  }
  EXPECT_TRUE(registry->Remove(kProject, "count", Operator()));
  EXPECT_FALSE(registry->Remove(kProject, "count", Operator()));
  EXPECT_EQ(registry->Clear("/projects/cell_b", *program, Operator()), 1U);
  EXPECT_EQ(registry->Values("/projects/cell_b").count("fixed"), 1U);
  EXPECT_EQ(registry->Values(kProject).count("fixed"), 1U);
}

TEST_F(RegisterTest, ResetToInitialForgetsEveryPersistentKeyInOneAuditedChange) {
  const auto program = CountProgram();
  auto registry = Open();
  ASSERT_FALSE(registry->Commit(kProject, *program->Find("count"), Int(3), Operator()));
  ASSERT_FALSE(registry->Commit(kProject, *program->Find("fixed"), Int(4), Operator()));
  const std::uint64_t before = registry->sequence();
  const KeyValues forgotten = registry->ResetToInitial(kProject, *program, Operator());
  EXPECT_EQ(forgotten.size(), 2U);
  EXPECT_EQ(registry->sequence(), before + 1U);
  const auto edits = registry->Edits(kProject);
  ASSERT_EQ(edits.size(), 4U);
  EXPECT_EQ(*edits.back().find_object_member("action"), Text("reset"));
  EXPECT_EQ(*edits.back().find_object_member("previous_value"), Int(4));
  // reset_without_stored_values_keeps_persistent_keys
  EXPECT_TRUE(registry->ResetToInitial(kProject, *program, Operator()).empty());
  EXPECT_EQ(registry->sequence(), before + 1U);
}

TEST_F(RegisterTest, ARunWriteIsAuditedWithItsRunNodeAndAttemptAndTheApplicationStart) {
  const auto program = CountProgram();
  auto registry = Open();
  auto binding = registry->Bind(kProject, RunId{12});
  ASSERT_FALSE(binding->Commit(*program->Find("count"), Int(5), NodeOrigin("set", 3U)));
  const auto edits = registry->Edits(kProject);
  ASSERT_EQ(edits.size(), 1U);
  const auto &edit = edits[0];
  EXPECT_EQ(*edit.find_object_member("action"), Text("set"));
  EXPECT_EQ(*edit.find_object_member("program_run_id"), Int(7));
  EXPECT_EQ(*edit.find_object_member("node_instance_id"), Text("set"));
  EXPECT_EQ(*edit.find_object_member("node_attempt_id"), Int(3));
  EXPECT_EQ(*edit.find_object_member("source_label"), Text("program_node"));
  EXPECT_EQ(*edit.find_object_member("application_start_id"), Text(std::string(kStart)));
}

TEST_F(RegisterTest, AResultBatchSharesOneSequenceAcrossChangedRowsAndAudits) {
  const auto program = CountProgram();
  const auto &count = *program->Find("count");
  const auto &name = *program->Find("name");
  const CanonicalValue value = Int(7);
  {
    auto registry = Open();
    ASSERT_FALSE(registry->Commit(kProject, name, Text("previous"), Operator()));
    const auto before = registry->sequence();
    const std::array edits{PersistentValueEdit{&count, &value}, PersistentValueEdit{&name, nullptr}};
    auto origin = NodeOrigin("exchange", 3U);
    origin.node_id = "data.exchange";
    const auto binding = registry->Bind(kProject, RunId{7});
    ASSERT_FALSE(binding->CheckBatch(edits));
    EXPECT_EQ(registry->sequence(), before);
    ASSERT_FALSE(binding->CommitBatch(edits, origin));
    EXPECT_EQ(registry->sequence(), before + 1U);
    EXPECT_EQ(registry->Values(kProject).at("count").value, value);
    EXPECT_FALSE(registry->Values(kProject).contains("name"));
    const auto audits = registry->Edits(kProject);
    ASSERT_EQ(audits.size(), 3U);
    EXPECT_EQ(*audits[1].find_object_member("action"), Text("set"));
    EXPECT_EQ(*audits[2].find_object_member("action"), Text("reset"));
    for (const auto i : {1U, 2U}) {
      EXPECT_EQ(*audits[i].find_object_member("sequence"), Int(static_cast<std::int64_t>(before + 1U)));
      EXPECT_EQ(*audits[i].find_object_member("node_instance_id"), Text("exchange"));
      EXPECT_EQ(*audits[i].find_object_member("node_attempt_id"), Int(3));
    }
    ASSERT_FALSE(binding->CommitBatch(edits, origin));
    EXPECT_EQ(registry->sequence(), before + 1U);
    EXPECT_EQ(registry->Edits(kProject).size(), 3U);
  }
  auto reloaded = Open();
  EXPECT_EQ(reloaded->Values(kProject).at("count").value, value);
  EXPECT_FALSE(reloaded->Values(kProject).contains("name"));
}

TEST_F(RegisterTest, AResultBatchRefusesCapacityAsAWholeAndCountsClearsBeforeInserts) {
  auto registry = Open();
  std::vector<KeyDeclaration> declarations;
  declarations.reserve(kMaximumRegisterRows);
  for (std::size_t i = 0; i < kMaximumRegisterRows; ++i) {
    auto &declaration = declarations.emplace_back(Persistent("key_" + std::to_string(i), "int64"));
    declaration.fingerprint = DeclarationFingerprint(declaration);
  }
  const CanonicalValue old = Int(1);
  std::vector<PersistentValueEdit> fill;
  fill.reserve(declarations.size());
  for (const auto &declaration : declarations)
    fill.push_back({&declaration, &old});
  ASSERT_FALSE(registry->CommitBatch(kProject, std::span(fill).first(fill.size() - 1U), Operator()));

  const auto program = CountProgram();
  const CanonicalValue value = Int(7);
  const PersistentValueEdit insert{program->Find("count"), &value};
  const std::array refused_edits{PersistentValueEdit{&declarations.front(), &value}, insert};
  ASSERT_FALSE(registry->CheckBatch(kProject, refused_edits));
  ASSERT_FALSE(registry->CommitBatch(kProject, std::span(fill).last(1U), Operator()));
  const auto before = registry->sequence();
  auto refusal = registry->CommitBatch(kProject, refused_edits, Operator());
  ASSERT_TRUE(refusal);
  EXPECT_TRUE(refusal->has_reason(ErrorReason::register_full));
  EXPECT_EQ(registry->sequence(), before);
  EXPECT_EQ(registry->Values(kProject).at(declarations.front().key).value, old);
  EXPECT_FALSE(registry->Values(kProject).contains("count"));

  const std::array admitted_edits{insert, PersistentValueEdit{&declarations.front(), nullptr}};
  ASSERT_FALSE(registry->CommitBatch(kProject, admitted_edits, Operator()));
  EXPECT_EQ(registry->sequence(), before + 1U);
  EXPECT_EQ(registry->Values(kProject).at("count").value, value);
  EXPECT_FALSE(registry->Values(kProject).contains(declarations.front().key));
}

TEST_F(RegisterTest, OperatorEditsAreAuditedWithTheChangeAndBounded) {
  const auto program = CountProgram();
  auto registry = Open();
  for (int i = 1; i <= 300; ++i)
    ASSERT_FALSE(registry->Commit(kProject, *program->Find("count"), Int(i), Operator()));
  const auto edits = registry->Edits(kProject);
  ASSERT_EQ(edits.size(), kMaximumRegisterEdits);
  EXPECT_EQ(*edits.back().find_object_member("request_key"), Text(std::string(32U, 'b')));
  EXPECT_EQ(*edits.front().find_object_member("sequence"), Int(45));
}

TEST_F(RegisterTest, AChangeKeepsTheApplicationStartThatWroteIt) {
  const auto program = CountProgram();
  {
    auto registry = Open();
    ASSERT_FALSE(registry->Commit(kProject, *program->Find("count"), Int(1), Operator()));
  }
  auto registry = Open(kLaterStart);
  ASSERT_FALSE(registry->Commit(kProject, *program->Find("count"), Int(2), Operator()));
  const auto edits = registry->Edits(kProject);
  ASSERT_EQ(edits.size(), 2U);
  EXPECT_EQ(*edits[0].find_object_member("application_start_id"), Text(std::string(kStart)));
  EXPECT_EQ(*edits[1].find_object_member("application_start_id"),
            Text(std::string(kLaterStart)));
}

TEST_F(RegisterTest, TheRegisterRequiresTheApplicationStartInItsTextForm) {
  auto opened = PersistentRegister::Open(directory_, "0000000000000000", log_);
  ASSERT_TRUE(std::holds_alternative<TypedError>(opened));
  auto relative = PersistentRegister::Open("relative/dir", std::string(kStart), log_);
  ASSERT_TRUE(std::holds_alternative<TypedError>(relative));
}

TEST_F(RegisterTest, AnotherRegisterVersionIsRefusedByNameAndLeftUntouched) {
  const std::string v4 = R"({"schema_version":"manyforge.persistent_key_register.v4"})";
  WriteFile(v4);
  auto opened = PersistentRegister::Open(directory_, std::string(kStart), log_);
  ASSERT_TRUE(std::holds_alternative<TypedError>(opened));
  EXPECT_EQ(std::get<TypedError>(opened).code(), codes::kPersistentKeyRegisterVersionUnsupported);
  EXPECT_EQ(ReadFile(), v4);
}

TEST_F(RegisterTest, AMalformedRegisterIsRefusedNotReplaced) {
  const std::string text =
      R"({"schema_version":"manyforge.persistent_key_register.v6","sequence":1,"rows":[{"key":"k"}],"edits":[],"activation":null})";
  WriteFile(text);
  auto opened = PersistentRegister::Open(directory_, std::string(kStart), log_);
  ASSERT_TRUE(std::holds_alternative<TypedError>(opened));
  EXPECT_EQ(std::get<TypedError>(opened).code(), codes::kPersistentKeyStorageUnavailable);
  EXPECT_EQ(ReadFile(), text);
  WriteFile("{not json");
  EXPECT_TRUE(std::holds_alternative<TypedError>(
      PersistentRegister::Open(directory_, std::string(kStart), log_)));
}

TEST_F(RegisterTest, AFileTheRunnerWroteIsRead) {
  // json.dumps(document, sort_keys=True, indent=1) with its ASCII escapes.
  const auto program = Program({Persistent("name", "string")});
  const std::string fingerprint = DeclarationFingerprint(*program->Find("name"));
  WriteFile("{\n \"activation\": {\n  \"application_start_id\": \"0123456789abcdef\",\n"
            "  \"apply_id\": 1,\n  \"project_path\": \"/projects/cell_a\",\n"
            "  \"record_digest\": \"sha256:apply-1\"\n },\n \"edits\": [],\n"
            " \"rows\": [\n  {\n   \"fingerprint\": \"" +
            fingerprint +
            "\",\n   \"key\": \"name\",\n   \"project_path\": \"/projects/cell_a\",\n"
            "   \"sequence\": 3,\n   \"value\": \"caf\\u00e9\"\n  }\n ],\n"
            " \"schema_version\": \"manyforge.persistent_key_register.v6\",\n"
            " \"sequence\": 3\n}");
  auto registry = Open();
  ASSERT_NE(registry, nullptr);
  EXPECT_EQ(registry->sequence(), 3U);
  EXPECT_EQ(registry->Restore(kProject, *program).at("name"), Text("café"));
}

TEST_F(RegisterTest, AnOlderRegisterFileIsLeftInPlaceAndNamedOnce) {
  {
    std::ofstream older(directory_ / "persistent-keys.v4.json");
    older << "{}";
  }
  auto registry = Open();
  const std::lock_guard lock(log_.mutex);
  ASSERT_EQ(log_.lines.size(), 1U);
  EXPECT_NE(log_.lines[0].second.find("persistent-keys.v4.json"), std::string::npos);
  EXPECT_TRUE(std::filesystem::exists(directory_ / "persistent-keys.v4.json"));
}

TEST_F(RegisterTest, NoOlderRegisterFileLogsNothing) {
  auto registry = Open();
  registry.reset();
  EXPECT_TRUE(log_.lines.empty());
}

TEST_F(RegisterTest, TheLatestValuesAreOnDiskAfterCloseAndTheFileIsReadOnlyAtOpen) {
  const auto program = CountProgram();
  {
    auto registry = Open();
    [[maybe_unused]] const auto reconciled = registry->Reconcile(Activation(program));
    ASSERT_FALSE(registry->Commit(kProject, *program->Find("count"), Int(1), Operator()));
  }
  {
    auto registry = Open();
    // The file is read once, at Open: replacing it changes nothing in memory.
    WriteFile("{not json");
    EXPECT_EQ(registry->Values(kProject).at("count").value, Int(1));
    for (int i = 2; i <= 20; ++i)
      ASSERT_FALSE(registry->Commit(kProject, *program->Find("count"), Int(i), Operator()));
  }
  auto parsed = json_text::Parse(ReadFile(), kMaximumRegisterFileBytes);
  ASSERT_TRUE(std::holds_alternative<CanonicalValue>(parsed));
  const auto &document = std::get<CanonicalValue>(parsed);
  EXPECT_EQ(*document.find_object_member("schema_version"),
            Text(std::string(kRegisterSchema)));
  EXPECT_EQ(document.find_object_member("rows")->as_array().size(), 1U);
}

// F7: the writer gets only the changes, merged while it writes; the file it
// leaves is the loop's state, removals and the audit bound included.
TEST_F(RegisterTest, TheWriterAppliesMergedChangesToTheSameState) {
  const auto program = CountProgram();
  std::map<std::string, StoredValue> values;
  std::vector<CanonicalValue> edits;
  std::uint64_t sequence = 0U;
  {
    auto registry = Open();
    [[maybe_unused]] const auto reconciled = registry->Reconcile(Activation(program));
    for (int i = 1; i <= 300; ++i) {
      ASSERT_FALSE(registry->Commit(kProject, *program->Find("count"), Int(i), Operator()));
      ASSERT_FALSE(registry->Commit(kProject, *program->Find("name"), Text("n" + std::to_string(i)), Operator()));
      if (i % 7 == 0)
        registry->Remove(kProject, "name", Operator());
      if (i % 50 == 0)
        static_cast<void>(registry->Clear(kProject, *program, Operator()));
    }
    ASSERT_FALSE(registry->Commit(kProject, *program->Find("count"), Int(1000), Operator()));
    values = registry->Values(kProject);
    edits = registry->Edits(kProject);
    sequence = registry->sequence();
  }
  EXPECT_EQ(edits.size(), kMaximumRegisterEdits);
  auto reopened = Open();
  EXPECT_EQ(reopened->sequence(), sequence);
  EXPECT_EQ(reopened->Edits(kProject), edits);
  [[maybe_unused]] const auto again = reopened->Reconcile(Activation(program, 2U, "sha256:apply-2"));
  const auto restored = reopened->Values(kProject);
  ASSERT_EQ(restored.size(), values.size());
  for (const auto &[key, value] : values) {
    EXPECT_EQ(restored.at(key).value, value.value) << key;
    EXPECT_EQ(restored.at(key).sequence, value.sequence) << key;
  }
}

// test_persistent_key_writer.py: no change waits for the disk.
TEST_F(RegisterTest, AChangeNeverWaitsForAStalledWrite) {
  const auto program = CountProgram();
  // The writer's temporary file is a FIFO with no reader: its open stalls.
  const auto fifo = directory_ / ("." + std::string(kRegisterFileName) + ".tmp");
  ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
  auto registry = Open();
  for (int i = 1; i <= 50; ++i)
    ASSERT_FALSE(registry->Commit(kProject, *program->Find("count"), Int(i), Operator()));
  // Every change returned and is read from memory while the write stalls.
  EXPECT_EQ(registry->Values(kProject).at("count").value, Int(50));
  EXPECT_EQ(registry->sequence(), 50U);
  // Release the writer: open the reader end and drain what it writes.
  const int reader = ::open(fifo.c_str(), O_RDONLY | O_NONBLOCK);
  ASSERT_GE(reader, 0);
  std::atomic<bool> done{false};
  std::thread drain([&] {
    char buffer[4096];
    while (!done.load())
      [[maybe_unused]] const ssize_t drained = ::read(reader, buffer, sizeof(buffer));
  });
  registry.reset();  // The writer ends (its writes into the FIFO fail to sync).
  done.store(true);
  drain.join();
  ::close(reader);
}

// The value store with the register: restore at run start, drop with notice.
TEST_F(RegisterTest, ARestoredValueTheCommittedProgramRefusesIsDroppedWithANotice) {
  const auto program = Program({Persistent("count", "int64", Int(0)),
                                Persistent("name", "string", Text("start"))});
  auto registry = Open();
  [[maybe_unused]] const auto reconciled = registry->Reconcile(Activation(program));
  ASSERT_FALSE(registry->Commit(kProject, *program->Find("count"), Int(6), Operator()));
  // A stored value of another type: the store's check refuses it.
  ASSERT_FALSE(registry->Commit(kProject, *program->Find("name"), Int(5), Operator()));
  auto binding = registry->Bind(kProject, RunId{7});
  auto store = OpenStore(program, nullptr, nullptr, binding.get(),
                         registry->Restore(kProject, *program));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("count")), Int(6));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("name")), Text("start"));
  const auto notices = registry->TakeNotices();
  ASSERT_EQ(notices.size(), 1U);
  EXPECT_EQ(notices[0].key, "name");
  EXPECT_EQ(notices[0].reason, kReasonValueInvalid);
  EXPECT_EQ(registry->Values(kProject).count("name"), 0U);
}

TEST_F(RegisterTest, ARunWriteOfAPersistentKeyReachesTheRegisterAtItsResult) {
  const auto program = Program({Persistent("count", "int64", Int(0))});
  auto registry = Open();
  auto binding = registry->Bind(kProject, RunId{7});
  auto store = OpenStore(program, nullptr, nullptr, binding.get());
  auto prepared = store->PrepareResultWrite({KeyWrite{"count", Int(3)}}, NodeOrigin("set"));
  ASSERT_TRUE(std::holds_alternative<PreparedWrite>(prepared));
  EXPECT_TRUE(registry->Values(kProject).empty());  // Not before the result.
  ASSERT_FALSE(store->CommitAtResult(std::get<PreparedWrite>(std::move(prepared))));
  EXPECT_EQ(registry->Values(kProject).at("count").value, Int(3));
  // An operator Reset forgets it and starts again from `initial:`.
  ASSERT_TRUE(std::holds_alternative<InputWrite>(
      store->ResetToInitial("count", OperatorOrigin())));
  EXPECT_EQ(std::get<CanonicalValue>(store->Read("count")), Int(0));
  EXPECT_TRUE(registry->Values(kProject).empty());
}

/// The writer's records, with the wait a test needs.
class SaveRecords final : public RecordSubmitter {
 public:
  bool SubmitAttempt(const AttemptRecordFacts &) noexcept override { return true; }
  void SubmitRunEvent(RunEventFacts &&) noexcept override {}
  void SubmitTriggerAnswer(const TriggerAnswerFacts &) noexcept override {}
  void CountLost(std::uint64_t) noexcept override {}
  void SubmitRecord(const std::span<const std::uint8_t> frame) noexcept override {
    const std::lock_guard lock(mutex_);
    records_.push_back(history_test::StoredRecord(frame));
    changed_.notify_all();
  }
  [[nodiscard]] std::vector<CanonicalValue> Await(const std::size_t count) {
    std::unique_lock lock(mutex_);
    changed_.wait_for(lock, std::chrono::seconds(5), [&] { return records_.size() >= count; });
    return records_;
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  std::vector<CanonicalValue> records_;
};

// Values that are not on the disk are lost at the next start: History gets the
// first failed write whole and, once they stayed saved, one end with the count.
TEST_F(RegisterTest, FailedSavesAreOneRecordAndOneEndWithTheirCount) {
  const auto temporary = directory_ / ("." + std::string(kRegisterFileName) + ".tmp");
  SaveRecords records;
  auto opened = PersistentRegister::Open(directory_, std::string(kStart), log_, &records, std::chrono::milliseconds(200));
  ASSERT_TRUE(std::holds_alternative<std::unique_ptr<PersistentRegister>>(opened));
  auto registry = std::get<std::unique_ptr<PersistentRegister>>(std::move(opened));
  KeyDeclaration key;
  key.key = "count";
  key.type = "int64";
  key.persistence = KeyPersistence::kPersistent;
  const auto written = [this](const std::size_t lines) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < until) {
      {
        const std::lock_guard lock(log_.mutex);
        if (log_.lines.size() >= lines)
          return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
  };
  std::filesystem::create_directories(temporary);  // its open fails
  for (int i = 1; i <= 5; ++i) {
    ASSERT_FALSE(registry->Commit("/projects/cell", key, CanonicalValue(static_cast<double>(i)), {}).has_value());
    ASSERT_TRUE(written(static_cast<std::size_t>(i)));
  }
  auto found = records.Await(1U);
  ASSERT_EQ(found.size(), 1U);
  EXPECT_EQ(*found[0].find_object_member("command"), CanonicalValue("stored_values_save"));
  EXPECT_EQ(*found[0].find_object_member("outcome"), CanonicalValue("failed"));
  EXPECT_EQ(*found[0].find_object_member("keys"), CanonicalValue("count"));
  EXPECT_EQ(*found[0].find_object_member("error")->find_object_member("code"),
            CanonicalValue("persistent_key_storage_unavailable"));
  EXPECT_NE(found[0].find_object_member("error")->find_object_member("external_text"), nullptr);
  std::filesystem::remove_all(temporary);
  ASSERT_FALSE(registry->Commit("/projects/cell", key, CanonicalValue(9.0), {}).has_value());
  found = records.Await(2U);
  ASSERT_EQ(found.size(), 2U);
  EXPECT_EQ(*found[1].find_object_member("outcome"), CanonicalValue("succeeded"));
  EXPECT_EQ(*found[1].find_object_member("failed_writes"), CanonicalValue(5.0));
  EXPECT_NE(found[1].find_object_member("duration_ms"), nullptr);
}

// The engine ends while the values are not saved, and its last try saves them.
TEST_F(RegisterTest, ALastTryThatSavesTheValuesIsRecorded) {
  const auto temporary = directory_ / ("." + std::string(kRegisterFileName) + ".tmp");
  SaveRecords records;
  auto opened = PersistentRegister::Open(directory_, std::string(kStart), log_, &records);
  ASSERT_TRUE(std::holds_alternative<std::unique_ptr<PersistentRegister>>(opened));
  auto registry = std::get<std::unique_ptr<PersistentRegister>>(std::move(opened));
  KeyDeclaration key;
  key.key = "count";
  key.type = "int64";
  key.persistence = KeyPersistence::kPersistent;
  std::filesystem::create_directories(temporary);  // its open fails
  ASSERT_FALSE(registry->Commit("/projects/cell", key, CanonicalValue(1.0), {}).has_value());
  ASSERT_EQ(records.Await(1U).size(), 1U);
  std::filesystem::remove_all(temporary);
  registry.reset();
  const auto found = records.Await(2U);
  ASSERT_EQ(found.size(), 2U);
  EXPECT_EQ(*found[1].find_object_member("outcome"), CanonicalValue("succeeded"));
  EXPECT_EQ(*found[1].find_object_member("failed_writes"), CanonicalValue(1.0));
}

// Values that keep changing do not hold the end of the episode back.
TEST_F(RegisterTest, TheFailedSavesEndWhileChangesKeepComing) {
  const auto temporary = directory_ / ("." + std::string(kRegisterFileName) + ".tmp");
  constexpr auto kQuiet = std::chrono::milliseconds(300);
  SaveRecords records;
  auto opened = PersistentRegister::Open(directory_, std::string(kStart), log_, &records, kQuiet);
  ASSERT_TRUE(std::holds_alternative<std::unique_ptr<PersistentRegister>>(opened));
  auto registry = std::get<std::unique_ptr<PersistentRegister>>(std::move(opened));
  KeyDeclaration key;
  key.key = "count";
  key.type = "int64";
  key.persistence = KeyPersistence::kPersistent;
  std::filesystem::create_directories(temporary);  // its open fails
  ASSERT_FALSE(registry->Commit("/projects/cell", key, CanonicalValue(0.0), {}).has_value());
  ASSERT_EQ(records.Await(1U).size(), 1U);
  std::filesystem::remove_all(temporary);
  std::size_t found = 1U;
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  for (int i = 1; found < 2U && std::chrono::steady_clock::now() < until; ++i) {
    ASSERT_FALSE(registry->Commit("/projects/cell", key, CanonicalValue(static_cast<double>(i)), {}).has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    found = records.Await(0U).size();
  }
  EXPECT_EQ(found, 2U);
  registry.reset();
  EXPECT_EQ(records.Await(0U).size(), 2U);  // ended once
}

}  // namespace
}  // namespace manyforge::program_engine::test
