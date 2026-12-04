// The engine's published bytes on representative runs (lat041-1204): every
// frame sent on P2 and the Kernel cycle facts with it, the read model's last
// frame, every cycle journal commit, every command reply, History and every
// request the engine sent, recorded in order and summarized as one SHA-256
// per run. The expected digests are the outputs of 0.4.1 before the
// frame-build work reductions (run status node statuses, offer reads,
// execution selections, allowed commands, offer refresh): a pure work
// reduction leaves them unchanged. A deliberate change of any of these
// outputs records the new digests here, with the change. FrameAudit checks
// every turn of every run as well.

#include "cycle_rig_support.hpp"
#include "real_producer_fixtures.hpp"

#include "manyforge_content_identity/content_identity.hpp"

#include <algorithm>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

namespace ci = manyforge::content_identity;
namespace fx = manyforge::program_engine::test_fixtures;

// ---------------------------------------------------------------------------
// The wire inputs: the real producers' samples, set for these runs.
// ---------------------------------------------------------------------------

void Set(Object &object, const std::string_view name, CanonicalValue value) {
  for (auto &[key, member] : object)
    if (key == name) {
      member = std::move(value);
      return;
    }
  object.emplace_back(std::string(name), std::move(value));
}

/// Edits the object member `name` of a sample.
template <typename Edit>
void EditInner(Object &object, const std::string_view name, Edit edit) {
  for (auto &[key, member] : object)
    if (key == name && member.is_object()) {
      Object inner = member.as_object();
      edit(inner);
      member = CanonicalValue(std::move(inner));
      return;
    }
  throw std::runtime_error("missing fixture object: " + std::string(name));
}

/// Posts an L1 sample with its subject and value edited by `edit`.
template <typename Edit>
void PostL1(Engine &engine, const std::string_view sample, Edit edit) {
  auto fact = std::get<el::Fact>(fx::LoadL1Frame(sample));
  edit(fact.subject, fact.value);
  engine.PostFact(fact.fact, std::move(fact.subject), std::move(fact.value));
}

/// F6: the edge rule's state, its `value` the reaction's number.
void Edge(Engine &engine, const int value) {
  PostL1(engine, "rule_state_pending", [value](Object &subject, Object &fact) {
    Set(subject, "rule_id", Text("edge"));
    Set(fact, "value", CanonicalValue(static_cast<double>(value)));
  });
}

// ---------------------------------------------------------------------------
// The record.
// ---------------------------------------------------------------------------

void Add(std::string &out, const std::string_view tag, const CanonicalValue &value) {
  out += tag;
  out += ' ';
  out += ci::canonical_json(value);
  out += '\n';
}

void Add(std::string &out, const std::string_view tag, const std::string &text) {
  out += tag;
  out += ' ';
  out += text;
  out += '\n';
}

CanonicalValue Opt(const std::optional<std::string> &text) {
  return text.has_value() ? CanonicalValue(*text) : CanonicalValue();
}

CanonicalValue Num(const std::uint64_t value) { return IntegerValue(static_cast<std::int64_t>(value)); }

void AddCommit(std::string &out, const JournalCommit &commit) {
  Object row{{"sequence", Num(commit.sequence)}};
  if (commit.cycle.has_value()) {
    const CycleRow &c = *commit.cycle;
    row.emplace_back("cycle", CanonicalValue(Object{
                                  {"cycle_generation", Num(c.cycle_generation)},
                                  {"state", CanonicalValue(c.state)},
                                  {"program_run_id", c.program_run_id ? Num(*c.program_run_id) : CanonicalValue()},
                                  {"claim_json", Opt(c.claim_json)},
                                  {"capture_identities_json", Opt(c.capture_identities_json)},
                                  {"terminal_reference", Opt(c.terminal_reference)},
                                  {"start_settlement_json", Opt(c.start_settlement_json)},
                                  {"execution_control_revision", Num(c.execution_control_revision)},
                                  {"causal_request_key", Opt(c.causal_request_key)},
                                  {"current_command_kind", Opt(c.current_command_kind)},
                                  {"failure_json", Opt(c.failure_json)},
                                  {"reset_phase", Opt(c.reset_phase)}}));
  }
  CanonicalValue::Array edits;
  for (const JournalEdit &edit : commit.edits) {
    if (const auto *put = std::get_if<InflightPut>(&edit))
      edits.emplace_back(Object{{"inflight_put", CanonicalValue(put->request_key)},
                                {"kind", CanonicalValue(put->request_kind)},
                                {"intent_json", CanonicalValue(put->intent_json)},
                                {"cycle_generation", Num(put->cycle_generation)}});
    else if (const auto *del = std::get_if<InflightDelete>(&edit))
      edits.emplace_back(Object{{"inflight_delete", CanonicalValue(del->request_key)}});
    else if (const auto *history = std::get_if<HistoryPut>(&edit))
      edits.emplace_back(Object{{"history_put", Num(history->program_run_id)},
                                {"run_revision", Num(history->run_revision)},
                                {"snapshot_json", CanonicalValue(history->snapshot_json)},
                                {"terminal", CanonicalValue(history->terminal)}});
    else if (const auto *gone = std::get_if<HistoryDelete>(&edit))
      edits.emplace_back(Object{{"history_delete", Num(gone->program_run_id)}});
    else if (const auto *insert = std::get_if<PersistentInsert>(&edit))
      edits.emplace_back(Object{{"persistent_insert", CanonicalValue(insert->request_key)},
                                {"action", CanonicalValue(insert->action)},
                                {"position", Num(insert->position)}});
    else if (const auto *trim = std::get_if<PersistentTrim>(&edit))
      edits.emplace_back(Object{{"persistent_trim", Num(trim->through_position)}});
  }
  row.emplace_back("edits", CanonicalValue(std::move(edits)));
  Add(out, "journal", CanonicalValue(std::move(row)));
}

void AddRequests(std::string &out, const std::string_view tag, const std::vector<el::Request> &sent) {
  for (const auto &request : sent)
    Add(out, tag, CanonicalValue(Object{{"request_id", Num(request.request_id)},
                                        {"command", CanonicalValue(request.command)},
                                        {"members", CanonicalValue(request.members)}}));
}

/// Everything the rig's engine published, in order (the journal writer is
/// closed first: every commit applied).
template <typename Rig>
std::string Record(Rig &rig) {
  rig.journal.Close();
  std::string out;
  for (std::size_t i = 0U; i < rig.frames.frames.size(); ++i) {
    Add(out, "frame", CanonicalValue(rig.frames.frames[i]));
    Add(out, "kernel", CanonicalValue(rig.frames.kernels[i]));
  }
  if (rig.frames.read != nullptr) {
    Add(out, "read", rig.frames.read->program_cycle);
    Add(out, "read_kernel", CanonicalValue(rig.frames.read->kernel_cycle_status));
  }
  Add(out, "now", rig.owner.Frame().program_cycle);
  {
    const std::lock_guard lock(rig.file.mutex);
    for (const auto &commit : rig.file.commits)
      AddCommit(out, commit);
  }
  for (const auto &[reply, row] : rig.replies.accepted)
    Add(out, "accepted " + std::to_string(reply), CanonicalValue(row));
  for (const auto &[reply, refusal] : rig.replies.refused)
    Add(out, "refused " + std::to_string(reply),
        CanonicalValue(Object{{"code", CanonicalValue(refusal.code)},
                              {"message", CanonicalValue(refusal.message)},
                              {"details", CanonicalValue(refusal.details)}}));
  for (const auto &[reply, value] : rig.replies.answered)
    Add(out, "answered " + std::to_string(reply), value);
  for (const auto &attempt : rig.records.attempts)
    Add(out, "history_attempt", attempt);
  for (const auto &event : rig.records.events)
    Add(out, "history_event", event);
  for (const auto &record : rig.records.records)
    Add(out, "history_record", record);
  AddRequests(out, "host", rig.engine.host.sent);
  AddRequests(out, "manager", rig.manager.sent);
  for (const auto &line : rig.engine.journal)
    Add(out, "leaf", line);
  return out;
}

/// The record's digest; with MANYFORGE_FRAME_BYTES_DIR set, the record
/// itself is written there too (`<name>.txt`, to compare two builds).
std::string Digest(const std::string &name, const std::string &record) {
  if (const char *dir = std::getenv("MANYFORGE_FRAME_BYTES_DIR"); dir != nullptr) {
    const std::string path = std::string(dir) + "/" + name + ".txt";
    if (std::FILE *file = std::fopen(path.c_str(), "wb"); file != nullptr) {
      std::fwrite(record.data(), 1U, record.size(), file);
      std::fclose(file);
    }
  }
  return ci::sha256_digest(record);
}

// ---------------------------------------------------------------------------
// Shared steps.
// ---------------------------------------------------------------------------

/// The frame's offers: the focused one and each failure hold's.
[[nodiscard]] Object FocusedOffer(const Object &frame) {
  const CanonicalValue &offer = Member(frame, "recovery_offer");
  return offer.is_object() ? offer.as_object() : Object{};
}

template <typename Rig>
void ApplyAction(Rig &rig, const std::uint64_t reply, const Object &offer, const std::string &action,
                 const std::string &key) {
  Object members = fx::LoadP1Members("apply_recovery_action");
  Set(members, "offer_id", Member(offer, "offer_id"));
  Set(members, "offer_revision", Member(offer, "offer_revision"));
  Set(members, "action_id", Text(action));
  Set(members, "request_key", Text(key));
  rig.PostRaw(reply, "apply_recovery_action", std::move(members), key);
}

/// F3: the run's scope with these node indices held.
void Scope(Engine &engine, const std::int64_t revision, const std::vector<std::int64_t> &held,
           CanonicalValue::Array program_held = {}) {
  CanonicalValue::Array indices;
  for (const auto index : held)
    indices.push_back(IntegerValue(index));
  const CanonicalValue none(CanonicalValue::Array{});
  PostL1(engine, "run_scope_settled", [&](Object &subject, Object &fact) {
    Set(subject, "program_run_id", IntegerValue(1));
    EditInner(fact, "scope", [&](Object &scope) {
      Set(scope, "program_run_id", IntegerValue(1));
      Set(scope, "hold_revision", IntegerValue(revision));
      Set(scope, "held_node_indices", CanonicalValue(indices));
      Set(scope, "ready_node_indices", none);
      Set(scope, "stopping_node_indices", none);
      Set(scope, "faulted_node_indices", none);
      Set(scope, "program_held_nodes", CanonicalValue(program_held));
      Set(scope, "rule_id", CanonicalValue());
      Set(scope, "stopped_by", CanonicalValue());
    });
    EditInner(fact, "program_run_hold", [&](Object &hold) {
      Set(hold, "program_run_id", IntegerValue(1));
      Set(hold, "hold_revision", IntegerValue(revision));
    });
  });
  engine.Settle();
}

/// F4: the request's operation assessed (the settled sample's shape).
template <typename Edit>
void Assessment(Engine &engine, const std::uint64_t request, Edit edit) {
  const CanonicalValue id = IntegerValue(static_cast<std::int64_t>(request));
  PostL1(engine, "operation_assessment_settled", [&](Object &subject, Object &fact) {
    Set(subject, "request_id", id);
    Set(fact, "operation_id", id);
    Object operation;
    EditInner(fact, "operation", [&](Object &inner) {
      Set(inner, "operation_id", id);
      Set(inner, "program_run_id", IntegerValue(1));
      operation = inner;
    });
    EditInner(fact, "recovery_assessment", [&](Object &assessment) { edit(operation, assessment); });
    Set(fact, "operation", CanonicalValue(std::move(operation)));
  });
  engine.Settle();
}

/// An operator Stop's settled assessment of the request's operation.
void StoppedAssessment(Engine &engine, const std::uint64_t request, const std::int64_t revision) {
  Assessment(engine, request, [revision](Object &operation, Object &assessment) {
    Set(operation, "operation_revision", IntegerValue(revision));
    Set(operation, "stop_event_id", IntegerValue(3));
    Set(assessment, "assessment_revision", IntegerValue(revision));
    Set(assessment, "stop_event_id", IntegerValue(3));
    Set(assessment, "status", Text("retry_ready"));
    Set(assessment, "retry_admissible", CanonicalValue(true));
    Set(assessment, "observed_state_valid_until_ns", IntegerValue(1000 + revision));
    Set(assessment, "allowed_actions",
        CanonicalValue(CanonicalValue::Array{Text("replan_from_stopped_state"), Text("reset_cycle")}));
  });
}

/// A failed operation's assessment: closable, known non-moving.
void FailedAssessment(Engine &engine, const std::uint64_t request) {
  Assessment(engine, request, [](Object &operation, Object &assessment) {
    Set(operation, "state", Text("failed"));
    Set(operation, "operation_revision", IntegerValue(1));
    Set(assessment, "recovery_class", Text("failed_validation"));
    Set(assessment, "status", Text("action_required"));
    Set(assessment, "execution_state", Text("Failed"));
    Set(assessment, "acknowledged_non_moving", CanonicalValue(true));
    Set(assessment, "assessment_revision", IntegerValue(1));
    Set(assessment, "allowed_actions", CanonicalValue(CanonicalValue::Array{}));
  });
}

[[nodiscard]] Object Question(const std::string &message) {
  return Object{{"message", Text(message)},
                {"severity", Text("warning")},
                {"options", CanonicalValue(CanonicalValue::Array{
                                CanonicalValue(Object{{"option_id", Text("continue")},
                                                      {"label", Text("Continue")},
                                                      {"result", Text("success")}}),
                                CanonicalValue(Object{{"option_id", Text("abort")},
                                                      {"label", Text("Abort")},
                                                      {"result", Text("failure")}})})},
                {"hold_motion_group_ids", CanonicalValue(CanonicalValue::Array{Text("arm")})}};
}

// ---------------------------------------------------------------------------
// A wide run (203 nodes): the cycle-owner rig with its own starter.
// ---------------------------------------------------------------------------

constexpr int kWide = 200;

[[nodiscard]] std::vector<std::string> WideIds() {
  std::vector<std::string> ids{"a", "m", "h"};
  for (int i = 1; i <= kWide; ++i) {
    char name[16];
    std::snprintf(name, sizeof name, "w%04d", i);
    ids.emplace_back(name);
  }
  return ids;
}

class WideStarter final : public RunStarter {
 public:
  explicit WideStarter(Engine &engine) : engine_(engine) {}
  std::variant<Described, TypedError> Describe(RunId, const Object &, const Object &, const Object &) override {
    Described described;
    described.owner.node_ids = WideIds();
    auto program = std::make_shared<CapturedProgram>();
    for (const auto &node : described.owner.node_ids) {
      OwnedLeaf leaf;
      leaf.node_id = "test.wait";
      leaf.recovery_policy = RecoveryPolicy::kPauseForOperator;
      leaf.owner_api = "kernel.operation";
      // Two named motion groups, the left one with the motion leaves.
      const bool left = node == "a" || node == "m" || (node[0] == 'w' && node < "w0100");
      leaf.groups = {left ? "left" : "right"};
      leaf.intervention_stop_scope = leaf.groups;
      described.owner.groups[leaf.groups.front()].push_back(node);
      CapturedNode captured;
      captured.instance_id = node;
      captured.node_id = leaf.node_id;
      captured.owner_api = leaf.owner_api;
      captured.leaf = true;
      captured.recovery_policy = leaf.recovery_policy;
      captured.groups = leaf.groups;
      captured.own_groups_only = true;
      if (node == "m" || node == "h") {
        leaf.motion = captured.motion = true;
        captured.robot_component_id = "ur5_robot";
        captured.robot_command_target_id = node == "m" ? "arm" : "gripper";
        described.owner.effect_targets[node] = {{"ur5_robot", captured.robot_command_target_id}};
      }
      program->nodes.push_back(std::move(captured));
      described.owner.leaves.emplace(node, std::move(leaf));
    }
    // Sorted by instance id, as CompileCapturedProgram leaves them.
    std::sort(program->nodes.begin(), program->nodes.end(),
              [](const CapturedNode &x, const CapturedNode &y) { return x.instance_id < y.instance_id; });
    program->groups = described.owner.groups;
    described.owner.program = std::move(program);
    const auto target_row = [](const std::string &command_target, const std::string &resource) {
      return CanonicalValue(Object{
          {"target", CanonicalValue(Object{{"component_id", Text("ur5_robot")},
                                           {"command_target_id", Text(command_target)}})},
          {"resource_role_bindings",
           CanonicalValue(CanonicalValue::Array{CanonicalValue(Object{
               {"resource_ids", CanonicalValue(CanonicalValue::Array{Text(resource)})}})})}});
    };
    described.owner.target_bindings = {target_row("arm", "robot.arm"), target_row("gripper", "robot.gripper")};
    described.owner.utc = [this] { return std::int64_t{1'700'000'000'000'000'000} + ++utc_; };
    return described;
  }
  std::variant<RunSetup, TypedError> Build(RunId, RunOwner &, RunnerKeyMinter &) override {
    std::vector<NodeSpec> branches;
    branches.push_back(Repeat("motion", -1, Sequence("react", {Leaf("a"), Leaf("m")})));
    for (const auto &id : WideIds())
      if (id != "a" && id != "m")
        branches.push_back(Leaf(id));
    RunSetup setup;
    setup.root = Parallel("root", "all", std::move(branches));
    setup.leaves = &engine_.leaves;
    return setup;
  }
  std::optional<TypedError> ResetStoredValues(RunId, const Object &) override { return std::nullopt; }
  std::optional<TypedError> ReconcileStoredValues(const Object &) override { return std::nullopt; }
  void Release(RunId) override {}

 private:
  Engine &engine_;
  std::int64_t utc_{0};
};

struct WideRig {
  WideRig() : requests(engine.loop), starter(engine), journal(file, engine.log),
              owner(engine.clock, engine.loop, requests, starter, replies, frames, journal, scenes),
              audit(owner, engine.loop, frames) {
    engine.loop.SetClient(audit);
    engine.loop.AttachLink(LinkId::kManager, manager);
    PostL1(engine, "cell_pending",
           [](Object &, Object &fact) { Set(fact, "admission_generation", IntegerValue(41)); });
    engine.Settle();
  }
  ~WideRig() { journal.Close(); }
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
  void AnswerManager(Object value) {
    ASSERT_FALSE(manager.sent.empty());
    el::Result result;
    result.seq = ++engine.seq;
    result.request_id = manager.sent.back().request_id;
    result.outcome = std::move(value);
    engine.inbox.PostFrame(LinkId::kManager, result);
    engine.Settle();
  }
  [[nodiscard]] const el::Request *Last(const std::string &command) const {
    const el::Request *found = nullptr;
    for (const auto &request : engine.host.sent)
      if (request.command == command)
        found = &request;
    return found;
  }
  void AnswerHost(const std::string &command, Object value) {
    const auto *sent = Last(command);
    ASSERT_NE(sent, nullptr) << command;
    el::Result result;
    result.seq = ++engine.seq;
    result.request_id = sent->request_id;
    result.outcome = std::move(value);
    engine.inbox.PostFrame(LinkId::kExecutionHost, result);
    engine.Settle();
  }
  /// CycleRig::Start's sequence.
  void Start() {
    PostRaw(1U, "start_run", CycleRig::StartMembers(), "k-start");
    AnswerManager(CycleRig::Applied());
    AnswerManager({{"read", Text("applied_program")}, {"value", CanonicalValue(Object{{"program", Text("artifact")}})}});
    AnswerManager({{"read", Text("applied_binding")},
                   {"value", CanonicalValue(Object{{"program_binding", Text("artifact")}})}});
    AnswerManager({{"read", Text("retained_model_map")},
                   {"value", CanonicalValue(Object{{"retained_bundle_id", Text("bundle")}})}});
    AnswerManager({{"read", Text("manager_graph")}, {"value", CanonicalValue(Object{})}});
    AnswerManager({{"read", Text("node_environment")}, {"value", CanonicalValue(Object{})}});
    AnswerManager({{"read", Text("run_readiness")}, {"value", CanonicalValue(Object{{"can_execute", CanonicalValue(true)}})}});
    AnswerHost("targets", CycleRig::Targets(true));
    const auto *acquire = Last("cell_admission_acquire");
    ASSERT_NE(acquire, nullptr);
    AnswerHost("cell_admission_acquire",
               {{"claim", CanonicalValue(Object{{"claim_generation", IntegerValue(5)},
                                                {"acquired_admission_generation", IntegerValue(41)},
                                                {"intent", Member(acquire->members, "request")}})}});
    AnswerManager(CycleRig::Applied());
    AnswerHost("open_run", {});
  }
  /// One reaction: the edge fact, `a` succeeds, `m` sends its request,
  /// which is answered.
  void React(const int value) {
    engine.clock.Advance(kDefaultMinimumBackgroundCycle);
    Edge(engine, value);
    engine.Settle();
    const auto *sent = Last("test_command");
    if (sent != nullptr && !answered.contains(sent->request_id) && sent->request_id != held_request) {
      answered.insert(sent->request_id);
      engine.Answer(sent->request_id);
      engine.Settle();
    }
  }
  std::set<std::uint64_t> answered;
  std::uint64_t held_request{0U};

  Engine engine;
  LoopOwnerRequests requests;
  WideStarter starter;
  Replies replies;
  Frames frames;
  MemoryJournal file;
  CycleJournal journal;
  NoScene scenes;
  FakeSender manager;
  CycleRig::HistorySink records;
  CycleOwner owner;
  FrameAudit audit;
};

// ---------------------------------------------------------------------------
// The runs.
// ---------------------------------------------------------------------------

// A failure pause: the hold's offer, a Retry, a second failure, Continue.
TEST(FrameBytes, AFailureHoldsOfferRetryAndContinue) {
  CycleRig rig;
  rig.WithHistory();
  rig.starter.policy = RecoveryPolicy::kPauseForOperator;
  rig.starter.groups = {{"a", {"arm"}}};
  rig.engine.leaves.scripts["a"] = Waits(LeafScript::Kind::kWaitRequest);
  rig.Start();
  rig.FailOperations({rig.Last("test_command")->request_id});
  for (const auto *stop : rig.Sent("stop_program_selection"))
    rig.engine.Answer(stop->request_id);
  rig.engine.Settle();
  Scope(rig.engine, 2, {0});
  ApplyAction(rig, 2U, FocusedOffer(FrameOf(rig.owner)), "retry_runtime_step", "40000000000000040000000000000002");
  rig.engine.AdvanceAndSettle(kDefaultMinimumBackgroundCycle, 2);
  Scope(rig.engine, 3, {});
  rig.FailOperations({rig.Last("test_command")->request_id});
  for (const auto *stop : rig.Sent("stop_program_selection"))
    rig.engine.Answer(stop->request_id);
  rig.engine.Settle();
  ApplyAction(rig, 3U, FocusedOffer(FrameOf(rig.owner)), "continue_with_failure", "40000000000000040000000000000003");
  rig.engine.AdvanceAndSettle(kDefaultMinimumBackgroundCycle, 2);
  EXPECT_EQ(Digest("failure_hold", Record(rig)),
            "sha256:0d74c15cda4920828374112e349ca502bc57b4260af9780bdd0b22be0723ab0f");
}

// An operator Stop's hold: its offer, a newer assessment (a new revision),
// the same one again (none), then the offer's Reset.
TEST(FrameBytes, AnOperatorStopHoldsOfferAndItsReset) {
  CycleRig rig;
  rig.WithHistory();
  rig.engine.leaves.scripts["a"] = Waits(LeafScript::Kind::kWaitRequest);
  rig.Start();
  const std::uint64_t request = rig.Last("test_command")->request_id;
  Scope(rig.engine, 2, {0});
  StoppedAssessment(rig.engine, request, 2);
  StoppedAssessment(rig.engine, request, 3);
  StoppedAssessment(rig.engine, request, 3);
  rig.engine.AdvanceAndSettle(kDefaultMinimumBackgroundCycle, 3);
  ApplyAction(rig, 2U, FocusedOffer(FrameOf(rig.owner)), "reset_cycle", "40000000000000040000000000000009");
  rig.AnswerReleases();
  EXPECT_EQ(Digest("operator_stop_hold", Record(rig)),
            "sha256:96a976b5c7b302c3db038bab55192e86f2cc728649eb211fa963d8f24b2072da");
}

// An operator question: asked, asked again unchanged, changed, answered.
TEST(FrameBytes, AnOperatorQuestionAskedChangedAndAnswered) {
  CycleRig rig;
  rig.WithHistory();
  std::optional<NodeAttempt> attempt;
  LeafScript script = Waits(LeafScript::Kind::kWaitCommand);
  script.on_enter = [&attempt](const NodeAttempt &entered) { attempt = entered; };
  rig.engine.leaves.scripts["a"] = script;
  rig.Start();
  ASSERT_TRUE(attempt.has_value());
  ASSERT_NE(rig.owner.run_owner(), nullptr);
  const auto turn = [&rig](const int value) {
    rig.engine.clock.Advance(kDefaultMinimumBackgroundCycle);
    Edge(rig.engine, value);
    rig.engine.Settle();
  };
  rig.owner.run_owner()->Open(*attempt, Question("Bin is full."));
  turn(1);
  rig.owner.run_owner()->Open(*attempt, Question("Bin is full."));
  turn(2);
  rig.owner.run_owner()->Open(*attempt, Question("Bin is still full."));
  turn(3);
  const Object frame = FrameOf(rig.owner);
  const auto &questions = Member(Member(frame, "runtime_controls").as_object(), "operator_questions").as_array();
  ASSERT_EQ(questions.size(), 1U);
  ApplyAction(rig, 2U, questions.front().as_object(), "continue", "40000000000000040000000000000005");
  turn(4);
  EXPECT_EQ(Digest("question", Record(rig)),
            "sha256:bd1aac079b05f561cbb83fe110152ecedd470674626097e561156f7c579ee2c3");
}

// 203 nodes in two named groups: reactions, an operator Stop's hold with its
// offer (held by a Program node's Stop too), a failure pause beside it,
// Continue.
TEST(FrameBytes, AWideRunsReactionsHoldsAndOffers) {
  WideRig rig;
  const FactKey edge = RuleFact("edge");
  LeafScript fact = Waits(LeafScript::Kind::kWaitFact);
  fact.fact = edge;
  rig.engine.leaves.scripts["a"] = fact;
  rig.engine.leaves.scripts["m"] = Waits(LeafScript::Kind::kWaitRequest);
  rig.engine.leaves.scripts["h"] = Waits(LeafScript::Kind::kWaitRequest);
  for (const auto &id : WideIds())
    if (id[0] == 'w')
      rig.engine.leaves.scripts[id] = Waits(LeafScript::Kind::kWaitCommand);
  rig.Start();
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  // `h` sent its request first (before `m`'s first reaction).
  for (const auto &request : rig.engine.host.sent)
    if (request.command == "test_command") {
      rig.held_request = request.request_id;
      break;
    }
  ASSERT_NE(rig.held_request, 0U);
  for (int i = 0; i < 4; ++i)
    rig.React(i);
  Scope(rig.engine, 2, {2}, {CanonicalValue(CanonicalValue::Array{IntegerValue(2), IntegerValue(0)})});
  StoppedAssessment(rig.engine, rig.held_request, 2);
  for (int i = 4; i < 8; ++i)
    rig.React(i);
  StoppedAssessment(rig.engine, rig.held_request, 3);
  // `m`'s next request fails: a failure pause of `left` beside the hold.
  rig.engine.clock.Advance(kDefaultMinimumBackgroundCycle);
  Edge(rig.engine, 8);
  rig.engine.Settle();
  const auto *failing = rig.Last("test_command");
  ASSERT_NE(failing, nullptr);
  const std::uint64_t failed = failing->request_id;
  FailedAssessment(rig.engine, failed);
  el::Result result;
  result.seq = ++rig.engine.seq;
  result.request_id = failed;
  result.outcome = el::LinkError{"planning_failed", "original failure", {}, "kernel"};
  rig.engine.inbox.PostFrame(LinkId::kExecutionHost, result);
  rig.engine.Settle();
  rig.answered.insert(failed);
  for (const auto *stop = rig.Last("stop_program_selection"); stop != nullptr; stop = nullptr) {
    rig.engine.Answer(stop->request_id);
    rig.engine.Settle();
  }
  ApplyAction(rig, 2U, FocusedOffer(FrameOf(rig.owner)), "continue_with_failure", "40000000000000040000000000000006");
  for (int i = 9; i < 12; ++i)
    rig.React(i);
  rig.React(12);
  EXPECT_EQ(Digest("wide", Record(rig)),
            "sha256:c9697ea7a81509768702b7f329dfe8ea2f5034ada5975167690937e8492b201f");
}

}  // namespace
}  // namespace manyforge::program_engine::test
