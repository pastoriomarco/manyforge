// The cell-level value source between runs (S2.2's "cell between runs";
// cell_value_source.hpp). Reference (kept): the between-runs cases of
// manyforge_program_runner/tests/test_bbkey_publication.py and the idle edit
// mirrored of test_persistent_values.py (`_follow_idle_persistent_edit`).
// The host and the Manager are scripted on the test thread; no sleep.

#include "node_action_test_support.hpp"
#include "value_test_support.hpp"

#include "manyforge_program_engine/captured_program.hpp"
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

[[nodiscard]] Object Accepted(const Object &frame);

/// Every owner request, answered by the test: recorded as its link carries
/// it (link_frame_support.hpp Recorded).
class ScriptedRequests final : public OwnerRequests {
 public:
  struct Sent {
    RequestRef ref;
    RunId run{};
    SentRequest request;
    OwnerAnswerSink *sink{nullptr};
    bool answered{false};
  };
  std::variant<RequestRef, TypedError> Send(const RunId run, const OutgoingRequest &request,
                                            OwnerAnswerSink &sink) override {
    const RequestRef ref{request.link(), next++};
    sent.push_back(Sent{ref, run, Recorded(request, ref.request_id), &sink, false});
    return ref;
  }
  /// The publication frames sent (their `request` members), in order.
  [[nodiscard]] std::vector<std::size_t> Frames() const {
    std::vector<std::size_t> frames;
    for (std::size_t i = 0U; i < sent.size(); ++i)
      if (sent[i].request.command == "publish_program_bbkeys")
        frames.push_back(i);
    return frames;
  }
  [[nodiscard]] const Object &FrameMembers(const std::size_t index) const {
    return Member(sent.at(index).request.members, "request").as_object();
  }
  /// Answers request `index` with its result `value` (its arm's table).
  void Answer(const std::size_t index, Object value) {
    const Sent &row = sent.at(index);
    Answer(index, ResultFrame(row.ref.link, row.ref.request_id, row.request.arm, std::move(value)));
  }
  void Answer(const std::size_t index, const HeldEvent &answer) {
    Sent &row = sent.at(index);
    row.answered = true;
    row.sink->OnAnswer(row.ref, answer.frame());
  }
  /// The host accepts publication frame `index`.
  void Accept(const std::size_t index) { Answer(index, Accepted(FrameMembers(index))); }
  /// The publication's refusal: `code` with its typed `reason`.
  void Refuse(const std::size_t index, std::string code, const std::optional<link::ErrorReason> reason = {}) {
    const Sent &row = sent.at(index);
    Answer(index, RefusalFrame(row.ref.link, row.ref.request_id, std::move(code), {}, reason));
  }
  std::vector<Sent> sent;
  std::uint64_t next{1U};
};

class RecordingLatch final : public PublicationFaultLatch {
 public:
  std::optional<std::string> LatchPublicationFault(const TypedError &fault) override {
    if (latched.has_value())
      return std::nullopt;
    latched = "fence-" + std::to_string(++count);
    messages.push_back(fault.cause() != nullptr ? std::string(fault.cause()->code()->string_view())
                                                : std::string(fault.code()));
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
  std::variant<AppliedValues, TypedError> FromApplied(const AppliedProgram &, const CatalogParameterRules *) override {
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

/// The host's publication reply (accepted, naming the frame's sequence).
[[nodiscard]] Object Accepted(const Object &frame) {
  return {{"status", Text("accepted")},
          {"program_binding_id", Member(frame, "program_binding_id")},
          {"active_publication_generation", Member(frame, "active_publication_generation")},
          {"cycle_generation", Member(frame, "cycle_generation")},
          {"program_run_id", CanonicalValue()},
          {"source_epoch", Text("epoch-1")},
          {"accepted_sequence", Member(frame, "message_sequence")}};
}

const std::string kRevision = "sha256:" + std::string(64U, 'e');

/// A Program whose interrupt move's condition reads `door` (or none), in
/// the typed L2 form (OD-493: the condition is `{compare {operand, op, value}}`);
/// with `rule_state`, `all` of that and `interrupt_state.curtain == tripped`.
[[nodiscard]] CanonicalValue ProgramDocument(const bool condition, const bool rule_state = false) {
  Object parameters;
  const CanonicalValue door =
      Obj({{"compare", Obj({{"operand", Obj({{"key", Text("door")}})}, {"op", Text("==")}, {"value", Flag(true)}})}});
  if (condition && !rule_state)
    parameters.emplace_back("interrupt_condition", door);
  if (condition && rule_state)
    parameters.emplace_back(
        "interrupt_condition",
        Obj({{"all", Arr({door, Obj({{"compare", Obj({{"operand", Obj({{"key", Text("interrupt_state.curtain")}})},
                                                      {"op", Text("==")},
                                                      {"value", Text("tripped")}})}})})}}));
  const CanonicalValue move = Obj({{"node_id", Text("motion.move_until_signal")},
                                   {"instance_id", Text("probe")},
                                   {"parameters", Obj(std::move(parameters))},
                                   {"children", Arr({})}});
  return Obj({{"api_version", Text("manyforge.program.v5")},
              {"program_revision", Text(kRevision)},
              {"program_profile", Text("standard")},
              {"catalog", Obj({{"api_version", Text("manyforge.node_catalog.v4")},
                               {"content_version", Text(std::string(params::kContentVersion))}})},
              {"tree", Obj({{"node_id", Text("sequence")},
                            {"instance_id", Text("root")},
                            {"parameters", Obj({})},
                            {"children", Arr({move})}})}});
}

[[nodiscard]] CanonicalValue Environment() {
  return Obj({{"catalog_digest", Text(std::string(params::kCatalogDigest))},
              {"catalog_id", Text(std::string(params::kCatalogId))},
              {"content_version", Text(std::string(params::kContentVersion))},
              {"environment_digest", Text("sha256:environment")}});
}

/// A Program binding document with these target bindings.
[[nodiscard]] CanonicalValue BindingDocument(const std::string &binding, CanonicalValue::Array targets) {
  return Obj({{"api_version", Text("manyforge.program_binding.v4")},
              {"collision_body_bindings", Arr({})},
              {"collision_rule_bodies", Arr({})},
              {"component_bindings", Arr({})},
              {"frame_bindings", Arr({})},
              {"graph_revision", Text("graph-1")},
              {"node_environment", Environment()},
              {"node_policies", Arr({})},
              {"program_binding_id", Text(binding)},
              {"program_revision", Text(kRevision)},
              {"provenance", Obj({{"binding_compiler_contract_digest", Text("sha256:compiler")},
                                  {"resolved_output_records", Arr({})},
                                  {"source_records", Arr({})}})},
              {"retained_bundle_id", Text("bundle-1")},
              {"signal_bindings", Arr({})},
              {"target_bindings", Arr(std::move(targets))}});
}

[[nodiscard]] CanonicalValue RobotTarget() {
  return Obj({{"component_id", Text("robot")}, {"command_target_id", Text("arm")}});
}

/// F8 of `publication` whose rule catalog, installed for the fixture's
/// selection (bundle-1, graph-1, `binding`), has `rules` reading `keys`
/// (OD-650 round 4).
[[nodiscard]] HeldEvent CatalogFact(const std::int64_t publication, const std::vector<std::string> &rules,
                                    const std::vector<std::string> &keys, const std::string &binding) {
  CanonicalValue::Array ids;
  for (const auto &rule : rules)
    ids.emplace_back(Text(rule));
  CanonicalValue::Array read;
  for (const auto &key : keys)
    read.emplace_back(Text(key));
  return FactFrameOf(LinkId::kExecutionHost, "cell", {},
                     completion::Completed(completion::FactValueTable(LinkId::kExecutionHost, "cell"),
                                           {{"publication_generation", Int(publication)},
                                            {"rule_catalog", Obj({{"retained_bundle_id", Text("bundle-1")},
                                                                  {"graph_revision", Text("graph-1")},
                                                                  {"program_binding_id", Text(binding)},
                                                                  {"rule_ids", CanonicalValue(std::move(ids))},
                                                                  {"read_keys", CanonicalValue(std::move(read))}})}}));
}
[[nodiscard]] const link::CellValue &CellOf(const HeldEvent &fact) {
  return *fact.frame().l1_fact()->fact_as_cell()->value();
}

/// F7 `active_tcp` of `robot` with `entry` (null: none), as the host sends it.
[[nodiscard]] HeldEvent ActiveTcpFact(const std::string &robot, CanonicalValue entry) {
  return FrameOf(LinkId::kExecutionHost,
                 {{"type", Text("fact")},
                  {"edges", Arr({})},
                  {"edge_count", CanonicalValue(0.0)},
                  {"fact", Text("system_value")},
                  {"subject", Obj({{"kind", Text("active_tcp")}, {"target", Obj({{"component_id", Text(robot)}})}})},
                  {"value", Obj({{"entry", std::move(entry)}, {"registration_generation", Int(1)}, {"sequence", Int(1)}})}},
                 {{"SystemValueValue", "active_tcp"}});
}
[[nodiscard]] const link::ActiveTcpValue &ActiveTcpOf(const HeldEvent &fact) {
  return *fact.frame().l1_fact()->fact_as_system_value()->value_as_active_tcp();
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
    // F6's states (OD-650 round 4: the rule catalog is the kept F8's, Hold).
    source_ = std::make_unique<CellValueSource>(requests_, *register_, applied_, [this] {
      CellContext context = context_;
      context.rule_state = [this](const std::string_view rule) -> std::optional<link::RuleState> {
        const auto found = rule_states_.find(rule);
        return found == rule_states_.end() ? std::nullopt : std::optional(found->second);
      };
      return context;
    });
    source_->SetFaultLatch(&latch_);
    source_->SetLog(&source_log_);
    context_.cycle_generation = 7U;
    context_.latest_fact = [this](const FactKey &key) -> const KeptFact * {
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
        if (row.answered || row.request.command == "publish_program_bbkeys")
          continue;
        const std::string command = row.request.command;
        if (command == "applied_selection" && selection_refusal_.has_value()) {
          requests_.Answer(i, RefusalFrame(row.ref.link, row.ref.request_id, *selection_refusal_, {},
                                           selection_refusal_reason_, "manager"));
          answered = true;
          break;
        }
        Object value;
        if (command == "applied_selection")
          value = Object{{"read", Text(command)}, {"value", Selection()}};
        else if (command == "applied_program")
          value = Object{{"read", Text(command)},
                         {"value", Obj({{"program", document_ ? *document_ : ProgramDocument(condition_, rule_state_condition_)},
                                        {"program_revision", Text(kRevision)}})}};
        else if (command == "applied_binding")
          value = Object{{"read", Text(command)},
                         {"value", Obj({{"program_binding", BindingDocument(binding_, binding_targets_)},
                                        {"program_binding_id", Text(binding_)}})}};
        else if (command == "program_frame_facts")
          value = Object{{"read", Text(command)},
                         {"value", Obj({{"applied_record_digest", Text("sha256:applied")},
                                        {"program_binding_id", Text(binding_)},
                                        {"program_revision", Text(kRevision)},
                                        {"retained_bundle_id", Text("bundle-1")},
                                        {"graph_revision", Text("graph-1")},
                                        {"components", Arr({})},
                                        {"frames", Arr({})}})}};
        else if (command == "node_environment")
          value = Object{{"read", Text(command)}, {"value", NodeEnvironment()}};
        else if (command == "targets")
          value = Object{{"identity", Obj({{"active_publication_generation", Int(generation_)},
                                           {"application_start_id", Text(std::string(kStart))},
                                           {"cell_id", Text("cell")},
                                           {"control_management_mode", Text("component_lifecycle")},
                                           {"graph_revision", Text("graph-1")},
                                           {"retained_bundle_id", Text(host_bundle_)},
                                           {"schema_version", Text("manyforge.execution_identity.v3")}})},
                         {"targets", Obj({{"components", Arr({})},
                                          {"schema_version", Text("manyforge.execution_targets.v1")}})}};
        requests_.Answer(i, std::move(value));
        answered = true;
        break;
      }
    }
  }
  /// The Applied selection's value (AppliedSelection).
  [[nodiscard]] CanonicalValue Selection() const {
    return Obj({{"assistant_mode", Text("optional")},
                {"assistant_projection", CanonicalValue()},
                {"baseline_program_binding_id", Text(binding_)},
                {"deployment_revision", Text("deployment-1")},
                {"graph_revision", Text("graph-1")},
                {"node_environment_digest", Text("sha256:environment")},
                {"owner_identities", Arr({})},
                {"preparation_digest", Text("sha256:preparation")},
                {"program", Text(kRevision)},
                {"program_binding", Text(binding_)},
                {"program_frame_facts",
                 Obj({{"identities", Obj({{"graph_revision", Text("graph-1")},
                                          {"program_binding_id", Text(binding_)},
                                          {"program_revision", Text(kRevision)},
                                          {"record_digest", Text("sha256:applied")},
                                          {"retained_bundle_id", Text("bundle-1")}})}})},
                {"program_binding_id", Text(binding_)},
                {"program_revision", Text(kRevision)},
                {"retained_bundle_id", Text("bundle-1")},
                {"source_document_digest", Text("sha256:doc")},
                {"scenario_id", Text("cell")},
                {"project_path", Text(kProject)},
                {"schema_version", Text("manyforge.applied_selection.v1")},
                {"simulation_scene", CanonicalValue()},
                {"source", Obj({{"record_digest", Text("sha256:applied")},
                                {"semantic_content_digest", Text("sha256:semantic")},
                                {"source_generation", Int(1)},
                                {"source_owner_id", Text("manager")}})}});
  }
  /// The node environment (its identity; OD-493: no catalog on L2).
  [[nodiscard]] static CanonicalValue NodeEnvironment() {
    return Obj({{"availability", Obj({{"binding_context", Text("unselected")},
                                      {"execution_available", Flag(true)},
                                      {"implementations", Arr({})},
                                      {"manager_runtime_converged", Flag(true)},
                                      {"portable_authoring_available", Flag(true)},
                                      {"reason_codes", Arr({})}})},
                {"capability_offers", Arr({})},
                {"catalog_digest", Text(std::string(params::kCatalogDigest))},
                {"catalog_id", Text(std::string(params::kCatalogId))},
                {"content_version", Text(std::string(params::kContentVersion))},
                {"environment_digest", Text("sha256:environment")},
                {"graph_revision", Text("graph-1")},
                {"package_environment", Environment()},
                {"retained_bundle_id", Text("bundle-1")},
                {"schema_version", Text("manyforge.node_environment_projection.v1")},
                {"source", Obj({{"available", Flag(true)},
                                {"freshness", Text("fresh")},
                                {"known_gaps", Arr({})},
                                {"projection_generation", Int(1)},
                                {"receiver_age_ns", CanonicalValue()},
                                {"selection_projection_generation", Int(1)},
                                {"selection_source_content_digest", Text("sha256:selection")},
                                {"selection_source_generation", Int(1)},
                                {"selection_source_owner_id", Text("manager")},
                                {"source_content_digest", Text("sha256:source")},
                                {"source_generation", Int(1)},
                                {"source_owner_id", Text("manager")},
                                {"source_owner_kind", Text("manager")}})}});
  }
  /// OD-650 round 4: the latest F8, its catalog of the host's publication
  /// unless a test names another (or none).
  void Hold() {
    if (!catalog_known_) {
      facts_.erase(CellFactKey());
      return;
    }
    held_cell_ = std::make_unique<HeldEvent>(Catalog(catalog_publication_.value_or(generation_), rule_keys_));
    facts_[CellFactKey()].Keep(held_cell_->message(), &CellOf(*held_cell_));
  }
  /// F8 of `publication` with the fixture's rules reading `keys`.
  [[nodiscard]] HeldEvent Catalog(const std::int64_t publication, const std::vector<std::string> &keys) const {
    return CatalogFact(publication, rule_ids_, keys, catalog_binding_.value_or(binding_));
  }
  void Follow() {
    Hold();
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
  /// OD-650 round 4: the latest F8 rule catalog (CellContext::catalog).
  bool catalog_known_{true};
  std::optional<std::int64_t> catalog_publication_;
  std::optional<std::string> catalog_binding_;
  std::vector<std::string> rule_ids_;
  std::vector<std::string> rule_keys_;
  std::unique_ptr<HeldEvent> held_cell_;
  std::map<std::string, link::RuleState, std::less<>> rule_states_;
  bool condition_{true};
  bool rule_state_condition_{false};
  /// The Applied Program document, when not ProgramDocument's.
  std::optional<CanonicalValue> document_;
  /// The refusal: its code and, when the code allows one, its reason.
  std::optional<std::string> selection_refusal_;
  std::optional<link::ErrorReason> selection_refusal_reason_;
  CanonicalValue::Array binding_targets_;
  std::map<FactKey, KeptFact> facts_;
};

// test_cell_level_source_between_runs_has_no_run_and_never_stops_one and
// test_every_new_applied_publication_is_a_new_between_run_source (first half).
TEST_F(CellValueSourceTest, TheBetweenRunsBaselineHasNoRunAndCarriesTheStoredAndInitialValues) {
  rule_keys_ = {"total"};
  Follow();
  const auto frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 1U);
  const auto &sent = requests_.sent[frames[0]];
  EXPECT_EQ(sent.run, RunId{0});  // outside any run
  EXPECT_EQ(sent.ref.link, LinkId::kExecutionHost);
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
  requests_.Accept(requests_.Frames().at(0));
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
  requests_.Accept(requests_.Frames().at(0));
  const ValuePublisher *source = source_->publisher();
  selection_refusal_ = "manager_command_unavailable";
  selection_refusal_reason_ = link::ErrorReason::limit_expired;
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
  Hold();             // the host's F8 catalog of publication 5 (OD-650 round 4)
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
  requests_.Refuse(requests_.Frames().at(0), "program_bb_scope_stale");
  auto frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 2U);
  const Object &loss = requests_.FrameMembers(frames[1]);
  // OD-498 (c), C22: the loss is its own kind at the next sequence; OD-499
  // (52): an arm without value members.
  EXPECT_EQ(Member(loss, "kind"), Text("lost"));
  EXPECT_EQ(Member(loss, "message_sequence"), Text("2"));
  bool carries_values = false;
  for (const auto &member : loss)
    carries_values = carries_values || member.first == "values";
  EXPECT_FALSE(carries_values);
  EXPECT_TRUE(Member(loss, "program_run_id").is_null());
  EXPECT_EQ(Member(loss, "cycle_generation"), Int(7));
  EXPECT_EQ(source_->publisher(), nullptr);  // No edit lands in a dead store.
  EXPECT_TRUE(latch_.latched.has_value());
  requests_.Refuse(frames[1], "stale_generation", link::ErrorReason::program_bb_source_lost);
  EXPECT_FALSE(latch_.latched.has_value());
  EXPECT_EQ(source_->open_losses(), 0U);
  // A repeated notice of the same scope is not a recovery: refused and
  // declared lost again, still without a fence once confirmed.
  Follow();
  frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 3U);
  requests_.Refuse(frames[2], "program_bb_scope_stale");
  frames = requests_.Frames();
  requests_.Refuse(frames.back(), "stale_generation", link::ErrorReason::program_bb_source_lost);
  EXPECT_FALSE(latch_.latched.has_value());
  // The next Reset (a new Idle cycle) establishes a fresh, accepted source.
  context_.cycle_generation = 8U;
  Follow();
  frames = requests_.Frames();
  requests_.Accept(frames.back());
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
  rule_keys_ = {"total"};
  Follow();
  requests_.Refuse(requests_.Frames().at(0), "bb_source_not_ready");
  ASSERT_NE(source_->publisher(), nullptr);
  EXPECT_TRUE(source_->publisher()->pending());
  EXPECT_FALSE(latch_.latched.has_value());
  // An edit meanwhile only commits; the next baseline carries it.
  bool done = false;
  source_->Mirror({InputEdit{"total", Int(9)}}, WriteOrigin{}, [&done] { done = true; });
  EXPECT_TRUE(done);
  EXPECT_EQ(requests_.Frames().size(), 1U);
  source_->SourceReady();
  const auto frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 2U);
  EXPECT_EQ(Member(requests_.FrameMembers(frames[1]), "kind"), Text("baseline"));
  EXPECT_EQ(FrameRows(frames[1]).at("total"), Text("9"));
  requests_.Accept(frames[1]);
  EXPECT_TRUE(source_->publisher()->baseline_accepted());
}

// test_between_run_loss_not_confirmed_by_the_kernel_fences_as_before.
TEST_F(CellValueSourceTest, ALossTheHostDoesNotConfirmKeepsTheFence) {
  Follow();
  requests_.Refuse(requests_.Frames().at(0), "program_bb_scope_stale");
  requests_.Refuse(requests_.Frames().at(1), "program_bb_scope_stale");
  EXPECT_TRUE(latch_.latched.has_value());
  ASSERT_EQ(latch_.messages.size(), 1U);
  EXPECT_EQ(latch_.messages[0], "program_bb_scope_stale");
  EXPECT_EQ(source_->open_losses(), 1U);
}

// test_late_reply_for_a_superseded_between_run_source_releases_the_fence.
TEST_F(CellValueSourceTest, TheAckedBaselineOfANewerSourceSettlesAnUnconfirmedLoss) {
  Follow();
  requests_.Refuse(requests_.Frames().at(0), "program_bb_scope_stale");
  requests_.Refuse(requests_.Frames().at(1), "program_bb_scope_stale");
  ASSERT_TRUE(latch_.latched.has_value());
  context_.cycle_generation = 8U;  // Reset: a new Idle cycle.
  Follow();
  requests_.Accept(requests_.Frames().back());
  EXPECT_FALSE(latch_.latched.has_value());
  EXPECT_EQ(source_->open_losses(), 0U);
}

// test_unacked_successor_does_not_release_the_fence.
TEST_F(CellValueSourceTest, ARefusedSuccessorDoesNotReleaseTheFence) {
  Follow();
  requests_.Refuse(requests_.Frames().at(0), "program_bb_scope_stale");
  requests_.Refuse(requests_.Frames().at(1), "program_bb_scope_stale");
  context_.cycle_generation = 8U;
  Follow();
  requests_.Refuse(requests_.Frames().at(2), "program_bb_scope_stale");
  requests_.Refuse(requests_.Frames().at(3), "program_bb_scope_stale");
  EXPECT_TRUE(latch_.latched.has_value());
  EXPECT_EQ(source_->open_losses(), 2U);
}

// test_fence_waits_for_every_unconfirmed_loss.
TEST_F(CellValueSourceTest, TheFenceWaitsForEveryUnconfirmedLoss) {
  Follow();
  requests_.Refuse(requests_.Frames().at(0), "program_bb_scope_stale");
  context_.cycle_generation = 8U;
  Follow();
  requests_.Refuse(requests_.Frames().at(2), "program_bb_scope_stale");
  // The first loss is confirmed, the second is not.
  requests_.Refuse(requests_.Frames().at(1), "stale_generation", link::ErrorReason::program_bb_source_lost);
  requests_.Refuse(requests_.Frames().at(3), "program_bb_scope_stale");
  EXPECT_TRUE(latch_.latched.has_value());
  EXPECT_EQ(source_->open_losses(), 1U);
}

// A run starts: the between-runs source ends there (the run's own source
// begins; test_source_creation_holds_no_lock_across_host_reads, last line).
TEST_F(CellValueSourceTest, ARunStartRetiresTheSourceAndNoSourceIsInstalledWhileARunIsOpen) {
  Follow();
  requests_.Accept(requests_.Frames().at(0));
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
  rule_keys_ = {"total"};
  Follow();
  requests_.Accept(requests_.Frames().at(0));
  WriteOrigin origin;
  origin.value_source = "runtime_control";
  bool done = false;
  source_->Mirror({InputEdit{"total", Int(9)}}, origin, [&done] { done = true; });
  auto frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 2U);
  EXPECT_EQ(FrameRows(frames[1]), (std::map<std::string, CanonicalValue>{{"total", Text("9")}}));
  EXPECT_FALSE(done);  // the reply waits for the host
  requests_.Accept(frames[1]);
  EXPECT_TRUE(done);
  // A Reset of the key: back to its `initial:`.
  done = false;
  source_->Mirror({InputEdit{"total", std::nullopt}}, origin, [&done] { done = true; });
  frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 3U);
  EXPECT_EQ(FrameRows(frames[2]), (std::map<std::string, CanonicalValue>{{"total", Text("1")}}));
  requests_.Accept(frames[2]);
  EXPECT_TRUE(done);
  // An edit of a key no rule reads sends nothing: answered at once.
  done = false;
  source_->Mirror({InputEdit{"count", Int(3)}}, origin, [&done] { done = true; });
  EXPECT_TRUE(done);
  EXPECT_EQ(requests_.Frames().size(), 3U);
}

TEST_F(CellValueSourceTest, AnIdleEditWithNoSourceIsAnsweredAtOnce) {
  bool done = false;
  source_->Mirror({InputEdit{"total", Int(9)}}, WriteOrigin{}, [&done] { done = true; });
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
  binding_targets_ = {Obj({{"capability_bindings", Arr({})},
                           {"collision_body_references", Arr({})},
                           {"frame_associations", Arr({})},
                           {"frame_references", Arr({})},
                           {"resource_role_bindings", Arr({})},
                           {"robot_tcps", Arr({})},
                           {"signal_references", Arr({})},
                           {"target", RobotTarget()}})};
  const CanonicalValue entry =
      Obj({{"target", RobotTarget()}, {"frame", Obj({{"component_id", Text("robot")}, {"frame_id", Text("tcp")}})}});
  const HeldEvent seeded = ActiveTcpFact("robot", entry);
  facts_[ActiveTcpFactKey("robot")].Keep(seeded.message(), &ActiveTcpOf(seeded));
  condition_ = false;  // W0: no Program key, no rule key
  Follow();
  EXPECT_TRUE(requests_.Frames().empty());
  EXPECT_EQ(source_->publisher(), nullptr);
  ASSERT_NE(source_->store(), nullptr);
  EXPECT_EQ(std::get<CanonicalValue>(source_->store()->Read(key)), entry);
  source_->OnActiveTcp("robot", ActiveTcpOf(ActiveTcpFact("robot", CanonicalValue())));
  EXPECT_EQ(std::get<ReadFailure>(source_->store()->Read(key)).problem, ReadProblem::kNoValue);
  source_->OnActiveTcp("robot", ActiveTcpOf(seeded));
  EXPECT_EQ(std::get<CanonicalValue>(source_->store()->Read(key)), entry);
}

// OD-510 (9): a node condition reading `interrupt_state.<rule>` does not
// put the rule state into the between-runs union: the host reads its own
// rule state; the condition's Program key is still published.
TEST_F(CellValueSourceTest, TheRuleStateANodeConditionReadsIsNeverPublished_OD510_9) {
  applied_.program = Program({Key("door", "bool", KeyAccess::kReadWrite, CanonicalValue(false)),
                              Key("interrupt_state.curtain", "string", KeyAccess::kRead)});
  rule_state_condition_ = true;
  rule_ids_ = {"curtain"};
  rule_states_ = {{"curtain", link::RuleState::clear}};
  Follow();
  const auto frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 1U);
  EXPECT_EQ(FrameRows(frames[0]), (std::map<std::string, CanonicalValue>{{"door", CanonicalValue(false)}}));
  requests_.Answer(frames[0], Accepted(requests_.FrameMembers(frames[0])));
  Pump();
  // A rule-state change sends nothing; the store still follows it.
  source_->OnRuleState("curtain", link::RuleState::tripped);
  Pump();
  EXPECT_EQ(requests_.Frames().size(), 1U);
  EXPECT_EQ(std::get<CanonicalValue>(source_->store()->Read(InterruptStateKey("curtain"))), Text("tripped"));
}

// The between-runs store follows F6 (`interrupt_state.<rule>`), for the
// Program keys computed from it.
TEST_F(CellValueSourceTest, TheRuleStatesSeedAndFollowTheStore) {
  applied_.program = Program({Key("door", "bool", KeyAccess::kReadWrite, CanonicalValue(false)),
                              Key("interrupt_state.curtain", "string", KeyAccess::kRead)});
  rule_ids_ = {"curtain"};
  rule_states_ = {{"curtain", link::RuleState::clear}};
  Follow();
  ASSERT_NE(source_->store(), nullptr);
  const std::string key = InterruptStateKey("curtain");
  EXPECT_EQ(std::get<CanonicalValue>(source_->store()->Read(key)), Text("clear"));
  source_->OnRuleState("curtain", link::RuleState::tripped);
  EXPECT_EQ(std::get<CanonicalValue>(source_->store()->Read(key)), Text("tripped"));
  source_->OnRuleState("curtain", std::nullopt);
  EXPECT_EQ(std::get<ReadFailure>(source_->store()->Read(key)).problem, ReadProblem::kNoValue);
}

/// A Program whose `write` sets `door` from `count` (its timing default or
/// `timing`) and runs no interrupt move.
[[nodiscard]] CanonicalValue CopyDocument(const std::optional<std::string> &timing) {
  Object write{{"node_id", Text("logic.set_value")},
               {"instance_id", Text("write")},
               {"parameters", Obj({{"key", Text("door")}})},
               {"children", Arr({})},
               {"value_sources", Obj({{"value", Obj({{"kind", Text("blackboard_key")}, {"reference", Text("count")}})}})}};
  if (timing)
    write.emplace_back("timing", Text(*timing));
  Object document = ProgramDocument(false).as_object();
  for (auto &[name, value] : document)
    if (name == "tree")
      value = Obj({{"node_id", Text("sequence")}, {"instance_id", Text("root")}, {"parameters", Obj({})},
                   {"children", Arr({Obj(std::move(write))})}});
  return Obj(std::move(document));
}

/// The keys a run of `document` with the Deployment's `rule_keys` publishes,
/// compiled fresh (a restored Program) and prepared (the Applied capture
/// with the rule keys at the start), as RunStarter::Describe makes them.
[[nodiscard]] std::pair<std::set<std::string, std::less<>>, std::set<std::string, std::less<>>> RunKeys(
    const CanonicalValue &document, const std::vector<std::string> &rule_keys, const ProgramValues &values) {
  namespace jv = link::json_view;
  flatbuffers::FlatBufferBuilder builder;
  builder.Finish(jv::FromJson(builder, jv::TableIndex("ProgramDocument"), document));
  const auto &program = *flatbuffers::GetRoot<link::ProgramDocument>(builder.GetBufferPointer());
  auto fresh = CompileCapturedProgram(program, CatalogParameterRules::Build(), rule_keys);
  auto prepared = CompileCapturedProgram(program, CatalogParameterRules::Build());
  EXPECT_TRUE(std::holds_alternative<CapturedProgram>(fresh));
  EXPECT_TRUE(std::holds_alternative<CapturedProgram>(prepared));
  if (!std::holds_alternative<CapturedProgram>(fresh) || !std::holds_alternative<CapturedProgram>(prepared))
    return {};
  const auto started = WithDeploymentRuleKeys(
      std::make_shared<const CapturedProgram>(std::get<CapturedProgram>(std::move(prepared))), rule_keys);
  return {PublishedKeys(std::get<CapturedProgram>(fresh), rule_keys, values),
          PublishedKeys(*started, rule_keys, values)};
}

// O2 (OD-650 (4a) round 2): the between-runs source publishes the keys a
// run of the same Applied Program and Deployment publishes, fresh or
// prepared (one derivation, PublishedKeys): the host's Run/Reset handoff
// takes only the same keys (io_signal_subsystem.cpp). A default write a
// Deployment rule reads runs blocking and guards nothing.
TEST_F(CellValueSourceTest, TheBetweenRunsKeysAreARunsFreshOrPrepared_DefaultTiming) {
  document_ = CopyDocument(std::nullopt);
  rule_keys_ = {"door"};
  Follow();
  const auto frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 1U);
  std::set<std::string, std::less<>> between;
  for (const auto &[name, value] : FrameRows(frames[0]))
    between.insert(name);
  EXPECT_EQ(between, (std::set<std::string, std::less<>>{"door"}));
  const auto [fresh, prepared] = RunKeys(*document_, {"door"}, *applied_.program);
  EXPECT_EQ(between, fresh);
  EXPECT_EQ(between, prepared);
}

// The same with an explicit `in_flow` write: it keeps its timing and its
// guard (`count`), and its write is published.
TEST_F(CellValueSourceTest, TheBetweenRunsKeysAreARunsFreshOrPrepared_ExplicitTiming) {
  document_ = CopyDocument("in_flow");
  rule_keys_ = {"door"};
  Follow();
  const auto frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 1U);
  std::set<std::string, std::less<>> between;
  for (const auto &[name, value] : FrameRows(frames[0]))
    between.insert(name);
  EXPECT_EQ(between, (std::set<std::string, std::less<>>{"count", "door"}));
  const auto [fresh, prepared] = RunKeys(*document_, {"door"}, *applied_.program);
  EXPECT_EQ(between, fresh);
  EXPECT_EQ(between, prepared);
}

// OD-650 round 4: the source's keys are its publication's complete rule
// catalog (F8). The `cell` fact and the `targets` reply travel apart: a
// catalog of an earlier publication (or none) is waited for, the follow in
// progress; the catalog of the source's publication installs it.
TEST_F(CellValueSourceTest, AnEarlierCatalogIsWaitedForAndItsPublicationsCatalogInstallsTheSource) {
  catalog_publication_ = generation_ - 1;
  rule_keys_ = {"stale"};
  Follow();
  EXPECT_TRUE(requests_.Frames().empty());
  EXPECT_EQ(source_->store(), nullptr);
  const std::size_t reads = requests_.sent.size();
  source_->Follow();  // asked meanwhile: runs after this one
  EXPECT_EQ(requests_.sent.size(), reads);
  source_->OnCatalog(CellOf(Catalog(generation_, {"total"})));
  ASSERT_NE(source_->store(), nullptr);
  const auto frames = requests_.Frames();
  ASSERT_EQ(frames.size(), 1U);
  EXPECT_EQ(FrameRows(frames[0]).count("total"), 1U);
  EXPECT_EQ(FrameRows(frames[0]).count("stale"), 0U);
  EXPECT_EQ(requests_.sent.back().request.command, "applied_selection");  // the follow asked meanwhile
}

TEST_F(CellValueSourceTest, NoCatalogYetIsWaitedFor) {
  catalog_known_ = false;
  Follow();
  EXPECT_EQ(source_->store(), nullptr);
  source_->OnCatalog(CellOf(Catalog(generation_, {"total"})));
  ASSERT_NE(source_->store(), nullptr);
  ASSERT_EQ(requests_.Frames().size(), 1U);
}

// A catalog of a later publication (a later Apply, whose notice follows
// again) drops the waiting follow; so does a run's start (Retire); a lost
// host link ends it, and a wait entered after the loss ends at its entry
// (OD-650 round 5). The wait is logged once, at its entry (round 5), not
// at each older F8.
TEST_F(CellValueSourceTest, AWaitForTheCatalogEndsOnALaterPublicationARunOrTheLostLink) {
  catalog_publication_ = generation_ - 1;
  const std::size_t lines = source_log_.lines.size();
  Follow();
  EXPECT_EQ(source_log_.lines.size(), lines + 1U);
  source_->OnCatalog(CellOf(Catalog(generation_ - 1, {"total"})));  // still older: no line
  EXPECT_EQ(source_log_.lines.size(), lines + 1U);
  source_->OnCatalog(CellOf(Catalog(generation_ + 1, {"total"})));
  EXPECT_EQ(source_->store(), nullptr);
  std::size_t reads = requests_.sent.size();
  Follow();  // not following any more: a new follow starts, and waits
  EXPECT_GT(requests_.sent.size(), reads);
  source_->Retire();
  source_->OnCatalog(CellOf(Catalog(generation_, {"total"})));
  EXPECT_EQ(source_->store(), nullptr);
  Follow();
  source_->CatalogLost();
  source_->OnCatalog(CellOf(Catalog(generation_, {"total"})));
  EXPECT_EQ(source_->store(), nullptr);
  reads = requests_.sent.size();
  Follow();  // after the loss: its reads, then no wait
  EXPECT_GT(requests_.sent.size(), reads);
  source_->OnCatalog(CellOf(Catalog(generation_, {"total"})));
  EXPECT_EQ(source_->store(), nullptr);
}

// OD-650 round 5: the catalog of the source's publication installed for
// another Program binding (the targets reply matched bundle and graph): not
// this selection's, the follow is superseded, never installed.
TEST_F(CellValueSourceTest, ACatalogOfAnotherBindingIsNeverInstalled) {
  catalog_binding_ = "sha256:" + std::string(64U, 'e');
  rule_keys_ = {"total"};
  Follow();
  EXPECT_EQ(source_->store(), nullptr);
  EXPECT_TRUE(requests_.Frames().empty());
  catalog_binding_.reset();
  Follow();
  EXPECT_NE(source_->store(), nullptr);
}

}  // namespace
}  // namespace manyforge::program_engine::test
