// The cell-level value source between runs (S2.2's "cell between runs";
// cell_value_source.hpp). Reference (kept): the between-runs cases of
// manyforge_program_runner/tests/test_bbkey_publication.py and the idle edit
// mirrored of test_persistent_values.py (`_follow_idle_persistent_edit`).
// The host and the Manager are scripted on the test thread; no sleep.

#include "node_action_test_support.hpp"
#include "value_test_support.hpp"

#include "manyforge_program_engine/cell_value_source.hpp"
#include "manyforge_program_engine/persistent_register.hpp"

#include <unistd.h>

#include <atomic>
#include <filesystem>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

constexpr std::string_view kStart = "3f9a00000000002a";
const std::string kProject = "/projects/cell";

class QuietLog final : public LogSink {
 public:
  void Line(core::LogSeverity severity, std::string_view, std::string text) noexcept override {
    lines.emplace_back(severity, std::move(text));
  }
  std::vector<std::pair<core::LogSeverity, std::string>> lines;
};

/// Every owner request, answered by the test.
class ScriptedRequests final : public OwnerRequests {
 public:
  struct Sent {
    RequestRef ref;
    RunId run{};
    LinkId link{};
    OutgoingRequest request;
    OwnerAnswerSink *sink{nullptr};
    bool answered{false};
  };
  std::variant<RequestRef, TypedError> Send(const RunId run, const LinkId link, OutgoingRequest request,
                                            OwnerAnswerSink &sink) override {
    const RequestRef ref{link, next++};
    sent.push_back(Sent{ref, run, link, std::move(request), &sink, false});
    return ref;
  }
  /// The publication frames sent (their `request` members), in order.
  [[nodiscard]] std::vector<std::size_t> Frames() const {
    std::vector<std::size_t> frames;
    for (std::size_t i = 0U; i < sent.size(); ++i)
      if (sent[i].request.command == kPublicationCommand)
        frames.push_back(i);
    return frames;
  }
  [[nodiscard]] const Object &FrameMembers(const std::size_t index) const {
    return Member(sent.at(index).request.members, "request").as_object();
  }
  void Answer(const std::size_t index, el::Result result) {
    Sent &row = sent.at(index);
    row.answered = true;
    row.sink->OnAnswer(row.ref, ReceiverAnswer(std::move(result)));
  }
  std::vector<Sent> sent;
  std::uint64_t next{1U};
};

class RecordingLatch final : public PublicationFaultLatch {
 public:
  std::optional<std::string> LatchPublicationFault(std::string message) override {
    if (latched.has_value())
      return std::nullopt;
    latched = "fence-" + std::to_string(++count);
    messages.push_back(std::move(message));
    return latched;
  }
  bool ClearPublicationFault(const std::string_view reference) override {
    if (!latched.has_value() || *latched != reference)
      return false;
    latched.reset();
    return true;
  }
  std::optional<std::string> latched;
  std::vector<std::string> messages;
  int count{0};
};

class Applied final : public AppliedValueSource {
 public:
  std::variant<AppliedValues, TypedError> FromApplied(const Object &) override {
    AppliedValues values;
    values.activation.record_digest = "sha256:applied";
    values.activation.project_path = kProject;
    values.activation.program = program;
    values.activation.apply_id = 1U;
    values.scenario_id = "cell";
    values.program_revision = "sha256:" + std::string(64U, 'e');
    return values;
  }
  // test_bbkey_publication.py `_Applied`: a run-scoped `door` (initial
  // false) and a persistent `total`.
  std::shared_ptr<const ProgramValues> program =
      Program({Key("door", "bool", KeyAccess::kReadWrite, CanonicalValue(false)),
               Persistent("total", "int64", Int(1)), Key("count", "int64")});
};

[[nodiscard]] el::Result Ok(Object value) {
  el::Result result;
  result.outcome = std::move(value);
  return result;
}

[[nodiscard]] CanonicalValue Catalog() {
  const auto entry = [](const char *id, const char *owner_api) {
    return Obj({{"id", Text(id)},
                {"parameters", Arr({})},
                {"execution", Obj({{"awaits_result", Flag(true)}, {"cancellable", Flag(true)},
                                   {"owner_api", Text(owner_api)}})}});
  };
  return Obj({{"api_version", Text("manyforge.node_catalog.v4")},
              {"entries", Arr({entry("sequence", "orchestration.control_flow"),
                               entry("motion.move_until_signal", "kernel.operation")})}});
}

/// A Program whose interrupt move's condition reads `door` (or none).
[[nodiscard]] CanonicalValue ProgramDocument(const bool condition) {
  Object parameters;
  if (condition)
    parameters.emplace_back(
        "interrupt_condition",
        Obj({{"kind", Text("compare")}, {"operand", Obj({{"key", Text("door")}})}, {"equals", Flag(true)}}));
  const CanonicalValue move = Obj({{"node_id", Text("motion.move_until_signal")},
                                   {"instance_id", Text("probe")},
                                   {"parameters", Obj(std::move(parameters))},
                                   {"children", Arr({})}});
  return Obj({{"api_version", Text("manyforge.program.v5")},
              {"program_revision", Text("sha256:" + std::string(64U, 'e'))},
              {"catalog", Obj({{"api_version", Text("manyforge.node_catalog.v4")}})},
              {"tree", Obj({{"node_id", Text("sequence")},
                            {"instance_id", Text("root")},
                            {"parameters", Obj({})},
                            {"children", Arr({move})}})}});
}

class CellValueSourceTest : public ::testing::Test {
 protected:
  void SetUp() override {
    static std::atomic<int> counter{0};
    directory_ = std::filesystem::temp_directory_path() /
                 ("program-engine-cell-source-" + std::to_string(::getpid()) + "-" + std::to_string(counter++));
    std::filesystem::remove_all(directory_);
    std::filesystem::create_directories(directory_);
    auto opened = PersistentRegister::Open(directory_, std::string(kStart), log_);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<PersistentRegister>>(opened));
    register_ = std::get<std::unique_ptr<PersistentRegister>>(std::move(opened));
    // `_Register.restore`: the stored `total` is 4.
    CommittedActivation activation;
    activation.record_digest = "sha256:applied";
    activation.project_path = kProject;
    activation.apply_id = 1U;
    activation.program = applied_.program;
    static_cast<void>(register_->Reconcile(activation));
    ASSERT_FALSE(register_->Commit(kProject, *applied_.program->Find("total"), Int(4), RegisterEditIdentity{})
                     .has_value());
    source_ = std::make_unique<CellValueSource>(requests_, *register_, applied_, [this] { return context_; });
    source_->SetFaultLatch(&latch_);
    source_->SetLog(&source_log_);
    context_.cycle_generation = 7U;
    context_.latest_fact = [this](const FactKey &key) -> const Object * {
      const auto found = facts_.find(key);
      return found == facts_.end() ? nullptr : &found->second;
    };
  }
  void TearDown() override {
    source_.reset();
    register_.reset();
    std::filesystem::remove_all(directory_);
  }

  /// Answers the Manager's reads and the host's `targets` as they come.
  void Pump() {
    for (bool answered = true; answered;) {
      answered = false;
      for (std::size_t i = 0U; i < requests_.sent.size(); ++i) {
        auto &row = requests_.sent[i];
        if (row.answered || row.request.command == kPublicationCommand)
          continue;
        const std::string command = row.request.command;
        if (command == "applied_selection" && selection_refusal_.has_value()) {
          el::Result refused;
          refused.outcome = el::LinkError{*selection_refusal_, "refused", {}, "manager"};
          requests_.Answer(i, std::move(refused));
          answered = true;
          break;
        }
        Object value;
        if (command == "applied_selection")
          value = Object{{"read", Text(command)},
                         {"value", Obj({{"program_revision", Text("sha256:" + std::string(64U, 'e'))},
                                        {"program_binding_id", Text(binding_)},
                                        {"retained_bundle_id", Text("bundle-1")},
                                        {"graph_revision", Text("graph-1")},
                                        {"scenario_id", Text("cell")},
                                        {"project_path", Text(kProject)}})}};
        else if (command == "applied_program")
          value = Object{{"program", ProgramDocument(condition_)}};
        else if (command == "applied_binding")
          value = Object{{"program_binding", binding_document_}};
        else if (command == "retained_model_map")
          value = Object{};
        else if (command == "node_environment")
          value = Object{{"catalog", Catalog()}};
        else if (command == "targets")
          value = Object{{"identity", Obj({{"active_publication_generation", Int(generation_)},
                                           {"retained_bundle_id", Text(host_bundle_)},
                                           {"graph_revision", Text("graph-1")}})},
                         {"targets", Obj({})}};
        requests_.Answer(i, Ok(std::move(value)));
        answered = true;
        break;
      }
    }
  }
  void Follow() {
    source_->Follow();
    Pump();
  }
  [[nodiscard]] std::map<std::string, CanonicalValue> FrameRows(const std::size_t index) const {
    std::map<std::string, CanonicalValue> rows;
    for (const auto &row : Member(requests_.FrameMembers(index), "values").as_array())
      rows[Member(row.as_object(), "name").as_string()] = Member(row.as_object(), "value");
    return rows;
  }

  std::filesystem::path directory_;
  QuietLog log_;
  QuietLog source_log_;  // the source's lines only (the register logs from its writer)
  ScriptedRequests requests_;
  RecordingLatch latch_;
  Applied applied_;
  std::unique_ptr<PersistentRegister> register_;
  CellContext context_;
  std::unique_ptr<CellValueSource> source_;
  std::string binding_{"sha256:" + std::string(64U, 'd')};
  std::string host_bundle_{"bundle-1"};
  std::int64_t generation_{5};
  bool condition_{true};
  std::optional<std::string> selection_refusal_;
  CanonicalValue binding_document_{Obj({})};
  std::map<FactKey, Object> facts_;
};

// test_cell_level_source_between_runs_has_no_run_and_never_stops_one and
// test_every_new_applied_publication_is_a_new_between_run_source (first half).
TEST_F(CellValueSourceTest, TheBetweenRunsBaselineHasNoRunAndCarriesTheStoredAndInitialValues) {
  context_.rule_keys = {"total"};
  Follow();
  const auto frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 1U);
  const auto &sent = requests_.sent[frames[0]];
  EXPECT_EQ(sent.run, RunId{0});  // outside any run
  EXPECT_EQ(sent.link, LinkId::kExecutionHost);
  const Object &frame = requests_.FrameMembers(frames[0]);
  EXPECT_TRUE(Member(frame, "program_run_id").is_null());
  EXPECT_TRUE(Member(frame, "claim_generation").is_null());
  EXPECT_EQ(Member(frame, "cycle_generation"), Int(7));
  EXPECT_EQ(Member(frame, "active_publication_generation"), Int(5));
  EXPECT_EQ(Member(frame, "program_binding_id"), Text(binding_));
  // Run-scoped key: its declared initial between runs; persistent: stored.
  EXPECT_EQ(FrameRows(frames[0]), (std::map<std::string, CanonicalValue>{{"door", CanonicalValue(false)},
                                                                         {"total", Text("4")}}));
  ASSERT_NE(source_->publisher(), nullptr);
  EXPECT_FALSE(source_->publisher()->scope().program_run_id.has_value());
}

// test_every_new_applied_publication_is_a_new_between_run_source.
TEST_F(CellValueSourceTest, ARepeatedNoticeIsANoOpAndEveryNewAppliedPublicationIsANewSource) {
  Follow();
  requests_.Answer(requests_.Frames().at(0), Accepted());
  Follow();  // The same publication notice: no-op.
  EXPECT_EQ(requests_.Frames().size(), 1U);
  const ValuePublisher *first = source_->publisher();
  generation_ = 6;  // A new Apply of the same binding and cycle.
  Follow();
  const auto frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 2U);
  EXPECT_EQ(Member(requests_.FrameMembers(frames[1]), "active_publication_generation"), Int(6));
  EXPECT_EQ(Member(requests_.FrameMembers(frames[1]), "message_sequence"), Text("1"));
  ASSERT_NE(source_->publisher(), nullptr);
  EXPECT_NE(source_->publisher(), first);
  EXPECT_EQ(source_->publisher()->scope().active_publication_generation, 6U);
}

// test_unchanged_identity_keeps_its_source_and_never_resends_its_baseline.
TEST_F(CellValueSourceTest, AnUnchangedIdentityKeepsItsSourceEvenWithNoKeysAndAResetIsANewOne) {
  Follow();
  const ValuePublisher *source = source_->publisher();
  ASSERT_NE(source, nullptr);
  condition_ = false;  // W0: no Program key, no rule key.
  Follow();
  condition_ = true;
  Follow();
  EXPECT_EQ(source_->publisher(), source);
  EXPECT_EQ(requests_.Frames().size(), 1U);
  context_.cycle_generation = 8U;  // A Reset: a new identity, a new source.
  Follow();
  const auto frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 2U);
  EXPECT_EQ(Member(requests_.FrameMembers(frames[1]), "cycle_generation"), Int(8));
}

// test_host_status_for_another_applied_occurrence_waits_for_its_notice.
TEST_F(CellValueSourceTest, AHostNamingAnotherAppliedOccurrenceWaitsForItsNotice) {
  host_bundle_ = "bundle-0";
  Follow();
  EXPECT_TRUE(requests_.Frames().empty());
  EXPECT_EQ(source_->publisher(), nullptr);
  EXPECT_FALSE(source_->following());
}

// W0 (test_w0_keeps_an_idle_active_tcp_store_without_a_bb_publisher, the
// publisher half): no key, no source.
TEST_F(CellValueSourceTest, NoKeysMeansNoSource) {
  condition_ = false;
  Follow();
  EXPECT_TRUE(requests_.Frames().empty());
  EXPECT_EQ(source_->publisher(), nullptr);
}

// test_between_run_baseline_start_failure_keeps_the_source_without_fence:
// a follow that fails changes no source and never fences.
TEST_F(CellValueSourceTest, AFailedFollowKeepsTheSourceAndNeverFences) {
  Follow();
  requests_.Answer(requests_.Frames().at(0), Accepted());
  const ValuePublisher *source = source_->publisher();
  selection_refusal_ = "manager_command_unavailable";
  context_.cycle_generation = 8U;
  Follow();
  EXPECT_EQ(source_->publisher(), source);
  EXPECT_FALSE(latch_.latched.has_value());
  EXPECT_FALSE(source_->following());
}

// test_runner_start_before_any_scenario_logs_one_line_without_a_trace (OD-305).
TEST_F(CellValueSourceTest, BeforeAnyScenarioOneInformationLineAndNoSource) {
  selection_refusal_ = std::string(codes::kProgramAppliedSelectionNotFound);
  Follow();
  EXPECT_EQ(source_->publisher(), nullptr);
  ASSERT_EQ(source_log_.lines.size(), 1U);
  EXPECT_EQ(source_log_.lines[0].first, core::LogSeverity::kInfo);
  EXPECT_NE(source_log_.lines[0].second.find("between-runs value source"), std::string::npos);
}

// A creation from older host reads drops (test_a_creation_from_older_host_reads_drops).
TEST_F(CellValueSourceTest, AFollowAskedForDuringAnotherRunsAfterItAndOlderReadsDrop) {
  source_->Follow();  // reads in flight
  source_->Follow();  // asked for meanwhile: runs after the first
  Pump();
  EXPECT_EQ(requests_.Frames().size(), 1U);
  generation_ = 6;
  Follow();
  generation_ = 5;  // an older publication read later: dropped
  Follow();
  const auto frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 2U);
  EXPECT_EQ(source_->publisher()->scope().active_publication_generation, 6U);
}

// test_refused_between_run_baseline_is_declared_lost_without_fence.
TEST_F(CellValueSourceTest, ARefusedBaselineIsDeclaredLostAndAConfirmedLossLeavesNoFence) {
  Follow();
  requests_.Answer(requests_.Frames().at(0), Refused("program_bb_sequence_stale"));
  auto frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 2U);
  const Object &loss = requests_.FrameMembers(frames[1]);
  EXPECT_EQ(Member(loss, "kind"), Text("update"));
  EXPECT_EQ(Member(loss, "message_sequence"), Text("18446744073709551615"));
  EXPECT_EQ(Member(loss, "previous_sequence"), Text("18446744073709551614"));
  EXPECT_TRUE(Member(loss, "program_run_id").is_null());
  EXPECT_EQ(Member(loss, "cycle_generation"), Int(7));
  EXPECT_EQ(source_->publisher(), nullptr);  // No edit lands in a dead store.
  EXPECT_TRUE(latch_.latched.has_value());
  requests_.Answer(frames[1], Refused("bb_sequence_gap", std::string(kSequenceGapReason)));
  EXPECT_FALSE(latch_.latched.has_value());
  EXPECT_EQ(source_->open_losses(), 0U);
  // A repeated notice of the same scope is not a recovery: refused and
  // declared lost again, still without a fence once confirmed.
  Follow();
  frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 3U);
  requests_.Answer(frames[2], Refused("program_bb_sequence_stale"));
  frames = requests_.Frames();
  requests_.Answer(frames.back(), Refused("bb_sequence_gap", std::string(kSequenceGapReason)));
  EXPECT_FALSE(latch_.latched.has_value());
  // The next Reset (a new Idle cycle) establishes a fresh, accepted source.
  context_.cycle_generation = 8U;
  Follow();
  frames = requests_.Frames();
  requests_.Answer(frames.back(), Accepted());
  ASSERT_NE(source_->publisher(), nullptr);
  EXPECT_EQ(source_->publisher()->scope().cycle_generation, 8U);
  EXPECT_TRUE(source_->publisher()->baseline_accepted());
  EXPECT_FALSE(source_->publisher()->fault().has_value());
  EXPECT_EQ(Member(requests_.FrameMembers(frames.back()), "message_sequence"), Text("1"));
}

// O20: a between-runs baseline answered `bb_source_not_ready` stays pending
// (no fault, no fence) until the host's ready fact for the run-less source;
// then a baseline from the values then.
TEST_F(CellValueSourceTest, APendingBaselineIsSentAgainOnTheReadyFact) {
  context_.rule_keys = {"total"};
  Follow();
  requests_.Answer(requests_.Frames().at(0), Refused("bb_source_not_ready"));
  ASSERT_NE(source_->publisher(), nullptr);
  EXPECT_TRUE(source_->publisher()->pending());
  EXPECT_FALSE(latch_.latched.has_value());
  // An edit meanwhile only commits; the next baseline carries it.
  bool done = false;
  source_->Mirror({MirroredEdit{"total", Int(9)}}, WriteOrigin{}, [&done] { done = true; });
  EXPECT_TRUE(done);
  EXPECT_EQ(requests_.Frames().size(), 1U);
  source_->SourceReady();
  const auto frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 2U);
  EXPECT_EQ(Member(requests_.FrameMembers(frames[1]), "kind"), Text("baseline"));
  EXPECT_EQ(FrameRows(frames[1]).at("total"), Text("9"));
  requests_.Answer(frames[1], Accepted());
  EXPECT_TRUE(source_->publisher()->baseline_accepted());
}

// test_between_run_loss_not_confirmed_by_the_kernel_fences_as_before.
TEST_F(CellValueSourceTest, ALossTheHostDoesNotConfirmKeepsTheFence) {
  Follow();
  requests_.Answer(requests_.Frames().at(0), Refused("program_bb_sequence_stale"));
  requests_.Answer(requests_.Frames().at(1), Refused("program_bb_scope_stale"));
  EXPECT_TRUE(latch_.latched.has_value());
  ASSERT_EQ(latch_.messages.size(), 1U);
  EXPECT_NE(latch_.messages[0].find("program_bb_sequence_stale"), std::string::npos);
  EXPECT_EQ(source_->open_losses(), 1U);
}

// test_late_reply_for_a_superseded_between_run_source_releases_the_fence.
TEST_F(CellValueSourceTest, TheAckedBaselineOfANewerSourceSettlesAnUnconfirmedLoss) {
  Follow();
  requests_.Answer(requests_.Frames().at(0), Refused("program_bb_sequence_stale"));
  requests_.Answer(requests_.Frames().at(1), Refused("program_bb_scope_stale"));
  ASSERT_TRUE(latch_.latched.has_value());
  context_.cycle_generation = 8U;  // Reset: a new Idle cycle.
  Follow();
  requests_.Answer(requests_.Frames().back(), Accepted());
  EXPECT_FALSE(latch_.latched.has_value());
  EXPECT_EQ(source_->open_losses(), 0U);
}

// test_unacked_successor_does_not_release_the_fence.
TEST_F(CellValueSourceTest, ARefusedSuccessorDoesNotReleaseTheFence) {
  Follow();
  requests_.Answer(requests_.Frames().at(0), Refused("program_bb_sequence_stale"));
  requests_.Answer(requests_.Frames().at(1), Refused("program_bb_scope_stale"));
  context_.cycle_generation = 8U;
  Follow();
  requests_.Answer(requests_.Frames().at(2), Refused("program_bb_sequence_stale"));
  requests_.Answer(requests_.Frames().at(3), Refused("program_bb_scope_stale"));
  EXPECT_TRUE(latch_.latched.has_value());
  EXPECT_EQ(source_->open_losses(), 2U);
}

// test_fence_waits_for_every_unconfirmed_loss.
TEST_F(CellValueSourceTest, TheFenceWaitsForEveryUnconfirmedLoss) {
  Follow();
  requests_.Answer(requests_.Frames().at(0), Refused("program_bb_sequence_stale"));
  context_.cycle_generation = 8U;
  Follow();
  requests_.Answer(requests_.Frames().at(2), Refused("program_bb_sequence_stale"));
  // The first loss is confirmed, the second is not.
  requests_.Answer(requests_.Frames().at(1), Refused("bb_sequence_gap", std::string(kSequenceGapReason)));
  requests_.Answer(requests_.Frames().at(3), Refused("program_bb_scope_stale"));
  EXPECT_TRUE(latch_.latched.has_value());
  EXPECT_EQ(source_->open_losses(), 1U);
}

// A run starts: the between-runs source ends there (the run's own source
// begins; test_source_creation_holds_no_lock_across_host_reads, last line).
TEST_F(CellValueSourceTest, ARunStartRetiresTheSourceAndNoSourceIsInstalledWhileARunIsOpen) {
  Follow();
  requests_.Answer(requests_.Frames().at(0), Accepted());
  source_->Retire();
  EXPECT_EQ(source_->publisher(), nullptr);
  context_.run_open = true;
  Follow();
  EXPECT_EQ(source_->publisher(), nullptr);
  EXPECT_EQ(requests_.Frames().size(), 1U);
}

// test_persistent_values.py: an operator edit between runs is mirrored into
// the cell-level source; its reply follows the host's answer (OD-213 part 3).
TEST_F(CellValueSourceTest, AnIdleEditIsMirroredAndItsReplyFollowsTheHostsAnswer) {
  context_.rule_keys = {"total"};
  Follow();
  requests_.Answer(requests_.Frames().at(0), Accepted());
  WriteOrigin origin;
  origin.value_source = "runtime_control";
  bool done = false;
  source_->Mirror({MirroredEdit{"total", Int(9)}}, origin, [&done] { done = true; });
  auto frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 2U);
  EXPECT_EQ(FrameRows(frames[1]), (std::map<std::string, CanonicalValue>{{"total", Text("9")}}));
  EXPECT_FALSE(done);  // the reply waits for the host
  requests_.Answer(frames[1], Accepted());
  EXPECT_TRUE(done);
  // A Reset of the key: back to its `initial:`.
  done = false;
  source_->Mirror({MirroredEdit{"total", std::nullopt}}, origin, [&done] { done = true; });
  frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 3U);
  EXPECT_EQ(FrameRows(frames[2]), (std::map<std::string, CanonicalValue>{{"total", Text("1")}}));
  requests_.Answer(frames[2], Accepted());
  EXPECT_TRUE(done);
  // An edit of a key no rule reads sends nothing: answered at once.
  done = false;
  source_->Mirror({MirroredEdit{"count", Int(3)}}, origin, [&done] { done = true; });
  EXPECT_TRUE(done);
  EXPECT_EQ(requests_.Frames().size(), 3U);
}

TEST_F(CellValueSourceTest, AnIdleEditWithNoSourceIsAnsweredAtOnce) {
  bool done = false;
  source_->Mirror({MirroredEdit{"total", Int(9)}}, WriteOrigin{}, [&done] { done = true; });
  EXPECT_TRUE(done);
  EXPECT_TRUE(requests_.sent.empty());
}

// test_w0_keeps_an_idle_active_tcp_store_without_a_bb_publisher: the
// robots' Active TCP values are kept between runs with no key to send,
// seeded from F7's latest and following it.
TEST_F(CellValueSourceTest, W0KeepsAnActiveTcpStoreWithoutAPublisher) {
  const std::string key = ActiveTcpKey("robot", "arm");
  applied_.program = Program({Key("door", "bool", KeyAccess::kReadWrite, CanonicalValue(false)),
                              Key(key, "tcp_entry", KeyAccess::kRead)});
  binding_document_ = Obj({{"target_bindings",
                            Arr({Obj({{"target", Obj({{"component_id", Text("robot")}, {"command_target_id", Text("arm")}})},
                                      {"robot_tcps", Arr({})}})})}});
  const CanonicalValue entry = Obj({{"target", Obj({{"component_id", Text("robot")}, {"command_target_id", Text("arm")}})},
                                    {"frame", Obj({{"component_id", Text("robot")}, {"frame_id", Text("tcp")}})}});
  facts_[ActiveTcpFactKey("robot")] = Object{{"entry", entry}};
  condition_ = false;  // W0: no Program key, no rule key
  Follow();
  EXPECT_TRUE(requests_.Frames().empty());
  EXPECT_EQ(source_->publisher(), nullptr);
  ASSERT_NE(source_->store(), nullptr);
  EXPECT_EQ(std::get<CanonicalValue>(source_->store()->Read(key)), entry);
  source_->OnActiveTcp("robot", Object{{"entry", CanonicalValue()}});
  EXPECT_EQ(std::get<ReadFailure>(source_->store()->Read(key)).problem, ReadProblem::kNoValue);
  source_->OnActiveTcp("robot", Object{{"entry", entry}});
  EXPECT_EQ(std::get<CanonicalValue>(source_->store()->Read(key)), entry);
}

// The between-runs store follows F6 (`interrupt_state.<rule>`).
TEST_F(CellValueSourceTest, TheRuleStatesSeedAndFollowTheStore) {
  applied_.program = Program({Key("door", "bool", KeyAccess::kReadWrite, CanonicalValue(false)),
                              Key("interrupt_state.curtain", "string", KeyAccess::kRead)});
  context_.rule_states = {{"curtain", std::string("clear")}};
  Follow();
  ASSERT_NE(source_->store(), nullptr);
  const std::string key = InterruptStateKey("curtain");
  EXPECT_EQ(std::get<CanonicalValue>(source_->store()->Read(key)), Text("clear"));
  source_->OnRuleState("curtain", std::string("tripped"));
  EXPECT_EQ(std::get<CanonicalValue>(source_->store()->Read(key)), Text("tripped"));
  source_->OnRuleState("curtain", std::nullopt);
  EXPECT_EQ(std::get<ReadFailure>(source_->store()->Read(key)).problem, ReadProblem::kNoValue);
}

}  // namespace
}  // namespace manyforge::program_engine::test
