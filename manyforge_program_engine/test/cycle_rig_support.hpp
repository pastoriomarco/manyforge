#pragma once

// The cycle-owner rig (S2.4; the one copy, shared by test_cycle_owner.cpp
// and the S2.8 reference ports): the cycle owner with a fake Manager and
// host and a one-leaf run. No sleep. Options (S2.8): the
// leaf's recovery policy (a failure pause), the Mock lane, a History sink
// (`WithHistory`), two leaves at once (`Starter::parallel_leaves`,
// `FailOperations`), a Reset's scene reload and releases.
//
// Typed links (C5, OD-470 (b); S9b): every request the engine sends is a
// SentRequest (link_frame_support.hpp: its catalog `command`, `members`,
// `element`, `arm`); every answer and fact is the verified frame its
// receiver would send, built from canonical JSON by the strict json_view.
// The rig completes what a test means to the schema (cycle_rig::Complete:
// every member a test leaves out at its schema default, nullable ones null,
// omittable ones absent), so a test names only the members it is about:
// - AnswerManager / AnswerHost: the value of the result arm of the request
//   answered (L2Result / L1Result), completed.
// - RefuseManager / RefuseHost: a refusal (RefusalFrame).
// - PostFact: an L1 fact value, completed (prefer it to engine.PostFact,
//   whose value must already be complete).
// The default Manager answers (Selection, ProgramArtifact, BindingArtifact,
// FrameFacts, ManagerGraph, Environment, Readiness) are complete and agree
// on one identity: record `sha256:applied`, Program `p1`, Binding
// `binding`, bundle `bundle`, graph `graph`, environment
// `sha256:environment` (installed = active).

#include "engine_test_support.hpp"
#include "history_capture_support.hpp"
#include "typed_command_support.hpp"

#include "manyforge_content_identity/canonical_value.hpp"
#include "manyforge_content_identity/content_identity.hpp"
#include "manyforge_program_engine/applied_reads.hpp"
#include "manyforge_program_engine/captured_program.hpp"
#include "manyforge_program_engine/cycle_owner.hpp"
#include "manyforge_program_engine/engine_liveness.hpp"
#include "manyforge_program_engine/engine_surface.hpp"
#include "manyforge_program_engine/history_records.hpp"
#include "manyforge_program_engine/persistent_register.hpp"
#include "manyforge_program_engine/program_values.hpp"
#include "manyforge_program_engine/status_stream.hpp"
#include "manyforge_program_engine/stored_value_commands.hpp"

#include <manyforge_link_schema/schema_json.hpp>

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::program_engine::test {
namespace {

using Object = CanonicalValue::Object;

[[nodiscard]] const CanonicalValue &Member(const Object &object, const std::string &name) {
  for (const auto &[key, value] : object)
    if (key == name)
      return value;
  static const CanonicalValue missing;
  return missing;
}

/// A command row end's refusal member (P2CommandEnd.error: the typed error
/// whole, null when the command succeeded); null when absent.
[[nodiscard, maybe_unused]] const CanonicalValue &EndMember(const Object &end, const std::string &name) {
  const CanonicalValue &error = Member(end, "error");
  if (!error.is_object()) {
    static const CanonicalValue missing;
    return missing;
  }
  return Member(error.as_object(), name);
}

// --- Schema completion (the strict JSON view needs every required member;
// the same rule as owner_rig_support.hpp CompleteTable, kept here under its
// own names so a test may include both rigs). ---
namespace cycle_rig {

namespace sj = link::schema_json;

/// The one completion rule (link_frame_support.hpp completion::Completed).
[[nodiscard]] inline CanonicalValue Complete(const int table, const CanonicalValue &json) {
  return completion::CompletedValue(table, json);
}
[[nodiscard]] inline Object Complete(const std::string_view table, Object json) {
  return Complete(sj::TableIndex(table), CanonicalValue(std::move(json))).as_object();
}

/// The table of union `union_name`'s arm `arm` (its name or JSON name).
[[nodiscard]] inline int ArmTable(const std::string_view union_name, const std::string_view arm) {
  const sj::EnumDesc &values = sj::EnumAt(sj::EnumIndex(union_name));
  for (std::size_t i = 1; i < values.count; ++i)
    if (std::string_view(values.values[i].name) == arm || std::string_view(values.values[i].json) == arm)
      return values.values[i].table;
  throw std::logic_error("no arm `" + std::string(arm) + "` in " + std::string(union_name));
}

/// A result value of arm `arm` (L1Result / L2Result), completed.
[[nodiscard]] inline Object CompletedResult(const LinkId link, const std::string_view arm, Object value) {
  return Complete(ArmTable(LinkPrefix(link) + "Result", arm), CanonicalValue(std::move(value))).as_object();
}

/// The value of L1 fact `fact`, completed (a value that is a union arm
/// itself, `system_value`, as it is).
[[nodiscard]] inline Object CompletedFact(const std::string_view fact, Object value) {
  const sj::TableDesc &table = sj::TableAt(ArmTable("L1Fact", fact));
  for (std::size_t f = 0; f < table.count; ++f)
    if (std::string_view(table.fields[f].json) == "value" && table.fields[f].kind == sj::FieldKind::kTable)
      return Complete(table.fields[f].ref, CanonicalValue(std::move(value))).as_object();
  return value;
}

/// One table of the schema as its JSON (the production writer).
[[nodiscard]] inline CanonicalValue JsonOf(const void *table, const std::string_view name) {
  return link::json_view::ToJson(static_cast<const flatbuffers::Table *>(table), link::json_view::TableIndex(name));
}

/// The Applied Program as the runner's `applied` dict showed it, for the
/// tests' assertions: the selection's members, `program` and
/// `program_binding` replaced by the artifacts' documents,
/// `program_frame_facts` by its read, and `manager_graph` and
/// `node_environment` when read (each the JSON view of its typed table).
[[nodiscard]] inline Object AppliedJson(const AppliedProgram &applied) {
  Object out;
  if (const auto *selection = applied.selection())
    out = JsonOf(selection, "AppliedSelection").as_object();
  if (const auto *program = applied.program())
    PutMember(out, "program", JsonOf(program, "ProgramDocument"));
  if (const auto *binding = applied.binding())
    PutMember(out, "program_binding", JsonOf(binding, "ProgramBindingDocument"));
  if (const auto *facts = applied.frame_facts())
    PutMember(out, "program_frame_facts", JsonOf(facts, "ProgramFrameFacts"));
  if (const auto *graph = applied.manager_graph())
    PutMember(out, "manager_graph", JsonOf(graph, "ManagerGraphProjection"));
  if (const auto *environment = applied.node_environment())
    PutMember(out, "node_environment", JsonOf(environment, "NodeEnvironmentProjection"));
  return out;
}

}  // namespace cycle_rig

class Replies final : public CommandReplies {
 public:
  void Accepted(const std::uint64_t reply, const CycleOwner::Row &typed) override {
    Object row = CycleOwner::View(typed);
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
  /// The preview as today's JSON answer (its operation in L1's form).
  void Previewed(const std::uint64_t reply, NodePreviewReply preview) override {
    preview.members.emplace_back("operation", preview.operation.has_value()
                                                  ? OperationJson(*preview.operation)
                                                  : CanonicalValue());
    answered.emplace_back(reply, CanonicalValue(std::move(preview.members)));
  }
  /// OD-467: called as each accepted reply is sent (what was published then).
  std::function<void(std::uint64_t, const Object &)> on_accepted;
  std::vector<std::pair<std::uint64_t, Object>> accepted;
  /// Typed (read `code()`, `reason()`, `error()`).
  std::vector<std::pair<std::uint64_t, TypedError>> refused;
  std::vector<std::pair<std::uint64_t, CanonicalValue>> answered;
};

/// The cycle owner's P2 publisher (StatusPublisher), recording as the
/// oracle frame (Frame(), test only until S9) what each publication point
/// saw (`read`) and what each one sent (`frames`).
class Frames final : public StatusPublisher {
 public:
  void Attach(const CycleOwner &owner) noexcept { owner_ = &owner; }
  std::optional<StatusChange> Prepare() override {
    read = std::make_shared<const CycleFrame>(owner_->Frame());
    return stream.Prepare(*owner_);
  }
  void Publish() override {
    EXPECT_FALSE(stream.Encode().empty());
    frames.push_back(read->program_cycle.as_object());
    kernels.push_back(read->kernel_cycle_status);
  }
  /// The newest publication point's frame (OD-467 (f)).
  std::shared_ptr<const CycleFrame> read;
  StatusStream stream;
  /// The frames sent on P2, in order.
  std::vector<Object> frames;
  /// The Kernel cycle facts sent with each frame.
  std::vector<Object> kernels;

 private:
  const CycleOwner *owner_{nullptr};
};

/// The flat control state v6 frame the owner would publish now.
[[nodiscard, maybe_unused]] Object FrameOf(const CycleOwner &owner) { return owner.Frame().program_cycle.as_object(); }

/// Review audit (test only): the cycle owner builds its read model `frame_`
/// from what Changed() marked, at the end of a turn after which no run is
/// ready (BuildStatus). This loop client stands between the loop and the
/// owner, forwards every call, and at each such turn end (where the frame
/// is built) checks that the stored frame (the publisher's newest, or the
/// owner's frame when the rig began) equals a freshly built Frame(), in canonical JSON. A difference is a
/// state change that missed its Changed(): a product defect.
class FrameAudit final : public LoopClient {
 public:
  FrameAudit(CycleOwner &owner, const EventLoop &loop, const Frames &frames)
      : owner_(owner), loop_(loop), frames_(frames), initial_(owner.Frame()) {}
  void OnOperatorCommand(OperatorCommand command) override { Owner().OnOperatorCommand(std::move(command)); }
  void OnUnroutedRunFact(const RunId run, const LinkFrame &fact) override {
    Owner().OnUnroutedRunFact(run, fact);
  }
  void OnGlobalFact(const LinkFrame &fact) override { Owner().OnGlobalFact(fact); }
  void OnLinkClosed(const LinkLost &lost) override { Owner().OnLinkClosed(lost); }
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

class Starter final : public RunStarter {
 public:
  explicit Starter(Engine &engine) : engine_(engine) {}
  std::variant<Described, TypedError> Describe(
      RunId, const StartRunRequest &, const AppliedProgram &applied,
      const AppliedRuleCatalog &rule_catalog) override {
    described_applied = cycle_rig::AppliedJson(applied);
    described_rule_catalog = rule_catalog;
    Described described;
    described.owner.node_ids = {"a"};
    OwnedLeaf leaf;
    leaf.node_id = "motion.move_to_pose";  // a node that keeps operation rows (OD-513 (14))
    leaf.recovery_policy = policy;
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
      // The Applied Binding's typed target rows (ProgramTargetBinding,
      // completed), kept by the starter while the run lives.
      binding_ = std::make_unique<OwnedTable>(OwnedTable::Complete(
          "ProgramBindingDocument", CanonicalValue(Object{{"target_bindings", CanonicalValue(target_bindings)}})));
      described.owner.target_bindings = binding_->as<link::ProgramBindingDocument>()->target_bindings();
    }
    described.owner.mock_lane = mock_lane;
    described.owner.store = store;
    // The run's capture (`manyforge.program_run_capture.v3`, complete as
    // run_starter.cpp builds it: P2's run status encodes every member), the
    // test's `capture` members over the rig's identities.
    described.owner.capture = Capture();
    for (const auto &[name, value] : capture)
      PutMember(described.owner.capture, name, value);
    described.owner.utc = utc;
    return described;
  }
  std::variant<RunSetup, TypedError> Build(RunId, RunOwner &owner, RunnerKeyMinter &) override {
    if (build_refusal.has_value())
      return *build_refusal;
    owner.ReserveRows(RigCapacities());  // as ProgramRunStarter::Build (OD-511)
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
  /// S2.7: the Applied Program Describe was given, as JSON
  /// (cycle_rig::AppliedJson: the selection's members with `program`,
  /// `program_binding`, `program_frame_facts`, `manager_graph`,
  /// `node_environment`).
  Object described_applied;
  /// The rule catalog Describe was given (F8's, OD-650 round 4; before S9b:
  /// `described_applied.rule_catalog`).
  AppliedRuleCatalog described_rule_catalog;
  /// S2.7: a refusal at Build (after the claim and the capture).
  std::optional<TypedError> build_refusal;
  std::optional<TypedError> ResetStoredValues(RunId, const AppliedProgram &) override {
    ++stored_value_resets;
    return reset_refusal;
  }
  std::optional<TypedError> ReconcileStoredValues(const AppliedProgram &) override {
    ++reconciled;
    return std::nullopt;
  }
  void Release(RunId) override { ++released; }
  std::variant<CanonicalValue, TypedError> NodeAvailability(const AppliedProgram &applied,
                                                            const KeptFact *targets) override {
    availability_applied = cycle_rig::AppliedJson(applied);
    availability_targets.reset();
    if (targets != nullptr && targets->present())
      availability_targets = cycle_rig::JsonOf(targets->as<link::TargetsReply>(), "TargetsReply").as_object();
    return CanonicalValue(Object{{"nodes", CanonicalValue(Object{})}});
  }
  /// What NodeAvailability was given, as JSON (AppliedJson; the host's
  /// TargetsReply, nullopt when the host did not answer).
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
  std::variant<NodePreviewReply, TypedError> PreviewNodeCorrection(const RunId run, const std::uint64_t run_revision,
                                                                   const bool held,
                                                                   const NodePreviewRequest &request) override {
    preview_calls.push_back(PreviewCall{run, run_revision, held, request});
    if (!held)
      return TypedError::Make("program_node_preview_attempt_stale");
    return NodePreviewReply{Object{{"schema_version", Text("manyforge.program_node_correction_preview_intent.v3")},
                                   {"program_run_id", IntegerValue(static_cast<std::int64_t>(run))},
                                   {"retained_bundle_id", Text("bundle")},
                                   {"graph_revision", Text("graph")},
                                   {"node_instance_id", Text(request.node_instance_id)},
                                   {"target", CanonicalValue(Object{{"component_id", Text("arm")}})},
                                   {"unavailable_reason", CanonicalValue()}},
                            intent::OperationIntent{}};
  }
  std::vector<PreviewCall> preview_calls;
  /// S2.8: the leaf's recovery policy and the run's lane.
  RecoveryPolicy policy{RecoveryPolicy::kFail};
  bool mock_lane{false};
  /// Members of the run's capture over the rig's (Capture(); e.g.
  /// `node_policies` for a Retry's policy).
  Object capture;
  /// The rig's complete run capture (`manyforge.program_run_capture.v3`).
  [[nodiscard]] static Object Capture() {
    return {{"schema_version", Text("manyforge.program_run_capture.v3")},
            {"program_run_id", IntegerValue(1)},
            {"applied_record_digest", Text("sha256:applied")},
            {"scenario_id", Text("s")},
            {"source_document_digest", Text("sha256:doc")},
            {"program_revision", Text("p1")},
            {"program_binding_id", Text("binding")},
            {"retained_bundle_id", Text("bundle")},
            {"graph_revision", Text("graph")},
            {"node_environment_digest", Text("sha256:environment")},
            {"node_policy_digest", Text("sha256:policies")},
            {"node_policies", Arr({})},
            {"owner_identities", Arr({})}};
  }
  /// S2.8: the stored-value register's refusal of a Reset to initial values
  /// (none: the values are reset).
  std::optional<TypedError> reset_refusal;
  /// Two leaves `a` and `b` under a Fallback: when `a` fails (Continue),
  /// `b` runs; two failure holds one after the other.
  bool two_leaves{false};
  /// S2.8: `a` and `b` under a Parallel `all`: both can fail at the same
  /// time (two holds at once, CycleRig::FailOperations).
  bool parallel_leaves{false};
  /// The run's store (none: the run has no Program values).
  ValueStore *store{nullptr};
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
  /// With `motion_targets`: the Applied Binding's `target_bindings`, as
  /// ProgramTargetBinding JSON rows (completed to the schema; Describe
  /// hands the run their typed table).
  CanonicalValue::Array target_bindings;
  int reconciled{0};
  int stored_value_resets{0};
  int released{0};

 private:
  Engine &engine_;
  std::unique_ptr<OwnedTable> binding_;
};

class NoScene final : public SceneTargetSource {
 public:
  std::variant<SceneTarget, TypedError> FromApplied(const AppliedProgram &) override {
    SceneTarget target;
    target.capture = SceneCapture{"sha256:applied", CanonicalValue("p1"), "binding", "bundle", "graph"};
    return target;
  }
};

struct CycleRig {
  CycleRig() : requests(engine.loop), starter(engine),
               owner(engine.clock, engine.loop, requests, starter, replies, frames, scenes),
               audit(owner, engine.loop, frames) {
    frames.Attach(owner);
    engine.host_answers = [this] { return AnswerManualRelease(); };
    // Every turn of every rig user ends with the frame audit (FrameAudit).
    engine.loop.SetClient(audit);
    engine.loop.AttachLink(LinkId::kManager, manager);
    engine.leaves.scripts["a"] = Waits(LeafScript::Kind::kWaitCommand);
    Cell(true);
  }

  /// A pushed L1 fact, its value completed to the schema, then settled. A
  /// `cell` fact is of the rig's publication (TargetsOf's default), with the
  /// host's capacities of a small cell (CellCapacities) and an empty rule
  /// catalog installed for the rig's Applied selection (RuleCatalog), unless
  /// the test names them (OD-510 (6): a run start waits for the fact of the
  /// `targets` reply's publication; OD-650 round 4: it is described with
  /// that fact's catalog).
  void PostFact(const std::string &fact, Object subject, Object value) {
    if (fact == "cell" && link::json_view::FindMember(value, "publication_generation") == nullptr)
      value.emplace_back("publication_generation", IntegerValue(kRigPublication));
    if (fact == "cell" && link::json_view::FindMember(value, "capacities") == nullptr)
      value.emplace_back("capacities", CellCapacities());
    if (fact == "cell" && link::json_view::FindMember(value, "rule_catalog") == nullptr)
      value.emplace_back("rule_catalog", RuleCatalog({}, {}));
    engine.PostFact(fact, std::move(subject), cycle_rig::CompletedFact(fact, std::move(value)));
    engine.Settle();
  }
  /// F19 (OD-415 NM-6), as the host pushes it.
  void Capability(const bool available) {
    PostFact("reset_position_capability", {},
             {{"available", CanonicalValue(available)},
              {"expected_deployment_identity",
               CanonicalValue(Object{{"application_start_id", Text("0123456789abcdef")},
                                     {"active_publication_generation", IntegerValue(3)},
                                     {"retained_bundle_id", Text("bundle")},
                                     {"graph_revision", Text("graph")}})},
              {"reason", available ? CanonicalValue() : Text("program_reset_position_disk_full")}});
  }
  /// OD-650 round 4: F8's rule catalog (RuleCatalogSnapshot): `rules` and
  /// the keys they read, installed for `bundle` and `binding` (the rig's
  /// selection names "bundle", "graph", "binding").
  [[nodiscard]] static CanonicalValue RuleCatalog(const std::vector<std::string> &rules,
                                                  const std::vector<std::string> &keys,
                                                  const std::string &bundle = "bundle",
                                                  const std::string &binding = "binding") {
    CanonicalValue::Array ids;
    for (const auto &rule : rules)
      ids.emplace_back(Text(rule));
    CanonicalValue::Array read;
    for (const auto &key : keys)
      read.emplace_back(Text(key));
    return CanonicalValue(Object{{"retained_bundle_id", Text(bundle)},
                                 {"graph_revision", Text("graph")},
                                 {"program_binding_id", Text(binding)},
                                 {"rule_ids", CanonicalValue(std::move(ids))},
                                 {"read_keys", CanonicalValue(std::move(read))}});
  }
  /// F8 of `publication` with this rule catalog (authoring open).
  void CellCatalog(const std::int64_t publication, const std::vector<std::string> &rules,
                   const std::vector<std::string> &keys, const std::string &bundle = "bundle",
                   const std::string &binding = "binding") {
    PostFact("cell", {},
             {{"admission_generation", IntegerValue(41)},
              {"authoring_allowed", CanonicalValue(true)},
              {"publication_generation", IntegerValue(publication)},
              {"rule_catalog", RuleCatalog(rules, keys, bundle, binding)}});
  }
  /// F8 with the authoring admission open or closed.
  void Cell(const bool authoring_allowed) {
    PostFact("cell", {},
             {{"admission_generation", IntegerValue(41)}, {"authoring_allowed", CanonicalValue(authoring_allowed)}});
  }

  /// S2.8: History on P4 into `records` (runtime.py `_NodeAttemptHistory`,
  /// `_record_run_started`, `_record_reset`).
  using HistorySink = history_test::HistoryCapture;
  void WithHistory() {
    history = std::make_unique<HistoryRecorder>(
        records, engine.clock, [] { return std::int64_t{1'700'000'000'000'000'000}; }, engine.log, "0123456789abcdef");
    owner.SetHistory(history.get());
  }

  /// Posts an operator command verbatim without filling absent fence fields
  /// (its members typed as the P1 port gives them, OD-470 (bj) 130).
  void PostRaw(const std::uint64_t reply, const std::string &kind, Object members = {},
               std::optional<std::string> key = std::nullopt) {
    engine.loop.OperatorCommandArrived(TypedCommand(reply, kind, members, std::move(key)));
    engine.Settle();
  }
  /// Posts a typed command (a decoded fixture's) as PostRaw posts one: this
  /// reply id and key, naming no run.
  void PostRaw(const std::uint64_t reply, OperatorCommand command, std::optional<std::string> key) {
    command.reply_id = reply;
    command.request_key = std::move(key);
    command.program_run_id.reset();
    engine.loop.OperatorCommandArrived(std::move(command));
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
  [[nodiscard]] const SentRequest &LastManager() const {
    static const SentRequest kNone{};
    if (manager.sent.empty()) {
      ADD_FAILURE() << "no Manager request was sent";
      return kNone;
    }
    return manager.sent.back();
  }
  /// The last host request with this catalog command (`cell_admission_acquire`).
  [[nodiscard]] const SentRequest *Last(const std::string &command) const {
    const SentRequest *found = nullptr;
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

  // --- The Manager's run-start reads, complete (L2 `{read, value}`). ---

  /// The Applied selection (AppliedSelection): identities only (S1.10b).
  [[nodiscard]] static Object Selection(const std::string &record_digest = "sha256:applied") {
    return {{"assistant_mode", Text("optional")},
            {"assistant_projection", CanonicalValue()},
            {"baseline_program_binding_id", Text("binding")},
            {"deployment_revision", Text("deployment")},
            {"graph_revision", Text("graph")},
            {"node_environment_digest", Text("sha256:environment")},
            {"owner_identities", Arr({})},
            {"preparation_digest", Text("sha256:preparation")},
            {"program", Text("p1")},
            {"program_binding", Text("binding")},
            {"program_frame_facts",
             Obj({{"identities", Obj({{"graph_revision", Text("graph")}, {"program_binding_id", Text("binding")},
                                      {"program_revision", Text("p1")}, {"record_digest", Text(record_digest)},
                                      {"retained_bundle_id", Text("bundle")}})}})},
            {"program_binding_id", Text("binding")},
            {"program_revision", Text("p1")},
            {"retained_bundle_id", Text("bundle")},
            {"source_document_digest", Text("sha256:doc")},
            {"scenario_id", Text("s")},
            {"project_path", Text("/projects/s")},
            {"schema_version", Text("manyforge.applied_selection.v1")},
            {"simulation_scene", CanonicalValue()},
            {"source", Obj({{"record_digest", Text(record_digest)}, {"semantic_content_digest", Text("sha256:semantic")},
                            {"source_generation", IntegerValue(7)}, {"source_owner_id", Text("manager")}})}};
  }
  /// A run-start read's result: `{read, value}`.
  [[nodiscard]] static Object Read(const std::string &read, Object value) {
    return {{"read", Text(read)}, {"value", Obj(std::move(value))}};
  }
  [[nodiscard]] static Object Applied(const std::string &record_digest = "sha256:applied") {
    return Read("applied_selection", Selection(record_digest));
  }
  /// `applied_program`'s artifact: a Program whose tree is one Sequence
  /// `root` (`tree`: another root node).
  [[nodiscard]] static Object ProgramArtifact(CanonicalValue tree = CanonicalValue()) {
    if (tree.is_null())
      tree = Obj({{"node_id", Text("sequence")}, {"instance_id", Text("root")},
                  {"parameters", Obj({})}, {"children", Arr({})}});
    return Read("applied_program",
                {{"program_revision", Text("p1")},
                 {"program", Obj({{"api_version", Text("manyforge.program.v5")},
                                  {"program_revision", Text("p1")},
                                  {"program_profile", Text("standard")},
                                  {"catalog", Obj({{"api_version", Text("manyforge.node_catalog.v1")},
                                                   {"content_version", Text("1")}})},
                                  {"scene", Arr({})},
                                  {"tree", std::move(tree)}})}});
  }
  /// `applied_program` with a whole Program document `program`.
  [[nodiscard]] static Object ProgramArtifactOf(CanonicalValue program) {
    return Read("applied_program", {{"program_revision", Text("p1")}, {"program", std::move(program)}});
  }
  /// `applied_binding`'s artifact (`target_bindings`: its target rows).
  [[nodiscard]] static Object BindingArtifact(CanonicalValue::Array target_bindings = {}) {
    return Read("applied_binding",
                {{"program_binding_id", Text("binding")},
                 {"program_binding",
                  Obj({{"api_version", Text("manyforge.program_binding.v1")},
                       {"graph_revision", Text("graph")},
                       {"node_environment", Obj({{"catalog_digest", Text("sha256:catalog")},
                                                 {"catalog_id", Text("catalog")},
                                                 {"content_version", Text("1")},
                                                 {"environment_digest", Text("sha256:environment")}})},
                       {"program_binding_id", Text("binding")},
                       {"program_revision", Text("p1")},
                       {"retained_bundle_id", Text("bundle")},
                       {"target_bindings", Arr(std::move(target_bindings))}})}});
  }
  /// `program_frame_facts` for the selection's identities (no frames).
  [[nodiscard]] static Object FrameFacts() {
    return Read("program_frame_facts",
                {{"applied_record_digest", Text("sha256:applied")}, {"program_binding_id", Text("binding")},
                 {"program_revision", Text("p1")}, {"retained_bundle_id", Text("bundle")},
                 {"graph_revision", Text("graph")}, {"components", Arr({})}, {"frames", Arr({})}});
  }
  /// `manager_graph` of the active bundle (an empty cell graph).
  [[nodiscard]] static Object ManagerGraph() {
    return Read("manager_graph", {{"graph_revision", Text("graph")}, {"retained_bundle_id", Text("bundle")},
                                  {"schema_version", Text("manyforge.manager_graph.v1")}});
  }
  /// The run start's node environment read: the active environment of the
  /// selection (OD-470 (ay): the start's node-availability join compares
  /// them; the installed palette is the active one).
  [[nodiscard]] static Object Environment(const std::string &graph = "graph", const std::string &bundle = "bundle",
                                          const std::string &digest = "sha256:environment") {
    return Read("node_environment", {{"graph_revision", Text(graph)},
                                     {"retained_bundle_id", Text(bundle)},
                                     {"environment_digest", Text(digest)},
                                     {"installed_environment_digest", Text(digest)},
                                     {"catalog_digest", Text("sha256:catalog")},
                                     {"catalog_id", Text("catalog")},
                                     {"content_version", Text("1")},
                                     {"schema_version", Text("manyforge.node_environment.v1")}});
  }
  /// `run_readiness`: `can_execute`, with its blocked reasons.
  [[nodiscard]] static Object Readiness(const bool can_execute, CanonicalValue::Array blocked_reasons = {}) {
    return Read("run_readiness",
                {{"can_execute", CanonicalValue(can_execute)}, {"blocked_reasons", Arr(std::move(blocked_reasons))}});
  }

  /// The selection, then the two artifacts it names (S1.10b read kinds),
  /// then the run start's Manager graph.
  void AnswerSelection() {
    AnswerAppliedArtifacts();
    EXPECT_EQ(LastManager().command, "manager_graph");
    AnswerManager(ManagerGraph());
  }
  /// AppliedReads' sequence: the selection, its two artifacts, the frame facts.
  void AnswerAppliedArtifacts() {
    AnswerManager(Applied());
    EXPECT_EQ(LastManager().command, "applied_program");
    EXPECT_EQ(Member(LastManager().members, "program_revision"), Text("p1"));
    AnswerManager(ProgramArtifact());
    EXPECT_EQ(LastManager().command, "applied_binding");
    EXPECT_EQ(Member(LastManager().members, "program_binding_id"), Text("binding"));
    AnswerManager(BindingArtifact());
    EXPECT_EQ(LastManager().command, "program_frame_facts");
    EXPECT_EQ(Member(LastManager().members, "retained_bundle_id"), Text("bundle"));
    AnswerManager(FrameFacts());
  }
  /// S2.2: the between-runs source's reads (AppliedReads with the node
  /// environment: the selection, its two artifacts, the frame facts, the
  /// environment), then the host's `targets` naming the publication.
  /// `program`: the Applied Program document (ProgramDocument JSON). (Before
  /// S9b also a `catalog`: the node environment carries no catalog on L2.)
  void AnswerBetweenRunsReads(const CanonicalValue &program, const std::int64_t publication_generation = kRigPublication) {
    AnswerManager(Applied());
    EXPECT_EQ(LastManager().command, "applied_program");
    AnswerManager(ProgramArtifactOf(program));
    AnswerManager(BindingArtifact());
    AnswerManager(FrameFacts());
    EXPECT_EQ(LastManager().command, "node_environment");
    AnswerManager(Environment());
    AnswerHost("targets", TargetsOf(false, publication_generation, false));
  }
  // An answer to a request the engine did not send fails the test instead
  // of reading past the end.
  /// The result of the last Manager request: `value` (`{read, value}`),
  /// completed to its arm's table.
  void AnswerManager(Object value) {
    if (manager.sent.empty()) {
      ADD_FAILURE() << "no Manager request to answer";
      return;
    }
    const SentRequest &sent = manager.sent.back();
    Deliver(engine.loop, ResultFrame(LinkId::kManager, sent.request_id, sent.arm,
                                     cycle_rig::CompletedResult(LinkId::kManager, sent.arm, std::move(value))));
    engine.Settle();
  }
  /// The result of the Manager request sent `index`-th (an earlier one still
  /// in flight beside a later one), `value` completed to its arm's table.
  void AnswerManagerAt(const std::size_t index, Object value) {
    if (index >= manager.sent.size()) {
      ADD_FAILURE() << "no Manager request " << index << " to answer";
      return;
    }
    const SentRequest &sent = manager.sent[index];
    Deliver(engine.loop, ResultFrame(LinkId::kManager, sent.request_id, sent.arm,
                                     cycle_rig::CompletedResult(LinkId::kManager, sent.arm, std::move(value))));
    engine.Settle();
  }
  /// The Manager's refusal of its last request (`code`, `details`, the peer's
  /// `external_text`, its typed `reason`).
  void RefuseManager(std::string code, Object details = {}, const std::string_view external_text = {},
                     const std::optional<link::ErrorReason> reason = std::nullopt) {
    if (manager.sent.empty()) {
      ADD_FAILURE() << "no Manager request to refuse";
      return;
    }
    Deliver(engine.loop, RefusalFrame(LinkId::kManager, manager.sent.back().request_id, std::move(code),
                                      std::move(details), reason, "manager", external_text));
    engine.Settle();
  }
  /// The result of the last host request `command`, `value` completed to its
  /// arm's table.
  void AnswerHost(const std::string &command, Object value) {
    const auto *sent = Last(command);
    if (sent == nullptr) {
      ADD_FAILURE() << "no host request `" << command << "` to answer";
      return;
    }
    released_answers.insert(sent->request_id);  // answered once (a second result breaks the link rules)
    Deliver(engine.loop, ResultFrame(LinkId::kExecutionHost, sent->request_id, sent->arm,
                                     cycle_rig::CompletedResult(LinkId::kExecutionHost, sent->arm, std::move(value))));
    engine.Settle();
  }
  /// The host's refusal of its last request `command` (producer `kernel`).
  void RefuseHost(const std::string &command, std::string code, Object details = {},
                  const std::string_view external_text = {},
                  const std::optional<link::ErrorReason> reason = std::nullopt) {
    const auto *sent = Last(command);
    if (sent == nullptr) {
      ADD_FAILURE() << "no host request `" << command << "` to refuse";
      return;
    }
    released_answers.insert(sent->request_id);
    Deliver(engine.loop, RefusalFrame(LinkId::kExecutionHost, sent->request_id, std::move(code), std::move(details),
                                      reason, "kernel", external_text));
    engine.Settle();
  }
  /// The host's refusal of its last `reset_robot_position` as the real host
  /// refuses it (ros_managed_runtime_host.cpp ResetPositionError): code
  /// `program_reset_position_unavailable`, reason
  /// `reset_position_switch_failed`, its effect known to be none or unknown.
  void RefuseResetPosition(const bool known_no_effect, const std::string_view external_text = {}) {
    RefuseHost("reset_robot_position", "program_reset_position_unavailable",
               {{"effect_disposition", Text(known_no_effect ? "known_no_effect" : "unknown")}}, external_text,
               link::ErrorReason::reset_position_switch_failed);
  }
  /// The last `cell_admission_release` answered as the real host answers it
  /// (C13, OD-470 (bd)): a settlement without a sha256 `evidence_digest` is
  /// refused by the host's decode (cell_admission_command_codec.cpp:40-47,
  /// cell_admission.cpp:371-381) as `execution_command_invalid`
  /// (execution_host_responses.cpp:55); otherwise it is released.
  void AnswerRelease() {
    const auto *sent = Last("cell_admission_release");
    if (sent == nullptr) {
      ADD_FAILURE() << "no host request `cell_admission_release` to answer";
      return;
    }
    AnswerReleaseAsHost(*sent);
    engine.Settle();
  }
  /// The real host's answer to `cell_admission_release` (C13): a settlement
  /// whose evidence digest is not a sha256 digest is refused, as the Kernel's
  /// cell-admission codec refuses it.
  void AnswerReleaseAsHost(const SentRequest &sent) {
    const CanonicalValue *settlement = nullptr;
    const CanonicalValue *digest = nullptr;
    const CanonicalValue &request = Member(sent.members, "request");
    if (request.is_object())
      settlement = request.find_object_member("settlement");
    if (settlement != nullptr && settlement->is_object())
      digest = settlement->find_object_member("evidence_digest");
    if (digest == nullptr || !digest->is_string()) {
      Deliver(engine.loop, RefusalFrame(LinkId::kExecutionHost, sent.request_id, "execution_command_invalid"));
    } else if (!content_identity::is_sha256_digest(digest->as_string())) {
      Deliver(engine.loop, RefusalFrame(LinkId::kExecutionHost, sent.request_id, "execution_command_invalid"));
    } else {
      if (held_claims != 0U)
        --held_claims;  // a test that granted claims counts them (H04)
      Deliver(engine.loop, ResultFrame(LinkId::kExecutionHost, sent.request_id, sent.arm,
                                       cycle_rig::CompletedResult(LinkId::kExecutionHost, sent.arm, {})));
    }
  }
  /// Claims granted by a test's host stand-in and not released yet (the real
  /// host grants no acquire while one is held, C13).
  std::size_t held_claims{0U};
  /// The host's `targets` reply (TargetsReply): its identity serves the
  /// Applied bundle and graph (the recovery fences, runtime.py
  /// `_run_recovery_fences`); with `robot`, one robot `arm` whose motion
  /// target has a TCP (`tcp`) or none.
  /// The host's active publication in the rig's replies and `cell` facts.
  static constexpr std::int64_t kRigPublication = 5;
  [[nodiscard]] static Object TargetsOf(const bool tcp, const std::int64_t publication_generation = kRigPublication,
                                        const bool robot = true) {
    CanonicalValue::Array components;
    if (robot)
      components.push_back(Obj({{"controllable_component_id", Text("arm")},
                                {"targets", Arr({Obj({{"presentation", Text("motion")},
                                                      {"command_target_id", Text("arm")},
                                                      {"command", Obj({{"tcp_frame", tcp ? Obj({{"component_id", Text("arm")},
                                                                                              {"frame_id", Text("tool0")}})
                                                                                         : CanonicalValue()}})}})})}}));
    return {{"identity", Obj({{"active_publication_generation", IntegerValue(publication_generation)},
                              {"application_start_id", Text("0123456789abcdef")},
                              {"retained_bundle_id", Text("bundle")},
                              {"graph_revision", Text("graph")}})},
            {"targets", Obj({{"components", Arr(std::move(components))}})}};
  }
  [[nodiscard]] static Object Targets(const bool tcp) { return TargetsOf(tcp); }
  /// R13 up to the claim: applied selection, node environment, readiness, TCP.
  void StartToClaim() {
    Post(1U, "start_run", StartMembers(), "k-start");
    AnswerSelection();
    AnswerManager(Environment());
    AnswerManager(Readiness(true));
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
    PostFact("run_scope", {{"program_run_id", IntegerValue(1)}},
             {{"scope", CanonicalValue(Object{{"hold_revision", IntegerValue(2)}})},
              {"program_run_hold", CanonicalValue(Object{{"frozen", Text("program_end")}})}});
  }

  // --- S2.8: failed operations, a Reset's scene reload and its releases. ---

  /// The requests sent to the host with this command, in order.
  [[nodiscard]] std::vector<const SentRequest *> Sent(const std::string &command) const {
    std::vector<const SentRequest *> found;
    for (const auto &request : engine.host.sent)
      if (request.command == command)
        found.push_back(&request);
    return found;
  }
  /// The host refuses each request with `code`, then pushes each failed
  /// operation's F4 facts (an operation-failure row: a local failure with no
  /// effect, `failed_validation`), all in one turn: the run takes them
  /// together (two holds at the same time with Starter::parallel_leaves).
  /// The rig's leaves send requests that are never `accepted`, so their F4
  /// follows the result (the link rules refuse an F4 of an open request
  /// before its `accepted`, event_loop.cpp Admit; before S9b: F4 first).
  /// `resident`: the Kernel still holds each operation (its F4's `resident`;
  /// absent reads false): an operator Continue then closes it with
  /// `apply_operation_recovery` (run_owner.cpp `_close_task`).
  /// `details`: the refusal's typed details, as the code's details table
  /// requires them (error_details.fbs; e.g. `sequence_id` for
  /// no_feasible_candidate).
  void FailOperations(const std::vector<std::uint64_t> &requests_to_fail, const std::string &code = "planning_failed",
                      const bool resident = false, const CanonicalValue::Object &details = {}) {
    for (const std::uint64_t request : requests_to_fail)
      Deliver(engine.loop, RefusalFrame(LinkId::kExecutionHost, request, code, details));
    for (const std::uint64_t request : requests_to_fail) {
      Object participant{{"state", Text("failed")},
                         {"resources", CanonicalValue(CanonicalValue::Array{Text("robot.arm")})},
                         {"terminal_fact", CanonicalValue(Object{{"kind", Text("local_failure")},
                                                                 {"effect", Text("no_effect")}})}};
      engine.PostFact("operation_assessment",
                      {{"request_id", IntegerValue(static_cast<std::int64_t>(request))}},
                      cycle_rig::CompletedFact(
                          "operation_assessment",
                          {{"operation", CanonicalValue(Object{
                                             {"state", Text("failed")},
                                             {"operation_id", IntegerValue(static_cast<std::int64_t>(request))},
                                             {"operation_revision", IntegerValue(1)},
                                             {"participants", CanonicalValue(CanonicalValue::Array{
                                                                  CanonicalValue(std::move(participant))})}})},
                           {"operation_id", IntegerValue(static_cast<std::int64_t>(request))},
                           {"resident", CanonicalValue(resident)},
                           // Closable: Continue and Retry are offered (the
                           // runner's owner offered them; the closed
                           // RecoveryAssessment has no `acknowledged_non_moving`).
                           {"recovery_assessment",
                            CanonicalValue(Object{{"recovery_class", Text("failed_validation")},
                                                  {"status", Text("action_required")},
                                                  {"eligible_close", CanonicalValue(true)},
                                                  {"assessment_revision", IntegerValue(1)}})},
                           {"recovery_participants", CanonicalValue(CanonicalValue::Array{})}}));
    }
    engine.Settle();
  }
  /// The Manager's logical scene view of the rig's empty Applied scene
  /// (`scene_owner_read`'s SceneSceneOwnerReadResult).
  [[nodiscard]] static Object EmptySceneView(const std::uint64_t revision = 1U) {
    const auto at = static_cast<double>(revision);
    return {{"projection_revision",
             Obj({{"retained_bundle_id", Text("bundle")},
                  {"graph_revision", Text("graph")},
                  {"scene_revision", Obj({{"scene_id", Text("scene-1")}, {"content_hash", Text("sha256:scene")},
                                          {"revision_id", Num(at)}})}})},
            {"logical_scene",
             Obj({{"cell_id", Text("cell")},
                  {"objects", Arr({})},
                  {"carried_object_attachments", Arr({})},
                  {"configured_collision_policy",
                   Obj({{"allowed_touch_link_pairs", Arr({})}, {"policy_id", Text("policy")},
                        {"require_full_diagnostics", Flag(false)},
                        {"revision", Obj({{"content_hash", Text("sha256:policy")}, {"revision_id", Num(1.0)}})},
                        {"static_body_ids", Arr({})}})},
                  {"policy_epoch", Num(1.0)},
                  {"revision", Obj({{"scene_id", Text("scene-1")}, {"content_hash", Text("sha256:scene")},
                                    {"revision_id", Num(at)}})},
                  {"topology_epoch", Num(1.0)},
                  {"transaction_sequence", Num(at)}})}};
  }
  /// A scene preparation's artifact reads after the Applied selection (the
  /// selection names them by identity, S1.10b; scene_preparation.cpp): the
  /// Program, then the Program Binding.
  void AnswerSceneArtifacts() {
    EXPECT_EQ(LastManager().command, "applied_program");
    AnswerManager(ProgramArtifact());
    EXPECT_EQ(LastManager().command, "applied_binding");
    AnswerManager(BindingArtifact());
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
    AnswerManager(Applied());
    if (active_tcp_ok)
      AnswerHost("reset_active_tcp", {});
    else
      RefuseHost("reset_active_tcp", "active_tcp_registry_unavailable");
  }
  /// Answers a Reset's releases (the run's host close, the rule reset, and
  /// the claims sent once host close_run succeeds; no scene close_run, W16),
  /// each once.
  void AnswerReleases() {
    for (bool progress = true; progress;) {
      progress = false;
      for (const auto &request : engine.host.sent)
        if ((request.command == "close_run" || request.command == "reset_rule_activation" ||
             request.command == "cell_admission_release") &&
            released_answers.insert(request.request_id).second) {
          if (request.command == "cell_admission_release")
            AnswerReleaseAsHost(request);
          else
            engine.Answer(request.request_id);
          progress = true;
          break;  // an answer may send more: the list is read again
        }
      if (progress)
        engine.Settle();
    }
  }
  /// A Reset's `release_manual_operations`, answered at once as the host
  /// answers it with no ended manual operation resident; not with
  /// `hold_manual_release`, for the tests of that request.
  bool AnswerManualRelease() {
    if (hold_manual_release)
      return false;
    for (const auto &request : engine.host.sent)
      if (request.command == "release_manual_operations" && released_answers.insert(request.request_id).second) {
        engine.Answer(request.request_id);
        return true;
      }
    return false;
  }
  bool hold_manual_release{false};
  /// The host requests the rig answered (AnswerHost, RefuseHost,
  /// AnswerReleases): AnswerReleases answers each once.
  std::set<std::uint64_t> released_answers;
  /// The Reset outcomes History received (`manyforge.program_reset_outcome.v1`).
  [[nodiscard]] const std::vector<CanonicalValue> &ResetRecords() const { return records.resets; }

  Engine engine;
  LoopOwnerRequests requests;
  Starter starter;
  Replies replies;
  Frames frames;
  NoScene scenes;
  FakeSender manager;
  HistorySink records;
  std::unique_ptr<HistoryRecorder> history;
  CycleOwner owner;
  FrameAudit audit;
};

}  // namespace
}  // namespace manyforge::program_engine::test
