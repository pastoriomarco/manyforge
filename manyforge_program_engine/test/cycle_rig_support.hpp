#pragma once

// The cycle-owner rig (S2.4; the one copy, shared by test_cycle_owner.cpp
// and the S2.8 reference ports): the cycle owner with a fake Manager and
// host, a memory journal and a one-leaf run. No sleep. Options (S2.8): the
// leaf's recovery policy (a failure pause), the Mock lane, a History sink
// (`WithHistory`), two leaves at once (`Starter::parallel_leaves`,
// `FailOperations`), a Reset's scene reload and releases.

#include "engine_test_support.hpp"

#include "manyforge_content_identity/canonical_value.hpp"
#include "manyforge_program_engine/captured_program.hpp"
#include "manyforge_program_engine/cycle_owner.hpp"
#include "manyforge_program_engine/engine_liveness.hpp"
#include "manyforge_program_engine/engine_surface.hpp"
#include "manyforge_program_engine/history_records.hpp"
#include "manyforge_program_engine/persistent_register.hpp"
#include "manyforge_program_engine/program_values.hpp"
#include "manyforge_program_engine/stored_value_commands.hpp"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

[[nodiscard]] CanonicalValue Text(const std::string &text) { return CanonicalValue(text); }

[[nodiscard]] const CanonicalValue &Member(const Object &object, const std::string &name) {
  for (const auto &[key, value] : object)
    if (key == name)
      return value;
  static const CanonicalValue missing;
  return missing;
}

class Replies final : public CommandReplies {
 public:
  void Accepted(const std::uint64_t reply, Object row) override {
    if (on_accepted)
      on_accepted(reply, row);
    accepted.emplace_back(reply, std::move(row));
  }
  void Refused(const std::uint64_t reply, TypedError refusal) override {
    refused.emplace_back(reply, std::move(refusal));
  }
  void Answered(const std::uint64_t reply, CanonicalValue value) override {
    answered.emplace_back(reply, std::move(value));
  }
  /// OD-467: called as each accepted reply is sent (what was published then).
  std::function<void(std::uint64_t, const Object &)> on_accepted;
  std::vector<std::pair<std::uint64_t, Object>> accepted;
  std::vector<std::pair<std::uint64_t, TypedError>> refused;
  std::vector<std::pair<std::uint64_t, CanonicalValue>> answered;
};

class Frames final : public StatusSink {
 public:
  void Update(Frame frame) override {
    surface.SetFrame(frame);
    read = std::move(frame);
  }
  void Send(Frame frame) override {
    frames.push_back(frame->program_cycle.as_object());
    kernels.push_back(frame->kernel_cycle_status);
  }
  /// The read model's newest frame (OD-467 (f)), and the surface P1's
  /// reads answer from.
  Frame read;
  SurfaceState surface;
  /// The frames sent on P2, in order.
  std::vector<Object> frames;
  /// The Kernel cycle facts sent with each frame.
  std::vector<Object> kernels;
};

/// The flat control state v6 frame the owner would publish now.
[[nodiscard, maybe_unused]] Object FrameOf(const CycleOwner &owner) { return owner.Frame().program_cycle.as_object(); }

/// Review audit (test only): the cycle owner builds its read model `frame_`
/// from what Changed() marked, at the end of a turn after which no run is
/// ready (BuildStatus). This loop client stands between the loop and the
/// owner, forwards every call, and at each such turn end (where the frame
/// is built) checks that the stored frame (the sink's newest, or the
/// owner's frame when the rig began, as PublishInitial would have stored
/// it) equals a freshly built Frame(), in canonical JSON. A difference is a
/// state change that missed its Changed(): a product defect.
class FrameAudit final : public LoopClient {
 public:
  FrameAudit(CycleOwner &owner, const EventLoop &loop, const Frames &frames)
      : owner_(owner), loop_(loop), frames_(frames), initial_(owner.Frame()) {}
  void OnOperatorCommand(OperatorCommand command) override { Owner().OnOperatorCommand(std::move(command)); }
  void OnUnroutedRunFact(const RunId run, const engine_link::Fact &fact) override {
    Owner().OnUnroutedRunFact(run, fact);
  }
  void OnGlobalFact(const engine_link::Fact &fact) override { Owner().OnGlobalFact(fact); }
  void OnTurnEnd() override {
    Owner().OnTurnEnd();
    if (loop_.RunReady())
      return;  // not built at this turn end
    const CycleFrame &stored = frames_.read != nullptr ? *frames_.read : initial_;
    const CycleFrame fresh = owner_.Frame();
    const std::string stored_cycle = content_identity::canonical_json(stored.program_cycle);
    const std::string fresh_cycle = content_identity::canonical_json(fresh.program_cycle);
    EXPECT_EQ(stored_cycle, fresh_cycle) << "the stored program_cycle frame differs from a fresh Frame(): a state "
                                            "change missed its Changed()";
    const std::string stored_kernel = content_identity::canonical_json(CanonicalValue(stored.kernel_cycle_status));
    const std::string fresh_kernel = content_identity::canonical_json(CanonicalValue(fresh.kernel_cycle_status));
    EXPECT_EQ(stored_kernel, fresh_kernel) << "the stored kernel_cycle_status differs from a fresh Frame(): a state "
                                              "change missed its Changed()";
  }
  [[nodiscard]] std::optional<Nanoseconds> Deadline() const override {
    return static_cast<const LoopClient &>(owner_).Deadline();
  }

 private:
  LoopClient &Owner() { return owner_; }
  CycleOwner &owner_;
  const EventLoop &loop_;
  const Frames &frames_;
  const CycleFrame initial_;
};

class MemoryJournal final : public JournalFile {
 public:
  bool Apply(const JournalCommit &commit) override {
    const std::lock_guard lock(mutex);
    commits.push_back(commit);
    return !fail;
  }
  bool MarkRecordsLost() override {
    const std::lock_guard lock(mutex);
    ++marks;
    return true;
  }
  std::mutex mutex;
  std::vector<JournalCommit> commits;
  int marks{0};
  bool fail{false};
};

class Starter final : public RunStarter {
 public:
  explicit Starter(Engine &engine) : engine_(engine) {}
  std::variant<Described, TypedError> Describe(RunId, const Object &, const Object &applied, const Object &) override {
    described_applied = applied;
    Described described;
    described.owner.node_ids = {"a"};
    OwnedLeaf leaf;
    leaf.node_id = "test.wait";
    leaf.recovery_policy = policy;
    leaf.counted_in_history = counted;
    described.owner.leaves = {{"a", leaf}};
    if (two_leaves || parallel_leaves) {  // S2.8: a second hold (`b`)
      described.owner.node_ids = {"a", "b"};
      described.owner.leaves.emplace("b", leaf);
      if (absorb_a) {
        described.owner.node_ids.push_back("c");
        described.owner.leaves.emplace("c", leaf);
      }
    }
    // Each leaf's own motion groups, its failure pause stopping just them
    // (`own_groups`, as captured_program.cpp FillOwnerSetup sets it).
    for (const auto &[node, own] : groups)
      if (const auto leaf = described.owner.leaves.find(node); leaf != described.owner.leaves.end()) {
        leaf->second.groups = own;
        leaf->second.intervention_stop_scope = own;
        for (const auto &group : own)
          described.owner.groups[group].push_back(node);
      }
    // Motion leaves (a motion Program's capture): each leaf's catalog
    // owner, its robot target and the Binding's target rows (the groups'
    // runtime-scale selectors).
    if (!owner_api.empty() || !motion_targets.empty()) {
      auto program = std::make_shared<CapturedProgram>();
      for (const auto &node : described.owner.node_ids) {  // sorted: `a`, `b`, `c`
        auto &leaf = described.owner.leaves.at(node);
        leaf.owner_api = owner_api;
        CapturedNode captured;
        captured.instance_id = node;
        captured.node_id = leaf.node_id;
        captured.owner_api = owner_api;
        captured.leaf = true;
        captured.recovery_policy = leaf.recovery_policy;
        captured.groups = leaf.groups;
        captured.own_groups_only = !leaf.groups.empty() && leaf.intervention_stop_scope == leaf.groups;
        if (const auto target = motion_targets.find(node); target != motion_targets.end()) {
          leaf.motion = captured.motion = true;
          captured.robot_component_id = target->second.first;
          captured.robot_command_target_id = target->second.second;
        }
        program->nodes.push_back(std::move(captured));
      }
      program->groups = described.owner.groups;
      described.owner.program = std::move(program);
      described.owner.target_bindings = target_bindings;
    }
    described.owner.mock_lane = mock_lane;
    described.owner.capture = capture;
    described.owner.utc = utc;
    return described;
  }
  std::variant<RunSetup, TypedError> Build(RunId, RunOwner &, RunnerKeyMinter &) override {
    if (build_refusal.has_value())
      return *build_refusal;
    RunSetup setup;
    setup.root = parallel_leaves ? Parallel("root", "all",
                                            {absorb_a ? Fallback("fa", {Leaf("a"), Leaf("c")}) : Leaf("a"), Leaf("b")})
                 : two_leaves    ? Fallback("root", {Leaf("a"), Leaf("b")})
                                 : Leaf("a");
    setup.leaves = &engine_.leaves;
    return setup;
  }
  /// The run's UTC clock (none: the waits' reads are not shown).
  std::function<std::int64_t()> utc;
  /// S2.7: the `applied` Describe was given (with `rule_catalog`).
  Object described_applied;
  /// S2.7: a refusal at Build (after the claim and the capture).
  std::optional<TypedError> build_refusal;
  std::optional<TypedError> ResetStoredValues(RunId, const Object &) override {
    ++stored_value_resets;
    return reset_refusal;
  }
  std::optional<TypedError> ReconcileStoredValues(const Object &) override {
    ++reconciled;
    return std::nullopt;
  }
  void Release(RunId) override { ++released; }
  std::variant<CanonicalValue, TypedError> NodeAvailability(const Object &applied, const Object &,
                                                            const std::optional<Object> &targets) override {
    availability_applied = applied;
    availability_targets = targets;
    return CanonicalValue(Object{{"nodes", CanonicalValue(Object{})}});
  }
  Object availability_applied;
  std::optional<Object> availability_targets;
  /// RP-11: each preview the cycle owner asked for, with its held flag;
  /// the reply names the rig's deployment and carries an operation.
  struct PreviewCall {
    RunId run{};
    std::uint64_t run_revision{};
    bool held{false};
    NodePreviewRequest request;
  };
  std::variant<Object, TypedError> PreviewNodeCorrection(const RunId run, const std::uint64_t run_revision,
                                                         const bool held, const NodePreviewRequest &request) override {
    preview_calls.push_back(PreviewCall{run, run_revision, held, request});
    if (!held)
      return TypedError{"program_node_preview_attempt_stale", "no exact held attempt", {}, {}};
    return Object{{"schema_version", Text("manyforge.program_node_correction_preview_intent.v3")},
                  {"program_run_id", IntegerValue(static_cast<std::int64_t>(run))},
                  {"retained_bundle_id", Text("bundle")},
                  {"graph_revision", Text("graph")},
                  {"node_instance_id", Text(request.node_instance_id)},
                  {"target", CanonicalValue(Object{{"component_id", Text("arm")}})},
                  {"unavailable_reason", CanonicalValue()},
                  {"operation", CanonicalValue(Object{{"participants", CanonicalValue(CanonicalValue::Array{})}})}};
  }
  std::vector<PreviewCall> preview_calls;
  /// S2.8: the leaf's recovery policy and the run's lane.
  RecoveryPolicy policy{RecoveryPolicy::kFail};
  /// OD-455: the leaves are an instant kind's (History counts them).
  bool counted{false};
  bool mock_lane{false};
  /// The run's capture (e.g. `node_policies` for a Retry's policy).
  Object capture;
  /// S2.8: the stored-value register's refusal of a Reset to initial values
  /// (none: the values are reset).
  std::optional<TypedError> reset_refusal;
  /// Two leaves `a` and `b` under a Fallback: when `a` fails (Continue),
  /// `b` runs; two failure holds one after the other.
  bool two_leaves{false};
  /// S2.8: `a` and `b` under a Parallel `all`: both can fail at the same
  /// time (two holds at once, CycleRig::FailOperations).
  bool parallel_leaves{false};
  /// With `parallel_leaves`: `a` under a Fallback whose next leaf `c`
  /// succeeds at once, so Continue of `a` leaves the sibling `b` held.
  bool absorb_a{false};
  /// Leaf -> its own named motion groups, with the `own_groups` Stop scope
  /// (none: no named group, the pause stops `all`).
  std::map<std::string, std::vector<std::string>, std::less<>> groups;
  /// Leaf -> its motion target (component, command target): a motion leaf
  /// of a captured Program (none: no captured Program, as before).
  std::map<std::string, std::pair<std::string, std::string>, std::less<>> motion_targets;
  /// Every leaf's catalog `execution.owner_api` (empty: none).
  std::string owner_api;
  /// With `motion_targets`: the Applied Binding's `target_bindings`.
  CanonicalValue::Array target_bindings;
  int reconciled{0};
  int stored_value_resets{0};
  int released{0};

 private:
  Engine &engine_;
};

class NoScene final : public SceneTargetSource {
 public:
  std::variant<SceneTarget, TypedError> FromApplied(const Object &) override {
    SceneTarget target;
    target.capture = SceneCapture{"sha256:applied", CanonicalValue("p1"), "binding", "bundle", "graph"};
    return target;
  }
};

struct CycleRig {
  CycleRig() : requests(engine.loop), starter(engine), journal(file, engine.log),
               owner(engine.clock, engine.loop, requests, starter, replies, frames, journal, scenes),
               audit(owner, engine.loop, frames) {
    // Every turn of every rig user ends with the frame audit (FrameAudit).
    engine.loop.SetClient(audit);
    engine.loop.AttachLink(LinkId::kManager, manager);
    engine.leaves.scripts["a"] = Waits(LeafScript::Kind::kWaitCommand);
    Cell(true);
  }
  /// F19 (OD-415 NM-6), as the host pushes it.
  void Capability(const bool available) {
    engine.PostFact(std::string(el::kFactResetPositionCapability), {},
                    {{"available", CanonicalValue(available)},
                     {"expected_deployment_identity",
                      CanonicalValue(Object{{"application_start_id", Text("0123456789abcdef")},
                                            {"active_publication_generation", IntegerValue(3)},
                                            {"retained_bundle_id", Text("bundle")},
                                            {"graph_revision", Text("graph")}})},
                     {"reason", available ? CanonicalValue() : Text("program_reset_position_disk_full")}});
    engine.Settle();
  }
  /// F8 with the authoring admission open or closed.
  void Cell(const bool authoring_allowed) {
    engine.PostFact(std::string(el::kFactCell), {},
                    {{"admission_generation", IntegerValue(41)},
                     {"authoring_allowed", CanonicalValue(authoring_allowed)}});
    engine.Settle();
  }
  ~CycleRig() { journal.Close(); }

  /// S2.8: History on P4 into `records` (runtime.py `_NodeAttemptHistory`,
  /// `_record_run_started`, `_record_reset`).
  class HistorySink final : public RecordSubmitter {
   public:
    void SubmitAttempt(CanonicalValue attempt) noexcept override { attempts.push_back(std::move(attempt)); }
    void SubmitRunEvent(CanonicalValue event) noexcept override { events.push_back(std::move(event)); }
    void SubmitRecord(CanonicalValue record) noexcept override {
      const CanonicalValue *schema = record.find_object_member("schema_version");
      if (schema != nullptr && *schema == CanonicalValue("manyforge.program_reset_outcome.v1"))
        resets.push_back(record);
      records.push_back(std::move(record));
    }
    std::vector<CanonicalValue> attempts;
    std::vector<CanonicalValue> events;
    /// Every standalone record (OD-455: also node counts and flight recorders).
    std::vector<CanonicalValue> records;
    /// The Reset outcomes among them.
    std::vector<CanonicalValue> resets;
  };
  void WithHistory() {
    history = std::make_unique<HistoryRecorder>(
        records, engine.clock, [] { return std::int64_t{1'700'000'000'000'000'000}; }, engine.log, "0123456789abcdef");
    owner.SetHistory(history.get());
  }

  /// Posts an operator command verbatim without filling absent fence fields.
  void PostRaw(const std::uint64_t reply, const std::string &kind, Object members = {},
               std::optional<std::string> key = std::nullopt) {
    OperatorCommand command;
    command.reply_id = reply;
    command.kind = kind;
    command.request_key = std::move(key);
    command.members = std::move(members);
    engine.inbox.PostOperatorCommand(std::move(command));
    engine.Settle();
  }
  void Post(const std::uint64_t reply, const std::string &kind, Object members = {},
            std::optional<std::string> key = std::nullopt) {
    // Legacy unit tests post `reset_cycle` without repeating the cycle's
    // fence fields; fill only absent fields from the current cycle frame so
    // explicit values (including stale ones) are preserved untouched.
    if (kind == "reset_cycle") {
      const auto has = [&](const std::string_view name) {
        return std::any_of(members.begin(), members.end(),
                           [name](const auto &m) { return m.first == name; });
      };
      const Object kernel = owner.Frame().kernel_cycle_status;
      if (!has("expected_cycle_generation"))
        members.emplace_back("expected_cycle_generation",
                             IntegerValue(static_cast<std::int64_t>(owner.cycle_generation())));
      const CanonicalValue &run_id = Member(kernel, "program_run_id");
      if (!has("program_run_id") && !run_id.is_null())
        members.emplace_back("program_run_id", run_id);
      const CanonicalValue &cg = Member(kernel, "cycle_claim_generation");
      if (!has("expected_claim_generation") && !cg.is_null())
        members.emplace_back("expected_claim_generation", cg);
      if (owner.state() == CycleState::kTerminalAwaitingReset) {
        const CanonicalValue &tref = Member(kernel, "terminal_or_settlement_reference");
        if (!tref.is_null()) {
          if (!has("terminal_reference"))
            members.emplace_back("terminal_reference", tref);
          if (!has("settlement_evidence_digest"))
            members.emplace_back("settlement_evidence_digest", tref);
        }
      }
    }
    PostRaw(reply, kind, std::move(members), std::move(key));
  }
  /// The last Manager request, or an empty one (and a test failure) when
  /// the engine sent none, so a test never reads past the end.
  [[nodiscard]] const el::Request &LastManager() const {
    static const el::Request kNone{};
    if (manager.sent.empty()) {
      ADD_FAILURE() << "no Manager request was sent";
      return kNone;
    }
    return manager.sent.back();
  }
  [[nodiscard]] const el::Request *Last(const std::string &command) const {
    const el::Request *found = nullptr;
    for (const auto &request : engine.host.sent)
      if (request.command == command)
        found = &request;
    return found;
  }
  /// The run start's request members (runtime.py ProgramRunStartRequest).
  [[nodiscard]] static Object StartMembers() {
    return {{"request_key", Text("k-start")}, {"expected_applied_record_digest", Text("sha256:applied")},
            {"scenario_id", Text("s")}, {"source_document_digest", Text("sha256:doc")},
            {"draft_program_revision", Text("p1")}};
  }
  [[nodiscard]] static Object Applied() {
    return {{"read", Text("applied_selection")},
            {"value", CanonicalValue(Object{{"source", CanonicalValue(Object{{"record_digest", Text("sha256:applied")},
                                                                              {"source_generation", IntegerValue(7)}})},
                                            {"graph_revision", Text("graph")},
                                            {"scenario_id", Text("s")},
                                            {"source_document_digest", Text("sha256:doc")},
                                            {"program_revision", Text("p1")},
                                            {"program_binding_id", Text("binding")},
                                            {"retained_bundle_id", Text("bundle")}})}};
  }
  /// The selection, then the two artifacts it names (S1.10b read kinds),
  /// then the run start's Manager graph.
  void AnswerSelection() {
    AnswerAppliedArtifacts();
    EXPECT_EQ(LastManager().command, "manager_graph");
    AnswerManager({{"read", Text("manager_graph")}, {"value", CanonicalValue(Object{})}});
  }
  /// AppliedReads' sequence: the selection, its two artifacts, the model map.
  void AnswerAppliedArtifacts() {
    AnswerManager(Applied());
    EXPECT_EQ(LastManager().command, "applied_program");
    EXPECT_EQ(Member(LastManager().members, "program_revision"), Text("p1"));
    AnswerManager({{"read", Text("applied_program")}, {"value", CanonicalValue(Object{{"program", Text("artifact")}})}});
    EXPECT_EQ(LastManager().command, "applied_binding");
    EXPECT_EQ(Member(LastManager().members, "program_binding_id"), Text("binding"));
    AnswerManager({{"read", Text("applied_binding")},
                   {"value", CanonicalValue(Object{{"program_binding", Text("artifact")}})}});
    EXPECT_EQ(LastManager().command, "retained_model_map");
    EXPECT_EQ(Member(LastManager().members, "retained_bundle_id"), Text("bundle"));
    AnswerManager({{"read", Text("retained_model_map")},
                   {"value", CanonicalValue(Object{{"retained_bundle_id", Text("bundle")}})}});
  }
  /// S2.2: the between-runs source's reads (AppliedReads with the node
  /// environment: the selection, its two artifacts, the model map, the
  /// environment), then the host's `targets` naming the publication.
  void AnswerBetweenRunsReads(const CanonicalValue &program, const CanonicalValue &catalog,
                              const std::int64_t publication_generation = 5) {
    AnswerManager(Applied());
    EXPECT_EQ(LastManager().command, "applied_program");
    AnswerManager({{"read", Text("applied_program")}, {"value", CanonicalValue(Object{{"program", program}})}});
    AnswerManager({{"read", Text("applied_binding")},
                   {"value", CanonicalValue(Object{{"program_binding", CanonicalValue(Object{})}})}});
    AnswerManager({{"read", Text("retained_model_map")}, {"value", CanonicalValue(Object{})}});
    EXPECT_EQ(LastManager().command, "node_environment");
    AnswerManager({{"read", Text("node_environment")}, {"value", CanonicalValue(Object{{"catalog", catalog}})}});
    AnswerHost("targets", {{"identity", CanonicalValue(Object{{"active_publication_generation",
                                                              IntegerValue(publication_generation)},
                                                             {"retained_bundle_id", Text("bundle")},
                                                             {"graph_revision", Text("graph")}})},
                           {"targets", CanonicalValue(Object{})}});
  }
  // An answer to a request the engine did not send fails the test instead
  // of reading past the end.
  void AnswerManager(Object value) {
    if (manager.sent.empty()) {
      ADD_FAILURE() << "no Manager request to answer";
      return;
    }
    el::Result result;
    result.seq = ++engine.seq;
    result.request_id = manager.sent.back().request_id;
    result.outcome = std::move(value);
    engine.inbox.PostFrame(LinkId::kManager, result);
    engine.Settle();
  }
  void AnswerHost(const std::string &command, Object value) {
    const auto *sent = Last(command);
    if (sent == nullptr) {
      ADD_FAILURE() << "no host request `" << command << "` to answer";
      return;
    }
    el::Result result;
    result.seq = ++engine.seq;
    result.request_id = sent->request_id;
    result.outcome = std::move(value);
    engine.inbox.PostFrame(LinkId::kExecutionHost, result);
    engine.Settle();
  }
  [[nodiscard]] static Object Targets(const bool tcp) {
    // The host's identity serves the Applied bundle and graph (the recovery
    // fences, runtime.py `_run_recovery_fences`).
    return {{"identity", CanonicalValue(Object{{"active_publication_generation", IntegerValue(5)},
                                               {"retained_bundle_id", Text("bundle")},
                                               {"graph_revision", Text("graph")}})},
            {"targets",
             CanonicalValue(Object{{"components",
                                    CanonicalValue(CanonicalValue::Array{CanonicalValue(Object{
                                        {"controllable_component_id", Text("arm")},
                                        {"targets", CanonicalValue(CanonicalValue::Array{CanonicalValue(Object{
                                                        {"presentation", Text("motion")},
                                                        {"command", CanonicalValue(Object{
                                                                        {"tcp_frame", tcp ? Text("tool0")
                                                                                          : CanonicalValue()}})}})})}})})}})}};
  }
  /// R13 up to the claim: applied selection, node environment, readiness, TCP.
  void StartToClaim() {
    Post(1U, "start_run", StartMembers(), "k-start");
    AnswerSelection();
    AnswerManager({{"read", Text("node_environment")}, {"value", CanonicalValue(Object{})}});
    AnswerManager({{"read", Text("run_readiness")},
                   {"value", CanonicalValue(Object{{"can_execute", CanonicalValue(true)}})}});
    AnswerHost("targets", Targets(true));
  }
  /// The run start's claim receipt: it names the intent sent (the host's
  /// receipt always does; cell_admission.py `acquire`).
  [[nodiscard]] Object StartClaim() const {
    return {{"claim", CanonicalValue(Object{{"claim_generation", IntegerValue(5)},
                                            {"acquired_admission_generation", IntegerValue(41)},
                                            {"intent", IntentSent()}})}};
  }
  /// The run start's claim intent, as the engine sent it.
  [[nodiscard]] CanonicalValue IntentSent() const {
    const auto *acquire = Last("cell_admission_acquire");
    if (acquire == nullptr) {
      ADD_FAILURE() << "no cell_admission_acquire was sent";
      return CanonicalValue();
    }
    return Member(acquire->members, "request");
  }
  void Start() {
    StartToClaim();
    AnswerHost("cell_admission_acquire", StartClaim());
    AnswerManager(Applied());
    AnswerHost("open_run", {});
  }
  void ProgramEnd() {
    engine.PostFact(std::string(el::kFactRunScope), {{"program_run_id", IntegerValue(1)}},
                    {{"scope", CanonicalValue(Object{{"hold_revision", IntegerValue(2)}})},
                     {"program_run_hold", CanonicalValue(Object{{"frozen", Text("program_end")}})}});
    engine.Settle();
  }

  // --- S2.8: failed operations, a Reset's scene reload and its releases. ---

  /// The requests sent to the host with this command, in order.
  [[nodiscard]] std::vector<const el::Request *> Sent(const std::string &command) const {
    std::vector<const el::Request *> found;
    for (const auto &request : engine.host.sent)
      if (request.command == command)
        found.push_back(&request);
    return found;
  }
  /// The host pushes each failed operation's F4 facts (an operation-failure
  /// row: a local failure with no effect, `failed_validation`), then
  /// refuses each request with `code`, all in one turn: the run takes them
  /// together (two holds at the same time with Starter::parallel_leaves).
  void FailOperations(const std::vector<std::uint64_t> &requests_to_fail, const std::string &code = "planning_failed") {
    for (const std::uint64_t request : requests_to_fail) {
      Object participant{{"state", Text("failed")},
                         {"resources", CanonicalValue(CanonicalValue::Array{Text("robot.arm")})},
                         {"terminal_fact", CanonicalValue(Object{{"kind", Text("local_failure")},
                                                                 {"effect", Text("no_effect")}})}};
      engine.PostFact(std::string(el::kFactOperationAssessment),
                      {{"request_id", IntegerValue(static_cast<std::int64_t>(request))}},
                      {{"operation", CanonicalValue(Object{
                                         {"state", Text("failed")},
                                         {"operation_id", IntegerValue(static_cast<std::int64_t>(request))},
                                         {"operation_revision", IntegerValue(1)},
                                         {"participants", CanonicalValue(CanonicalValue::Array{
                                                              CanonicalValue(std::move(participant))})}})},
                       {"operation_id", IntegerValue(static_cast<std::int64_t>(request))},
                       // Closable and known non-moving: Continue and Retry
                       // are offered (the runner's owner offered them).
                       {"recovery_assessment", CanonicalValue(Object{{"recovery_class", Text("failed_validation")},
                                                                     {"status", Text("action_required")},
                                                                     {"eligible_close", CanonicalValue(true)},
                                                                     {"acknowledged_non_moving", CanonicalValue(true)},
                                                                     {"assessment_revision", IntegerValue(1)}})},
                       {"recovery_participants", CanonicalValue(CanonicalValue::Array{})}});
    }
    for (const std::uint64_t request : requests_to_fail) {
      el::Result result;
      result.seq = ++engine.seq;
      result.request_id = request;
      result.outcome = el::LinkError{code, "original failure", {}, "kernel"};
      engine.inbox.PostFrame(LinkId::kExecutionHost, result);
    }
    engine.Settle();
  }
  /// The Manager's logical scene view of the rig's empty Applied scene.
  [[nodiscard]] static Object EmptySceneView(const std::uint64_t revision = 1U) {
    return {{"projection_revision",
             CanonicalValue(Object{{"retained_bundle_id", Text("bundle")},
                                   {"graph_revision", Text("graph")},
                                   {"scene_revision", CanonicalValue(Object{{"scene_id", Text("scene-1")},
                                                                            {"revision_id", CanonicalValue(static_cast<double>(revision))}})}})},
            {"logical_scene", CanonicalValue(Object{{"cell_id", Text("cell")},
                                                    {"objects", CanonicalValue(CanonicalValue::Array{})},
                                                    {"carried_object_attachments",
                                                     CanonicalValue(CanonicalValue::Array{})}})}};
  }
  /// A scene preparation's artifact reads after the Applied selection (the
  /// selection names them by identity, S1.10b; scene_preparation.cpp): the
  /// Program, then the Program Binding.
  void AnswerSceneArtifacts() {
    EXPECT_EQ(LastManager().command, "applied_program");
    AnswerManager({{"read", Text("applied_program")},
                   {"value", CanonicalValue(Object{{"program", CanonicalValue(Object{})}})}});
    EXPECT_EQ(LastManager().command, "applied_binding");
    AnswerManager({{"read", Text("applied_binding")},
                   {"value", CanonicalValue(Object{{"program_binding", CanonicalValue(Object{})}})}});
  }
  /// A Reset's reload of the Applied scene (the rig's target has no
  /// objects, so nothing is committed): the selection, the scene view, its
  /// verification, the selection unchanged (its artifacts read after the
  /// selection); then the host's Active TCP reset
  /// (`active_tcp_ok` false refuses it).
  void AnswerSceneReload(const bool active_tcp_ok = true) {
    AnswerManager(Applied());
    AnswerSceneArtifacts();
    AnswerManager(EmptySceneView());
    AnswerManager(EmptySceneView());
    AnswerManager(Member(Applied(), "value").as_object());
    if (active_tcp_ok) {
      AnswerHost("reset_active_tcp", {});
    } else {
      el::Result result;
      result.seq = ++engine.seq;
      result.request_id = Last("reset_active_tcp")->request_id;
      result.outcome = el::LinkError{"active_tcp_registry_unavailable", "refused", {}, "kernel"};
      engine.inbox.PostFrame(LinkId::kExecutionHost, result);
      engine.Settle();
    }
  }
  /// Answers a Reset's releases (the run's close on both links, the rule
  /// reset, and the claims sent once host close_run succeeds), each once.
  void AnswerReleases() {
    for (bool progress = true; progress;) {
      progress = false;
      for (const auto &request : engine.host.sent)
        if ((request.command == "close_run" || request.command == "reset_rule_activation" ||
             request.command == "cell_admission_release") &&
            released_answers.insert(request.request_id).second) {
          engine.Answer(request.request_id);
          progress = true;
        }
      for (const auto &request : manager.sent)
        if (request.command == "close_run" && manager_answers.insert(request.request_id).second) {
          el::Result result;
          result.seq = ++engine.seq;
          result.request_id = request.request_id;
          result.outcome = Object{};
          engine.inbox.PostFrame(LinkId::kManager, result);
          progress = true;
        }
      if (progress)
        engine.Settle();
    }
  }
  std::set<std::uint64_t> released_answers;
  std::set<std::uint64_t> manager_answers;
  /// The Reset outcomes History received (`manyforge.program_reset_outcome.v1`).
  [[nodiscard]] const std::vector<CanonicalValue> &ResetRecords() const { return records.resets; }

  Engine engine;
  LoopOwnerRequests requests;
  Starter starter;
  Replies replies;
  Frames frames;
  MemoryJournal file;
  CycleJournal journal;
  NoScene scenes;
  FakeSender manager;
  HistorySink records;
  std::unique_ptr<HistoryRecorder> history;
  CycleOwner owner;
  FrameAudit audit;
};

}  // namespace
}  // namespace manyforge::program_engine::test
