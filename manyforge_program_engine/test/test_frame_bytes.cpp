// The engine's published bytes on representative runs (lat041-1204): every
// frame sent on P2 and the Kernel cycle facts with it, the read model's last
// frame, every command reply, History and every request the engine sent,
// recorded in order and summarized as one SHA-256 per run. A pure work
// reduction leaves the digests unchanged. A deliberate change of any of
// these outputs records the new digests here, with the change. FrameAudit
// checks every turn of every run as well.
//
// Digests re-recorded 2026-12-08 (S9b) for deliberate output changes: the
// Program cycle journal is deleted (OD-487 item 4, OD-498 (b): no journal
// commits in the record), every request is a typed SentRequest and every
// answer and fact the verified frame of the schema (OD-470 (b): requests
// carry the schema's members, refusals typed details), the run capture is
// complete (`manyforge.program_run_capture.v3`). The 0.4.1 digests these
// replace: failure_hold 0d74c15c…, question bd1aac07…
//
// operator_stop_hold re-recorded 2026-12-08 (OD-499 (63) R1): the held node's
// motion is a complete robot_submit (accepted, then its F4s), and the Reset
// of the run with that open motion is driven to its end (`stop_program_run`
// answered, the scope's `program_end`, the releases); the run checks the
// Reset taken and the cycle idle. 0.4.1 digest replaced: 96a976b5….
//
// wide re-recorded 2026-12-08 (E-fix, T-2): its reactions now run. The rig
// declares the `edge` rule subject before the run opens (N4, as the cycle
// owner's DeclareSubjects does), `m`'s captured node policy allows the
// Continue, `m` and `h` send complete robot_submits (OD-499 (63) R1), and the
// run checks the Continue taken. Stable over 3 runs. 0.4.1 digest replaced:
// c9697ea7….

// failure_hold, operator_stop_hold and question re-recorded 2026-12-08
// (OD-505 (71)): each History attempt entry gains `assessment`, its deciding
// F4 typed (null when it had none). Stable over 3 runs. Digests replaced:
// aa991ccc…, 7e4c1eef…, 53f44991…. `wide` keeps History off, unchanged.

// failure_hold, operator_stop_hold and question re-recorded 2026-12-09
// (E-fix round 3). Each History attempt entry:
// - carries its error as the whole typed LinkError (OD-511 (c): `producer`,
//   `details` {} for a code without details, no `message`);
// - names the rig leaf's catalog node type `motion.move_to_pose` (OD-511:
//   the rig's node types).
// Nothing else differs (a member-by-member diff of the records). Stable over
// 3 runs. Digests replaced: 0bcd4683…, 09eca97f…, 3296a19e….

// All four re-recorded 2026-12-13 (typed errors batch 1). The records of the
// committed tree (b1-base) and of this build differ member by member only in:
// - a P2 command row's `end` (frames, `now`, `read`, accepted replies) is
//   {outcome, error, finished_at_ns}, its error the whole LinkError or null
//   (was {outcome, code, details, finished_at_ns}; C19, status_stream.cpp Row,
//   cycle_owner.cpp StatusRow);
// - a recovery offer without a reason omits `reason` (was `"reason":null`;
//   p2.fbs P2RecoveryOffer `reason` omittable, C20; run_owner.cpp offer
//   material and wire), and so each such offer's `offer_id` (the digest of
//   that material) and the audit and History facts naming it.
// The committed tree's own digests (b08f563e…, a344712c…, 4495fa11…,
// 6579c458…) already differed from the ones pinned before (e9eb0371…,
// 41fec205…, 390d5ea0…, 0f2dfeb0…).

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

/// Posts an L1 sample (the real producer's fact, subject and value; the
/// fixture's transport members are no frame members) with its subject and
/// value edited by `edit`, its value completed to the schema.
template <typename Edit>
void PostL1(Engine &engine, const std::string_view sample, Edit edit) {
  const Object fixture = fx::LoadFixtureObject("l1", sample);
  Object subject = Member(fixture, "subject").as_object();
  Object value = Member(fixture, "value").as_object();
  edit(subject, value);
  const std::string fact = Member(fixture, "fact").as_string();
  engine.PostFact(fact, std::move(subject), cycle_rig::CompletedFact(fact, std::move(value)));
}

/// F6: the edge rule's state, its `value` the reaction's number.
void Edge(Engine &engine, const int value) {
  PostL1(engine, "rule_state_pending", [value](Object &subject, Object &fact) {
    Set(subject, "rule_id", Text("edge"));
    // RuleStateValue has no `value` (l1_values.fbs): the reaction's number
    // is the rule state's `sequence`.
    Set(fact, "sequence", IntegerValue(value));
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

CanonicalValue Num(const std::uint64_t value) { return IntegerValue(static_cast<std::int64_t>(value)); }

void AddRequests(std::string &out, const std::string_view tag, const std::vector<SentRequest> &sent) {
  for (const auto &request : sent)
    Add(out, tag, CanonicalValue(Object{{"request_id", Num(request.request_id)},
                                        {"command", CanonicalValue(request.command)},
                                        {"members", CanonicalValue(request.members)}}));
}

/// Everything the rig's engine published, in order.
template <typename Rig>
std::string Record(Rig &rig) {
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
  for (const auto &[reply, row] : rig.replies.accepted)
    Add(out, "accepted " + std::to_string(reply), CanonicalValue(row));
  for (const auto &[reply, refusal] : rig.replies.refused)
    Add(out, "refused " + std::to_string(reply), ErrorValue(refusal));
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

/// Answers each failure pause's `stop_program_selection` once.
void AnswerStops(CycleRig &rig) {
  for (const auto *stop : rig.Sent("stop_program_selection"))
    if (rig.released_answers.insert(stop->request_id).second)
      rig.engine.Answer(stop->request_id);
  rig.engine.Settle();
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

/// F3: the run's scope with these node indices held; `frozen`, when given,
/// the run hold's `frozen` (`program_end`: the run's Stop has ended it).
void Scope(Engine &engine, const std::int64_t revision, const std::vector<std::int64_t> &held,
           CanonicalValue::Array program_held = {}, const std::string &frozen = {}) {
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
      if (!frozen.empty())
        Set(hold, "frozen", Text(frozen));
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

/// A failed operation's assessment. (RecoveryAssessment has no
/// `acknowledged_non_moving`, shared.fbs:1391: the owner sets it only after
/// its own acknowledge, run_owner.cpp:1359; test input.)
void FailedAssessment(Engine &engine, const std::uint64_t request) {
  Assessment(engine, request, [](Object &operation, Object &assessment) {
    Set(operation, "state", Text("failed"));
    Set(operation, "operation_revision", IntegerValue(1));
    Set(assessment, "recovery_class", Text("failed_validation"));
    Set(assessment, "status", Text("action_required"));
    Set(assessment, "execution_state", Text("Failed"));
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
  std::variant<Described, TypedError> Describe(
      RunId, const StartRunRequest &, const AppliedProgram &,
      const std::map<std::string, std::vector<std::string>, std::less<>> &) override {
    Described described;
    described.owner.node_ids = WideIds();
    auto program = std::make_shared<CapturedProgram>();
    for (const auto &node : described.owner.node_ids) {
      OwnedLeaf leaf;
      leaf.node_id = "motion.move_to_pose";  // keeps operation rows (OD-513 (14))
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
    // The Applied Binding's typed target rows, kept while the run lives.
    binding_ = std::make_unique<OwnedTable>(OwnedTable::Complete(
        "ProgramBindingDocument",
        CanonicalValue(Object{{"target_bindings", CanonicalValue(CanonicalValue::Array{
                                                      target_row("arm", "robot.arm"),
                                                      target_row("gripper", "robot.gripper")})}})));
    described.owner.target_bindings = binding_->as<link::ProgramBindingDocument>()->target_bindings();
    // The run's complete capture (P2's run status encodes every member).
    // `m`'s captured node policy allows the failure pause's Continue (since
    // S9b the rig's empty `node_policies` forbid it, as in
    // AFailureHoldsOfferRetryAndContinue).
    described.owner.capture = Starter::Capture();
    PutMember(described.owner.capture, "node_policies",
              CanonicalValue(CanonicalValue::Array{CanonicalValue(Object{
                  {"instance_id", Text("m")},
                  {"operator_stop_policy", Text("hold")},
                  {"recovery_policy", CanonicalValue(Object{{"allow_intervention", CanonicalValue(true)},
                                                            {"max_retries", IntegerValue(0)}})}})}));
    described.owner.utc = [this] { return std::int64_t{1'700'000'000'000'000'000} + ++utc_; };
    return described;
  }
  std::variant<RunSetup, TypedError> Build(RunId, RunOwner &owner, RunnerKeyMinter &) override {
    owner.ReserveRows(RigCapacities());  // as ProgramRunStarter::Build (OD-511)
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
  std::optional<TypedError> ResetStoredValues(RunId, const AppliedProgram &) override { return std::nullopt; }
  std::optional<TypedError> ReconcileStoredValues(const AppliedProgram &) override { return std::nullopt; }
  void Release(RunId) override {}

 private:
  Engine &engine_;
  std::int64_t utc_{0};
  std::unique_ptr<OwnedTable> binding_;
};

struct WideRig {
  WideRig() : requests(engine.loop), starter(engine),
              owner(engine.clock, engine.loop, requests, starter, replies, frames, scenes),
              audit(owner, engine.loop, frames) {
    frames.Attach(owner);
    engine.loop.SetClient(audit);
    engine.loop.AttachLink(LinkId::kManager, manager);
    PostL1(engine, "cell_pending",
           [](Object &, Object &fact) {
             Set(fact, "admission_generation", IntegerValue(41));
             // OD-510 (6): the fact of the targets reply's publication (CycleRig::Targets).
             Set(fact, "publication_generation", IntegerValue(CycleRig::kRigPublication));
           });
    engine.Settle();
  }
  void PostRaw(const std::uint64_t reply, const std::string &kind, Object members = {},
               std::optional<std::string> key = std::nullopt) {
    engine.loop.OperatorCommandArrived(TypedCommand(reply, kind, members, std::move(key)));
    engine.Settle();
  }
  /// The result of the last Manager request, completed to its arm's table.
  void AnswerManager(Object value) {
    ASSERT_FALSE(manager.sent.empty());
    const SentRequest &sent = manager.sent.back();
    Deliver(engine.loop, ResultFrame(LinkId::kManager, sent.request_id, sent.arm,
                                     cycle_rig::CompletedResult(LinkId::kManager, sent.arm, std::move(value))));
    engine.Settle();
  }
  [[nodiscard]] const SentRequest *Last(const std::string &command) const {
    const SentRequest *found = nullptr;
    for (const auto &request : engine.host.sent)
      if (request.command == command)
        found = &request;
    return found;
  }
  void AnswerHost(const std::string &command, Object value) {
    const auto *sent = Last(command);
    ASSERT_NE(sent, nullptr) << command;
    Deliver(engine.loop,
            ResultFrame(LinkId::kExecutionHost, sent->request_id, sent->arm,
                        cycle_rig::CompletedResult(LinkId::kExecutionHost, sent->arm, std::move(value))));
    engine.Settle();
  }
  /// CycleRig::Start's sequence.
  void Start() {
    PostRaw(1U, "start_run", CycleRig::StartMembers(), "k-start");
    AnswerManager(CycleRig::Applied());
    AnswerManager(CycleRig::ProgramArtifact());
    AnswerManager(CycleRig::BindingArtifact());
    AnswerManager(CycleRig::FrameFacts());
    AnswerManager(CycleRig::ManagerGraph());
    AnswerManager(CycleRig::Environment());
    AnswerManager(CycleRig::Readiness(true));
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
    const auto *sent = Last("submit");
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
  // The captured node policy that offers Retry and Continue (the run's
  // capture is complete since S9b: with the rig's empty `node_policies`
  // both are forbidden by the captured policy).
  rig.starter.capture = {
      {"node_policies",
       CanonicalValue(CanonicalValue::Array{CanonicalValue(Object{
           {"instance_id", Text("a")},
           {"operator_stop_policy", Text("hold")},
           {"recovery_policy", CanonicalValue(Object{{"allow_intervention", CanonicalValue(true)},
                                                     {"max_retries", IntegerValue(1)}})}})})}};
  rig.engine.leaves.scripts["a"] = Waits(LeafScript::Kind::kWaitRequest);
  rig.Start();
  rig.FailOperations({rig.Last("clear_outside_change")->request_id});
  AnswerStops(rig);
  Scope(rig.engine, 2, {0});
  ApplyAction(rig, 2U, FocusedOffer(FrameOf(rig.owner)), "retry_runtime_step", "40000000000000040000000000000002");
  rig.engine.AdvanceAndSettle(kDefaultMinimumBackgroundCycle, 2);
  Scope(rig.engine, 3, {});
  rig.FailOperations({rig.Last("clear_outside_change")->request_id});
  AnswerStops(rig);
  ApplyAction(rig, 3U, FocusedOffer(FrameOf(rig.owner)), "continue_with_failure", "40000000000000040000000000000003");
  rig.engine.AdvanceAndSettle(kDefaultMinimumBackgroundCycle, 2);
  EXPECT_EQ(Digest("failure_hold", Record(rig)),
            "sha256:37a2000cfa22b1f866ca2175b0e75addb6d6df9d443a2ac23ee2c19779cf1fc1");
}

// An operator Stop's hold: its offer, a newer assessment (a new revision),
// the same one again (none), then the offer's Reset.
TEST(FrameBytes, AnOperatorStopHoldsOfferAndItsReset) {
  CycleRig rig;
  rig.WithHistory();
  // OD-499 (63) R1: the held node's motion is a complete robot_submit
  // (accepted, then its F4s), as a motion node's.
  rig.engine.leaves.scripts["a"] = Waits(LeafScript::Kind::kWaitSubmit);
  rig.Start();
  const std::uint64_t request = rig.Last("submit")->request_id;
  rig.engine.Accept(request);
  Scope(rig.engine, 2, {0});
  StoppedAssessment(rig.engine, request, 2);
  StoppedAssessment(rig.engine, request, 3);
  StoppedAssessment(rig.engine, request, 3);
  rig.engine.AdvanceAndSettle(kDefaultMinimumBackgroundCycle, 3);
  ApplyAction(rig, 2U, FocusedOffer(FrameOf(rig.owner)), "reset_cycle", "40000000000000040000000000000009");
  // OD-499 (63) R1: the Reset of a run with an open motion stops it
  // (`stop_program_run`); the host answers, the run's scope empties with the
  // run hold `program_end`, then the releases (as ref6 runtime_b2
  // OperatorMotionStopReset…).
  rig.AnswerHost("stop_program_run", {});
  Scope(rig.engine, 4, {}, {}, "program_end");
  rig.AnswerReleases();
  // OD-499 (63) R1: the Reset was taken (no refusal) and the cycle is idle.
  EXPECT_TRUE(rig.replies.refused.empty());
  EXPECT_EQ(rig.owner.state(), CycleState::kIdleAfterReset);
  EXPECT_EQ(Digest("operator_stop_hold", Record(rig)),
            "sha256:2695fe9d77d7b65c8e245cd72d502f5daa7b50a6bd3fc3fee96ba29480162698");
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
            "sha256:3c736f876203810a6d9fb0cdfea276bfeffe21dff8519e04627f94a4841f8495");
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
  // OD-499 (63) R1: `m` and `h` move: complete robot_submits (accepted,
  // then their F4s), as motion nodes'.
  rig.engine.leaves.scripts["m"] = Waits(LeafScript::Kind::kWaitSubmit);
  rig.engine.leaves.scripts["h"] = Waits(LeafScript::Kind::kWaitSubmit);
  for (const auto &id : WideIds())
    if (id[0] == 'w')
      rig.engine.leaves.scripts[id] = Waits(LeafScript::Kind::kWaitCommand);
  // N4: the subject `a` watches is declared before the run opens, as the
  // cycle owner's DeclareSubjects does between runs (at startup and at each
  // Apply); an undeclared subject has nothing to watch (event_loop.cpp
  // LinkFact, B4). The rig never runs that follow, so it declares here.
  SubjectDeclaration edge_subject;
  edge_subject.fact = link::L1Fact::rule_state;
  edge_subject.first = "edge";
  rig.engine.Declare({edge_subject});
  rig.Start();
  ASSERT_EQ(rig.owner.state(), CycleState::kRunning);
  // `h` sent its request first (before `m`'s first reaction).
  for (const auto &request : rig.engine.host.sent)
    if (request.command == "submit") {
      rig.held_request = request.request_id;
      break;
    }
  ASSERT_NE(rig.held_request, 0U);
  rig.engine.Accept(rig.held_request);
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
  const auto *failing = rig.Last("submit");
  ASSERT_NE(failing, nullptr);
  const std::uint64_t failed = failing->request_id;
  // The refusal, then its F4 (the link rules refuse an F4 of an open
  // request before its `accepted`, event_loop.cpp Admit; before S9b: F4
  // first).
  Deliver(rig.engine.loop, RefusalFrame(LinkId::kExecutionHost, failed, "planning_failed", {}, std::nullopt,
                                        "kernel", "original failure"));
  rig.engine.Settle();
  FailedAssessment(rig.engine, failed);
  rig.answered.insert(failed);
  for (const auto *stop = rig.Last("stop_program_selection"); stop != nullptr; stop = nullptr) {
    rig.engine.Answer(stop->request_id);
    rig.engine.Settle();
  }
  ApplyAction(rig, 2U, FocusedOffer(FrameOf(rig.owner)), "continue_with_failure", "40000000000000040000000000000006");
  EXPECT_TRUE(rig.replies.refused.empty())  // OD-499 (63) R1: the Continue was taken
      << (rig.replies.refused.empty() ? std::string() : ErrorJson(rig.replies.refused.front().second));
  for (int i = 9; i < 12; ++i)
    rig.React(i);
  rig.React(12);
  EXPECT_EQ(Digest("wide", Record(rig)),
            "sha256:b3883b1605a9a9cb9ec23d7619336b7917a0ea1acc525363764808273329e7ab");
}

}  // namespace
}  // namespace manyforge::program_engine::test
