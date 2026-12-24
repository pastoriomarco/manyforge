#pragma once

// E1/E2 seeded harness, first version (S2.8).
// E1: Timing never changes meaning. E2: Tree order is effect order.
//
// What it does: a captured Program runs through the real engine (EventLoop,
// Run, the tree's composites and S2.3's NodeActionFactory with its real node
// actions and value store) against a scripted execution host. The host
// answers every request from REAL producer samples (C13, OD-431:
// test/fixtures/real_producers/l1, loaded with real_producer_fixtures.hpp and
// read into verified L1 frames by the test-only json_view, link_frame_support;
// only the ids the host would assign are rewritten: the request id, a fact's
// `request_id` subject and the operation id). A seed drives:
//   - the order in which answers and facts that are due in the same engine
//     turn arrive at the loop (one request's own frames keep their
//     order, as the link keeps them, contract §4 R1 to R3);
//   - injected delays: how many engine turns each answer frame takes;
//   - machine speed: how much fake monotonic time passes per turn;
//   - unrelated engine-wide facts (F8 `cell`, `rule_state`) at random turns.
// Same seed, same run (splitmix64; no std distribution, no wall clock).
//
// What it asserts, per Program, over N seeds against an undelayed in-order
// reference run:
//   - E1: each branch's record (leaf entries, requests sent with command,
//     element and members, bookkeeping after a result, node results with
//     their typed code, composite failures) is identical to the reference;
//     so are the tree's end and the final value of every Program key;
//   - E2: within a branch effects follow tree order: a leaf is entered only
//     after every leaf it is sequential with has ended (no overlap unless the
//     two meet at a Parallel), entries of one branch move forward in tree
//     order except where a Repeat/Retry common to both loops back, and every
//     request is sent by the branch's open attempt;
//   - no order is ever asserted between Parallel branches; the harness
//     checks instead that the seeds DID interleave the branches differently
//     (else it would prove nothing).
//
// Out of scope in this first version (phase 2 has no look-ahead and no
// blending yet): the look-ahead 0/N axis, blending on/off/starved, the
// commit invariant (E12), Stops and their recording (the 400 Stop cases of
// the harness's first invariant), the run owner (S2.4) in the loop, operator
// commands, Halt/Resume, E4/E6/E3 invariants, and Programs whose meaning is
// declared time dependent (races, timeouts). Those are the five invariants
// S2.8 step 4 extends this harness with.
//
// No sleep: the clock is fake and the loop is turned on the test's thread.

#include "engine_test_support.hpp"
#include "node_action_test_support.hpp"
#include "real_producer_fixtures.hpp"
#include "typed_values_support.hpp"

#include "manyforge_program_engine/json_text.hpp"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::program_engine::test::seeded {

using Object = CanonicalValue::Object;

/// splitmix64: portable, so a seed means the same run on every machine.
class SeededRandom {
 public:
  explicit SeededRandom(const std::uint64_t seed) : state_(seed) {}
  std::uint64_t Next() {
    std::uint64_t z = (state_ += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31U);
  }
  /// Uniform enough in [0, bound).
  std::uint64_t Below(const std::uint64_t bound) { return bound == 0U ? 0U : Next() % bound; }

 private:
  std::uint64_t state_;
};

/// How a run is perturbed. The reference run has every knob at zero.
struct Perturbation {
  std::optional<std::uint64_t> seed;  // nullopt: the reference run
  std::uint64_t max_delay_turns{4U};
  /// One answer frame in `long_delay_one_in` takes 10 to 40 turns.
  std::uint64_t long_delay_one_in{8U};
  /// Fake time per turn: 0 to `max_jitter` (machine speed and load).
  Nanoseconds max_jitter{3 * kMillisecond};
  std::uint64_t noise_facts{4U};
};

// --- The Program under test. -----------------------------------------------

/// A leaf's captured attempt request: its typed parameters (the catalog
/// defaults, then the authored ones), its value sources and its derived
/// Active TCP key (OD-493).
struct LeafDecl {
  AttemptInputRequest inputs;
};

struct HarnessProgram {
  std::string name;
  NodeSpec root;
  std::map<std::string, LeafDecl> leaves;
  std::vector<KeyDeclaration> keys;
  std::vector<ParameterDeclaration> parameters;
  /// Robots (component, command target) whose confirmed Active TCP the host
  /// has published before the run starts: written into the store from the
  /// real F7 sample, as the run owner does at its start
  /// (RunOwner::StartFromActiveTcp, run_owner.cpp OnFrame F7).
  std::vector<std::pair<std::string, std::string>> active_tcp_targets;
  /// (node, attempt ordinal from 1) -> the L1 fixture its request is answered
  /// with instead of the command's success sample (e.g. `host_refusal`).
  std::map<std::pair<std::string, std::uint64_t>, std::string> answer_overrides;
  TreeEnd expected_end{TreeEnd::kSucceeded};
  /// Optional: per innermost branch, the leaf ids entered in order.
  std::map<std::string, std::vector<std::string>> expected_entries;
  /// The Program has branches whose interleaving the seeds must vary.
  bool expect_interleaving{false};
  /// Harness self-test only: a faulty host that refuses (real
  /// `host_refusal` sample) every request it answers late (10 turns or
  /// more), so a node's result depends on timing; the harness must see it.
  bool timing_dependent_host{false};
};

/// Builds leaves and composites, recording each leaf's declaration.
class ProgramBuilder {
 public:
  explicit ProgramBuilder(HarnessProgram &program) : program_(program) {}

  NodeSpec Node(const std::string &id, const std::string &node_id, Object parameters) {
    LeafDecl leaf;
    leaf.inputs.kind = params::KindOf(node_id).value_or(link::NodeParameters::NONE);
    leaf.inputs.node_instance_id = id;
    leaf.inputs.parameters = TypedParameters(node_id, std::move(parameters));
    program_.leaves[id] = std::move(leaf);
    NodeSpec node;
    node.node_instance_id = id;
    node.node_id = node_id;
    node.kind = NodeKind::kLeaf;
    return node;
  }

 private:
  HarnessProgram &program_;
};

// --- Tree shape: branches, ancestors, tree order. ---------------------------

struct TreeShape {
  struct LeafInfo {
    std::string branch;
    std::size_t dfs{0U};
    /// Ancestors from the root down to the parent: (id, kind).
    std::vector<std::pair<std::string, NodeKind>> ancestors;
  };
  std::map<std::string, LeafInfo> leaves;
  std::map<std::string, std::string> composite_branch;

  explicit TreeShape(const NodeSpec &root) {
    std::vector<std::pair<std::string, NodeKind>> path;
    std::size_t dfs = 0U;
    Walk(root, "root", path, dfs);
  }

  /// The lowest common ancestor's kind of two leaves (nullopt: none).
  [[nodiscard]] std::optional<NodeKind> MeetKind(const std::string &a, const std::string &b) const {
    const auto &pa = leaves.at(a).ancestors;
    const auto &pb = leaves.at(b).ancestors;
    std::optional<NodeKind> kind;
    for (std::size_t i = 0U; i < pa.size() && i < pb.size() && pa[i].first == pb[i].first; ++i)
      kind = pa[i].second;
    return kind;
  }
  /// A Repeat or Retry is an ancestor of both.
  [[nodiscard]] bool SharedLoop(const std::string &a, const std::string &b) const {
    const auto &pa = leaves.at(a).ancestors;
    const auto &pb = leaves.at(b).ancestors;
    for (std::size_t i = 0U; i < pa.size() && i < pb.size() && pa[i].first == pb[i].first; ++i)
      if (pa[i].second == NodeKind::kRepeat || pa[i].second == NodeKind::kRetry)
        return true;
    return false;
  }

 private:
  void Walk(const NodeSpec &node, const std::string &branch, std::vector<std::pair<std::string, NodeKind>> &path,
            std::size_t &dfs) {
    if (node.kind == NodeKind::kLeaf) {
      leaves[node.node_instance_id] = LeafInfo{branch, dfs++, path};
      return;
    }
    composite_branch[node.node_instance_id] = branch;
    path.emplace_back(node.node_instance_id, node.kind);
    for (std::size_t i = 0U; i < node.children.size(); ++i) {
      const std::string child_branch =
          node.kind == NodeKind::kParallel ? branch + "/" + node.node_instance_id + "[" + std::to_string(i) + "]"
                                           : branch;
      Walk(node.children[i], child_branch, path, dfs);
    }
    path.pop_back();
  }
};

// --- Text of records. --------------------------------------------------------

[[nodiscard]] inline std::string EndText(const LeafEnd end) {
  switch (end) {
    case LeafEnd::kSucceeded: return "succeeded";
    case LeafEnd::kFailed: return "failed";
    case LeafEnd::kEnded: return "ended";
    case LeafEnd::kNotStarted: return "not_started";
    case LeafEnd::kInterrupted: return "interrupted";
    case LeafEnd::kStoppedByEarlierFailure: return "stopped_by_earlier_failure";
  }
  return "?";
}

[[nodiscard]] inline std::string TreeEndText(const std::optional<TreeEnd> end) {
  if (!end.has_value())
    return "running";
  switch (*end) {
    case TreeEnd::kSucceeded: return "succeeded";
    case TreeEnd::kFailed: return "failed";
    case TreeEnd::kEnded: return "ended";
  }
  return "?";
}

[[nodiscard]] inline std::string Json(const CanonicalValue &value) { return json_text::PythonCompactAscii(value); }
[[nodiscard]] inline std::string Json(const Object &value) { return Json(CanonicalValue(value)); }

// --- The scripted host: real producer samples. -------------------------------

/// The execution host link is a FakeSender (engine_test_support.hpp): it
/// records each request as its link carries it and gives it the next id.
using SeededHost = FakeSender;

inline void SetRequestId(Object &object, const std::string_view member, const std::uint64_t id) {
  for (auto &[name, value] : object)
    if (name == member) {
      value = IntegerValue(static_cast<std::int64_t>(id));
      return;
    }
}

/// The operation id the host would give the request's operation (fixtures
/// carry 41 for every sample): one per request.
inline void SetOperationIds(Object &value, const std::uint64_t operation) {
  SetRequestId(value, "operation_id", operation);
  for (auto &[name, member] : value)
    if (name == "operation" && member.is_object()) {
      Object op = member.as_object();
      SetRequestId(op, "operation_id", operation);
      member = CanonicalValue(std::move(op));
    }
}

/// Real sample `fixture` as the verified L1 frame the host sends; with
/// `request`, addressed to it (a result's `request_id`, a fact's
/// `request_id` subject; the operation id one per request), its result
/// value read as the request's union arm `arm`. Built from the sample's
/// fact, subject and value through the typed support (link_frame_support,
/// typed_values_support: the value completed to the schema's shape; the
/// samples' envelopes predate the current L1 schema, see the S9b-B report).
[[nodiscard]] inline HeldEvent Sample(const std::string &fixture, const std::optional<std::uint64_t> request = std::nullopt,
                                      const std::string &arm = {}) {
  const Object frame = test_fixtures::LoadFixtureObject("l1", fixture);
  const std::string type = Member(frame, "type").as_string();
  const std::uint64_t id = request.value_or(0U);
  if (type == "result" && !Member(frame, "ok").as_bool()) {
    const Object &error = Member(frame, "error").as_object();
    return RefusalFrame(LinkId::kExecutionHost, id, Member(error, "code").as_string(),
                        Member(error, "details").as_object(), std::nullopt, Member(error, "producer").as_string());
  }
  Object value = Member(frame, "value").as_object();
  if (request.has_value())
    SetOperationIds(value, 1000U + id);
  if (type == "fact") {
    // Test-input correction: the `cell` sample predates the typed CellValue,
    // whose `runtime_faults` is a RuntimeFaults table (l1_values.fbs), not an
    // array; it takes the table's neutral value (the samples' staleness is in
    // the S9b-B report).
    if (Member(frame, "fact").as_string() == "cell")
      std::erase_if(value, [](const auto &member) { return member.first == "runtime_faults"; });
    Object subject = Member(frame, "subject").as_object();
    if (request.has_value())
      SetRequestId(subject, "request_id", id);
    return CompleteFactFrameOf(LinkId::kExecutionHost, Member(frame, "fact").as_string(), std::move(subject),
                               std::move(value));
  }
  return CompleteResultFrame(LinkId::kExecutionHost, id, arm, std::move(value));
}

/// The host's frames for one request, in link order, from real samples.
[[nodiscard]] inline std::deque<HeldEvent> AnswersFor(const SentRequest &request,
                                                      const std::optional<std::string> &override_fixture) {
  std::deque<HeldEvent> frames;
  if (override_fixture.has_value()) {
    frames.push_back(Sample(*override_fixture, request.request_id, request.arm));
    return frames;
  }
  if (request.command == "submit") {
    // A motion: its `accepted` (the host admits the operation; ordering R1:
    // its F4 only after it, EventLoop::Admit), the operation's F4 while it
    // executes, then its end. No sample of a submit's `accepted` exists: its
    // value is the schema's neutral SubmitAccepted (typed_values_support.hpp).
    frames.push_back(AcceptedOf(RequestRef{LinkId::kExecutionHost, request.request_id}, request.arm,
                                completion::Completed(completion::ArmTable("L1Accepted", request.arm), {})));
    frames.push_back(Sample("operation_assessment_pending", request.request_id));
    frames.push_back(Sample("motion_succeeded", request.request_id, request.arm));
    return frames;
  }
  if (request.command == "set_io_output") {
    frames.push_back(Sample("set_io_output_succeeded", request.request_id, request.arm));
    return frames;
  }
  ADD_FAILURE() << "the scripted host has no real producer sample for command '" << request.command << "'";
  frames.push_back(Sample("host_refusal", request.request_id, request.arm));
  return frames;
}

// --- What the run did: the per-branch record. --------------------------------

struct RunRecord {
  std::map<std::string, std::vector<std::string>> branches;
  /// Every line in the order it happened, prefixed with its branch.
  std::vector<std::string> merged;
  std::string tree_end;
  std::map<std::string, std::string> final_values;
  std::uint64_t turns{0U};
  std::uint64_t frames_posted{0U};
  std::vector<std::string> e2_violations;
};

/// The engine-assigned identities in a request: numbered run-wide in the
/// order attempts start (the run's attempt counter, the action span, the
/// class 1 request-key counter of request_keys.hpp, the move id minted from
/// it). E2 leaves that order free between branches, so these numbers may
/// differ with timing; they name an attempt, they are not its meaning. The
/// record names each attempt by node and per-node ordinal instead.
[[nodiscard]] inline bool EngineIdentity(const std::string_view name) {
  return name == "request_key" || name == "node_attempt_id" || name == "parent_node_attempt_id" ||
         name == "action_span_id" || name == "move_id";
}

/// The host's operation ids, by the attempt whose request opened each
/// (the host numbers operations in arrival order, so the number itself
/// depends on timing; which attempt's operation is named does not).
using OperationNames = std::map<std::int64_t, std::string>;

/// The members of a request with the engine-assigned identities masked and
/// each host operation id replaced by the attempt that owns it.
[[nodiscard]] inline CanonicalValue Normalized(const CanonicalValue &value, const OperationNames &operations) {
  if (value.is_object()) {
    Object out;
    for (const auto &[name, member] : value.as_object()) {
      if (EngineIdentity(name) && !member.is_null()) {
        out.emplace_back(name, CanonicalValue(std::string("<key>")));
      } else if (name == "operation_id" && member.is_number()) {
        const auto found = operations.find(static_cast<std::int64_t>(member.as_number()));
        out.emplace_back(name, CanonicalValue(found == operations.end() ? std::string("<unknown operation>")
                                                                        : "operation of " + found->second));
      } else {
        out.emplace_back(name, Normalized(member, operations));
      }
    }
    return CanonicalValue(std::move(out));
  }
  if (value.is_array()) {
    CanonicalValue::Array out;
    for (const auto &item : value.as_array())
      out.push_back(Normalized(item, operations));
    return CanonicalValue(std::move(out));
  }
  return value;
}

/// The error reference identifies its History record, whose sequence is
/// assigned anew each run. Keep its presence and all of the error's content.
[[nodiscard]] inline std::string RecordedFailure(const NodeFailure &failure) {
  if (failure.empty())
    return {};
  Object members = ErrorValue(failure).as_object();
  for (auto &[name, value] : members) {
    if (name != "reference")
      continue;
    const auto *reference = failure.error().reference();
    EXPECT_NE(reference, nullptr);
    if (reference != nullptr) {
      EXPECT_NE(reference->writer_epoch(), 0U);
      EXPECT_NE(reference->sequence(), 0U);
      value = CanonicalValue(std::string("<history record>"));
    }
  }
  return Json(members);
}

class HarnessObserver final : public RunObserver, public AfterResultSink {
 public:
  HarnessObserver(const TreeShape &shape, const SeededHost &host, const OperationNames &operations,
                  RunRecord &record)
      : shape_(shape), host_(host), operations_(operations), record_(record) {}

  void OnLeafEntered(const NodeAttempt &attempt) override {
    const std::string &id = attempt.node_instance_id;
    const std::uint64_t ordinal = ++entries_[id];
    ordinals_[{id, attempt.node_attempt_id}] = ordinal;
    CheckEntry(id);
    open_[id] = attempt.node_attempt_id;
    Line(id, "enter " + Name(attempt));
  }

  // `sent` is what the host recorded of it (the frame as its link carries
  // it, read back through its JSON view).
  void OnRequestSent(const NodeAttempt &attempt, const RequestRef request, const OutgoingRequest &) override {
    const std::string &id = attempt.node_instance_id;
    const SentRequest *sent = host_.Find(request.request_id);
    const std::string command = sent != nullptr ? sent->command : "?";
    const auto open = open_.find(id);
    if (open == open_.end() || open->second != attempt.node_attempt_id)
      Violation("E2: " + Name(attempt) + " sent '" + command + "' while not its branch's open attempt");
    if (sent == nullptr) {
      Line(id, "send " + Name(attempt) + " ? (not recorded by the host)");
      return;
    }
    Line(id, "send " + Name(attempt) + " " + command + " element=" + Json(sent->element) +
                 " members=" + Json(Normalized(CanonicalValue(sent->members), operations_)));
  }

  void AfterResult(const NodeAttempt &attempt, const LinkId, OutgoingRequest request) override {
    const link::NodeAddressIn node{attempt.node_attempt_id, attempt.node_instance_id};
    const SentRequest after = Recorded(request, 0U, attempt.program_run_id, &node);
    Line(attempt.node_instance_id, "after " + Name(attempt) + " " + after.command + " element=" +
                                       Json(after.element) + " members=" +
                                       Json(Normalized(CanonicalValue(after.members), operations_)));
  }

  void OnLeafFinished(const NodeAttempt &attempt, const LeafEnd end, const bool ended_by_parent,
                      const NodeFailure *failure, AttemptInputs *) override {
    const std::string &id = attempt.node_instance_id;
    const auto open = open_.find(id);
    if (open == open_.end() || open->second != attempt.node_attempt_id)
      Violation("E2: " + Name(attempt) + " finished but was not open");
    else
      open_.erase(open);
    Line(id, "end " + Name(attempt) + " " + EndText(end) + (ended_by_parent ? " by_parent" : "") +
                 (failure != nullptr ? " code=" + std::string(failure->code()) + " error=" + RecordedFailure(*failure)
                                     : ""));
  }

  void OnCompositeFailed(const NodeSpec &node, const NodeFailure &failure) override {
    const auto found = shape_.composite_branch.find(node.node_instance_id);
    const std::string branch = found == shape_.composite_branch.end() ? "root" : found->second;
    Append(branch, "composite_failed " + node.node_instance_id + " code=" + std::string(failure.code()));
  }

  void OnTreeFinished(const TreeEnd end) override { tree_end = end; }

  /// The ordinal (from 1) of a node's attempt; 0 when it was not entered.
  [[nodiscard]] std::uint64_t Ordinal(const std::string &node, const std::uint64_t attempt_id) const {
    const auto found = ordinals_.find({node, attempt_id});
    return found == ordinals_.end() ? 0U : found->second;
  }

  std::optional<TreeEnd> tree_end;

 private:
  [[nodiscard]] std::string Name(const NodeAttempt &attempt) const {
    const auto found = ordinals_.find({attempt.node_instance_id, attempt.node_attempt_id});
    return attempt.node_instance_id + "#" + (found == ordinals_.end() ? "?" : std::to_string(found->second));
  }

  /// E2 at an entry: nothing this leaf is sequential with is still open,
  /// and within its branch the entry moves forward in tree order unless a
  /// loop common to both goes round again.
  void CheckEntry(const std::string &id) {
    const auto info = shape_.leaves.find(id);
    if (info == shape_.leaves.end()) {
      Violation("entered a leaf the tree does not have: " + id);
      return;
    }
    for (const auto &[other, attempt] : open_) {
      static_cast<void>(attempt);
      if (other == id || shape_.MeetKind(other, id) != NodeKind::kParallel)
        Violation("E2: " + id + " entered while " + other + " (sequential with it) is still open");
    }
    const std::string &branch = info->second.branch;
    if (const auto last = last_entry_.find(branch); last != last_entry_.end()) {
      const auto &previous = shape_.leaves.at(last->second);
      if (info->second.dfs <= previous.dfs && !shape_.SharedLoop(last->second, id))
        Violation("E2: in branch " + branch + " " + id + " entered after " + last->second +
                  " against tree order with no loop between them");
    }
    last_entry_[branch] = id;
  }

  void Line(const std::string &leaf, std::string text) {
    const auto info = shape_.leaves.find(leaf);
    Append(info == shape_.leaves.end() ? "?" : info->second.branch, std::move(text));
  }
  void Append(const std::string &branch, std::string text) {
    record_.merged.push_back(branch + ": " + text);
    record_.branches[branch].push_back(std::move(text));
  }
  void Violation(std::string text) { record_.e2_violations.push_back(std::move(text)); }

  const TreeShape &shape_;
  const SeededHost &host_;
  const OperationNames &operations_;
  RunRecord &record_;
  std::map<std::string, std::uint64_t> entries_;
  std::map<std::pair<std::string, std::uint64_t>, std::uint64_t> ordinals_;
  std::map<std::string, std::uint64_t> open_;
  std::map<std::string, std::string> last_entry_;
};

/// The store's met watches go to the run at once (run_starter.cpp
/// RunEvents: Run::DeliverLocal), as in production.
class LocalEvents final : public RunEventSink {
 public:
  void Post(RunEvent event) override {
    if (run != nullptr)
      run->DeliverLocal(std::move(event));
    else
      ADD_FAILURE() << "a store event before the run opened";
  }
  ::manyforge::program_engine::Run *run{nullptr};
};

// --- One run. -----------------------------------------------------------------

/// One run of `program` under `perturbation`, to its end.
inline RunRecord RunOnce(const HarnessProgram &program, const Perturbation &perturbation) {
  RunRecord record;
  const TreeShape shape(program.root);
  SeededRandom random(perturbation.seed.value_or(0U));
  const bool reference = !perturbation.seed.has_value();

  // Declared so that the store outlives the loop (the run's node actions
  // release their store watches when destroyed), and the sinks the store.
  LocalEvents events;
  Rig rig;
  auto opened = ValueStore::Open(Program(program.keys, program.parameters), RunId{7}, nullptr, {}, &events,
                                 &rig.frames);
  if (!std::holds_alternative<std::unique_ptr<ValueStore>>(opened)) {
    ADD_FAILURE() << program.name << ": the store was refused: " << ErrorJson(std::get<TypedError>(opened));
    return record;
  }
  rig.store = std::get<std::unique_ptr<ValueStore>>(std::move(opened));
  rig.services.store = rig.store.get();
  for (const auto &[component, command_target] : program.active_tcp_targets) {
    // The host's F7 entry names the robot it is for (an id the host fills).
    const Object f7 = test_fixtures::LoadFixtureObject("l1", "system_value_active_tcp_pending");
    Object entry = Member(Member(f7, "value").as_object(), "entry").as_object();
    test_fixtures::ReplaceFixtureMember(entry, "target",
                                        Obj({{"command_target_id", Text(command_target)},
                                             {"component_id", Text(component)}}));
    const OwnedTable typed("TcpEntryReference", CanonicalValue(std::move(entry)));
    bool declared = false;
    const auto wrote =
        rig.store->WriteActiveTcp(component, command_target, typed.as<link::TcpEntryReference>(), declared);
    EXPECT_TRUE(std::holds_alternative<InputWrite>(wrote) && declared)
        << program.name << ": the Active TCP of " << component << "/" << command_target << " was not written";
  }

  FakeClock clock;
  RecordingLog log;
  SeededHost host;
  OperationNames operations;
  HarnessObserver observer(shape, host, operations, record);
  rig.services.after_result = &observer;

  // The rules are the build's own catalog (Rig: CatalogParameterRules::Build).
  for (const auto &[id, leaf] : program.leaves) {
    LeafCapture capture;
    capture.inputs = leaf.inputs;
    capture.hold_scope = "root";
    rig.captures[id] = std::move(capture);
  }
  rig.factory = std::make_unique<NodeActionFactory>(rig.services, rig.keys, rig.captures, program.root);

  EventLoop loop(clock, log);
  loop.AttachLink(LinkId::kExecutionHost, host);
  loop.AttachUrgent(host);
  RunSetup setup;
  setup.program_run_id = 7U;
  setup.root = program.root;
  setup.leaves = rig.factory.get();
  setup.observer = &observer;
  auto run_opened = loop.OpenRun(std::move(setup));
  if (!std::holds_alternative<::manyforge::program_engine::Run *>(run_opened)) {
    ADD_FAILURE() << program.name << ": the run was refused: " << std::get<TypedError>(run_opened).code() << " "
                  << ErrorJson(std::get<TypedError>(run_opened));
    return record;
  }
  ::manyforge::program_engine::Run *run = std::get<::manyforge::program_engine::Run *>(run_opened);
  events.run = run;

  // The answers in flight: one chain per request (its frames in link order).
  struct Chain {
    std::uint64_t due{0U};
    std::deque<HeldEvent> frames;
  };
  // A deque: a chain's frames own their bytes and are moved, never copied.
  std::deque<Chain> chains;
  std::uint64_t turn = 0U;
  const auto delay = [&]() -> std::uint64_t {
    if (reference)
      return 0U;
    if (perturbation.long_delay_one_in != 0U && random.Below(perturbation.long_delay_one_in) == 0U)
      return 10U + random.Below(31U);
    return random.Below(perturbation.max_delay_turns + 1U);
  };
  if (!reference) {
    for (std::uint64_t i = 0U; i < perturbation.noise_facts; ++i) {
      Chain noise;
      noise.due = random.Below(30U);
      noise.frames.push_back(Sample(i % 2U == 0U ? "cell_pending" : "rule_state_pending"));
      chains.push_back(std::move(noise));
    }
  }
  std::size_t harvested = 0U;
  const auto harvest = [&] {
    for (; harvested < host.sent.size(); ++harvested) {
      const SentRequest &request = host.sent[harvested];
      const std::uint64_t id = request.request_id;
      std::optional<std::string> override_fixture;
      if (request.node.has_value()) {
        const std::uint64_t ordinal =
            observer.Ordinal(request.node->node_instance_id, request.node->node_attempt_id);
        operations[static_cast<std::int64_t>(1000U + id)] =
            request.node->node_instance_id + "#" + std::to_string(ordinal) + " " + request.command;
        if (const auto found = program.answer_overrides.find({request.node->node_instance_id, ordinal});
            found != program.answer_overrides.end())
          override_fixture = found->second;
      }
      Chain chain;
      const std::uint64_t first_delay = delay();
      chain.due = turn + first_delay;
      if (program.timing_dependent_host && first_delay >= 10U)
        override_fixture = "host_refusal";
      chain.frames = AnswersFor(request, override_fixture);
      chains.push_back(std::move(chain));
    }
  };

  const auto deliver_due = [&] {
    for (;;) {
      std::vector<std::size_t> due;
      for (std::size_t i = 0U; i < chains.size(); ++i)
        if (!chains[i].frames.empty() && chains[i].due <= turn)
          due.push_back(i);
      if (due.empty())
        break;
      if (!reference)  // Fisher-Yates on the seed: the order of simultaneous arrivals
        for (std::size_t i = due.size(); i > 1U; --i)
          std::swap(due[i - 1U], due[random.Below(i)]);
      for (const std::size_t i : due) {
        const HeldEvent frame = std::move(chains[i].frames.front());
        chains[i].frames.pop_front();
        // The link port's read step (OD-470 (aw) N1): the link rules, then
        // handled at once.
        Deliver(loop, frame);
        ++record.frames_posted;
        chains[i].due = turn + delay();
      }
    }
    std::erase_if(chains, [](const Chain &chain) { return chain.frames.empty(); });
  };

  constexpr std::uint64_t kMaximumTurns = 200'000U;
  while (turn < kMaximumTurns) {
    deliver_due();
    if (!reference && perturbation.max_jitter > 0)
      clock.Advance(static_cast<Nanoseconds>(random.Below(static_cast<std::uint64_t>(perturbation.max_jitter) + 1U)));
    const bool worked = loop.Turn();
    ++turn;
    harvest();
    if (worked || !chains.empty())
      continue;
    if (run->tree_end().has_value())
      break;
    // Idle with nothing in flight: the next Program-clock deadline (a timer,
    // a loop's background cycle) is all that can wake the run.
    const auto next = loop.NextDeadline();
    if (!next.has_value()) {
      ADD_FAILURE() << program.name << " seed " << perturbation.seed.value_or(0U)
                    << ": the run is stuck: idle, nothing in flight, no deadline";
      break;
    }
    if (*next > clock.Now())
      clock.Advance(*next - clock.Now());
  }
  if (turn >= kMaximumTurns)
    ADD_FAILURE() << program.name << ": the run did not end within " << kMaximumTurns << " turns";
  record.turns = turn;
  record.tree_end = TreeEndText(observer.tree_end);
  for (const auto &[key, declaration] : rig.store->program().keys()) {
    static_cast<void>(declaration);
    const auto read = rig.store->Read(key);
    record.final_values[key] =
        std::holds_alternative<CanonicalValue>(read) ? Json(std::get<CanonicalValue>(read)) : "<unreadable>";
  }
  loop.CloseRun(7U);
  return record;
}

/// Lines of `actual` that differ from `expected` (for the failure message).
[[nodiscard]] inline std::string Diff(const std::vector<std::string> &expected, const std::vector<std::string> &actual) {
  std::ostringstream out;
  const std::size_t n = std::max(expected.size(), actual.size());
  for (std::size_t i = 0U; i < n; ++i) {
    const std::string e = i < expected.size() ? expected[i] : "<none>";
    const std::string a = i < actual.size() ? actual[i] : "<none>";
    if (e != a) {
      out << "  line " << i << "\n    reference: " << e << "\n    this seed: " << a << "\n";
      break;
    }
  }
  return out.str();
}

struct HarnessSummary {
  std::size_t distinct_interleavings{0U};
  std::uint64_t max_turns{0U};
  std::uint64_t frames{0U};
};

/// E1 and E2 over `seeds` seeds against the reference run.
inline HarnessSummary CheckProgram(const HarnessProgram &program, const std::uint64_t seeds,
                                   const std::uint64_t first_seed = 1U) {
  HarnessSummary summary;
  const RunRecord reference = RunOnce(program, Perturbation{std::nullopt, 0U, 0U, 0, 0U});
  EXPECT_TRUE(reference.e2_violations.empty())
      << program.name << " (reference): " << (reference.e2_violations.empty() ? "" : reference.e2_violations[0]);
  if (reference.tree_end != TreeEndText(program.expected_end)) {
    std::ostringstream lines;
    for (const auto &line : reference.merged)
      lines << "  " << line.substr(0U, 400U) << "\n";
    ADD_FAILURE() << program.name << " (reference): the tree ended " << reference.tree_end << ", expected "
                  << TreeEndText(program.expected_end) << "\n"
                  << lines.str();
  }
  for (const auto &[branch, expected] : program.expected_entries) {
    std::vector<std::string> entered;
    if (const auto found = reference.branches.find(branch); found != reference.branches.end())
      for (const auto &line : found->second)
        if (line.rfind("enter ", 0U) == 0U)
          entered.push_back(line.substr(6U, line.find('#') - 6U));
    EXPECT_EQ(entered, expected) << program.name << ": the leaves entered in branch " << branch;
  }
  std::set<std::vector<std::string>> interleavings{reference.merged};
  for (std::uint64_t seed = first_seed; seed < first_seed + seeds; ++seed) {
    const RunRecord run = RunOnce(program, Perturbation{seed});
    summary.max_turns = std::max(summary.max_turns, run.turns);
    summary.frames += run.frames_posted;
    interleavings.insert(run.merged);
    // E2: within each branch, tree order.
    for (const auto &violation : run.e2_violations)
      ADD_FAILURE() << program.name << " seed " << seed << ": " << violation;
    // E1: the per-branch record, the end and the final values are the reference's.
    EXPECT_EQ(run.tree_end, reference.tree_end) << program.name << " seed " << seed;
    EXPECT_EQ(run.final_values, reference.final_values) << program.name << " seed " << seed;
    std::set<std::string> names;
    for (const auto &[branch, lines] : reference.branches)
      names.insert(branch);
    for (const auto &[branch, lines] : run.branches)
      names.insert(branch);
    for (const auto &branch : names) {
      static const std::vector<std::string> kNone;
      const auto r = reference.branches.find(branch);
      const auto s = run.branches.find(branch);
      const auto &expected = r == reference.branches.end() ? kNone : r->second;
      const auto &actual = s == run.branches.end() ? kNone : s->second;
      EXPECT_EQ(actual, expected) << program.name << " seed " << seed << ": branch " << branch
                                  << " differs from the reference (E1)\n"
                                  << Diff(expected, actual);
    }
    // Same seed, same run.
    if (seed == first_seed) {
      const RunRecord again = RunOnce(program, Perturbation{seed});
      EXPECT_EQ(again.merged, run.merged) << program.name << ": seed " << seed << " is not reproducible";
      EXPECT_EQ(again.turns, run.turns) << program.name << ": seed " << seed << " is not reproducible";
    }
  }
  summary.distinct_interleavings = interleavings.size();
  if (program.expect_interleaving) {
    EXPECT_GT(summary.distinct_interleavings, 1U)
        << program.name << ": the seeds never changed the interleaving of its branches; the harness proves nothing";
  }
  return summary;
}

}  // namespace manyforge::program_engine::test::seeded
