#include "manyforge_program_engine/node_actions.hpp"

#include "manyforge_program_engine/pose_math.hpp"
#include "manyforge_program_engine/history_records.hpp"
#include "manyforge_program_engine/stop_outcome.hpp"
#include "node_action_base.hpp"
#include "operation_intent_in.hpp"

#include <manyforge_link_schema/blocking_pair.hpp>
#include <manyforge_content_identity/content_identity.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <vector>

namespace manyforge::program_engine {
namespace {

// ---------------------------------------------------------------------------
// Shared pieces.
// ---------------------------------------------------------------------------

constexpr std::string_view kQuerySchema = "manyforge.target_observation_query.v3";

/// The block of a node's own arena for an arm effect's views (RequestViews).
constexpr std::size_t kGapArenaBytes = 4096U;

[[nodiscard]] Nanoseconds Seconds(const double seconds) {
  const double ns = seconds * 1e9;
  if (!std::isfinite(ns) || ns <= 0.0)
    return 0;
  if (ns >= static_cast<double>(std::numeric_limits<Nanoseconds>::max() / 2))
    return std::numeric_limits<Nanoseconds>::max() / 2;
  return static_cast<Nanoseconds>(ns);
}

/// The binding's refusal (a ProductionPortError of the runner): the Program
/// input at `path` is refused with `problem`; `reason` when the refusal is
/// not the general binding one.
[[nodiscard]] NodeFailure Unbound(const std::string_view path, const ProblemKind problem,
                                  const ErrorReason reason = ErrorReason::binding_invalid) {
  link::ValidationProblemIn finding;
  finding.path = path;
  finding.problem = problem;
  link::ErrorDetailsOwnerStateIn details;
  details.problem = &finding;
  return TypedError::Encode(codes::kOwnerRequestFailed, reason, details);
}

[[nodiscard]] LeafStep Fail(NodeFailure failure) { return LeafStep::Failed(std::move(failure)); }

/// A stopped request's failure when a Program or collision Stop (or the
/// result) names its typed cause: that cause itself, its own code kept
/// (0.4.1 InterruptedReason); the engine's failure. Cold.
[[nodiscard]] NodeFailure StopCauseFailure(const link::LinkError &cause) {
  NodeFailure failure = TypedError::CopyOf(cause);
  failure.SetProducer(kEngineProducer);
  return failure;
}

/// A stopped request without a projected interrupted operation: its own
/// terminal error when it names one (its code kept, 0.4.1), else
/// `node_request_interrupted`. The engine's failure. Cold.
[[nodiscard]] NodeFailure UnprojectedInterruptFailure(const link::LinkError *terminal) {
  if (terminal == nullptr || View(terminal->code()).empty())
    return Failure(codes::kNodeRequestInterrupted, ErrorReason::request_interrupted);
  return StopCauseFailure(*terminal);
}

/// The member `name` of an object value (nullptr when `value` is no object):
/// Program values only (the store's keys).
[[nodiscard]] const CanonicalValue *Field(const CanonicalValue *value, const std::string_view name) {
  return value != nullptr && value->is_object() ? value->find_object_member(name) : nullptr;
}
/// A `{component_id, command_target_id}` Program value (the active TCP
/// entry's).
[[nodiscard]] intent::TargetReference TargetOf(const CanonicalValue *value) {
  return {TextOf(Field(value, "component_id")), TextOf(Field(value, "command_target_id"))};
}
/// A `{component_id, frame_id}` Program value (a TCP frame).
[[nodiscard]] intent::FrameReference FrameOf(const CanonicalValue *value) {
  return {TextOf(Field(value, "component_id")), TextOf(Field(value, "frame_id"))};
}
/// The same, authored (OD-493: typed parameters).
[[nodiscard]] intent::TargetReference TargetOf(const params::TargetReference &target) {
  return {target.component_id, target.command_target_id};
}
[[nodiscard]] intent::FrameReference FrameOf(const params::FrameReference &frame) {
  return {frame.component_id, frame.frame_id};
}
/// The request's element of a bound target.
[[nodiscard]] link::ElementIn ElementOf(const TargetBinding &target) {
  link::ElementIn element;
  element.component_id = target.component_id;
  element.command_target_id = target.command_target_id;
  return element;
}
/// A stored pose (`_pose3`, a Program value) as the operation's Pose, or its
/// problem.
[[nodiscard]] std::variant<intent::Pose, std::string> TypedPose(const CanonicalValue &pose) {
  auto parts = StoredPoseParts(pose);
  if (auto *problem = std::get_if<std::string>(&parts))
    return std::move(*problem);
  return IntentPose(std::get<PoseParts>(parts));
}
/// The same, authored (a pose literal or a sourced pose, typed).
[[nodiscard]] std::variant<intent::Pose, std::string> TypedPose(const params::InlineVector<double, 3> &position,
                                                                const params::PoseOrientation &orientation) {
  auto parts = StoredPoseParts(position, orientation);
  if (auto *problem = std::get_if<std::string>(&parts))
    return std::move(*problem);
  return IntentPose(std::get<PoseParts>(parts));
}
template <class AuthoredPose>
[[nodiscard]] std::variant<intent::Pose, std::string> TypedPose(const AuthoredPose &pose) {
  return TypedPose(pose.position_m, pose.orientation);
}

/// The participant's `action_span` (kernel_client.py `ActionSpan.as_request`;
/// attempt ids as text, P-21 (a)).
[[nodiscard]] intent::ActionSpan ActionSpan(const NodeAttempt &attempt, const std::string &span_id,
                                            const std::string &node_instance_id,
                                            const std::optional<std::uint64_t> parent) {
  return intent::ActionSpan{link::ActionSource::program_node,
                            span_id,
                            attempt.program_run_id,
                            node_instance_id,
                            span_id,
                            parent.has_value() ? std::optional<std::string>(std::to_string(*parent)) : std::nullopt};
}

/// The operation intent of one participant (production_ports.py
/// `_operation_intent` and `_phase_operation`, kernel_client.py
/// `_operation_wire`).
[[nodiscard]] intent::OperationIntent OperationIntent(const CapturedBinding &binding, const NodeAttempt &attempt,
                                                      const std::string &request_key, const TargetBinding &target,
                                                      std::string_view capability, intent::OperationPayload payload,
                                                      intent::ActionSpan action_span) {
  return OperationOf(binding, request_key, attempt.program_run_id,
                     intent::OperationIntentParticipant{
                         {target.component_id, target.command_target_id},
                         std::string(capability),
                         std::move(action_span),
                         std::move(payload),
                         intent::NodeAddress{attempt.node_attempt_id, attempt.node_instance_id}});
}

/// A node's own operation (`_start`): its span is the attempt.
[[nodiscard]] intent::OperationIntent NodeOperation(const CapturedBinding &binding, const NodeAttempt &attempt,
                                                    const std::string &request_key, const TargetBinding &target,
                                                    std::string_view capability, intent::OperationPayload payload) {
  return OperationIntent(binding, attempt, request_key, target, capability, std::move(payload),
                         ActionSpan(attempt, std::to_string(attempt.node_attempt_id),
                                    attempt.node_instance_id, std::nullopt));
}

/// The value of a gripper position, in its own unit.
[[nodiscard]] double PositionValue(const intent::CoordinatePosition &position) {
  if (const auto *angular = std::get_if<intent::AngularPosition>(&position))
    return angular->value_rad;
  return std::get<intent::LinearPosition>(position).value_m;
}

/// `_named_gripper_position` / the requested position: a named preset is
/// the descriptor's alias, anything else is the authored position
/// (`coordinate_position`). OD-493: the reader admits only the open and
/// closed aliases and the two units, so only an absent position and an
/// alias the descriptor does not resolve are left to refuse.
[[nodiscard]] std::variant<intent::CoordinatePosition, NodeFailure> GripperPosition(
    const GripperBinding &gripper, const std::optional<params::CoordinatePositionParameter> &position) {
  if (!position.has_value())
    return Unbound("position", ProblemKind::wrong_type);
  if (const auto *angular = std::get_if<params::AngularPosition>(&position->value))
    return intent::CoordinatePosition(intent::AngularPosition{angular->value_rad});
  if (const auto *linear = std::get_if<params::LinearPosition>(&position->value))
    return intent::CoordinatePosition(intent::LinearPosition{linear->value_m});
  const std::string_view name =
      link::EnumNameGripperNamedPreset(std::get<params::CoordinatePositionParameterNamedPreset>(position->value).name);
  const auto found = gripper.named_positions.find(name);
  if (found == gripper.named_positions.end())
    return Failure(codes::kOwnerRequestFailed, ErrorReason::gripper_preset_invalid);
  return found->second;
}

/// The servo `capability_command` payload (production_ports.py
/// `_gripper_payload`) of a resolved position; `effort` the authored
/// `coordinate_effort_limit` (absent: none).
[[nodiscard]] intent::CapabilityCommandPayload ServoPayload(const GripperBinding &gripper,
                                                            intent::CoordinatePosition position,
                                                            const std::optional<params::CoordinateEffort> &effort,
                                                            const double completion_timeout_s,
                                                            const double command_duration_s,
                                                            const bool wait_for_duration,
                                                            const params::PartHeld *range = nullptr) {
  std::optional<intent::CoordinateEffort> max_effort;
  if (effort.has_value()) {
    if (const auto *angular = std::get_if<params::AngularEffort>(&effort->value))
      max_effort = intent::AngularEffort{angular->value_nm};
    else
      max_effort = intent::LinearEffort{std::get<params::LinearEffort>(effort->value).value_n};
  }
  std::optional<intent::PartHeldRange> held;
  if (range)
    held = intent::PartHeldRange{range->min_position, range->max_position, range->expected_position};
  std::vector<intent::CommandOption> caller_options{{"command_duration_s", std::nullopt, command_duration_s}};
  if (wait_for_duration)
    caller_options.push_back({"wait_for_duration", true, std::nullopt});
  return intent::CapabilityCommandPayload{gripper.command_schema_id,
                                          gripper.command_schema_revision,
                                          intent::GripperPositionCommandValue{std::move(position), max_effort, held},
                                          completion_timeout_s,
                                          std::move(caller_options)};
}

/// The Mock lane's input script of an I/O node or an interrupt move (O4):
/// the request's `mock_simulation` member, its rows sorted by signal, with
/// the node's start index; null off the Mock lane or without rows. Its views
/// are made in `arena` and point into `rows` and `index` (the caller's
/// storage for the decimal start index): valid until the request is sent.
[[nodiscard]] const link::MockIoNodeStartIn *MockScript(
    link_input::Arena &arena, const std::optional<std::vector<params::MockSignalSimulation>> &rows,
    NodeCarry &carry, const NodeAttempt &attempt, const CapturedBinding &binding, const bool mock_lane) {
  // Off the Mock lane authored rows are ignored and the node runs normally:
  // today's host acknowledges such a start with every row `inactive`
  // (host_io_signal_runtime.hpp, `profile != "mock"`), so the runner's script
  // never changed a non-Mock input.
  if (!mock_lane || !rows.has_value() || rows->empty())
    return nullptr;
  // Sorted by (component_id, signal_name); an omitted `change` is an
  // explicit null (production_ports.py `mock_simulation.request`).
  std::vector<const params::MockSignalSimulation *> sorted;
  sorted.reserve(rows->size());
  for (const auto &row : *rows)
    sorted.push_back(&row);
  std::stable_sort(sorted.begin(), sorted.end(), [](const auto *a, const auto *b) {
    return std::tie(a->signal.component_id, a->signal.signal_name) <
           std::tie(b->signal.component_id, b->signal.signal_name);
  });
  auto *signals = arena.Make<link::MockSignalRowIn>(sorted.size());
  for (std::size_t i = 0U; i < sorted.size(); ++i) {
    const params::MockSignalSimulation &row = *sorted[i];
    auto *signal = arena.Make<link::SignalReferenceIn>(1U);
    signal->component_id = row.signal.component_id;
    signal->signal_name = row.signal.signal_name;
    signals[i].signal = signal;
    signals[i].start_value = row.start_value;
    if (row.change.has_value()) {
      auto *change = arena.Make<link::MockSignalChangeIn>(1U);
      change->after_ms = row.change->after_ms;
      change->value = row.change->value;
      signals[i].change = change;
    }
  }
  ++carry.mock_start_index;
  // Today's `start_mock_io_node_simulation` request: the node attempt's
  // occurrence, its decimal start index (a new one per attempt) and rows.
  auto *script = arena.Make<link::MockIoNodeStartIn>(1U);
  script->schema_version = link::MockIoNodeStartSchema::v3;
  script->program_binding_id = binding.program_binding_id();
  script->claim_generation = binding.claim_generation();
  script->program_run_id = attempt.program_run_id;
  script->node_instance_id = attempt.node_instance_id;
  script->node_attempt_id = attempt.node_attempt_id;
  script->node_start_index = arena.Decimal(static_cast<std::int64_t>(carry.mock_start_index));
  script->signals = {signals, sorted.size()};
  return script;
}

// --- The Program-value edge (OD-493): a typed parameter that becomes a
// Program value (a key written, a comparison's operand) is written here as
// the store's value, and a Program value's frame is read here as the typed
// form the binding takes. ---

/// A number as a Program value (a CanonicalValue holds no -0.0).
[[nodiscard]] CanonicalValue Real(const double value) { return CanonicalValue(value == 0.0 ? 0.0 : value); }

/// A Program value's `frame_ref` (a stored pose key's) as the typed frame
/// the binding resolves: the form checks and texts of 0.4.1's binding
/// (`_frame_reference`); the binding keeps the rest (the frame bound,
/// non-empty and bounded text).
[[nodiscard]] std::variant<params::PoseFrameRef, NodeFailure> FrameRefOf(const CanonicalValue *frame,
                                                                       const std::string_view field) {
  const std::string at(field);
  if (frame == nullptr || !frame->is_object())
    return Unbound(at, ProblemKind::wrong_type);
  const auto names = [](const CanonicalValue &value) {
    std::vector<std::string_view> found;
    for (const auto &[name, member] : value.as_object()) {
      static_cast<void>(member);
      found.push_back(name);
    }
    std::sort(found.begin(), found.end());
    return found;
  };
  const auto has_exactly = [&names](const CanonicalValue &value, std::initializer_list<std::string_view> wanted) {
    std::vector<std::string_view> expected(wanted);
    std::sort(expected.begin(), expected.end());
    return names(value) == expected;
  };
  const std::string_view kind = TextView(frame->find_object_member("kind"));
  params::PoseFrameRef typed;
  if (kind == "cell_frame" && has_exactly(*frame, {"kind"})) {
    typed.value = params::CellFrameReference{};
    return typed;
  }
  if (kind == "scene_resource" && has_exactly(*frame, {"kind", "scene_resource_id"})) {
    typed.value = params::SceneResourceReference{TextOf(frame->find_object_member("scene_resource_id"))};
    return typed;
  }
  if (kind == "target_frame" && has_exactly(*frame, {"kind", "frame"})) {
    const CanonicalValue &reference = *frame->find_object_member("frame");
    if (!reference.is_object())
      return Unbound(at + ".frame", ProblemKind::wrong_type);
    if (!has_exactly(reference, {"component_id", "frame_id"}))
      return Unbound(at, ProblemKind::mismatch);
    typed.value = params::ComponentFrameReference{
        {TextOf(reference.find_object_member("component_id")), TextOf(reference.find_object_member("frame_id"))}};
    return typed;
  }
  return Unbound(at, ProblemKind::unsupported);
}


/// The I/O element of a signal's device.
[[nodiscard]] link::ElementIn IoElement(const std::string_view component_id) {
  link::ElementIn element;
  element.component_id = component_id;
  return element;
}

// --- Comparison (nodes/logic.py `comparison_supported`, `compare_values`). ---

/// Two Program values alike, objects member by member in any order (a
/// tcp_entry mirrored from F7 and an authored one); allocates nothing.
[[nodiscard]] bool SameValue(const CanonicalValue &a, const CanonicalValue &b) {
  if (!a.is_object() || !b.is_object())
    return a == b;
  const auto &left = a.as_object();
  const auto &right = b.as_object();
  if (left.size() != right.size())
    return false;
  for (const auto &[name, value] : left) {
    const CanonicalValue *other = b.find_object_member(name);
    if (other == nullptr || !SameValue(value, *other))
      return false;
  }
  return true;
}

/// A comparison the key's type or the operand cannot make: the node
/// parameter that named it and the finding there (OD-516 (3.1)).
struct ComparisonProblem {
  std::string_view parameter;
  ProblemKind problem;
};

/// `program_node_failed` `reason` with the problem at the node's parameter
/// `parameter`; `key` when the failure names the Program key it read.
[[nodiscard]] NodeFailure ProgramNodeFailure(const std::string_view node_id, const ErrorReason reason,
                                             const std::string_view parameter, const ProblemKind problem,
                                             const std::optional<std::string_view> &key = std::nullopt) {
  const std::string path = "node[" + std::string(node_id) + "].parameters." + std::string(parameter);
  link::ValidationProblemIn finding;
  finding.path = path;
  finding.problem = problem;
  link::ErrorDetailsProgramNodeIn details;
  if (key.has_value())
    details.key = *key;
  details.problem = &finding;
  return TypedError::Encode(codes::kProgramNodeFailed, reason, details);
}

/// OD-493: the reader admits only the six operators, so 0.4.1's refusal
/// "operator '<op>' is unsupported" cannot arrive. `entry_keys`: the wait
/// compares an active-TCP (`tcp_entry`) key too, with == and != only
/// (OD-499 (62) B3, OD-422 (2): evaluated on the pushed F7 mirror).
[[nodiscard]] std::variant<bool, ComparisonProblem> Compare(const std::string_view type,
                                                           const CanonicalValue &actual,
                                                           const link::ComparisonOperator op,
                                                           const CanonicalValue &expected,
                                                           const std::optional<double> tolerance,
                                                           const bool entry_keys = false) {
  using Op = link::ComparisonOperator;
  const bool numeric = type == "int64" || type == "float64";
  const bool equality = op == Op::eq || op == Op::ne;
  if (entry_keys && type == "tcp_entry") {
    if (!equality)
      return ComparisonProblem{"operator", ProblemKind::not_allowed};
    if (tolerance.has_value())
      return ComparisonProblem{"tolerance", ProblemKind::not_allowed};
    if (!actual.is_object() || !expected.is_object())
      return ComparisonProblem{"value", ProblemKind::wrong_type};
    return SameValue(actual, expected) == (op == Op::eq);
  }
  if (type != "bool" && type != "float64" && type != "int64" && type != "string")
    return ComparisonProblem{"value", ProblemKind::not_allowed};
  if (!numeric && !equality)
    return ComparisonProblem{"operator", ProblemKind::not_allowed};
  if (tolerance.has_value() && (!numeric || !equality))
    return ComparisonProblem{"tolerance", ProblemKind::not_allowed};
  if (!numeric) {
    const bool same = type == "bool" ? actual.is_bool() && expected.is_bool()
                                     : actual.is_string() && expected.is_string();
    if (!same)
      return ComparisonProblem{"value", ProblemKind::wrong_type};
    return (actual == expected) == (op == Op::eq);
  }
  if (!actual.is_number() || !expected.is_number())
    return ComparisonProblem{"value", ProblemKind::not_finite};
  const double a = actual.as_number();
  const double b = expected.as_number();
  if (type == "int64" && (!IsExactInteger(actual) || !IsExactInteger(expected)))
    return ComparisonProblem{"value", ProblemKind::wrong_type};
  if (equality) {
    const bool equal = tolerance.has_value() ? std::fabs(a - b) <= *tolerance : a == b;
    return equal == (op == Op::eq);
  }
  switch (op) {
    case Op::lt:
      return a < b;
    case Op::le:
      return a <= b;
    case Op::gt:
      return a > b;
    default:
      return a >= b;
  }
}

// ---------------------------------------------------------------------------
// Engine-local kinds (E4: L).
// ---------------------------------------------------------------------------

/// A node of a committed gap (model §2.5): what A's commit gave it, taken
/// once when the tree passes it (leaf.hpp CommitPass); the carry is cleared.
[[nodiscard]] std::optional<CommitPass> TakeCommitPass(NodeCarry &carry) {
  std::optional<CommitPass> pass = std::move(carry.commit_pass);
  carry.commit_pass.reset();
  return pass;
}

/// The value a `confirm_at_blend` node is recorded with when the tree
/// passes it at A's commit (model §2.5; §2.10: a decision is recorded once,
/// with one value): the value confirmed when B was sent. Nullopt: none; the
/// node is evaluated at its entry. Any commit pass is cleared.
[[nodiscard]] std::optional<std::variant<bool, CanonicalValue>> TakeConfirmedValue(NodeCarry &carry) {
  if (auto pass = TakeCommitPass(carry); pass.has_value() && pass->kind == GapMemberKind::kConfirmed)
    return std::move(pass->confirmed);
  return std::nullopt;
}

/// A `decide_ahead` decision's result (model §2.4), recorded when the tree
/// passes the node, at the commit or at the stop; taken once (the carry and
/// a commit pass that passed it are cleared). Nullopt: none held.
[[nodiscard]] std::optional<LeafStep> TakeAheadStep(NodeCarry &carry) {
  if (!carry.ahead.has_value() || !carry.ahead->step.has_value())
    return std::nullopt;
  std::optional<LeafStep> step = std::move(carry.ahead->step);
  carry.ahead.reset();
  if (carry.commit_pass.has_value() && carry.commit_pass->kind == GapMemberKind::kDecidedAhead)
    carry.commit_pass.reset();
  return step;
}

/// A check's result from a taken value (a decision's value is its result).
[[nodiscard]] std::optional<bool> DecidedResult(const std::optional<std::variant<bool, CanonicalValue>> &value) {
  if (!value.has_value())
    return std::nullopt;
  if (const bool *result = std::get_if<bool>(&*value))
    return *result;
  const CanonicalValue &read = std::get<CanonicalValue>(*value);
  return read.is_bool() ? std::optional<bool>(read.as_bool()) : std::nullopt;
}

/// A kind whose value can be taken ahead (D24; model §2.4): its one read is
/// sent when the value is taken (NodeActionFactory::TakeAhead, the node's
/// own Begin under its reserved attempt) and its answer judged when the tree
/// passes the node, as on its arrival (the read is not sent again).
class AheadAction : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  /// Whether the node's read was taken ahead and answered (SendOrReplay
  /// judges that answer and sends nothing).
  [[nodiscard]] bool Replays() const { return carry_.ahead.has_value() && !carry_.ahead->answer.empty(); }
  /// Whether the node's read was taken ahead (answered or still in flight,
  /// OD-627): nothing it builds now is sent.
  [[nodiscard]] bool ReadTaken() const {
    return carry_.ahead.has_value() && (!carry_.ahead->answer.empty() || carry_.ahead->read.has_value());
  }
  /// The node's one read: its answer taken ahead judged now, else sent now.
  LeafStep SendOrReplay(LeafContext &context, const OutgoingRequest &request) {
    // OD-627: one read. A read refused when taken ahead is the node's
    // result; one still in flight is the node's: it waits for that answer
    // (the request it built now is the same one; nothing is sent).
    if (auto held = TakeAheadStep(carry_))
      return std::move(*held);
    if (carry_.ahead.has_value() && carry_.ahead->read.has_value()) {
      const RequestRef sent = *carry_.ahead->read;
      carry_.ahead.reset();
      if (carry_.commit_pass.has_value() && carry_.commit_pass->kind == GapMemberKind::kDecidedAhead)
        carry_.commit_pass.reset();
      return AwaitSent(sent, request);
    }
    if (Replays()) {
      const std::string answer = std::move(carry_.ahead->answer);
      const LinkId link = carry_.ahead->answer_link;
      carry_.ahead.reset();
      if (carry_.commit_pass.has_value() && carry_.commit_pass->kind == GapMemberKind::kDecidedAhead)
        carry_.commit_pass.reset();
      if (const auto frame = LinkFrame::Of(link, answer); frame.has_value()) {
        LatchResult(context, *frame);
        return OnResult(context);
      }
    }
    carry_.ahead.reset();
    return SendAndWait(context, request);
  }
};

/// `timer` (v2_pure.py ProgramTimer): a Program-clock deadline; held time
/// paused (`duration_while_held: pause`) or counted.
class TimerAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    const auto &p = Params<params::TimerParameters>();
    duration_ = Seconds(p.duration_s.value_or(0.0));
    pause_ = p.duration_while_held != link::WhileHeldTime::count;
    if (TimeLimitReached(context, duration_, pause_))
      return LeafStep::Succeeded();
    return Waiting();
  }
  LeafStep OnResult(LeafContext &) override { return Waiting(); }
  LeafStep OnOther(LeafContext &context, const RunEvent &event) override {
    if (std::holds_alternative<DeadlineReached>(event) && TimeLimitReached(context, duration_, pause_)) {
      // OD-673: History compares it (its resolved duration) and counts it
      // when unchanged, unless a Halt or a Stop's hold held it (RunOwner).
      history_facts_.timed_wait_completed = true;
      return LeafStep::Succeeded();
    }
    return Waiting();
  }

 private:
  Nanoseconds duration_{0};
  bool pause_{true};
};

/// `logic.check_condition` (v2_pure.py LogicCheckCondition; logic.py
/// `boolean_condition_matches`: only a boolean true is true).
class CheckConditionAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &) override {
    // S5.2: a value confirmed at A's commit, or the result taken ahead.
    const auto decided = DecidedResult(TakeConfirmedValue(carry_));
    if (auto step = TakeAheadStep(carry_))
      return std::move(*step);
    if (decided.has_value() ? *decided : Params<params::LogicCheckConditionParameters>().condition.value_or(false))
      return LeafStep::Succeeded();
    return Fail(PlainFailure(ErrorReason::condition_false));
  }
  LeafStep OnResult(LeafContext &) override { return Waiting(); }
};

/// The comparison of `logic.check_value` and `logic.wait_for_value`: the
/// key's declared type and the operand as Program values.
struct ComparisonInputs {
  std::string key;
  std::string type;
  link::ComparisonOperator op{link::ComparisonOperator::eq};
  CanonicalValue value;
  std::optional<double> tolerance;
};

template <class Parameters>
[[nodiscard]] ComparisonInputs ComparisonOf(const Parameters &p, const ValueStore &store) {
  ComparisonInputs inputs;
  inputs.key = p.key.value_or(std::string());
  const KeyDeclaration *declaration = store.program().Find(inputs.key);
  inputs.type = declaration != nullptr ? declaration->type : std::string();
  inputs.op = p.operator_.value_or(link::ComparisonOperator::eq);
  inputs.value = p.value.has_value() ? ProgramValueJson(*p.value) : CanonicalValue();
  inputs.tolerance = p.tolerance;
  return inputs;
}

/// The input views of a comparison as a host condition (contract §5.4
/// `watch_value`, §3.4 `confirm[]` key source).
struct ConditionViews {
  link::BoolValueIn flag;
  link::Int64ValueIn integer;
  link::Float64ValueIn real;
  link::TextValueIn text;
  link::WatchValueConditionIn condition;
};

/// `comparison` as the host's condition {operator, value, tolerance}: the
/// operand's arm is the key's declared type (the caller checked that the
/// value is one of it). Views into `views` and `comparison`.
const link::WatchValueConditionIn &ConditionIn(const ComparisonInputs &comparison, ConditionViews &views) {
  views.condition = link::WatchValueConditionIn{};
  views.condition.operator_ = comparison.op;
  views.condition.tolerance = comparison.tolerance;
  const CanonicalValue &value = comparison.value;
  if (comparison.type == "bool") {
    views.flag.value = value.as_bool();
    views.condition.value = {link::ComparisonValue::bool_value, &views.flag};
  } else if (comparison.type == "int64") {
    views.integer.value = static_cast<std::int64_t>(value.as_number());
    views.condition.value = {link::ComparisonValue::int64_value, &views.integer};
  } else if (comparison.type == "float64") {
    views.real.value = value.as_number();
    views.condition.value = {link::ComparisonValue::float64_value, &views.real};
  } else {
    views.text.value = value.as_string();
    views.condition.value = {link::ComparisonValue::text_value, &views.text};
  }
  return views.condition;
}

/// `logic.check_value`'s comparison of the key's read `actual` (null: no
/// value): the check's result, or its typed failure.
[[nodiscard]] std::variant<bool, NodeFailure> CheckValueVerdict(const std::string_view node_id,
                                                                const params::LogicCheckValueParameters &p,
                                                                const ValueStore &store,
                                                                const CanonicalValue *actual) {
  const auto inputs = ComparisonOf(p, store);
  if (actual == nullptr)
    return ProgramNodeFailure(node_id, ErrorReason::comparison_failed, "key", ProblemKind::missing, inputs.key);
  const auto matched = Compare(inputs.type, *actual, inputs.op, inputs.value, inputs.tolerance);
  if (const auto *problem = std::get_if<ComparisonProblem>(&matched))
    return ProgramNodeFailure(node_id, ErrorReason::comparison_failed, problem->parameter, problem->problem,
                              inputs.key);
  return std::get<bool>(matched);
}

/// `logic.check_value` (v2_pure.py LogicCheckValue): the key read in the
/// attempt's snapshot (its parameter `key` is a blackboard read).
class CheckValueAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &) override {
    // S5.2: a value confirmed at A's commit, or the result taken ahead.
    const auto decided = DecidedResult(TakeConfirmedValue(carry_));
    if (auto step = TakeAheadStep(carry_))
      return std::move(*step);
    if (decided.has_value())
      return *decided ? LeafStep::Succeeded() : Fail(PlainFailure(ErrorReason::value_mismatch));
    auto verdict = CheckValueVerdict(node_id(), Params<params::LogicCheckValueParameters>(), store(), Read("key"));
    if (auto *failure = std::get_if<NodeFailure>(&verdict))
      return Fail(std::move(*failure));
    if (std::get<bool>(verdict))
      return LeafStep::Succeeded();
    return Fail(PlainFailure(ErrorReason::value_mismatch));
  }
  LeafStep OnResult(LeafContext &) override { return Waiting(); }
};

/// O9: the published key write GapMemberOf prepared at the arm (none
/// otherwise); taken once.
std::optional<PreparedWrite> TakeGapWrite(NodeCarry &carry);

/// `logic.set_value` (v2_pure.py LogicSetValue; D23): the key is written at
/// the result; through the host's answer when a host rule reads it (then C).
class SetValueAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    // An engine-local node of a committed gap runs here, on A's commit
    // result, in tree order (contract §3.4). A published write the arm
    // carried (O9) was sent at the commit: it is written now; its
    // publication's answer goes to the publisher (GapAnswerOf).
    const auto pass = TakeCommitPass(carry_);
    if (auto write = TakeGapWrite(carry_)) {
      if (pass.has_value() && pass->sent.has_value()) {
        if (auto failure = store().CommitAtResult(std::move(*write)))
          return Fail(std::move(*failure));
        return LeafStep::Succeeded();
      }
      store().Abandon(*write);  // armed, not committed: written as on any entry
    }
    const auto &p = Params<params::LogicSetValueParameters>();
    return Finish(context, LeafStep::Succeeded(),
                  {KeyWrite{p.key.value_or(std::string()),
                            p.value.has_value() ? ProgramValueJson(*p.value) : CanonicalValue()}});
  }
  LeafStep OnResult(LeafContext &) override { return Waiting(); }
};

/// The host-written keys a wait is evaluated at (contract §3.1:
/// `watch_value` to the rules element for `interrupt_state.<rule>`). The
/// active TCP key and a grasp-lost key are not: the run owner writes them
/// into the store from every pushed F7 and carried-object-lost fact, in
/// arrival order (OD-406 inputs), and the store's watch evaluates each write
/// and keeps a met condition (OD-422 (2)).
[[nodiscard]] bool HostWatched(const std::string &key) { return IsInterruptStateKey(key); }

/// `logic.wait_for_value` (v2_pure.py LogicWaitForValue; D8): evaluated at
/// the value's writer, kept when met and pushed; a missing key waits. The
/// optional `timeout_s` counts from the node's Start (R7), held time paused
/// or counted per `timeout_while_held`.
class WaitForValueAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;
  ~WaitForValueAction() override {
    if (watch_.has_value())
      store().Unwatch(*watch_);
  }

 protected:
  LeafStep Begin(LeafContext &context) override {
    // S5.2 (spec 420 §9.2): confirmed met when B was sent, it has passed.
    if (DecidedResult(TakeConfirmedValue(carry_)).value_or(false))
      return LeafStep::Succeeded();
    const auto &p = Params<params::LogicWaitForValueParameters>();
    comparison_ = ComparisonOf(p, store());
    const auto supported = Supported();
    if (const auto *problem = std::get_if<ComparisonProblem>(&supported))
      return Fail(ProgramNodeFailure(node_id(), ErrorReason::comparison_failed, problem->parameter,
                                     problem->problem, comparison_.key));
    if (p.timeout_s.has_value())
      timeout_ = Seconds(*p.timeout_s);
    pause_ = p.timeout_while_held != link::WhileHeldTime::count;
    if (timeout_.has_value() && TimeLimitReached(context, *timeout_, pause_))
      return Fail(TimedOut());
    return Arm(context);
  }

  /// OD-423: a wait pauses with a Halt and is evaluated again on the current
  /// value at the resume (a level wait: met now completes it).
  bool PausesWithHalt() const override { return true; }

  /// v2_pure.py's feedback: the key did not match within `timeout_s`.
  [[nodiscard]] NodeFailure TimedOut() const {
    link::ErrorDetailsProgramNodeIn details;
    details.key = comparison_.key;
    details.timeout_s = Params<params::LogicWaitForValueParameters>().timeout_s.value_or(0.0);
    return TypedError::Encode(codes::kProgramNodeFailed, ErrorReason::wait_timed_out, details);
  }
  LeafStep ResumeAfterHalt(LeafContext &context) override {
    DropWatchReports();  // 0.4.1 DropHaltReports
    if (matched_ || timed_out_ || ending())
      return Watching();
    if (watch_.has_value()) {
      store().Unwatch(*watch_);
      watch_.reset();
      return Arm(context);
    }
    if (request().has_value()) {
      // The paused host watch is cancelled as bookkeeping; a new one is
      // evaluated at the host on the current value (R7: a level already met
      // is matched right after its `accepted`).
      CancelHostWatch(context);
      ForgetRequest();
      return Arm(context);
    }
    return Watching();
  }

 private:
  /// The watch on the current value: at the host for its keys, else in the
  /// store (evaluated at once on the value now, then at each write).
  LeafStep Arm(LeafContext &context) {
    if (HostWatched(comparison_.key)) {
      // Contract §5.4: `watch_value` {key, condition {operator, value,
      // tolerance}, trigger}. The operand's arm is the key's declared type
      // (Supported() checked that the value is one of it).
      ConditionViews condition;
      link::WatchValueMembersIn members;
      members.key = comparison_.key;
      members.condition = &ConditionIn(comparison_, condition);
      members.trigger = link::WatchTrigger::level;
      OutgoingRequest request;
      request.frame = OutgoingRequest::L1{{}, {link::L1Request::rules_watch_value, &members}};
      return SendAndWait(context, request);
    }
    const ComparisonInputs comparison = comparison_;
    auto watch = store().Watch(
        comparison_.key,
        [comparison, node = std::string(node_id()), waits = services().waits, attempt = attempt_](
            const ValueObservation &seen) -> std::variant<bool, NodeFailure> {
          if (waits != nullptr && !seen.failure.has_value()) {  // the read, for display
            WaitObservation observed;
            observed.key = comparison.key;
            observed.value = seen.value;
            waits->Observed(attempt, std::move(observed));
          }
          if (seen.failure.has_value())
            return *seen.failure;
          if (!seen.value.has_value())
            return false;  // A key without a value keeps the wait waiting.
          const auto matched = Compare(comparison.type, *seen.value, comparison.op,
                                       comparison.value, comparison.tolerance, true);
          if (const auto *problem = std::get_if<ComparisonProblem>(&matched))
            return ProgramNodeFailure(node, ErrorReason::comparison_failed, problem->parameter,
                                      problem->problem, comparison.key);
          return std::get<bool>(matched);
        });
    if (auto *failure = std::get_if<ReadFailure>(&watch))
      return Fail(ReadFailureOf(*failure));
    watch_ = std::get<ValueWatchId>(watch);
    return Watching();
  }

  /// The host watch's `cancel` after the result (bookkeeping).
  void CancelHostWatch(LeafContext &context) {
    link::CancelMembersIn members;
    members.target_request_id = request()->request_id;
    OutgoingRequest cancel;
    cancel.frame = OutgoingRequest::L1{{}, {link::L1Request::rules_cancel, &members}};
    AfterResult(context, cancel);
  }

 protected:
  LeafStep OnResult(LeafContext &) override {
    // The host watch's result after its release: a match crossing the
    // release is the real result (ordering R7).
    if (matched_)
      return LeafStep::Succeeded();
    if (refused() != nullptr)
      return Fail(RefusalOf(latches_.request_refusal));
    if (timed_out_)
      return Fail(TimedOut());
    // A watch's result carries no operation and no terminal error (l1_values
    // WatchValueResult): 0.4.1's InterruptedReason gave this.
    return LeafStep::Interrupted(Failure(codes::kNodeRequestInterrupted, ErrorReason::wait_released));
  }

  LeafStep OnRequestFact(LeafContext &context, const link::L1Fact fact, const FactSlot) override {
    if (fact != link::L1Fact::watch_matched)
      return Waiting();
    matched_ = true;
    if (ending() || timed_out_)
      return Waiting();  // The release's result follows (R7).
    CancelHostWatch(context);
    return LeafStep::Succeeded();
  }

  LeafStep OnOther(LeafContext &context, const RunEvent &event) override {
    if (const auto *met = std::get_if<ValueMet>(&event); met != nullptr && watch_ == met->watch_id) {
      store().Unwatch(*watch_);
      watch_.reset();
      if (met->failure.has_value())
        return Fail(*met->failure);
      return LeafStep::Succeeded();
    }
    if (std::holds_alternative<DeadlineReached>(event) && timeout_.has_value() && !timed_out_ &&
        TimeLimitReached(context, *timeout_, pause_)) {
      timed_out_ = true;
      if (watch_.has_value()) {
        store().Unwatch(*watch_);
        watch_.reset();
        return Fail(TimedOut());
      }
      if (!SendCancel(context))
        return Fail(TimedOut());
    }
    return Watching();
  }

  EndResult OnEnd(LeafContext &context) override {
    if (watch_.has_value()) {
      store().Unwatch(*watch_);
      watch_.reset();
      return EndResult::Ended();
    }
    return ActionBase::OnEnd(context);
  }
  LeafStep Unchanged() const override { return Watching(); }

 private:
  [[nodiscard]] std::variant<bool, ComparisonProblem> Supported() const {
    const CanonicalValue probe = comparison_.value;
    return Compare(comparison_.type, probe, comparison_.op, comparison_.value, comparison_.tolerance, true);
  }
  [[nodiscard]] LeafStep Watching() const {
    if (!watch_.has_value())
      return Waiting();
    Wait wait = Wait::ForValue(*watch_);
    if (deadline().has_value())
      wait = wait.Or(Wait::Until(*deadline()));
    return LeafStep::Running(wait);
  }

  ComparisonInputs comparison_;
  std::optional<ValueWatchId> watch_;
  std::optional<Nanoseconds> timeout_;
  bool pause_{true};
  bool matched_{false};
  bool timed_out_{false};
};

/// The geometry kinds (v2_pure.py GeometryCheckPoseDistance,
/// GeometryOffsetPose, GeometryCheckPoseBounds; nodes/geometry.py): engine
/// arithmetic, after one frame transform when the frames differ (the
/// runner's `_expressed_in`, production_ports.py `express_pose`). The
/// distance's poses are Program values (two keys read); the bounds' and the
/// offset's are authored (typed).
class GeometryAction final : public AheadAction {
 public:
  using AheadAction::AheadAction;

 protected:
  LeafStep Begin(LeafContext &context) override {
    if (auto step = TakeAheadStep(carry_))  // a check decided ahead (D24)
      return std::move(*step);
    static_cast<void>(TakeCommitPass(carry_));  // engine-local in a committed gap
    if (kind() == link::NodeParameters::geometry_check_pose_distance) {
      const CanonicalValue *a = Read("pose_key_a");
      const CanonicalValue *b = Read("pose_key_b");
      if (a == nullptr || b == nullptr || !a->is_object())
        return Fail(PlainFailure(ErrorReason::pose_snapshot_absent));
      first_ = a;
      second_ = b;
      const CanonicalValue *frame = a->find_object_member("frame_ref");
      const CanonicalValue target = frame != nullptr ? *frame : CanonicalValue();
      const CanonicalValue *own = b->is_object() ? b->find_object_member("frame_ref") : nullptr;
      if (own != nullptr && *own == target)
        return DecideDistance(nullptr);
      auto wire = TypedPose(*b);
      if (std::holds_alternative<std::string>(wire))
        return Fail(PlainFailure(Feedback()));
      auto source = FrameRefOf(own, "pose.frame_ref");
      if (auto *failure = std::get_if<NodeFailure>(&source))
        return Fail(std::move(*failure));
      auto source_bound = binding().Frame(std::get<params::PoseFrameRef>(source), "pose.frame_ref");
      if (auto *failure = std::get_if<NodeFailure>(&source_bound))
        return Fail(std::move(*failure));
      auto target_ref = FrameRefOf(frame != nullptr ? frame : &target, "target_frame");
      if (auto *failure = std::get_if<NodeFailure>(&target_ref))
        return Fail(std::move(*failure));
      auto target_bound = binding().Frame(std::get<params::PoseFrameRef>(target_ref), "target_frame");
      if (auto *failure = std::get_if<NodeFailure>(&target_bound))
        return Fail(std::move(*failure));
      return SendTransform(context, std::get<intent::Pose>(wire), std::get<intent::MotionReference>(source_bound),
                           std::get<intent::MotionReference>(target_bound));
    }
    if (kind() == link::NodeParameters::geometry_check_pose_bounds) {
      const auto &p = Params<params::GeometryCheckPoseBoundsParameters>();
      if (!p.pose.has_value() || !p.frame_ref.has_value())
        return Fail(PlainFailure(ErrorReason::pose_bounds_input_absent));
      if (p.pose->frame_ref == *p.frame_ref)
        return DecideBounds(p.pose->position_m);
      return Express(context, TypedPose(*p.pose), p.pose->frame_ref, *p.frame_ref);
    }
    // geometry.offset_pose: the offset's axes are `offset_frame`'s, read in
    // the pose's frame (an identity pose of offset_frame expressed there).
    const auto &p = Params<params::GeometryOffsetPoseParameters>();
    if (!p.pose.has_value())
      return Fail(PlainFailure(ErrorReason::pose_offset_input_absent));
    if (!p.offset_frame.has_value())
      return DecideOffset(context, nullptr);
    params::StoredPose identity;
    identity.frame_ref = *p.offset_frame;
    identity.position_m = {0.0, 0.0, 0.0};
    identity.orientation.xyzw = params::InlineVector<double, 4>{0.0, 0.0, 0.0, 1.0};
    if (*p.offset_frame == p.pose->frame_ref) {
      auto parts = StoredPoseParts(identity);
      if (std::holds_alternative<std::string>(parts))
        return Fail(PlainFailure(ErrorReason::pose_offset_failed));
      return DecideOffset(context, &std::get<PoseParts>(parts).orientation);
    }
    return Express(context, TypedPose(identity), *p.offset_frame, p.pose->frame_ref);
  }

  /// The transform's answer: its pose (judged at arrival; scalars only).
  void LatchResult(LeafContext &, const LinkFrame &frame) override {
    const auto *result = frame.l1_result();
    const auto *reply = result != nullptr ? result->value_as_frames_query_target() : nullptr;
    // The answer to a frame_transform query is its arm.
    const auto *observation = reply != nullptr ? reply->target_observation_as_frame_transform() : nullptr;
    const link::Pose *pose = observation != nullptr ? observation->value() : nullptr;
    answered_ = pose != nullptr && pose->position_m() != nullptr && pose->orientation() != nullptr;
    if (!answered_)
      return;
    position_ = {pose->position_m()->x_m(), pose->position_m()->y_m(), pose->position_m()->z_m()};
    orientation_ = {pose->orientation()->x(), pose->orientation()->y(), pose->orientation()->z(),
                    pose->orientation()->w()};
  }

  LeafStep OnResult(LeafContext &context) override {
    // A refusal is the node's failure (0.4.1 filled an empty code with
    // frame_transform_failed: a LinkError always names its code).
    if (refused() != nullptr)
      return Fail(RefusalOf(latches_.request_refusal));
    if (!answered_)
      return Fail(Failure(codes::kFrameTransformFailed, ErrorReason::answer_malformed));
    auto unit = NormalizeQuaternion(orientation_);
    if (std::holds_alternative<std::string>(unit) || !std::isfinite(position_[0]) ||
        !std::isfinite(position_[1]) || !std::isfinite(position_[2]))
      return Fail(Failure(codes::kFrameTransformFailed, ErrorReason::answer_malformed));
    // The expressed pose, read as 0.4.1 read its stored form (position_m,
    // xyzw of the normalized quaternion).
    const auto &q = std::get<Quaternion>(unit);
    const params::InlineVector<double, 3> position{position_[0], position_[1], position_[2]};
    params::PoseOrientation orientation;
    orientation.xyzw = params::InlineVector<double, 4>{q[0], q[1], q[2], q[3]};
    if (kind() == link::NodeParameters::geometry_check_pose_bounds)
      return DecideBounds(position);
    auto parts = StoredPoseParts(position, orientation);
    if (std::holds_alternative<std::string>(parts))
      return Fail(PlainFailure(Feedback()));
    if (kind() == link::NodeParameters::geometry_check_pose_distance)
      return DecideDistance(&std::get<PoseParts>(parts));
    return DecideOffset(context, &std::get<PoseParts>(parts).orientation);
  }

 private:
  /// `pose` (in `own`) expressed in `frame`: one transform.
  LeafStep Express(LeafContext &context, std::variant<intent::Pose, std::string> wire,
                   const params::PoseFrameRef &own, const params::PoseFrameRef &frame) {
    if (std::holds_alternative<std::string>(wire))
      return Fail(PlainFailure(Feedback()));
    auto source = binding().Frame(own, "pose.frame_ref");
    if (auto *failure = std::get_if<NodeFailure>(&source))
      return Fail(std::move(*failure));
    auto target = binding().Frame(frame, "target_frame");
    if (auto *failure = std::get_if<NodeFailure>(&target))
      return Fail(std::move(*failure));
    return SendTransform(context, std::get<intent::Pose>(wire), std::get<intent::MotionReference>(source),
                         std::get<intent::MotionReference>(target));
  }

  /// The frames element's `query_target` frame_transform.
  LeafStep SendTransform(LeafContext &context, const intent::Pose &pose, const intent::MotionReference &source,
                         const intent::MotionReference &target) {
    const auto mark = shared_.arena.Here();
    link::PositionMIn position;
    position.x_m = pose.position_m.x_m;
    position.y_m = pose.position_m.y_m;
    position.z_m = pose.position_m.z_m;
    link::QuaternionIn orientation;
    orientation.w = pose.orientation.w;
    orientation.x = pose.orientation.x;
    orientation.y = pose.orientation.y;
    orientation.z = pose.orientation.z;
    link::PoseIn wire;
    wire.position_m = &position;
    wire.orientation = &orientation;
    link::FrameTransformQueryIn query;
    query.schema_version = link::TargetObservationQuerySchema::v3;
    query.program_binding_id = binding().program_binding_id();
    query.pose = &wire;
    query.source_frame = MotionReferenceInOf(shared_.arena, source);
    query.target_frame = MotionReferenceInOf(shared_.arena, target);
    link::QueryTargetCommandIn members;
    members.query = {link::TargetObservationQuery::frame_transform, &query};
    OutgoingRequest request;
    request.frame = OutgoingRequest::L1{{}, {link::L1Request::frames_query_target, &members}};
    LeafStep step = SendOrReplay(context, request);
    shared_.arena.Rewind(mark);
    return step;
  }

  [[nodiscard]] ErrorReason Feedback() const {
    if (kind() == link::NodeParameters::geometry_check_pose_distance)
      return ErrorReason::pose_comparison_failed;
    if (kind() == link::NodeParameters::geometry_check_pose_bounds)
      return ErrorReason::pose_bounds_failed;
    return ErrorReason::pose_offset_failed;
  }

  /// `geometry.check_pose_distance`: key a against key b, or against b
  /// expressed in a's frame (`expressed`).
  LeafStep DecideDistance(const PoseParts *expressed) {
    std::variant<PoseDistance, std::string> distance = std::string();
    if (expressed == nullptr) {
      distance = DistanceBetween(*first_, *second_);
    } else {
      auto first = StoredPoseParts(*first_);
      if (std::holds_alternative<std::string>(first))
        return Fail(PlainFailure(ErrorReason::pose_comparison_failed));
      distance = DistanceBetween(std::get<PoseParts>(first), *expressed);
    }
    if (std::holds_alternative<std::string>(distance))
      return Fail(PlainFailure(ErrorReason::pose_comparison_failed));
    const auto &p = Params<params::GeometryCheckPoseDistanceParameters>();
    const auto &d = std::get<PoseDistance>(distance);
    if (d.translation_m <= p.translation_threshold_m.value_or(-1.0) &&
        d.rotation_rad <= p.rotation_threshold_rad.value_or(-1.0))
      return LeafStep::Succeeded();
    return Fail(PlainFailure(ErrorReason::poses_apart));
  }

  /// `geometry.check_pose_bounds` on the pose's position in `frame_ref`.
  LeafStep DecideBounds(const params::InlineVector<double, 3> &position) {
    const auto &p = Params<params::GeometryCheckPoseBoundsParameters>();
    auto inside = WithinBounds(position, p.min_position_m, p.max_position_m, p.inclusive.value_or(true));
    if (std::holds_alternative<std::string>(inside))
      return Fail(PlainFailure(ErrorReason::pose_bounds_failed));
    if (std::get<bool>(inside))
      return LeafStep::Succeeded();
    return Fail(PlainFailure(ErrorReason::pose_outside_bounds));
  }

  /// `geometry.offset_pose`: along the pose's axes, or along `axes`.
  LeafStep DecideOffset(LeafContext &context, const Quaternion *axes) {
    const auto &p = Params<params::GeometryOffsetPoseParameters>();
    auto result = OffsetPose(*p.pose, p.offset, axes);
    if (std::holds_alternative<std::string>(result))
      return Fail(PlainFailure(ErrorReason::pose_offset_failed));
    return Finish(context, LeafStep::Succeeded(),
                  {KeyWrite{p.output_key.value_or(std::string()),
                            StoredPoseJson(std::get<params::StoredPose>(result))}});
  }

  /// The distance's two Program values (the attempt's reads).
  const CanonicalValue *first_{nullptr};
  const CanonicalValue *second_{nullptr};
  /// The transform's answer, latched at its arrival.
  bool answered_{false};
  Vector3 position_{};
  Quaternion orientation_{};
};

// ---------------------------------------------------------------------------
// I/O, rules, frames, gripper status (contract §3.1).
// ---------------------------------------------------------------------------

/// An output write's failed result (production_ports.py: the owner's
/// failure, producer `owner`; 0.4.1 TerminalFailure of the write result).
/// `one`: the write was `io.set_output`, else `io.set_outputs` (named in the
/// details of a missing result).
/// Failure path only (Act).
[[nodiscard]] NodeFailure OutputWriteFailure(const link::IoOutputWriteResult *result, const bool one) {
  if (result == nullptr) {
    link::ErrorDetailsOwnerStateIn details;
    details.command = one ? "set_io_output" : "set_io_outputs";
    return TypedError::Encode(codes::kOwnerRequestFailed, ErrorReason::reply_result_missing, details);
  }
  const link::LinkError *error = result->error();
  if (error == nullptr || View(error->code()).empty())
    return Failure(codes::kOwnerRequestFailed, ErrorReason::output_write_failed);
  return TypedError::CopyOf(*error);
}

// The node's reaction enums and the wire's list the same values in the same order.
static_assert(static_cast<std::uint8_t>(link::IoNodeAnomalyReaction::record) ==
              static_cast<std::uint8_t>(link::IoOutputReaction::record));
static_assert(static_cast<std::uint8_t>(link::IoNodeAnomalyReaction::alarm) ==
              static_cast<std::uint8_t>(link::IoOutputReaction::alarm));
static_assert(static_cast<std::uint8_t>(link::IoNodeAnomalyReaction::fail_node) ==
              static_cast<std::uint8_t>(link::IoOutputReaction::fail_node));
static_assert(static_cast<std::uint8_t>(link::IoNodeAnomalyAlarmReaction::record) ==
              static_cast<std::uint8_t>(link::IoOutputReaction::record));
static_assert(static_cast<std::uint8_t>(link::IoNodeAnomalyAlarmReaction::alarm) ==
              static_cast<std::uint8_t>(link::IoOutputReaction::alarm));

/// A write node's `automatic_retries` and `anomaly_reactions` as the request's
/// members (`io.set_output`, `io.set_outputs`): the retries are always sent
/// (the catalog default is 0); the reactions only when the node names them.
/// Lives until the request is encoded.
struct IoWriteOptionsIn final {
  template <class Parameters> explicit IoWriteOptionsIn(const Parameters &p) {
    retries = p.automatic_retries.value_or(0U);
    if (!p.anomaly_reactions.has_value()) return;
    const auto &given = *p.anomaly_reactions;
    reactions.output_overwritten = Reaction(given.output_overwritten);
    reactions.output_externally_set = Reaction(given.output_externally_set);
    reactions.wrong_io_seq_number = Reaction(given.wrong_io_seq_number);
    present = true;
  }
  /// Copies the options onto a request (`SetIoOutputRequestIn` or `SetIoOutputsRequestIn`).
  template <class Request> void Apply(Request &request) const {
    request.automatic_retries = retries;
    request.reactions = present ? &reactions : nullptr;
  }

 private:
  template <class Enum>
  [[nodiscard]] static std::optional<link::IoOutputReaction> Reaction(const std::optional<Enum> &value) {
    if (!value.has_value()) return std::nullopt;
    return static_cast<link::IoOutputReaction>(static_cast<std::uint8_t>(*value));
  }
  std::uint64_t retries{};
  link::IoOutputReactionsIn reactions;
  bool present{false};
};

/// The input views of one output write request (`io.set_output`,
/// `io.set_outputs`): built at the node's entry, or at a blend's arm for an
/// `in_flow` node of the gap (contract §3.4 `effects[]`, values fixed then),
/// and valid while this object is unchanged.
struct OutputWriteViews {
  std::string signal_id;
  std::vector<std::string> ids;
  link::ValueIn value;
  std::vector<link::ValueIn> values;
  std::vector<link::IoOutputWriteIn> writes;
  link::SetIoOutputRequestIn one;
  link::SetIoOutputsRequestIn several;
  std::optional<IoWriteOptionsIn> options;
  link::SetIoOutputCommandIn one_members;
  link::SetIoOutputsCommandIn several_members;
};

/// `io.set_output`'s one write of its bound signal (its parameters checked
/// as the node's entry checks them).
[[nodiscard]] std::variant<OutgoingRequest, NodeFailure> OutputWrite(const CapturedBinding &binding,
                                                                     const params::IoSetOutputParameters &p,
                                                                     OutputWriteViews &views) {
  if (auto refused = binding.RequireSignal(p.signal, true))
    return std::move(*refused);
  // OD-493: the reader admits only a boolean; an absent value is left.
  if (!p.value.has_value())
    return Unbound("value", ProblemKind::wrong_type);
  views.signal_id = p.signal->component_id + "/" + p.signal->signal_name;
  views.value = link::ValueIn{};
  views.value.kind = link::ValueKind::Bool;
  views.value.boolean = *p.value;
  views.one = link::SetIoOutputRequestIn{};
  views.one.signal_id = views.signal_id;
  views.one.value = &views.value;
  views.one.origin = link::IoOutputOrigin::program;
  views.options.emplace(p);
  views.options->Apply(views.one);
  views.one_members = link::SetIoOutputCommandIn{};
  views.one_members.request = &views.one;
  OutgoingRequest request;
  request.frame = OutgoingRequest::L1{IoElement(p.signal->component_id),
                                      {link::L1Request::io_set_io_output, &views.one_members}};
  return request;
}

/// `io.set_outputs`' one command of several outputs of one device.
[[nodiscard]] std::variant<OutgoingRequest, NodeFailure> OutputsWrite(const CapturedBinding &binding,
                                                                      const params::IoSetOutputsParameters &p,
                                                                      OutputWriteViews &views) {
  if (!p.outputs.has_value() || p.outputs->empty())
    return Unbound("outputs", ProblemKind::empty);
  const auto &rows = *p.outputs;
  // OD-493: each row's value is a boolean (0.4.1's "set_outputs values
  // must be boolean" cannot arrive).
  views.ids.clear();
  views.ids.reserve(rows.size());
  std::string_view component;
  for (const auto &row : rows) {
    if (auto refused = binding.RequireSignal(std::optional<params::SignalReference>(row.signal), true))
      return std::move(*refused);
    std::string id = row.signal.component_id + "/" + row.signal.signal_name;
    if (component.empty())
      component = row.signal.component_id;
    else if (row.signal.component_id != component)
      return Failure(codes::kIoOutputsSeveralDevices);
    if (std::find(views.ids.begin(), views.ids.end(), id) != views.ids.end())
      return Failure(codes::kIoOutputNamedTwice);
    views.ids.push_back(std::move(id));
  }
  views.values.assign(rows.size(), link::ValueIn{});
  views.writes.assign(rows.size(), link::IoOutputWriteIn{});
  for (std::size_t i = 0U; i < rows.size(); ++i) {
    views.values[i].kind = link::ValueKind::Bool;
    views.values[i].boolean = rows[i].value;
    views.writes[i].signal_id = views.ids[i];
    views.writes[i].value = &views.values[i];
  }
  views.several = link::SetIoOutputsRequestIn{};
  views.several.outputs = {views.writes.data(), views.writes.size()};
  views.several.origin = link::IoOutputOrigin::program;
  views.options.emplace(p);
  views.options->Apply(views.several);
  views.several_members = link::SetIoOutputsCommandIn{};
  views.several_members.request = &views.several;
  OutgoingRequest request;
  request.frame = OutgoingRequest::L1{IoElement(component),
                                      {link::L1Request::io_set_io_outputs, &views.several_members}};
  return request;
}

/// The answer of an output write (the node's own request, or its arm
/// effect's): nullopt when it succeeded, else the write's typed failure. A
/// write is never re-sent.
[[nodiscard]] std::optional<NodeFailure> OutputWriteVerdict(const link::NodeParameters kind,
                                                            const link::L1ResultFrame *frame) {
  const bool one = kind == link::NodeParameters::io_set_output;
  const link::IoOutputWriteResult *result = nullptr;
  if (frame != nullptr) {
    if (one) {
      if (const auto *reply = frame->value_as_io_set_io_output())
        result = reply->result();
    } else if (const auto *reply = frame->value_as_io_set_io_outputs()) {
      result = reply->result();
    }
  }
  if (result != nullptr && result->outcome() == link::ActionOutcome::succeeded)
    return std::nullopt;
  // execution_host_surface.cpp `SetIoOutputResponse` wraps the write result
  // under `result` (kernel_client.py:1026-1028).
  return OutputWriteFailure(result, one);
}

/// `io.set_output` (production_ports.py `_set_io_output`; kernel_client.py
/// `set_io_output`): one write, its device's real result; re-sent only as the
/// node's `automatic_retries` says, and only when the device did not apply it.
/// An `in_flow` node of a committed gap was sent by the element at A's
/// commit: it is passed as sent, and the run owner completes its record on
/// the answer (D35).
class SetOutputAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    if (auto pass = TakeCommitPass(carry_); pass.has_value() && pass->sent.has_value())
      return LeafStep::Succeeded();
    OutputWriteViews views;
    auto built = OutputWrite(binding(), Params<params::IoSetOutputParameters>(), views);
    if (auto *failure = std::get_if<NodeFailure>(&built))
      return Fail(std::move(*failure));
    return SendAndWait(context, std::get<OutgoingRequest>(built));
  }
  void LatchResult(LeafContext &, const LinkFrame &frame) override {
    const auto *reply = frame.l1_result()->value_as_io_set_io_output();
    succeeded_ = reply != nullptr && reply->result() != nullptr &&
                 reply->result()->outcome() == link::ActionOutcome::succeeded;
    if (!succeeded_)
      latches_.result_failure.Latch(frame);
  }
  LeafStep OnResult(LeafContext &) override {
    if (refused() != nullptr)
      return Fail(RefusalOf(latches_.request_refusal));
    if (succeeded_)
      return LeafStep::Succeeded();
    return Fail(*OutputWriteVerdict(kind(), latches_.result_failure.frame()->l1_result()));
  }

 private:
  bool succeeded_{false};
};

/// `io.set_outputs` (OD-432): several outputs of ONE I/O device in one request,
/// applied by the device in one command; one result for all (E3, E4). In a
/// committed gap it is passed as sent, as `io.set_output`.
class SetOutputsAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    if (auto pass = TakeCommitPass(carry_); pass.has_value() && pass->sent.has_value())
      return LeafStep::Succeeded();
    OutputWriteViews views;
    auto built = OutputsWrite(binding(), Params<params::IoSetOutputsParameters>(), views);
    if (auto *failure = std::get_if<NodeFailure>(&built))
      return Fail(std::move(*failure));
    return SendAndWait(context, std::get<OutgoingRequest>(built));
  }
  void LatchResult(LeafContext &, const LinkFrame &frame) override {
    const auto *reply = frame.l1_result()->value_as_io_set_io_outputs();
    succeeded_ = reply != nullptr && reply->result() != nullptr &&
                 reply->result()->outcome() == link::ActionOutcome::succeeded;
    if (!succeeded_)
      latches_.result_failure.Latch(frame);
  }
  LeafStep OnResult(LeafContext &) override {
    if (refused() != nullptr)
      return Fail(RefusalOf(latches_.request_refusal));
    if (succeeded_)
      return LeafStep::Succeeded();
    return Fail(*OutputWriteVerdict(kind(), latches_.result_failure.frame()->l1_result()));
  }

 private:
  bool succeeded_{false};
};

/// The signal an input read names (`io.get_input`, `io.check_input`).
[[nodiscard]] const std::optional<params::SignalReference> &InputSignal(const params::Parameters &parameters) {
  if (const auto *get = std::get_if<params::IoGetInputParameters>(&parameters))
    return get->signal;
  return std::get<params::IoCheckInputParameters>(parameters).signal;
}

/// The input views of one input read (`io_query_target`), valid while this
/// object is unchanged.
struct InputReadViews {
  link::SignalReferenceIn reference;
  link::IoSignalQueryIn query;
  link::QueryTargetCommandIn read;
  link::IoQueryTargetMembersIn members;
};

/// One read of a fresh value of `signal` (production_ports.py
/// `_read_io_input`), without the Mock lane's input script.
[[nodiscard]] OutgoingRequest InputRead(const CapturedBinding &binding, const params::SignalReference &signal,
                                        InputReadViews &views) {
  views = InputReadViews{};
  views.reference.component_id = signal.component_id;
  views.reference.signal_name = signal.signal_name;
  views.query.schema_version = link::TargetObservationQuerySchema::v3;
  views.query.program_binding_id = binding.program_binding_id();
  views.query.signal = &views.reference;
  views.read.query = {link::TargetObservationQuery::io_signal, &views.query};
  views.members.read = &views.read;
  OutgoingRequest request;
  request.frame = OutgoingRequest::L1{IoElement(signal.component_id), {link::L1Request::io_query_target, &views.members}};
  return request;
}

/// What an input read's result says: production_ports.py's echo check (the
/// observation echoes the query exactly, else it crossed the captured
/// query) and the read value (scalars only).
struct InputReadResult {
  bool echoes{false};
  link::IoSignalQuality quality{link::IoSignalQuality::missing};
  std::optional<bool> value;
};
[[nodiscard]] InputReadResult InputReadOf(const link::L1ResultFrame *frame, const params::SignalReference &signal,
                                          const CapturedBinding &binding) {
  InputReadResult result;
  const auto *reply = frame != nullptr ? frame->value_as_io_query_target() : nullptr;
  const auto *observation = reply != nullptr ? reply->target_observation_as_io_signal() : nullptr;
  result.echoes = observation != nullptr && observation->signal() != nullptr && observation->value() != nullptr &&
                  View(observation->schema_version()) == "manyforge.target_observation.v3" &&
                  View(observation->program_binding_id()) == binding.program_binding_id() &&
                  View(observation->signal()->component_id()) == signal.component_id &&
                  View(observation->signal()->signal_name()) == signal.signal_name;
  if (!result.echoes)
    return result;
  result.quality = observation->value()->quality();
  const auto read = observation->value()->value();
  result.value = read.has_value() ? std::optional<bool>(*read) : std::nullopt;
  return result;
}

/// `io_input_unavailable` with 0.4.1's details (node_actions.cpp:836-840):
/// {reason, reference_type "signal", reference: the signal}, the reference
/// typed (OD-498 (a) G1-2).
[[nodiscard]] NodeFailure InputUnavailable(const params::SignalReference &signal, const link::IoSignalQuality quality) {
  link::SignalReferenceIn reference;
  reference.component_id = signal.component_id;
  reference.signal_name = signal.signal_name;
  link::ErrorDetailsIoSignalIn details;
  details.quality = link::EnumNameIoSignalQuality(quality);
  details.reference_type = "signal";
  details.reference = &reference;
  return TypedError::Encode(codes::kIoInputUnavailable, details);
}

/// `io.get_input` and `io.check_input` (production_ports.py
/// `_read_io_input`): one read of a fresh value; on the Mock lane the
/// node's input script rides with it (O4).
class ReadInputAction final : public AheadAction {
 public:
  using AheadAction::AheadAction;

 protected:
  LeafStep Begin(LeafContext &context) override {
    // S5.2: a value confirmed at A's commit is the read; a check decided
    // ahead is its result; a read taken ahead is judged now (SendOrReplay).
    if (auto confirmed = TakeConfirmedValue(carry_); confirmed.has_value())
      return Confirmed(context, *confirmed);
    if (auto step = TakeAheadStep(carry_))
      return std::move(*step);
    const auto &signal = InputSignal(inputs_.parameters);
    if (auto refused = binding().RequireSignal(signal, false))
      return Fail(std::move(*refused));
    const auto mark = shared_.arena.Here();
    InputReadViews views;
    OutgoingRequest request = InputRead(binding(), *signal, views);
    const auto *get = std::get_if<params::IoGetInputParameters>(&inputs_.parameters);
    // OD-498 (a) G1-1: the script rides on the L1 row, beside the read
    // (BATCH-050-ROWS-2 C7: not in the shared QueryTargetCommand).
    // A read taken ahead started its script then (the index is its own).
    views.members.mock_simulation =
        ReadTaken() ? nullptr
                  : MockScript(shared_.arena,
                               get != nullptr ? get->mock_simulation : Params<params::IoCheckInputParameters>().mock_simulation,
                               carry_, attempt_, binding(), services().mock_lane);
    LeafStep step = SendOrReplay(context, request);
    shared_.arena.Rewind(mark);
    return step;
  }
  /// The read, judged at arrival (InputReadOf).
  void LatchResult(LeafContext &, const LinkFrame &frame) override {
    read_ = InputReadOf(frame.l1_result(), *InputSignal(inputs_.parameters), binding());
  }
  LeafStep OnResult(LeafContext &context) override {
    if (refused() != nullptr)
      return Fail(RefusalOf(latches_.request_refusal));
    if (!read_.echoes)
      return Fail(Unbound("signal", ProblemKind::mismatch, ErrorReason::observation_crossed_query));
    if (read_.quality != link::IoSignalQuality::fresh || !read_.value.has_value())
      return Fail(InputUnavailable(*InputSignal(inputs_.parameters), read_.quality));
    if (const auto *get = std::get_if<params::IoGetInputParameters>(&inputs_.parameters))
      return Finish(context, LeafStep::Succeeded(), {KeyWrite{get->output_key.value_or(std::string()), Bool(*read_.value)}});
    const auto expected = Params<params::IoCheckInputParameters>().expected_value;
    if (!expected.has_value())
      return Fail(Unbound("expected_value", ProblemKind::wrong_type));
    return Checked(*read_.value, *expected);
  }

 private:
  /// The node passed with the value confirmed when B was sent (a read's
  /// value, a check's result), recorded once (§2.10).
  LeafStep Confirmed(LeafContext &context, const std::variant<bool, CanonicalValue> &value) {
    if (const auto *get = std::get_if<params::IoGetInputParameters>(&inputs_.parameters)) {
      CanonicalValue read = std::holds_alternative<bool>(value) ? Bool(std::get<bool>(value))
                                                                : std::get<CanonicalValue>(value);
      return Finish(context, LeafStep::Succeeded(), {KeyWrite{get->output_key.value_or(std::string()), std::move(read)}});
    }
    const auto expected = Params<params::IoCheckInputParameters>().expected_value;
    if (!expected.has_value())
      return Fail(Unbound("expected_value", ProblemKind::wrong_type));
    const bool matched = DecidedResult(value).value_or(false);
    return Checked(matched ? *expected : !*expected, *expected);
  }
  [[nodiscard]] static LeafStep Checked(const bool read, const bool expected) {
    if (read == expected)
      return LeafStep::Succeeded();
    link::ErrorDetailsIoSignalIn details;
    details.read = read;
    details.expected = expected;
    return Fail(TypedError::Encode(codes::kIoInputNotMatched, details));
  }

  InputReadResult read_;
};

/// `io.wait_for_input` (v2_owner.py IoInputWaitAdapter;
/// production_ports.py `_NativeIoWatchTaskPort`): one zero-claim watch,
/// level or edge (D8), matched at the source and pushed (F1); released after
/// the result. `timeout_s` counts from the Start (R7), held time per
/// `timeout_while_held`.
class WaitForInputAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    // S5.2 (spec 420 §9.2): confirmed met when B was sent, it has passed.
    if (DecidedResult(TakeConfirmedValue(carry_)).value_or(false))
      return LeafStep::Succeeded();
    const auto &p = Params<params::IoWaitForInputParameters>();
    if (auto refused = binding().RequireSignal(p.signal, false))
      return Fail(std::move(*refused));
    // OD-493: `edge` is the catalog's enum (only `level`), so 0.4.1's
    // refusal "edge must be level or edge" cannot arrive.
    if (p.timeout_s.has_value()) {
      timeout_ = Seconds(*p.timeout_s);
      SetDeadline(context.ProgramNow() + *timeout_);
    }
    pause_ = p.timeout_while_held != link::WhileHeldTime::count;
    registration_.catalog_generation.reserve(kRegistrationTextCapacity);  // judging assigns into it (C2)
    registration_.registration_id.reserve(kRegistrationTextCapacity);
    registration_.node_instance_id.reserve(kRegistrationTextCapacity);
    return Register(context, true);
  }

  /// OD-423: the watch pauses with a Halt. At the resume the paused watch is
  /// released (bookkeeping) and a new one registered with the same trigger:
  /// a level watch is matched at once when the input holds now (R7); an edge
  /// watch needs an edge after the resume.
  bool PausesWithHalt() const override { return true; }
  LeafStep ResumeAfterHalt(LeafContext &context) override {
    DropWatchReports();  // 0.4.1 DropHaltReports
    held_ = true;  // OD-673: a Halt held it; it waited
    if (matched_ || timed_out_ || ending() || !request().has_value())
      return Waiting();
    // The attempt's input script keeps running (the Halt paused it): the
    // element keeps it for the watch registered again, which carries none.
    ReleaseView release;
    Release(release, scripted_);
    AfterResult(context, release.request);
    ForgetRequest();
    return Register(context, false);
  }

  /// The registration the `accepted` names (copied at its arrival into the
  /// room reserved at Begin).
  void LatchAccepted(const LinkFrame &frame) override {
    const auto *accepted = frame.l1_accepted()->value_as_io_register_io_watch();
    const auto *registration = accepted != nullptr ? accepted->registration() : nullptr;
    registration_.present = registration != nullptr && registration->scope() != nullptr &&
                            registration->scope()->node() != nullptr;
    if (!registration_.present)
      return;
    registration_.catalog_generation.assign(View(registration->catalog_generation()));
    registration_.registration_id.assign(View(registration->registration_id()));
    registration_.program_run_id = registration->scope()->program_run_id();
    registration_.node_attempt_id = registration->scope()->node()->node_attempt_id();
    registration_.node_instance_id.assign(View(registration->scope()->node()->node_instance_id()));
    armed_met_ = accepted->matched_when_armed();
  }

  LeafStep OnRequestFact(LeafContext &context, const link::L1Fact fact, const FactSlot) override {
    if (fact != link::L1Fact::watch_matched)
      return Waiting();
    if (!ending() && !timed_out_ && timeout_.has_value() && Elapsed(context, pause_) >= *timeout_) {
      // A match taken after `timeout_s` ran out is late: the wait fails now
      // and its watch is released once, after the result (bookkeeping;
      // `a_match_returned_after_the_deadline_times_out_and_releases`,
      // `a_sent_registration_answered_after_the_timeout_fails_and_releases`).
      timed_out_ = true;
      ClearDeadline();
      ReleaseView release;
      Release(release, false);
      AfterResult(context, release.request);
      return Fail(Failure(codes::kIoWaitTimeout, ErrorReason::read_after_timeout));
    }
    matched_ = true;
    if (ending() || timed_out_)
      return Waiting();  // The release's result follows (R7).
    ReleaseView release;
    Release(release, false);
    AfterResult(context, release.request);
    // OD-673: met when the host armed the watch, no Halt since: completed in
    // effect in the step it started (History counts it when identical).
    history_facts_.matched_when_armed = armed_met_ && !held_;
    return LeafStep::Succeeded();
  }

  LeafStep OnResult(LeafContext &) override {
    if (refused() != nullptr) {
      // OD-531 / OD-517 E-1: the node fails with its own code `io_wait_refused`
      // and carries the host's whole refusal as its typed cause. The Mock
      // simulation's refusal stays whole, as for every other node kind
      // (its own cause kept; 0.4.2 exempted it).
      NodeFailure host_refusal = RefusalOf(latches_.request_refusal);
      if (host_refusal.code() == codes::kMockSimulationRefused)
        return Fail(std::move(host_refusal));
      return Fail(Failure("io_wait_refused", std::nullopt, {.cause = &host_refusal.error()}));
    }
    if (timed_out_)
      return Fail(Failure(codes::kIoWaitTimeout, ErrorReason::not_matched_in_time));
    if (matched_)
      return LeafStep::Succeeded();
    // A watch's result carries no operation and no terminal error (l1_values
    // RegisterIoWatchResult): the release gave this.
    if (ending())
      return LeafStep::Interrupted(Failure(codes::kNodeRequestInterrupted, ErrorReason::watch_released));
    return Fail(Failure(codes::kIoWatchReleased));
  }

  LeafStep OnOther(LeafContext &context, const RunEvent &event) override {
    if (std::holds_alternative<DeadlineReached>(event) && timeout_.has_value() && !timed_out_ &&
        !matched_ && TimeLimitReached(context, *timeout_, pause_)) {
      timed_out_ = true;
      ReleaseView release;
      Release(release, false);
      if (!SendOnElement(context, release.request))
        return Fail(Failure(codes::kIoWaitTimeout, ErrorReason::not_matched_in_time));
    }
    return Waiting();
  }

  EndResult OnEnd(LeafContext &context) override {
    ClearDeadline();
    if (!request().has_value())
      return EndResult::Ended();
    ReleaseView release;
    Release(release, false);
    if (!SendOnElement(context, release.request))
      return EndResult::Ending(Wait::ForRequest(*request()));
    return EndResult::Ending(Wait::ForRequest(*request()));
  }

 private:
  /// The `register_io_watch` of the node's signal; `with_script`: the
  /// attempt's input script rides with it (the first registration).
  LeafStep Register(LeafContext &context, const bool with_script) {
    const auto &p = Params<params::IoWaitForInputParameters>();
    const auto mark = shared_.arena.Here();
    link::SignalReferenceIn signal;
    signal.component_id = p.signal->component_id;
    signal.signal_name = p.signal->signal_name;
    link::IoWatchConditionIn condition;
    condition.kind = link::IoWatchConditionKind::level;
    condition.expected_value = *p.expected_value;
    link::IoWatchRequestIn watch;
    watch.schema_version = link::IoWatchRequestSchema::v4;
    watch.program_binding_id = binding().program_binding_id();
    watch.claim_generation = binding().claim_generation();
    watch.program_run_id = attempt_.program_run_id;
    watch.node_instance_id = attempt_.node_instance_id;
    watch.node_attempt_id = attempt_.node_attempt_id;
    watch.signal = &signal;
    watch.condition = &condition;
    watch.trigger = link::WatchTrigger::level;
    link::RegisterIoWatchMembersIn members;
    members.attribution = AttributionOf(link::L1Request::io_register_io_watch);
    members.request = &watch;
    if (with_script) {
      members.mock_simulation =
          MockScript(shared_.arena, p.mock_simulation, carry_, attempt_, binding(), services().mock_lane);
      scripted_ = members.mock_simulation != nullptr;
    }
    registration_.present = false;
    armed_met_ = false;
    OutgoingRequest request;
    request.frame =
        OutgoingRequest::L1{IoElement(p.signal->component_id), {link::L1Request::io_register_io_watch, &members}};
    LeafStep step = SendAndWait(context, request);
    shared_.arena.Rewind(mark);
    return step;
  }

  /// One `release_io_watch`'s input views (they point into each other: built
  /// in place, used before it goes out of scope).
  struct ReleaseView {
    link::NodeAddressIn node;
    link::IoWatchScopeIn scope;
    link::IoWatchRegistrationIn registration;
    link::ReleaseIoWatchMembersIn members;
    OutgoingRequest request;
  };
  /// The release of the registration the `accepted` named, or of the
  /// attempt's scope; `keep_script`: the element keeps the running script.
  void Release(ReleaseView &view, const bool keep_script) const {
    view.members.attribution = AttributionOf(link::L1Request::io_release_io_watch);
    if (accepted() && registration_.present) {
      view.node.node_attempt_id = registration_.node_attempt_id;
      view.node.node_instance_id = registration_.node_instance_id;
      view.scope.program_run_id = registration_.program_run_id;
      view.scope.node = &view.node;
      view.registration.catalog_generation = registration_.catalog_generation;
      view.registration.registration_id = registration_.registration_id;
      view.registration.scope = &view.scope;
      view.members.registration = &view.registration;
    } else {
      view.members.target_request_id = request()->request_id;
    }
    if (keep_script)
      view.members.keep_mock_simulation = true;
    view.request.frame = OutgoingRequest::L1{IoElement(Params<params::IoWaitForInputParameters>().signal->component_id),
                                             {link::L1Request::io_release_io_watch, &view.members}};
  }

  /// The room reserved at Begin for each registration text (the schema's
  /// identity capacity, C16; the two decimal ids are shorter): latching the
  /// `accepted` assigns into it.
  static constexpr std::size_t kRegistrationTextCapacity = link::catalog::kIdentityBytes;
  /// The registration the request's `accepted` named (IoWatchRegistration).
  struct Registration {
    bool present{false};
    std::string catalog_generation;
    std::string registration_id;
    std::uint64_t program_run_id{0U};
    std::uint64_t node_attempt_id{0U};
    std::string node_instance_id;
  };

  Registration registration_;
  std::optional<Nanoseconds> timeout_;
  bool pause_{true};
  bool matched_{false};
  bool timed_out_{false};
  bool scripted_{false};
  /// OD-673: the current registration's `matched_when_armed`.
  bool armed_met_{false};
  /// OD-673: a Halt held the attempt (ResumeAfterHalt ran).
  bool held_{false};
};

/// The input views of one Kernel call (`rules.set_active`,
/// `io.clear_outside_change`), valid while this object is unchanged.
struct KernelCallViews {
  link::SetRuleActiveCommandIn rule;
  link::ClearOutsideChangeCommandIn clear;
};

/// The node's one Kernel call, its views in `views`; or the binding's
/// refusal of its signal.
[[nodiscard]] std::variant<OutgoingRequest, NodeFailure> KernelCall(const CapturedBinding &binding,
                                                                    const params::Parameters &parameters,
                                                                    KernelCallViews &views) {
  OutgoingRequest request;
  if (const auto *rule = std::get_if<params::RulesSetActiveParameters>(&parameters)) {
    views.rule = link::SetRuleActiveCommandIn{};
    // A view of the parameter itself (a `value_or` temporary would dangle).
    views.rule.rule_id = rule->rule_id.has_value() ? std::string_view(*rule->rule_id) : std::string_view();
    views.rule.active = rule->active.value_or(false);
    request.frame = OutgoingRequest::L1{{}, {link::L1Request::rules_set_rule_active, &views.rule}};
    return request;
  }
  const auto &signal = std::get<params::IoClearOutsideChangeParameters>(parameters).signal;
  if (auto refused = binding.RequireSignal(signal, true))
    return std::move(*refused);
  views.clear = link::ClearOutsideChangeCommandIn{};
  views.clear.controllable_component_id = signal->component_id;
  views.clear.signal_name = signal->signal_name;
  link::ElementIn element;
  element.component_id = signal->component_id;
  request.frame = OutgoingRequest::L1{element, {link::L1Request::io_clear_outside_change, &views.clear}};
  return request;
}

/// `io.clear_outside_change` and `rules.set_active`: one Kernel call.
class KernelCallAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    // S5.1: passed as sent at A's commit (the arm carried it, D35).
    if (auto pass = TakeCommitPass(carry_); pass.has_value() && pass->sent.has_value())
      return LeafStep::Succeeded();
    // The request's input views live for this call (Send encodes at once).
    KernelCallViews views;
    auto request = KernelCall(binding(), inputs_.parameters, views);
    if (auto *failure = std::get_if<NodeFailure>(&request))
      return Fail(std::move(*failure));
    return SendAndWait(context, std::get<OutgoingRequest>(request));
  }
  /// A refusal is the node's failure; an ok result its success.
  LeafStep OnResult(LeafContext &) override {
    if (refused() != nullptr)
      return Fail(RefusalOf(latches_.request_refusal));
    return LeafStep::Succeeded();
  }
};

/// gripper `expected_state` → the Kernel's command state
/// (production_ports.py:4862-4866); none for an absent one (matches no
/// state).
[[nodiscard]] std::optional<link::GripperCommandState> GripperState(
    const std::optional<link::GripperExpectedState> expected) {
  if (!expected.has_value())
    return std::nullopt;
  switch (*expected) {
    case link::GripperExpectedState::moving:
      return link::GripperCommandState::executing;
    case link::GripperExpectedState::reached:
      return link::GripperCommandState::completed;
    case link::GripperExpectedState::failed:
      return link::GripperCommandState::failed;
    case link::GripperExpectedState::idle:
      break;
  }
  return link::GripperCommandState::idle;
}

/// `gripper.check_status`: one status read (`query_target` gripper_status).
class GripperStatusAction final : public AheadAction {
 public:
  using AheadAction::AheadAction;

 protected:
  LeafStep Begin(LeafContext &context) override {
    if (auto step = TakeAheadStep(carry_))  // decided ahead (D24)
      return std::move(*step);
    auto target = binding().Target(Params<params::GripperCheckStatusParameters>().target);
    if (auto *failure = std::get_if<NodeFailure>(&target))
      return Fail(std::move(*failure));
    const TargetBinding &bound = std::get<TargetBinding>(target);
    link::TargetReferenceIn reference;
    reference.component_id = bound.component_id;
    reference.command_target_id = bound.command_target_id;
    link::GripperStatusQueryIn query;
    query.schema_version = link::TargetObservationQuerySchema::v3;
    query.program_binding_id = binding().program_binding_id();
    query.target = &reference;
    link::QueryTargetCommandIn members;
    members.query = {link::TargetObservationQuery::gripper_status, &query};
    OutgoingRequest request;
    request.frame = OutgoingRequest::L1{ElementOf(bound), {link::L1Request::target_query_target, &members}};
    return SendOrReplay(context, request);
  }
  void LatchResult(LeafContext &, const LinkFrame &frame) override {
    const auto *reply = frame.l1_result()->value_as_target_query_target();
    const auto *observation = reply != nullptr ? reply->target_observation_as_gripper_status() : nullptr;
    state_ = observation != nullptr && observation->value() != nullptr
                 ? std::optional<link::GripperCommandState>(observation->value()->state())
                 : std::nullopt;
  }
  LeafStep OnResult(LeafContext &) override {
    if (refused() != nullptr)
      return Fail(RefusalOf(latches_.request_refusal));
    const auto expected = GripperState(Params<params::GripperCheckStatusParameters>().expected_state);
    if (state_.has_value() && state_ == expected)
      return LeafStep::Succeeded();
    link::ErrorDetailsComponentActionIn details;
    details.state = state_.has_value() ? link::EnumNameGripperCommandState(*state_) : std::string_view();
    return Fail(TypedError::Encode(codes::kGripperStatusNotMatched, details));
  }

 private:
  std::optional<link::GripperCommandState> state_;
};

/// `gripper.wait_for_status` (OD-422 (1)): evaluated by the engine on each
/// pushed gripper status fact, in arrival order, and kept once met; no
/// request and no tick while waiting. `timeout_s` counts from the Start
/// (R7), held time per `timeout_while_held`.
/// The first status seen fixes the command scope (command, generation,
/// source and active control configuration); a later status with another
/// scope fails the wait `gripper_wait_stale`, checked before the state, as
/// the runner's wait did.
class GripperWaitAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    const auto &p = Params<params::GripperWaitForStatusParameters>();
    auto target = binding().Target(p.target);
    if (auto *failure = std::get_if<NodeFailure>(&target))
      return Fail(std::move(*failure));
    const TargetBinding &bound = std::get<TargetBinding>(target);
    fact_ = GripperStatusFactKey(bound.component_id, bound.command_target_id);
    expected_ = GripperState(p.expected_state);
    timeout_ = Seconds(p.timeout_s.value_or(0.0));
    pause_ = p.timeout_while_held != link::WhileHeldTime::count;
    for (Scope *scope : {&scope_, &acted_scope_})
      for (auto &text : scope->text)
        text.reserve(kScopeTextCapacity);  // judging assigns into it (C2)
    // A status already met answers at once.
    const KeptFact *latest = context.LatestFact(*fact_);
    if (auto step = DecideNow(latest != nullptr ? latest->as<link::GripperStatusValue>() : nullptr))
      return std::move(*step);
    if (TimeLimitReached(context, timeout_, pause_))
      return TimedOut();
    return Watching();
  }
  LeafStep OnResult(LeafContext &) override { return Watching(); }

  /// OD-470 (au): each status is judged at its arrival, also while the tree
  /// is not scheduled (a failure pause): the first that decides (a brief
  /// match is kept, D8; a failed command; a replaced scope; a status taken
  /// after the time ran out) is kept and never replaced by a later one. The
  /// judgement is the kind's own state, copied from the typed status in its
  /// arrival turn (no view kept, nothing allocated).
  // TODO(S0c, decision 145 form A): replay the delivery's ordered F18 edges
  // (first scope's states, then the next scope's first entry) before the
  // latest value once FactEdge is a struct and LinkFrame exposes the edges.
  Judgement JudgeOther(LeafContext &context, const RunEvent &event) override {
    const auto *frame = std::get_if<LinkFrame>(&event);
    const auto *facts = frame != nullptr ? frame->l1_fact() : nullptr;
    const auto *status = facts != nullptr ? facts->fact_as_gripper_status() : nullptr;
    const auto subject = status != nullptr ? SubjectOf(*frame) : std::nullopt;
    if (!subject.has_value() || !fact_.has_value() || KeyOf(*subject) != *fact_)
      return ActionBase::JudgeOther(context, event);
    if (verdict_ != Verdict::kNone)
      return Judgement::kNothing;
    // A status taken after the time ran out cannot report a late success
    // (`slow_read_cannot_report_late_success`).
    if (Elapsed(context, pause_) >= timeout_) {
      verdict_ = Verdict::kTimedOut;
      return Judgement::kDecidedMark;
    }
    verdict_ = Decide(status->value());
    return verdict_ != Verdict::kNone ? Judgement::kDecidedMark : Judgement::kMark;
  }
  /// The decision judged and not acted on yet (decision 143).
  std::optional<PendingEffect> PendingOfKind() const override {
    switch (verdict_) {
      case Verdict::kMatched:
        return Effect(PendingEffectKind::kResultReady, PendingOutcome::kSucceeded);
      case Verdict::kNone:
        return std::nullopt;
      case Verdict::kCommandFailed:
      case Verdict::kStale:
      case Verdict::kTimedOut:
        break;
    }
    PendingEffect effect = Effect(PendingEffectKind::kFailurePending, PendingOutcome::kFailed);
    effect.code = verdict_ == Verdict::kCommandFailed ? codes::kGripperStatusNotMatched
                  : verdict_ == Verdict::kStale       ? codes::kGripperWaitStale
                                                      : codes::kGripperWaitTimeout;
    return effect;
  }
  /// A status judged: its read shown; the one that decided, its result.
  LeafStep OnJudged(LeafContext &, const bool decided) override {
    acted_scope_ = scope_;
    Show();
    if (!decided || verdict_ == Verdict::kNone)
      return Watching();
    ClearDeadline();
    const Verdict verdict = verdict_;
    verdict_ = Verdict::kNone;
    return StepOf(verdict);
  }
  LeafStep OnOther(LeafContext &context, const RunEvent &event) override {
    if (std::holds_alternative<DeadlineReached>(event) && TimeLimitReached(context, timeout_, pause_))
      return TimedOut();
    return Watching();
  }
  LeafStep Unchanged() const override { return Watching(); }
  EndResult OnEnd(LeafContext &) override { return EndResult::Ended(); }

  /// OD-423: the statuses pushed during a Halt are disregarded; those judged
  /// before it and not acted on are dropped (0.4.1 DropHaltReports); at the
  /// resume the latest status is judged (a state wait is a level wait).
  bool PausesWithHalt() const override { return true; }
  LeafStep ResumeAfterHalt(LeafContext &context) override {
    DropWatchReports();
    verdict_ = Verdict::kNone;
    scope_ = acted_scope_;
    observed_.reset();
    const KeptFact *latest = context.LatestFact(*fact_);
    if (auto step = DecideNow(latest != nullptr ? latest->as<link::GripperStatusValue>() : nullptr))
      return std::move(*step);
    return Watching();
  }

 private:
  /// What a status decided. (0.4.1's kNoScope, a status without its scope
  /// members, cannot arrive: the members are required and a frame without
  /// them is refused at verification, OD-470 (s).)
  enum class Verdict : std::uint8_t { kNone, kMatched, kCommandFailed, kStale, kTimedOut };

  /// Decides on `status` now (entry, resume after a Halt): its read shown.
  [[nodiscard]] std::optional<LeafStep> DecideNow(const link::GripperStatusValue *status) {
    const Verdict verdict = Decide(status);
    acted_scope_ = scope_;
    Show();
    if (verdict == Verdict::kNone)
      return std::nullopt;
    return StepOf(verdict);
  }
  /// The status's judgement, without effects: the first status fixes the
  /// command scope, a later one with another scope is stale; the state read
  /// is kept for display (Show).
  [[nodiscard]] Verdict Decide(const link::GripperStatusValue *status) {
    if (status == nullptr)
      return Verdict::kNone;
    if (!scope_.fixed)
      FixScope(scope_, *status);
    else if (!SameScope(scope_, *status))
      return Verdict::kStale;
    const link::GripperCommandState state = status->state();
    observed_ = state;
    if (state == expected_)
      return Verdict::kMatched;
    if (state == link::GripperCommandState::failed)
      return Verdict::kCommandFailed;
    return Verdict::kNone;
  }
  [[nodiscard]] static LeafStep StepOf(const Verdict verdict) {
    switch (verdict) {
      case Verdict::kMatched:
        return LeafStep::Succeeded();
      case Verdict::kCommandFailed:
        return Fail(Failure(codes::kGripperStatusNotMatched, ErrorReason::command_failed));
      case Verdict::kStale:
        return Fail(Failure(codes::kGripperWaitStale));
      case Verdict::kTimedOut:
      case Verdict::kNone:
        break;
    }
    return TimedOut();
  }
  /// The last judged state, for display (once).
  void Show() {
    if (!observed_.has_value() || services().waits == nullptr)
      return;
    WaitObservation observed;
    observed.kind = WaitObservation::Kind::kGripper;
    observed.state = *observed_;
    if (const auto &target = Params<params::GripperWaitForStatusParameters>().target; target.has_value())
      observed.component_id = target->component_id;
    services().waits->Observed(attempt_, std::move(observed));
    observed_.reset();
  }
  [[nodiscard]] LeafStep Watching() const {
    Wait wait = Wait::ForFact(*fact_);
    if (deadline().has_value())
      wait = wait.Or(Wait::Until(*deadline()));
    return LeafStep::Running(wait);
  }
  [[nodiscard]] static LeafStep TimedOut() {
    return Fail(Failure(codes::kGripperWaitTimeout));
  }

  /// The room reserved at Begin for each text member (l1_values.fbs
  /// GripperStatusValue scope texts: the schema's identity capacity, C16):
  /// fixing a scope assigns into it.
  static constexpr std::size_t kScopeTextCapacity = link::catalog::kIdentityBytes;
  /// F18's command scope (the 7 `edge_scope` members, l1_values.fbs
  /// GripperStatusValue) as the first status fixed it: copied into storage
  /// reserved at Begin and compared in place, exactly (no digest).
  struct Scope {
    bool fixed{false};
    std::uint64_t command_id{0U};
    std::uint64_t generation{0U};
    std::uint64_t active_control_configuration_generation{0U};
    /// source_id, source_revision, source_epoch, active_control_configuration_id.
    std::array<std::string, 4U> text;
  };
  [[nodiscard]] static std::array<std::string_view, 4U> TextOfScope(const link::GripperStatusValue &status) {
    return {View(status.source_id()), View(status.source_revision()), View(status.source_epoch()),
            View(status.active_control_configuration_id())};
  }
  static void FixScope(Scope &scope, const link::GripperStatusValue &status) {
    scope.command_id = status.command_id();
    scope.generation = status.generation();
    scope.active_control_configuration_generation = status.active_control_configuration_generation();
    const auto text = TextOfScope(status);
    for (std::size_t i = 0U; i < text.size(); ++i)
      scope.text[i].assign(text[i]);
    scope.fixed = true;
  }
  [[nodiscard]] static bool SameScope(const Scope &scope, const link::GripperStatusValue &status) {
    if (scope.command_id != status.command_id() || scope.generation != status.generation() ||
        scope.active_control_configuration_generation != status.active_control_configuration_generation())
      return false;
    const auto text = TextOfScope(status);
    for (std::size_t i = 0U; i < text.size(); ++i)
      if (text[i] != scope.text[i])
        return false;
    return true;
  }

  std::optional<FactKey> fact_;
  /// The command scope the first judged status fixed, and the one the acted
  /// statuses fixed (restored when a Halt drops the judged ones).
  Scope scope_;
  Scope acted_scope_;
  /// The command state `expected_state` names (none: matches no state).
  std::optional<link::GripperCommandState> expected_;
  Nanoseconds timeout_{0};
  bool pause_{true};
  /// The decision judged and not acted on yet (OD-470 (au)).
  Verdict verdict_{Verdict::kNone};
  /// The state judged and not shown yet.
  std::optional<link::GripperCommandState> observed_;
};

/// `model.get_frame_pose` (production_ports.py invoke `frame_pose`): one
/// read; the pose written to `output_key` at the result.
class FramePoseAction final : public AheadAction {
 public:
  using AheadAction::AheadAction;

 protected:
  LeafStep Begin(LeafContext &context) override {
    const auto &p = Params<params::ModelGetFramePoseParameters>();
    auto target = binding().Target(p.target);
    if (auto *failure = std::get_if<NodeFailure>(&target))
      return Fail(std::move(*failure));
    const TargetBinding &bound = std::get<TargetBinding>(target);
    link::TargetReferenceIn reference;
    reference.component_id = bound.component_id;
    reference.command_target_id = bound.command_target_id;
    link::FrameReferenceIn frame;
    frame.component_id = p.frame->component_id;
    frame.frame_id = p.frame->frame_id;
    link::FramePoseQueryIn query;
    query.schema_version = link::TargetObservationQuerySchema::v3;
    query.program_binding_id = binding().program_binding_id();
    query.target = &reference;
    query.frame = &frame;
    link::QueryTargetCommandIn members;
    members.query = {link::TargetObservationQuery::frame_pose, &query};
    OutgoingRequest request;
    request.frame = OutgoingRequest::L1{{}, {link::L1Request::frames_query_target, &members}};
    return SendOrReplay(context, request);
  }
  /// The read pose, judged at arrival (scalars only).
  void LatchResult(LeafContext &, const LinkFrame &frame) override {
    const auto *reply = frame.l1_result()->value_as_frames_query_target();
    const auto *observation = reply != nullptr ? reply->target_observation_as_frame_pose() : nullptr;
    const link::Pose *pose = observation != nullptr ? observation->value() : nullptr;
    answered_ = pose != nullptr && pose->position_m() != nullptr && pose->orientation() != nullptr;
    if (!answered_)
      return;
    position_ = {pose->position_m()->x_m(), pose->position_m()->y_m(), pose->position_m()->z_m()};
    xyzw_ = {pose->orientation()->x(), pose->orientation()->y(), pose->orientation()->z(),
             pose->orientation()->w()};
  }
  LeafStep OnResult(LeafContext &context) override {
    if (refused() != nullptr)
      return Fail(RefusalOf(latches_.request_refusal));
    // A non-finite number is refused as malformed: edge validation of the
    // peer's answer (a Program value cannot hold one; OD-498 (a) C-4 keeps it).
    const auto finite = [](const auto &values) {
      return std::all_of(values.begin(), values.end(), [](const double v) { return std::isfinite(v); });
    };
    if (!answered_ || !finite(position_) || !finite(xyzw_))
      return Fail(Failure(codes::kOwnerResultInvalid, ErrorReason::frame_pose_answer_malformed));
    // The runner's shape: cell frame, position list, xyzw (not normalized).
    CanonicalValue pose = Obj(
        {{"frame_ref", Obj({{"kind", Str("cell_frame")}})},
         {"position_m", CanonicalValue(CanonicalValue::Array{Real(position_[0]), Real(position_[1]), Real(position_[2])})},
         {"orientation", Obj({{"xyzw", CanonicalValue(CanonicalValue::Array{Real(xyzw_[0]), Real(xyzw_[1]),
                                                                            Real(xyzw_[2]), Real(xyzw_[3])})}})}});
    return Finish(context, LeafStep::Succeeded(),
                  {KeyWrite{Params<params::ModelGetFramePoseParameters>().output_key.value_or(std::string()),
                            std::move(pose)}});
  }

 private:
  bool answered_{false};
  Vector3 position_{};
  Quaternion xyzw_{};
};

// ---------------------------------------------------------------------------
// Scene (L2; contract §3.1 scene rows, §5.6; O14).
// ---------------------------------------------------------------------------

/// The attach's content identity (production_ports.py
/// `_carried_object_attachment_id`).
[[nodiscard]] std::string AttachmentId(const RunId run, const std::string_view resource,
                                       const std::string_view component, const std::string_view target) {
  std::string bytes = std::to_string(run);
  for (const std::string_view part : {resource, component, target}) {
    bytes.push_back('\0');
    bytes += part;
  }
  const std::string digest = content_identity::sha256_digest(bytes);  // "sha256:<hex>"
  return "carried-object:" + digest.substr(digest.find(':') + 1U);
}

/// A scene request's `expected_projection_revision`: the pushed F17's (its
/// views point into the kept fact, valid during the entry's step).
void ExpectedRevisionIn(const link::ProjectionRevision &projection, link::ProjectionRevisionIn &expected,
                        link::SceneRevisionIn &scene) {
  const link::SceneRevision *revision = projection.scene_revision();
  scene.content_hash = View(revision->content_hash());
  scene.revision_id = revision->revision_id();
  scene.scene_id = View(revision->scene_id());
  expected.graph_revision = View(projection.graph_revision());
  expected.retained_bundle_id = View(projection.retained_bundle_id());
  expected.scene_revision = &scene;
}

/// The wire's Pose of a scene operation, made in `arena`.
[[nodiscard]] const link::PoseIn *PoseInOf(link_input::Arena &arena, const intent::Pose &pose) {
  auto *orientation = arena.Make<link::QuaternionIn>(1U);
  orientation->w = pose.orientation.w;
  orientation->x = pose.orientation.x;
  orientation->y = pose.orientation.y;
  orientation->z = pose.orientation.z;
  auto *position = arena.Make<link::PositionMIn>(1U);
  position->x_m = pose.position_m.x_m;
  position->y_m = pose.position_m.y_m;
  position->z_m = pose.position_m.z_m;
  auto *out = arena.Make<link::PoseIn>(1U);
  out->orientation = orientation;
  out->position_m = position;
  return out;
}

/// A scene operation's `frame_ref`, made in `arena` (its text points into
/// `frame`).
[[nodiscard]] link::UnionIn<link::SceneTransactionFrameRef> FrameRefInOf(link_input::Arena &arena,
                                                                       const SceneCommitFrame &frame) {
  using U = link::SceneTransactionFrameRef;
  if (const auto *cell = std::get_if<SceneCommitCellFrame>(&frame)) {
    auto *in = arena.Make<link::CellFrameRefIn>(1U);
    in->cell_id = cell->cell_id;
    return {U::cell_frame, in};
  }
  if (const auto *component = std::get_if<SceneCommitComponentFrame>(&frame)) {
    auto *in = arena.Make<link::ComponentFrameRefIn>(1U);
    in->controllable_component_id = component->controllable_component_id;
    in->frame_role_id = component->frame_role_id;
    in->model_instance_id = component->model_instance_id;
    return {U::component_frame, in};
  }
  auto *in = arena.Make<link::SceneResourceFrameRefIn>(1U);
  in->scene_resource_id = std::get<SceneCommitResourceFrame>(frame).scene_resource_id;
  return {U::scene_resource, in};
}

/// A scene operation's `shape`, made in `arena` (a mesh without its digest:
/// the Manager fills it).
[[nodiscard]] link::UnionIn<link::RequestCollisionShape> ShapeInOf(link_input::Arena &arena,
                                                                 const SceneCommitShape &shape) {
  using U = link::RequestCollisionShape;
  const auto triple = [&arena](const intent::PositionM &value) {
    auto *out = arena.Make<link::PositionMIn>(1U);
    out->x_m = value.x_m;
    out->y_m = value.y_m;
    out->z_m = value.z_m;
    return out;
  };
  if (const auto *box = std::get_if<SceneCommitBox>(&shape)) {
    auto *in = arena.Make<link::BoxShapeIn>(1U);
    in->box_dimensions_m = triple(box->box_dimensions_m);
    return {U::box, in};
  }
  if (const auto *sphere = std::get_if<SceneCommitSphere>(&shape)) {
    auto *in = arena.Make<link::SphereShapeIn>(1U);
    in->sphere_radius_m = sphere->sphere_radius_m;
    return {U::sphere, in};
  }
  if (const auto *cylinder = std::get_if<SceneCommitCylinder>(&shape)) {
    auto *in = arena.Make<link::CylinderShapeIn>(1U);
    in->cylinder_height_m = cylinder->cylinder_height_m;
    in->cylinder_radius_m = cylinder->cylinder_radius_m;
    return {U::cylinder, in};
  }
  const auto &mesh = std::get<SceneCommitMesh>(shape);
  auto *in = arena.Make<link::RequestMeshShapeIn>(1U);
  in->mesh_resource_uri = mesh.mesh_resource_uri;
  in->mesh_scale = triple(mesh.mesh_scale);
  return {U::mesh, in};
}



/// The scene nodes: one `scene_commit` (add, upsert, remove, update pose,
/// attach, detach), one `scene_pose_query` (get object pose; a declared
/// frame other than the cell frame: one `frame_transform` query on the
/// `frames` element) or one `scene_owner_read` of one object (check object,
/// OD-608). The admission generation (F8) and the scene revision (F17) are
/// the latest pushed facts, read at entry, not pre-reads. A commit completes
/// by itself (E4, C).
class SceneAction final : public AheadAction {
 public:
  using AheadAction::AheadAction;

 protected:
  LeafStep Begin(LeafContext &context) override {
    if (auto step = TakeAheadStep(carry_))  // `scene.check_object` decided ahead (D24)
      return std::move(*step);
    const KeptFact *kept = context.LatestFact(SceneRevisionFactKey());
    const link::SceneRevisionValue *revision = kept != nullptr ? kept->as<link::SceneRevisionValue>() : nullptr;
    const link::ProjectionRevision *projection = revision != nullptr ? revision->projection_revision() : nullptr;
    if (const auto *query = std::get_if<params::SceneGetObjectPoseParameters>(&inputs_.parameters))
      return BeginPoseQuery(context, *query, projection);
    if (const auto *check = std::get_if<params::SceneCheckObjectParameters>(&inputs_.parameters))
      return BeginStateQuery(context, *check);
    if (projection == nullptr)
      return Fail(Failure(codes::kSceneProgramRequestFailed, ErrorReason::scene_revision_not_pushed));
    const CapturedIdentity &captured = binding().IntentIdentity();
    const auto crossed = [](const std::string &expected, const flatbuffers::String *actual) {
      return !expected.empty() && View(actual) != expected;
    };
    if (crossed(captured.expected_retained_bundle_id, projection->retained_bundle_id()) ||
        crossed(captured.expected_graph_revision, projection->graph_revision())) {
      return Fail(Failure(codes::kSceneProgramRequestFailed, ErrorReason::deployment_mismatch));
    }
    mode_ = Mode::kCommit;
    const auto mark = shared_.arena.Here();
    LeafStep step = BeginCommit(context, *projection, *revision);
    shared_.arena.Rewind(mark);
    return step;
  }

  /// Judged at arrival: what the pose answer says, its numbers copied
  /// (nothing allocated). A commit's result without `error` is its success;
  /// a failed commit (OD-499 (47): the scene owner's `error` with its typed
  /// `projection_status`) is latched whole for Act.
  void LatchResult(LeafContext &, const LinkFrame &frame) override {
    answer_ = Answer::kNone;
    if (mode_ == Mode::kCommit) {
      failed_commit_ = FailedCommitOf(frame) != nullptr;
      if (failed_commit_)
        latches_.result_failure.Latch(frame);
      return;
    }
    if (mode_ == Mode::kStateQuery) {
      const link::L2ResultFrame *result = frame.l2_result();
      JudgeState(result != nullptr ? result->value_as_scene_scene_owner_read() : nullptr);
      return;
    }
    if (mode_ == Mode::kPoseViaFrames) {
      // The host answers in the observation's `value` (FrameTransformResponse).
      const link::L1ResultFrame *result = frame.l1_result();
      const link::QueryTargetReply *reply = result != nullptr ? result->value_as_frames_query_target() : nullptr;
      const link::Pose *pose = nullptr;
      if (reply != nullptr) {
        if (const auto *transform = reply->target_observation_as_frame_transform())
          pose = transform->value();
        else if (const auto *frame_pose = reply->target_observation_as_frame_pose())
          pose = frame_pose->value();
      }
      if (pose == nullptr) {
        answer_ = Answer::kMalformed;
        return;
      }
      xyz_ = {pose->position_m()->x_m(), pose->position_m()->y_m(), pose->position_m()->z_m()};
      q_ = {pose->orientation()->x(), pose->orientation()->y(), pose->orientation()->z(), pose->orientation()->w()};
      answer_ = Answer::kPose;
      return;
    }
    // manager_daemon.cpp `ScenePoseResponse`: one row per named resource,
    // `pose_in_cell: {position_m: {x, y, z}, orientation_xyzw: [x, y, z, w]}`.
    const link::L2ResultFrame *result = frame.l2_result();
    const link::SceneScenePoseQueryResult *reply =
        result != nullptr ? result->value_as_scene_scene_pose_query() : nullptr;
    if (reply == nullptr || reply->poses()->size() != 1U) {
      answer_ = Answer::kNoPose;
      return;
    }
    const link::ScenePoseRow *row = reply->poses()->Get(0U);
    if (View(row->scene_resource_id()) != resource_id_) {
      answer_ = Answer::kOtherResource;
      return;
    }
    const auto *orientation = row->pose_in_cell()->orientation_xyzw();
    if (orientation->size() != 4U) {
      answer_ = Answer::kMalformed;
      return;
    }
    const link::PositionXyz *position = row->pose_in_cell()->position_m();
    xyz_ = {position->x(), position->y(), position->z()};
    q_ = {orientation->Get(0U), orientation->Get(1U), orientation->Get(2U), orientation->Get(3U)};
    answer_ = Answer::kPose;
  }

  LeafStep OnResult(LeafContext &context) override {
    if (const link::LinkError *error = refused()) {
      if (HeldBeforeAdmission(View(error->code())))
        return LeafStep::NotStarted(RefusalOf(latches_.request_refusal));
      if (mode_ == Mode::kCommit)
        return Fail(CommitUnknown(*error));
      NodeFailure failure = RefusalOf(latches_.request_refusal);
      return Fail(std::move(failure));
    }
    if (mode_ == Mode::kCommit && failed_commit_) {
      const auto frame = latches_.result_failure.frame();
      const link::SceneSceneCommitResult &commit = *FailedCommitOf(*frame);
      if (HeldBeforeAdmission(View(commit.error()->code())))
        return LeafStep::NotStarted(TypedError::Of(frame->message(), *commit.error()));
      return Fail(CommitFailure(*commit.error(), commit));
    }
    if (mode_ == Mode::kCommit)
      return LeafStep::Succeeded();
    if (mode_ == Mode::kStateQuery) {
      if (answer_ != Answer::kState)
        return Fail(Failure(codes::kSceneProgramRequestFailed, StateFailureReason()));
      if (!StateMatched())
        return Fail(NotMatched());
      return LeafStep::Succeeded();
    }
    if (const std::string_view code = PoseFailureCode(); !code.empty())
      return Fail(Failure(code, PoseFailureReason()));
    const Quaternion q = *UnitOrientation();
    CanonicalValue expressed = Obj(
        {{"frame_ref", mode_ == Mode::kPoseViaFrames ? PoseFrameRefJson(*pose_frame_) : Obj({{"kind", Str("cell_frame")}})},
         {"position_m", CanonicalValue(CanonicalValue::Array{Num(xyz_[0]), Num(xyz_[1]), Num(xyz_[2])})},
         {"orientation",
          Obj({{"xyzw", CanonicalValue(CanonicalValue::Array{Num(q[0]), Num(q[1]), Num(q[2]), Num(q[3])})}})}});
    const auto &query = Params<params::SceneGetObjectPoseParameters>();
    return Finish(context, LeafStep::Succeeded(),
                  {KeyWrite{query.output_key.value_or(std::string()), std::move(expressed)}});
  }

  /// The result judged and not acted on yet (decision 143).
  std::optional<PendingEffect> PendingOfKind() const override {
    if (!result_judged())
      return std::nullopt;
    if (mode_ == Mode::kCommit && failed_commit_) {
      const link::SceneSceneCommitResult &commit = *FailedCommitOf(*latches_.result_failure.frame());
      const std::string_view code = View(commit.error()->code());
      if (HeldBeforeAdmission(code)) {
        PendingEffect effect = Effect(PendingEffectKind::kResultReady, PendingOutcome::kNotStarted);
        effect.code = code;
        return effect;
      }
      PendingEffect effect = Effect(PendingEffectKind::kFailurePending, PendingOutcome::kFailed);
      effect.code = NoEffect(commit.projection_status()) ? code : codes::kSceneProgramRequestFailed;
      return effect;
    }
    if (mode_ == Mode::kCommit)
      return Effect(PendingEffectKind::kResultReady, PendingOutcome::kSucceeded);
    if (mode_ == Mode::kStateQuery) {
      if (answer_ == Answer::kState && StateMatched())
        return Effect(PendingEffectKind::kResultReady, PendingOutcome::kSucceeded);
      PendingEffect effect = Effect(PendingEffectKind::kFailurePending, PendingOutcome::kFailed);
      effect.code = answer_ == Answer::kState ? codes::kSceneObjectNotMatched : codes::kSceneProgramRequestFailed;
      return effect;
    }
    if (const std::string_view code = PoseFailureCode(); !code.empty()) {
      PendingEffect effect = Effect(PendingEffectKind::kFailurePending, PendingOutcome::kFailed);
      effect.code = code;
      return effect;
    }
    PendingEffect effect = Effect(PendingEffectKind::kResultReady, PendingOutcome::kSucceeded);
    effect.writes_keys = true;
    return effect;
  }

  // O15: the Manager keeps no result lookup for a run's own commit; a lost
  // reply is an unknown outcome, never sent again, and the scene node fails
  // with `scene_program_request_failed` (production_ports.py
  // `SceneOutcomeUnknownError`: it has no `code`), its typed cause the
  // link's code in the details.
  [[nodiscard]] std::string_view LostRequestCode() const noexcept override {
    return codes::kSceneProgramRequestFailed;
  }

 private:
  enum class Mode : std::uint8_t { kCommit, kPoseQuery, kPoseViaFrames, kStateQuery };
  /// What the pose or state answer said (judged at its arrival).
  enum class Answer : std::uint8_t { kNone, kPose, kNoPose, kOtherResource, kMalformed, kState, kCrossed };

  /// `scene.check_object` (OD-608): one `scene_owner_read` naming the one
  /// object. It names no expected revision: the answer is the Scene as the
  /// owner holds it now, with this run's earlier scene commits in it (the
  /// Manager's scene lane serves the engine's scene requests in arrival
  /// order, and a commit is done before its result). The authored carrier
  /// is resolved here; the answer is judged at its arrival (JudgeState).
  LeafStep BeginStateQuery(LeafContext &context, const params::SceneCheckObjectParameters &check) {
    mode_ = Mode::kStateQuery;
    resource_id_ = check.scene_resource_id.has_value() ? std::string_view(*check.scene_resource_id)
                                                        : std::string_view();
    carrier_.reset();
    found_component_.reserve(link::catalog::kIdentityBytes);  // judging assigns into them (C2)
    found_target_.reserve(link::catalog::kIdentityBytes);
    if (check.target.has_value()) {
      auto target = binding().Target(check.target);
      if (auto *failure = std::get_if<NodeFailure>(&target))
        return Fail(std::move(*failure));
      carrier_ = std::move(std::get<TargetBinding>(target));
    }
    const std::array<std::string_view, 1U> ids{resource_id_};
    link::SceneSceneOwnerReadCommandIn members;
    members.scene_resource_ids = link::Seq<std::string_view>{ids.data(), ids.size()};
    OutgoingRequest request;
    request.frame = OutgoingRequest::L2{{}, {link::L2Request::scene_scene_owner_read, &members}};
    return SendOrReplay(context, request);
  }

  /// The read's answer (manager_daemon.cpp SelectSceneResources): no object
  /// row is absent; one row of this object is free (cell fixed) or carried,
  /// its attachment row naming the carrier. A Deployment the run did not
  /// capture is `kCrossed`, as a commit's (Begin). Nothing is allocated.
  void JudgeState(const link::SceneSceneOwnerReadResult *reply) {
    if (reply == nullptr) {
      answer_ = Answer::kOtherResource;
      return;
    }
    const CapturedIdentity &captured = binding().IntentIdentity();
    const link::ProjectionRevision &projection = *reply->projection_revision();
    const auto crossed = [](const std::string &expected, const flatbuffers::String *actual) {
      return !expected.empty() && View(actual) != expected;
    };
    if (crossed(captured.expected_retained_bundle_id, projection.retained_bundle_id()) ||
        crossed(captured.expected_graph_revision, projection.graph_revision())) {
      answer_ = Answer::kCrossed;
      return;
    }
    const link::LogicalSceneSnapshot &scene = *reply->logical_scene();
    const auto &objects = *scene.objects();
    if (objects.size() == 0U) {
      answer_ = Answer::kState;
      state_ = link::SceneObjectState::absent;
      return;
    }
    if (objects.size() != 1U || View(objects.Get(0U)->scene_resource_id()) != resource_id_) {
      answer_ = Answer::kOtherResource;
      return;
    }
    answer_ = Answer::kState;
    const link::CarriedPlacement *carried = objects.Get(0U)->placement_as_carried();
    if (carried == nullptr) {
      state_ = link::SceneObjectState::free;
      return;
    }
    state_ = link::SceneObjectState::carried;
    found_component_.clear();
    found_target_.clear();
    for (const auto *row : *scene.carried_object_attachments())
      if (View(row->carried_object_attachment_id()) == View(carried->carried_object_attachment_id())) {
        found_component_.assign(View(row->controllable_component_id()).substr(0U, link::catalog::kIdentityBytes));
        found_target_.assign(View(row->command_target_id()).substr(0U, link::catalog::kIdentityBytes));
      }
    carried_by_target_ = carrier_.has_value() && found_component_ == carrier_->component_id &&
                         found_target_ == carrier_->command_target_id;
  }
  /// Whether the judged state is one the author chose; carried counts only
  /// when the authored carrier, if any, carries the object.
  [[nodiscard]] bool StateMatched() const {
    const auto &chosen = Params<params::SceneCheckObjectParameters>().succeed_when;
    if (!chosen.has_value() || std::find(chosen->begin(), chosen->end(), state_) == chosen->end())
      return false;
    return state_ != link::SceneObjectState::carried || !carrier_.has_value() || carried_by_target_;
  }
  /// `scene_object_not_matched` (OD-608, as `io_input_not_matched`): the
  /// object, the state found and, when carried, its carrier.
  [[nodiscard]] NodeFailure NotMatched() const {
    link::ErrorDetailsSceneObjectIn details;
    details.scene_resource_id = resource_id_;
    details.state = link::EnumNameSceneObjectState(state_);
    if (state_ == link::SceneObjectState::carried && !found_component_.empty()) {
      details.component_id = std::string_view(found_component_);
      details.command_target_id = std::string_view(found_target_);
    }
    return TypedError::Encode(codes::kSceneObjectNotMatched, details);
  }
  [[nodiscard]] ErrorReason StateFailureReason() const {
    return answer_ == Answer::kCrossed ? ErrorReason::deployment_mismatch : ErrorReason::scene_other_resource_named;
  }

  /// `scene.get_object_pose` (executable_node_resolver.py
  /// `FramedObjectPoseQuery` 399-440): the Scene owner answers in the cell
  /// frame; any other declared frame is one `frame_transform` query of the
  /// object's own frame on the `frames` element.
  LeafStep BeginPoseQuery(LeafContext &context, const params::SceneGetObjectPoseParameters &query,
                          const link::ProjectionRevision *projection) {
    resource_id_ = query.scene_resource_id.has_value() ? std::string_view(*query.scene_resource_id)
                                                        : std::string_view();
    if (query.frame.has_value() && !std::holds_alternative<params::CellFrameReference>(query.frame->value)) {
      mode_ = Mode::kPoseViaFrames;
      pose_frame_ = &*query.frame;
      params::PoseFrameRef object_frame;
      object_frame.value = params::SceneResourceReference{std::string(resource_id_)};
      auto source = binding().Frame(object_frame, "scene_resource_id");
      if (auto *failure = std::get_if<NodeFailure>(&source))
        return Fail(std::move(*failure));
      auto target = binding().Frame(*query.frame, "frame");
      if (auto *failure = std::get_if<NodeFailure>(&target))
        return Fail(std::move(*failure));
      const auto mark = shared_.arena.Here();
      link::QuaternionIn orientation;
      orientation.w = 1.0;
      link::PositionMIn position;
      link::PoseIn identity;
      identity.orientation = &orientation;
      identity.position_m = &position;
      link::FrameTransformQueryIn transform;
      transform.schema_version = link::TargetObservationQuerySchema::v3;
      transform.program_binding_id = binding().program_binding_id();
      transform.pose = &identity;
      transform.source_frame = MotionReferenceInOf(shared_.arena, std::get<intent::MotionReference>(source));
      transform.target_frame = MotionReferenceInOf(shared_.arena, std::get<intent::MotionReference>(target));
      link::QueryTargetCommandIn members;
      members.query = {link::TargetObservationQuery::frame_transform, &transform};
      OutgoingRequest request;
      request.frame = OutgoingRequest::L1{{}, {link::L1Request::frames_query_target, &members}};
      LeafStep step = SendOrReplay(context, request);
      shared_.arena.Rewind(mark);
      return step;
    }
    if (projection == nullptr)
      return Fail(Failure(codes::kSceneProgramRequestFailed, ErrorReason::scene_revision_not_pushed));
    mode_ = Mode::kPoseQuery;
    // production_ports.py:6648-6651 & manager_daemon.cpp:1713-1721:
    // `scene_pose_query` takes exactly `expected_projection_revision` and
    // `scene_resource_ids`.
    link::SceneRevisionIn scene;
    link::ProjectionRevisionIn expected;
    ExpectedRevisionIn(*projection, expected, scene);
    const std::array<std::string_view, 1U> ids{resource_id_};
    link::SceneScenePoseQueryCommandIn members;
    members.expected_projection_revision = &expected;
    members.scene_resource_ids = {ids.data(), ids.size()};
    OutgoingRequest request;
    request.frame = OutgoingRequest::L2{{}, {link::L2Request::scene_scene_pose_query, &members}};
    return SendOrReplay(context, request);
  }

  /// The commit kinds' operations (their views made in the arena, rewound
  /// by Begin after the send).
  LeafStep BeginCommit(LeafContext &context, const link::ProjectionRevision &projection,
                       const link::SceneRevisionValue &revision) {
    using Op = link::SceneOperation;
    link_input::Arena &arena = shared_.arena;
    if (const auto *add = std::get_if<params::SceneAddObjectParameters>(&inputs_.parameters)) {
      link::AddObjectOperationIn operation;
      return PlacedCommit(context, projection, *add, operation, Op::add_object);
    }
    if (const auto *upsert = std::get_if<params::SceneUpsertObjectParameters>(&inputs_.parameters)) {
      link::UpsertObjectOperationIn operation;
      return PlacedCommit(context, projection, *upsert, operation, Op::upsert_object);
    }
    if (const auto *update = std::get_if<params::SceneUpdateObjectPoseParameters>(&inputs_.parameters)) {
      auto placed = binding().ScenePose(update->pose, "pose");
      if (auto *failure = std::get_if<NodeFailure>(&placed))
        return Fail(std::move(*failure));
      const SceneCommitPose &pose = std::get<SceneCommitPose>(placed);
      // `provider_evidence` and `expected_attached` null.
      link::UpdateObjectPoseOperationIn operation;
      operation.frame_ref = FrameRefInOf(arena, pose.frame_ref);
      operation.pose = PoseInOf(arena, pose.pose);
      operation.scene_resource_id = ResourceOf(*update);
      return SendCommit(context, projection, {Op::update_object_pose, &operation}, "scene.transaction");
    }
    if (const auto *remove = std::get_if<params::SceneRemoveObjectParameters>(&inputs_.parameters)) {
      link::RemoveObjectOperationIn operation;
      operation.scene_resource_id = ResourceOf(*remove);
      return SendCommit(context, projection, {Op::remove_object, &operation}, "scene.transaction");
    }
    if (const auto *attach = std::get_if<params::SceneAttachCarriedObjectParameters>(&inputs_.parameters))
      return Attach(context, projection, *attach);
    return Detach(context, projection, revision, Params<params::SceneDetachCarriedObjectParameters>());
  }

  template <class Parameters>
  [[nodiscard]] static std::string_view ResourceOf(const Parameters &parameters) {
    return parameters.scene_resource_id.has_value() ? std::string_view(*parameters.scene_resource_id)
                                                    : std::string_view();
  }

  /// `scene.add_object` / `scene.upsert_object`: pose, then shape.
  template <class Parameters, class OperationIn>
  LeafStep PlacedCommit(LeafContext &context, const link::ProjectionRevision &projection,
                        const Parameters &parameters, OperationIn &operation, const link::SceneOperation kind) {
    auto placed = binding().ScenePose(parameters.pose, "pose");
    if (auto *failure = std::get_if<NodeFailure>(&placed))
      return Fail(std::move(*failure));
    auto shape = binding().SceneShape(parameters.shape);
    if (auto *failure = std::get_if<NodeFailure>(&shape))
      return Fail(std::move(*failure));
    const SceneCommitPose &pose = std::get<SceneCommitPose>(placed);
    operation.frame_ref = FrameRefInOf(shared_.arena, pose.frame_ref);
    operation.pose = PoseInOf(shared_.arena, pose.pose);
    operation.scene_resource_id = ResourceOf(parameters);
    operation.shape = ShapeInOf(shared_.arena, std::get<SceneCommitShape>(shape));
    return SendCommit(context, projection, {kind, &operation}, "scene.transaction");
  }

  /// Detach: the resource's unique attachment, from the attachments F17
  /// carries at the revision the commit names (production_ports.py:6903-6945).
  LeafStep Detach(LeafContext &context, const link::ProjectionRevision &projection,
                  const link::SceneRevisionValue &revision, const params::SceneDetachCarriedObjectParameters &detach) {
    auto target_found = binding().Target(detach.target);
    if (auto *failure = std::get_if<NodeFailure>(&target_found))
      return Fail(std::move(*failure));
    const auto &target = std::get<TargetBinding>(target_found);
    const std::string_view resource_id = ResourceOf(detach);
    const link::SceneRevisionAttachment *match = nullptr;
    std::size_t matches = 0U;
    for (const auto *row : *revision.attachments())
      if (View(row->scene_resource_id()) == resource_id) {
        match = row;
        ++matches;
      }
    if (matches != 1U)
      return Fail(Unbound("scene_resource_id", ProblemKind::cardinality, ErrorReason::carried_attachment_invalid));
    if (View(match->controllable_component_id()) != target.component_id ||
        View(match->command_target_id()) != target.command_target_id)
      return Fail(Unbound("target", ProblemKind::mismatch, ErrorReason::carried_attachment_invalid));
    if (View(match->carried_object_attachment_id()).empty() ||
        View(match->carried_object_attachment_revision()).empty())
      return Fail(
          Unbound("carried_object_attachment_id", ProblemKind::empty, ErrorReason::carried_attachment_invalid));
    link::DetachCarriedObjectAtCurrentPoseOperationIn operation;
    operation.carried_object_attachment_id = View(match->carried_object_attachment_id());
    operation.expected_carried_object_attachment_revision = View(match->carried_object_attachment_revision());
    operation.expected_command_target_id = target.command_target_id;
    operation.expected_controllable_component_id = target.component_id;
    operation.expected_scene_resource_id = resource_id;
    return SendCommit(context, projection, {link::SceneOperation::detach_carried_object_at_current_pose, &operation},
                      "scene.carried_attachment");
  }

  /// The attach; with the carrier frame `active_tcp` the holder frame is the
  /// latest pushed active-TCP fact's (F7, O14).
  LeafStep Attach(LeafContext &context, const link::ProjectionRevision &projection,
                  const params::SceneAttachCarriedObjectParameters &attach) {
    auto target_found = binding().Target(attach.target);
    if (auto *failure = std::get_if<NodeFailure>(&target_found))
      return Fail(std::move(*failure));
    const auto &target = std::get<TargetBinding>(target_found);
    if (attach.carrier_frame.has_value() == attach.carrier_frame_ref.has_value())
      return Fail(Unbound("carrier_frame", ProblemKind::cardinality));
    // (0.4.1's "invalid carrier frame selector" cannot arrive: the reader
    // admits only `{kind: active_tcp}`, OD-493.)
    params::FrameReference active;
    const params::FrameReference *frame = nullptr;
    if (attach.carrier_frame.has_value()) {
      const KeptFact *kept = context.LatestFact(ActiveTcpFactKey(target.component_id));
      const link::ActiveTcpValue *tcp = kept != nullptr ? kept->as<link::ActiveTcpValue>() : nullptr;
      const link::TcpEntryReference *entry = tcp != nullptr ? tcp->entry() : nullptr;
      if (entry == nullptr)
        return Fail(Unbound("carrier_frame", ProblemKind::missing, ErrorReason::active_tcp_unavailable));
      active.component_id = View(entry->frame()->component_id());
      active.frame_id = View(entry->frame()->frame_id());
      frame = &active;
    } else {
      frame = &*attach.carrier_frame_ref;
    }
    auto carrier = binding().Carrier(target, *frame, attach.carrier_frame_ref.has_value(), attach.touch_bodies);
    if (auto *failure = std::get_if<NodeFailure>(&carrier))
      return Fail(std::move(*failure));
    const auto &resolved = std::get<CarrierResolution>(carrier);
    const std::string_view resource_id = ResourceOf(attach);
    const std::string attachment_id =
        AttachmentId(attempt_.program_run_id, resource_id, target.component_id, target.command_target_id);
    auto *roles = shared_.arena.Make<std::string_view>(resolved.touch_body_roles.size());
    for (std::size_t i = 0U; i < resolved.touch_body_roles.size(); ++i)
      roles[i] = resolved.touch_body_roles[i];
    link::AttachCarriedObjectOperationIn operation;
    operation.carried_object_attachment_id = attachment_id;
    operation.command_target_id = target.command_target_id;
    operation.controllable_component_id = target.component_id;
    operation.expected_component_attachment_revisions = {};
    operation.frame_role_id = resolved.frame_role_id;
    operation.scene_resource_id = resource_id;
    operation.touch_body_roles = {roles, resolved.touch_body_roles.size()};
    if (!resolved.own)
      operation.carrier_component_id = resolved.carrier_component_id;
    link::GraspLostResponseIn lost;
    if (attach.on_grasp_lost.has_value()) {
      const params::SceneAttachCarriedObjectOnGraspLost &authored = *attach.on_grasp_lost;
      lost.raise_alarm = authored.raise_alarm.value_or(true);
      lost.stop_motion = authored.stop_motion.value_or(true);
      if (authored.set_key.has_value() && authored.set_key->value.has_value())
        lost.set_key = std::string_view(*authored.set_key->value);
      if (authored.detach_on_overclose.value_or(false)) lost.detach_on_overclose = true;
      if (!lost.raise_alarm || !lost.stop_motion || lost.set_key.has_value() ||
          lost.detach_on_overclose.has_value())
        operation.on_grasp_lost = &lost;
    }
    return SendCommit(context, projection, {link::SceneOperation::attach_carried_object, &operation},
                      "scene.carried_attachment");
  }

  /// The one `scene_commit` (production_ports.py `_send_commit`): its
  /// request context and attribution, the expected revisions, the run's
  /// node evidence when one is owed (runtime.py `program_node_evidence`).
  LeafStep SendCommit(LeafContext &context, const link::ProjectionRevision &projection,
                      const link::UnionIn<link::SceneOperation> operation, const std::string_view owner_api) {
    const KeptFact *cell = context.LatestFact(CellFactKey());
    const link::CellValue *cell_value = cell != nullptr ? cell->as<link::CellValue>() : nullptr;
    const std::string request_key = minter().Next();
    link::SceneRequestContextIn request_context;
    request_context.request_key = request_key;
    request_context.source_label = "manyforge.behavior.program_scene";
    link::RequestAttributionIn attribution;  // principal_id null
    attribution.assurance = link::AttributionAssurance::unverified;
    attribution.transport = link::AttributionTransport::http;
    link::SceneRevisionIn scene;
    link::ProjectionRevisionIn expected;
    ExpectedRevisionIn(projection, expected, scene);
    link::SceneTransactionRequestIn transaction;  // program_reset_scene_authorization null
    transaction.attribution = &attribution;
    if (cell_value != nullptr)
      transaction.expected_admission_generation = cell_value->admission_generation();
    transaction.expected_projection_revision = &expected;
    transaction.operation = operation;
    transaction.request_context = &request_context;
    // TODO(S3b lead): NodeEvidenceSource answers a JSON object; read here
    // at its edge until it answers the typed evidence.
    std::optional<Object> owed;
    link::ProgramNodeEvidenceIn evidence;
    if (services().evidence != nullptr)
      owed = services().evidence->ProgramNodeEvidence(attempt_, owner_api);
    if (owed.has_value()) {
      const auto count = [&owed](const std::string_view name) {
        return static_cast<std::uint64_t>(NumberOf(Find(*owed, name)).value_or(0.0));
      };
      evidence.node_attempt_id = count("node_attempt_id");
      evidence.node_instance_id = TextView(Find(*owed, "node_instance_id"));
      evidence.owner_api = TextView(Find(*owed, "owner_api"));
      evidence.parent_program_cycle_claim_generation = count("parent_program_cycle_claim_generation");
      evidence.program_run_id = count("program_run_id");
      transaction.program_node_evidence = &evidence;
    }
    link::SceneSceneCommitCommandIn members;
    members.transaction = &transaction;
    OutgoingRequest request;
    request.frame = OutgoingRequest::L2{{}, {link::L2Request::scene_scene_commit, &members}};
    return SendAndWait(context, request);
  }

  /// The scene owner's failed commit in `frame` (a SceneSceneCommitResult
  /// with `error`), else null.
  [[nodiscard]] static const link::SceneSceneCommitResult *FailedCommitOf(const LinkFrame &frame) noexcept {
    const link::L2ResultFrame *result = frame.l2_result();
    const link::SceneSceneCommitResult *commit = result != nullptr ? result->value_as_scene_scene_commit() : nullptr;
    return commit != nullptr && commit->error() != nullptr ? commit : nullptr;
  }
  /// The owner proved the failed commit had no effect.
  [[nodiscard]] static bool NoEffect(const link::SceneProjectionCommitStatus status) noexcept {
    return status == link::SceneProjectionCommitStatus::not_attempted ||
           status == link::SceneProjectionCommitStatus::rejected_rollback_proven;
  }
  /// production_ports.py `_scene_result` / `_send_commit`: only a failure
  /// the owner proved without effect (its typed `projection_status`
  /// `not_attempted` or `rejected_rollback_proven`, OD-499 (47)) keeps the
  /// owner's typed error. An uncertain projection leaves the outcome
  /// unknown (CommitUnknown). Act only (cold).
  [[nodiscard]] static NodeFailure CommitFailure(const link::LinkError &error,
                                                const link::SceneSceneCommitResult &commit) {
    if (NoEffect(commit.projection_status()))
      return TypedError::CopyOf(error);
    return CommitUnknown(error);
  }
  /// An unconfirmed commit (an uncertain projection, or a refusal: the
  /// Manager answered without the scene owner's outcome): its outcome is
  /// unknown, `scene_program_request_failed` with the owner's error as its
  /// typed cause, as a lost reply.
  [[nodiscard]] static NodeFailure CommitUnknown(const link::LinkError &error) {
    link::ErrorDetailsSceneObjectIn details;
    details.outcome = link::ErrorDetailsApplyOutcome::unknown;
    return TypedError::Encode(codes::kSceneProgramRequestFailed, ErrorReason::outcome_unconfirmed, details,
                              {.cause = &error});
  }

  /// The pose answer's unit orientation; nullopt when it is malformed (a
  /// zero or non-finite quaternion, a non-finite position).
  [[nodiscard]] std::optional<Quaternion> UnitOrientation() const {
    auto unit = NormalizeQuaternion(q_);
    if (std::holds_alternative<std::string>(unit) || !std::isfinite(xyz_[0]) || !std::isfinite(xyz_[1]) ||
        !std::isfinite(xyz_[2]))
      return std::nullopt;
    return std::get<Quaternion>(unit);
  }
  /// The pose answer's failure code (empty: its pose is good).
  [[nodiscard]] std::string_view PoseFailureCode() const {
    if (answer_ == Answer::kPose && UnitOrientation().has_value())
      return {};
    return mode_ == Mode::kPoseViaFrames ? codes::kFrameTransformFailed : codes::kSceneProgramRequestFailed;
  }
  [[nodiscard]] ErrorReason PoseFailureReason() const {
    if (mode_ == Mode::kPoseViaFrames)
      return ErrorReason::answer_malformed;
    if (answer_ == Answer::kNoPose)
      return ErrorReason::scene_pose_absent;
    if (answer_ == Answer::kOtherResource)
      return ErrorReason::scene_other_resource_named;
    return ErrorReason::scene_pose_malformed;
  }

  Mode mode_{Mode::kCommit};
  /// The node's `scene_resource_id` (a view into its parameters).
  std::string_view resource_id_;
  /// The authored frame of a pose read through `frames` (its parameters').
  const params::PoseFrameRef *pose_frame_{nullptr};
  Answer answer_{Answer::kNone};
  /// The judged commit result is the scene owner's failure (its frame in
  /// `latches_.result_failure`).
  bool failed_commit_{false};
  std::array<double, 3> xyz_{};
  /// x, y, z, w as answered.
  Quaternion q_{};
  /// Check object: the authored carrier (resolved at Begin), the judged
  /// state, and whether that carrier carries the object.
  std::optional<TargetBinding> carrier_;
  link::SceneObjectState state_{link::SceneObjectState::absent};
  bool carried_by_target_{false};
  /// The found carrier of a carried object (capacity reserved at Begin).
  std::string found_component_;
  std::string found_target_;
};

// ---------------------------------------------------------------------------
// Motion, Set TCP, gripper command (robot and gripper elements).
// ---------------------------------------------------------------------------

/// The retry causes an automatic retry admits (v2_owner.py `_retry_for`).
constexpr std::array<link::MotionRetryCause, 2> kRetryCauses{link::MotionRetryCause::planning_no_effect,
                                                             link::MotionRetryCause::collision_stop_nominal};

[[nodiscard]] bool IsInterruptMotion(const link::NodeParameters kind) noexcept {
  return kind == link::NodeParameters::motion_move_until_signal || kind == link::NodeParameters::motion_probe_search;
}

/// production_ports.py `_motion_spec` of a joint target.
[[nodiscard]] std::variant<intent::MotionSpec, NodeFailure> MotionSpec(
    const params::MotionMoveToJointTargetParameters &p) {
  if (!p.goal.has_value())
    return Unbound("goal", ProblemKind::missing);
  // OD-493: the reader admits only entries with a joint name and a number.
  intent::JointGoal joint;
  for (const auto &goal : *p.goal) {
    joint.joint_names.push_back(goal.joint_name);
    joint.positions_rad.push_back(goal.position_rad);
  }
  return intent::MotionSpec(std::move(joint));
}

/// The same of a Cartesian path.
[[nodiscard]] std::variant<intent::MotionSpec, NodeFailure> MotionSpec(
    const params::MotionFollowCartesianPathParameters &p) {
  if (!p.path.has_value())
    return Unbound("path", ProblemKind::missing);
  intent::CartesianPath motion;
  for (const auto &waypoint : *p.path) {
    auto pose = TypedPose(waypoint);
    if (std::holds_alternative<std::string>(pose))
      return Unbound("path", ProblemKind::invalid_value);
    motion.waypoints.push_back(std::get<intent::Pose>(pose));
    motion.blend_radii_m.push_back(waypoint.blend_radius_m.has_value() ? *waypoint.blend_radius_m
                                                                       : p.blend_radius_m.value_or(0.0));
  }
  motion.max_translation_step_m = p.max_translation_step_m.value_or(0.0);
  motion.max_rotation_step_rad = p.max_rotation_step_rad.value_or(0.0);
  motion.max_angular_speed_rad_s = p.max_angular_speed_rad_s.value_or(0.0);
  motion.max_linear_acceleration_mps2 = p.max_linear_acceleration_mps2.value_or(0.0);
  motion.max_angular_acceleration_rad_s2 = p.max_angular_acceleration_rad_s2.value_or(0.0);
  motion.speed_mode = p.cartesian_timing;
  motion.fallback_policy = p.fallback_policy.value_or(link::CartesianFallbackPolicy::fail_closed);
  return intent::MotionSpec(std::move(motion));
}

/// The same of a pose goal: move_to_pose (`goal` a MotionPose) and the
/// interrupt moves (`goal` a StoredPose).
template <class P>
[[nodiscard]] std::variant<intent::MotionSpec, NodeFailure> MotionSpec(const P &p) {
  if (!p.goal.has_value())
    return Unbound("goal", ProblemKind::wrong_type);
  auto pose = TypedPose(*p.goal);
  if (std::holds_alternative<std::string>(pose))
    return Unbound("goal", ProblemKind::invalid_value);
  intent::PoseGoal motion;
  motion.goal = std::get<intent::Pose>(pose);
  // A null `motion_type` was no `joint` (the runner read its text).
  if (!p.motion_type.has_value())
    return Unbound("motion_type", ProblemKind::unsupported);
  if (*p.motion_type == link::MoveMotionType::linear) {
    motion.motion_type = link::PoseMotionType::linear;
    motion.max_translation_step_m = p.max_translation_step_m;
    motion.max_rotation_step_rad = p.max_rotation_step_rad;
    motion.max_angular_speed_rad_s = p.max_angular_speed_rad_s;
    motion.max_linear_acceleration_mps2 = p.max_linear_acceleration_mps2;
    motion.max_angular_acceleration_rad_s2 = p.max_angular_acceleration_rad_s2;
    motion.speed_mode = p.cartesian_timing;
  }
  return intent::MotionSpec(std::move(motion));
}

/// program.py `_IDENTIFIER_RE` (`^[a-z][a-z0-9_.-]*$`) or, `catalog`,
/// `_CATALOG_IDENTIFIER_RE` (`^[A-Za-z0-9][A-Za-z0-9_.-]*$`), at most 128.
[[nodiscard]] bool SelectorIdentifier(const std::string_view text, const bool catalog) {
  if (text.empty() || text.size() > 128U)
    return false;
  const auto lower = [](const char c) { return c >= 'a' && c <= 'z'; };
  const auto upper = [](const char c) { return c >= 'A' && c <= 'Z'; };
  const auto digit = [](const char c) { return c >= '0' && c <= '9'; };
  const char first = text.front();
  if (catalog ? !(lower(first) || upper(first) || digit(first)) : !lower(first))
    return false;
  return std::all_of(text.begin() + 1, text.end(), [&](const char c) {
    return lower(c) || digit(c) || c == '_' || c == '.' || c == '-' || (catalog && upper(c));
  });
}

/// program.py `motion_tcp_selection(direct_references=True)`, the strict
/// selector check the runner made on the frozen selector at the Start.
/// OD-493: the reader admits only the three kinds with exactly their
/// members, so the identifiers are what is left to check.
[[nodiscard]] std::optional<NodeFailure> CheckTcpSelector(const params::TcpSelector &selector) {
  const auto check = [](const std::string_view path, const std::string_view component, const std::string_view member,
                        const std::string_view value) -> std::optional<NodeFailure> {
    if (!SelectorIdentifier(component, false))
      return Unbound(std::string(path) + ".component_id", ProblemKind::invalid_identifier);
    if (!SelectorIdentifier(value, true))
      return Unbound(std::string(path) + "." + std::string(member), ProblemKind::invalid_identifier);
    return std::nullopt;
  };
  const auto target = [&](const params::TargetReference &row) {
    return check("parameters.tcp_endpoint.target", row.component_id, "command_target_id", row.command_target_id);
  };
  if (const auto *of_target = std::get_if<params::DefaultTcpOfTarget>(&selector.value))
    return target(of_target->target);
  if (const auto *entry = std::get_if<params::TcpEntrySelector>(&selector.value)) {
    // The runner checked the members in name order: `frame`, then `target`.
    if (auto failure =
            check("parameters.tcp_endpoint.frame", entry->frame.component_id, "frame_id", entry->frame.frame_id))
      return failure;
    return target(entry->target);
  }
  return std::nullopt;
}

/// production_ports.py `_tcp_selector_payload`: `current` is the attempt's
/// active TCP (the derived key's snapshot value, a Program value). An absent
/// selector is `current`, as the runner defaulted it; a present one is
/// checked first.
[[nodiscard]] std::variant<intent::TcpSelector, NodeFailure> TcpSelector(
    const std::optional<params::TcpSelector> &selector, const CanonicalValue *active_tcp) {
  if (selector.has_value())
    if (auto failure = CheckTcpSelector(*selector))
      return std::move(*failure);
  if (!selector.has_value() || std::holds_alternative<params::CurrentTcp>(selector->value)) {
    if (active_tcp == nullptr || !active_tcp->is_object())
      return Unbound("tcp_endpoint", ProblemKind::missing, ErrorReason::active_tcp_unavailable);
    const CanonicalValue *target = active_tcp->find_object_member("target");
    const CanonicalValue *frame = active_tcp->find_object_member("frame");
    if (target == nullptr || frame == nullptr || active_tcp->as_object().size() != 2U)
      return Unbound("tcp_endpoint", ProblemKind::mismatch, ErrorReason::active_tcp_unavailable);
    return intent::TcpSelector(intent::TcpEntrySelector{TargetOf(target), FrameOf(frame)});
  }
  if (const auto *of_target = std::get_if<params::DefaultTcpOfTarget>(&selector->value))
    return intent::TcpSelector(intent::DefaultTcpOfTarget{TargetOf(of_target->target)});
  const auto &entry = std::get<params::TcpEntrySelector>(selector->value);
  return intent::TcpSelector(intent::TcpEntrySelector{TargetOf(entry.target), FrameOf(entry.frame)});
}

/// The authored `planner_override`: the members it sets (a null one is not
/// set); none when it is absent.
[[nodiscard]] std::optional<intent::PlannerOverride> Planner(const std::optional<params::PlannerOverride> &planner) {
  if (!planner.has_value())
    return std::nullopt;
  intent::PlannerOverride out;
  out.search = planner->search;
  out.optimize = planner->optimize;
  out.n = planner->n;
  out.collision_check_step_rad = planner->collision_check_step_rad;
  out.max_nodes = planner->max_nodes;
  return out;
}

/// The F4 row a fact frame carries (null when it carries none).
[[nodiscard]] const link::OperationAssessmentValue *AssessmentRowOf(const LinkFrame &frame) noexcept {
  const auto *fact = frame.l1_fact();
  const auto *row = fact != nullptr ? fact->fact_as_operation_assessment() : nullptr;
  return row != nullptr ? row->value() : nullptr;
}

/// A motion kind's `triggers` (D30); null for a kind without them.
[[nodiscard]] const std::optional<std::vector<params::MotionTrigger>> *TriggerList(const params::Parameters &parameters) {
  return std::visit([](const auto &p) -> const std::optional<std::vector<params::MotionTrigger>> * {
    if constexpr (requires { p.triggers; })
      return &p.triggers;
    else
      return nullptr;
  }, parameters);
}

void TriggerPointIn(const params::MotionTriggerPoint &point, link::MotionTriggerPointIn &in) {
  in.from = point.from;
  in.distance_m = point.distance_m;
  in.time_s = point.time_s;
}

/// The `triggers[]` of a motion's Start (`submit`, or B's `arm`), in
/// `arena` (contract §3.3): values as resolved for this Start, `fired` and
/// `travelled` from the node's execution so far (D30 b). Nullopt for none.
[[nodiscard]] std::optional<link::Seq<link::TriggerRequestIn>> TriggersIn(link_input::Arena &arena, const params::Parameters &parameters,
                                                             const TriggerProgress &progress) {
  const auto *list = TriggerList(parameters);
  if (list == nullptr || !list->has_value() || (*list)->empty())
    return std::nullopt;
  const auto &rows = **list;
  const std::size_t count = rows.size();  // at most kMaxMotionTriggers (Program validation)
  auto *requests = arena.Make<link::TriggerRequestIn>(count);
  auto *triggers = arena.Make<link::MotionTriggerIn>(count);
  auto *signals = arena.Make<link::SignalReferenceIn>(count);
  auto *points = arena.Make<link::MotionTriggerPointIn>(3U * count);
  auto *travelled = arena.Make<link::TriggerTravelledIn>(1U);
  travelled->distance_m = progress.travelled_distance_m;
  travelled->time_s = progress.travelled_time_s;
  for (std::size_t i = 0U; i < count; ++i) {
    const params::MotionTrigger &row = rows[i];
    signals[i].component_id = row.signal.component_id;
    signals[i].signal_name = row.signal.signal_name;
    link::MotionTriggerIn &trigger = triggers[i];
    trigger.signal = &signals[i];
    trigger.value = row.value;
    TriggerPointIn(row.point, points[3U * i]);
    trigger.point = &points[3U * i];
    if (row.point_if_not_blended_in.has_value()) {
      TriggerPointIn(*row.point_if_not_blended_in, points[3U * i + 1U]);
      trigger.point_if_not_blended_in = &points[3U * i + 1U];
    }
    if (row.point_if_blending_out.has_value()) {
      TriggerPointIn(*row.point_if_blending_out, points[3U * i + 2U]);
      trigger.point_if_blending_out = &points[3U * i + 2U];
    }
    requests[i].trigger = &trigger;
    requests[i].fired = progress.Fired(i);
    requests[i].travelled = travelled;
  }
  return link::Seq<link::TriggerRequestIn>{requests, count};
}

/// The motion kinds (v2_owner.py MotionTaskAdapter and
/// InterruptMotionTaskAdapter; production_ports.py
/// `program_motion_participant`): one `submit`, opened (E4, O). Kept: the
/// outcome mapping (preempted, superseded, refused_by_priority by
/// `preempted_result`), automatic retries (R6) and `node_outcome`. New:
/// held before admission is not started (E4), the stop pose of the
/// interrupt moves written to `stop_pose_key` (D27). The authored planning
/// and execution timeouts travel in the payload and count from this Start
/// (R7).
///
/// Typed Judge (DESIGN-042-typed-judge.md §2, OD-507, OD-511): the submit's
/// ok result is copied whole at its arrival (LeafLatches::submit: every path
/// reads its typed SubmitResult again at Act); each F4
/// `operation_assessment` row naming the request is copied whole into its
/// base slot (before / after the result, the two decided slots) and becomes
/// the acted row when Act takes it; the acceptance's operation id and the
/// close's `accepted` are scalars. The slots are reserved at run open at the
/// schema's maxima, and a row past them closed the link at its admission
/// (OD-510 (2)), so Judge allocates nothing and always keeps the row.
class MotionAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    outcome_key_declared_ = store().program().Find(NodeOutcomeKey(attempt_.node_instance_id)) != nullptr;
    // `node_outcome` is `none` at each new attempt (S2.2 ResetNodeOutcome).
    if (auto *committed = committed_motion()) {
      // The motion already crossed the host's dispatch boundary. Bind the
      // exact request and the captured inputs without sending a second Start.
      target_ = std::move(committed->motion.target);
      payload_ = std::move(committed->motion.payload);
      accepted_operation_id_ = committed->operation_id;
      AdoptRequest(committed->request, *target_, committed->operation_id.has_value());
      if (auto failure = ResetOutcome())
        committed_outcome_reset_failure_ = std::move(*failure);
      return Waiting();
    }
    if (auto failure = ResetOutcome())
      return Fail(std::move(*failure));
    auto built = Payload();
    if (auto *failure = std::get_if<NodeFailure>(&built))
      return Fail(std::move(*failure));
    payload_ = std::move(std::get<intent::MotionPayload>(built));
    return Submit(context);
  }

  // --- Judge (no effects, nothing allocated beyond the reserved latches). ---

  void LatchAccepted(const LinkFrame &accepted) override {
    const auto *frame = accepted.l1_accepted();
    const auto *value = frame == nullptr ? nullptr
        : frame->value_type() == link::L1Accepted::target_arm ? frame->value_as_target_arm()
        : frame->value_as_target_submit();
    if (value != nullptr)
      accepted_operation_id_ = value->operation_id();
  }

  void LatchResult(LeafContext &, const LinkFrame &result) override {
    if (step_ == Step::kSubmitted) {
      // The submit's result, read on every path at Act; the wait it enters
      // once acted on is worked out at the first F4 row after it.
      const auto *frame = result.l1_result();
      // OD-513 (14): kept once, in the run owner's store (its owner kept it
      // first when the run has one).
      if (frame != nullptr)
        latches_.request->KeepResult(result.message(), *frame);
      judged_wait_ = JudgedWait{true, RowWait::kNone, nullptr};
      return;
    }
    judged_wait_ = JudgedWait{false, RowWait::kNone, nullptr};
    if (step_ == Step::kClosingForRetry || step_ == Step::kClosingForInterrupt ||
        step_ == Step::kDrainingInterruption) {
      const auto *frame = result.l1_result();
      const auto *reply = frame != nullptr ? frame->value_as_target_close_operation() : nullptr;
      close_accepted_ = reply != nullptr && reply->result() != nullptr && reply->result()->accepted();
    }
  }

  /// OD-470 (au): every F4 row judged at its arrival; a row that ends the
  /// wait the judged events leave decides (kept, never replaced).
  // TODO(decision 145, design §1.2 open 2-3): a coalesced F4 delivery's
  // `visited` edges (`resident`) are not read here; each row is judged on
  // its latest value, as delivered row by row today.
  Judgement JudgeRequestFact(LeafContext &, const LinkFrame &frame) override {
    const auto *fact = frame.l1_fact();
    const auto *assessment = fact != nullptr ? fact->fact_as_operation_assessment() : nullptr;
    if (assessment == nullptr || assessment->value() == nullptr)
      return Judgement::kNothing;  // no other fact naming a submit changes anything
    const link::OperationAssessmentValue &row = *assessment->value();
    if (judged_wait_.has_value() && judged_wait_->from_result) {
      // The result judged and not acted on: the wait it enters, with the
      // latest F4 row judged before it (what OnResult will read).
      const link::SubmitResult *value = refused() == nullptr ? Result() : nullptr;
      judged_wait_ = JudgedWait{false, value != nullptr ? ResultWait(*value, BeforeResultRow()) : RowWait::kNone,
                                value};
    }
    const link::SubmitResult *value = nullptr;
    const RowWait wait = judged_wait_.has_value() ? judged_wait_->wait : CurrentWait(value);
    if (judged_wait_.has_value())
      value = judged_wait_->value;
    if (wait == RowWait::kNone || !RowDecides(wait, value, row))
      return Judgement::kKeep;
    // Decided: the wait the decision leaves (InterruptResult again after the
    // participant Stops: a settled assessment may still be waited for).
    decided_wait_ = wait;
    judged_wait_ = JudgedWait{
        false, wait == RowWait::kParticipantStops ? InterruptWait(*value, &row) : RowWait::kNone, value};
    return Judgement::kDecided;
  }

  void LatchRequestFact(const LinkFrame &fact, const FactSlot slot) override {
    TypedCopy<link::OperationAssessmentValue> &latch = latches_.judged->f4[SlotIndex(slot)];
    if (const link::OperationAssessmentValue *row = AssessmentRowOf(fact); row == nullptr || !latch.SetCopy(*row))
      latch.Clear();
    if (slot == FactSlot::kBeforeResult)
      before_result_judged_ = true;
    if (slot == FactSlot::kDecided0 || slot == FactSlot::kDecided1)
      decided_slot_ = SlotIndex(slot);
  }

  /// What the latched result or decided row will apply at Act (decision
  /// 143, DESIGN-042-typed-judge.md §3). The interrupt moves' rule-row
  /// judgment (JudgeInterruptOperation) is Act's: the descriptor maps their
  /// `ended_by` as the result names it.
  std::optional<PendingEffect> PendingOfKind() const override {
    if (result_judged() && refused() == nullptr) {
      switch (step_) {
        case Step::kSubmitted: {
          const link::SubmitResult *value = Result();
          const link::OperationAssessmentValue *row = BeforeResultRow();
          if (value != nullptr && ResultWait(*value, row) != RowWait::kNone)
            return std::nullopt;  // it waits for a later F4 row
          return DescribeResult(value, row);
        }
        case Step::kClosingForRetry:
          if (close_accepted_)
            return std::nullopt;  // the retry follows
          return DescribeFailure(TerminalCode(Result(), codes::kOperationFailed), false);
        case Step::kClosingForInterrupt:
          return DescribeMapped(Result(), AssessmentFact(), pending_interrupt_trip_.value_or(false),
                                pending_interrupt_outcome_, close_accepted_);
        case Step::kDrainingInterruption: {
          const bool late = drained_interruption_.has_value() && drained_interruption_->stopped_by_earlier_failure();
          PendingEffect effect = Effect(PendingEffectKind::kFailurePending,
                                        late ? PendingOutcome::kStoppedByEarlierFailure : PendingOutcome::kInterrupted);
          if (drained_interruption_.has_value() && drained_interruption_->failure().has_value())
            effect.code = drained_interruption_->failure()->code();
          return effect;
        }
        case Step::kCheckingAttention:
        case Step::kWaitingAssessment:
        case Step::kWaitingParticipantStops:
          break;
      }
      return std::nullopt;
    }
    if (!decided_slot_.has_value() || !judged_wait_.has_value() || judged_wait_->wait != RowWait::kNone)
      return std::nullopt;
    const link::OperationAssessmentValue *row = latches_.judged->f4[*decided_slot_].get();
    const link::SubmitResult *value = Result();
    switch (decided_wait_) {
      case RowWait::kOrdinaryStop:
        return DescribeInterrupted(value, row);
      case RowWait::kParticipantStops:
      case RowWait::kSettled:
        if (pending_interrupt_)
          return DescribeInterrupt(value, row, pending_interrupt_outcome_, pending_ended_by_);
        if (failed_)
          return DescribeFailed(value, row);
        break;
      case RowWait::kFailureDecidable:
        return DescribeFailed(value, row);
      case RowWait::kNone:
        break;
    }
    return std::nullopt;
  }

  // --- Act. ---

  LeafStep OnResult(LeafContext &context) override {
    // Acted on: the acted state is the wait again (OD-470 (au)).
    judged_wait_.reset();
    if (step_ == Step::kClosingForRetry)
      return AfterRetryClose(context);
    if (step_ == Step::kCheckingAttention)
      return AfterAttention(context);
    if (step_ == Step::kClosingForInterrupt)
      return AfterInterruptClose(context);
    if (step_ == Step::kDrainingInterruption)
      return EndStopped(context, std::move(*drained_interruption_));
    if (const link::LinkError *error = refused())
      return OnRefusal(context, *error);
    const link::SubmitResult *result = Result();
    if (result == nullptr) {
      // A submit withdrawn before it was sent (L1Result `withdrawn`,
      // `{outcome: not_started}`): the runner's ordinary failure of an
      // operation without its own error (no operation: nothing waits).
      if (IsInterruptMotion(kind())) {
        if (CloseEligible())
          SendCloseAfter(context, nullptr);
        return Outcome(context, Fail(TerminalFailure(nullptr, codes::kOperationFailed)), "failed");
      }
      return DecideFailure(context, nullptr);
    }
    const link::SubmitResult &value = *result;
    KeepTriggerProgress(value);
    // OD-498 (a) G3-1 (0.4.2 node_actions.cpp:1884-1931): held before
    // admission is not started; a node stopped by an earlier failure names
    // the node that failed (no host producer before phase 5); preempted,
    // superseded and refused by priority name the winner the result's
    // `operation.preemption.by` carries.
    switch (PathOf(value)) {
      case ResultPath::kHeld:
        return LeafStep::NotStarted(
            TypedError::Make(codes::kProgramNodeStopFenceActive, ErrorReason::held_before_admission));
      case ResultPath::kInterruptRule:
        return InterruptResult(context, value.outcome(), EndedBy(value));
      case ResultPath::kInterruptStopFailed:
        // A trip contained beyond the rule's threshold: the rule failed.
        return InterruptResult(context, value.outcome(), link::MotionEndedBy::rule_failed);
      case ResultPath::kInterrupted:
      case ResultPath::kStoppedByEarlierFailure:
        return FinishInterruption(context, value);
      case ResultPath::kPreempted: {
        const std::string_view outcome = link::EnumNameMotionOutcome(value.outcome());
        // `preempted_result` decides; never held, never retried.
        if (PreemptedSuccess())
          return Outcome(context, LeafStep::Succeeded(), outcome);
        // The winner: the result's `operation.preemption.by` (null when the
        // result names no preemption).
        const link::OperationPreemption *preemption =
            value.operation() != nullptr ? value.operation()->preemption() : nullptr;
        const link::OperationPreemptionActor *winner = preemption != nullptr ? preemption->by() : nullptr;
        link::OperationPreemptionActorIn by;
        if (winner != nullptr) {
          by.operation_id = winner->operation_id();
          by.node_instance_id = View(winner->node_instance_id());
          by.node_attempt_id = winner->node_attempt_id();
        }
        if (value.outcome() == link::MotionOutcome::preempted) {
          link::ErrorDetailsPreemptionIn details;
          details.by = winner != nullptr ? &by : nullptr;
          return Outcome(context, Fail(TypedError::Encode(codes::kMotionPreempted, details)), outcome);
        }
        if (value.outcome() == link::MotionOutcome::superseded) {
          link::ErrorDetailsPreemptionIn details;
          details.by = winner != nullptr ? &by : nullptr;
          return Outcome(context, Fail(TypedError::Encode(codes::kMotionSuperseded, details)), outcome);
        }
        // refused_by_priority: the winner as the refusal's `winner_*` members
        // (OnRefusal), decimal ids as the Kernel writes them.
        link::ErrorDetailsKernelRefusalIn details;
        if (winner != nullptr) {
          details.winner_operation_id = winner->operation_id();
          details.winner_node_attempt_id = winner->node_attempt_id();
        }
        details.winner_node_instance_id = by.node_instance_id;
        return Outcome(context, Fail(TypedError::Encode(codes::kRefusedByPriority, details)), outcome);
      }
      case ResultPath::kInterruptOther:
        return InterruptResult(context, value.outcome(), EndedBy(value));
      case ResultPath::kSucceeded:
        if (committed_outcome_reset_failure_)
          return Fail(std::move(*committed_outcome_reset_failure_));
        // OD-450: the Kernel retires the completed operation itself.
        return Outcome(context, LeafStep::Succeeded(), "completed");
      case ResultPath::kFailed:
        break;
    }
    // Failed (v2_owner.py `_settle`, `_fail_to_tree`, `_advance_close`): the
    // Kernel's close permission on the current assessment decides first. An
    // eligible failure is retried only once its close was accepted (R6); a
    // final failure is closed when permitted, else its operation is
    // retained for Reset. A node whose own recovery policy holds its failure
    // keeps the operation live (the run owner keeps that close).
    // When automatic retries are configured, wait for a settled F4 assessment
    // (`v2_owner.py:2692-2695`) because `mf_engine_ends` can deliver `Result`
    // before `mf_engine_facts` pushes F4.
    if (FailureWaits(value, AssessmentFact())) {
      failed_ = true;
      step_ = Step::kWaitingAssessment;
      return LeafStep::Running(Wait::ForRequest(*request()));
    }
    return DecideFailure(context, &value);
  }

  LeafStep OnRequestFact(LeafContext &context, link::L1Fact, const FactSlot slot) override {
    // Acted on: the row is the acted one; the acted state is the wait again.
    judged_wait_.reset();
    std::swap(latches_.judged->acted, latches_.judged->f4[SlotIndex(slot)]);
    if (slot == FactSlot::kBeforeResult)
      before_result_judged_ = false;
    if (decided_slot_ == SlotIndex(slot))
      decided_slot_.reset();
    if (pending_ordinary_stop_) {
      pending_ordinary_stop_ = false;
      step_ = Step::kSubmitted;
      return FinishInterruption(context, *Result());
    }
    if (step_ == Step::kWaitingParticipantStops && pending_interrupt_ &&
        !InterruptStopPending(InterruptOperation(*Result(), AssessmentFact()))) {
      step_ = Step::kSubmitted;
      return TakePendingInterrupt(context);
    }
    if (step_ == Step::kWaitingAssessment &&
        (failed_ ? FailureDecidable(AssessmentFact()) : AssessmentSettled(AssessmentFact()))) {
      step_ = Step::kSubmitted;
      if (pending_interrupt_)
        return TakePendingInterrupt(context);
      if (failed_) {
        failed_ = false;
        return DecideFailure(context, Result());
      }
    }
    return Waiting();
  }

  LeafStep OnOther(LeafContext &context, const RunEvent &event) override {
    if (backoff_ && std::holds_alternative<DeadlineReached>(event)) {
      // The delay is Program time with held time left out (v2_owner.py:2717).
      const Nanoseconds waited = Elapsed(context, true) - retry_wait_started_;
      if (waited < RetryDelay()) {
        SetDeadline(context.ProgramNow() + (RetryDelay() - waited));
        return Waiting();
      }
      ClearDeadline();
      backoff_ = false;
      if (auto failure = ResetOutcome())
        return Fail(std::move(*failure));
      // O5 (v2_owner.py `_update`, BACKOFF): the owner's motion-attention
      // check an operator Retry makes, before any motion effect; the
      // Kernel's refusal keeps its own code. The fresh submit follows.
      step_ = Step::kCheckingAttention;
      const std::string key = NodeKey(KeyPhase::kAutomaticRetry, static_cast<std::uint8_t>(retries_used_));
      link::RequestContextIn request_context;
      request_context.request_key = key;
      request_context.source_label = "program_recovery_control";
      link::ProgramNodeMotionAttentionCheckIn check;
      check.schema_version = link::ProgramNodeMotionAttentionCheckSchema::v2;
      check.request_context = &request_context;
      check.program_run_id = attempt_.program_run_id;
      check.node_instance_id = attempt_.node_instance_id;
      link::CheckProgramNodeMotionAttentionCommandIn members;
      members.attribution = AttributionOf(link::L1Request::run_check_program_node_motion_attention);
      members.request = &check;
      OutgoingRequest request;
      request.frame =
          OutgoingRequest::L1{link::ElementIn{}, {link::L1Request::run_check_program_node_motion_attention, &members}};
      return SendAndWait(context, request);
    }
    return Waiting();
  }

  EndResult OnEnd(LeafContext &context) override {
    // OD-622: the parent ends the node, so its execution ends; a result
    // still on its way adds nothing to the next one's trigger progress.
    carry_.triggers.Reset();
    ended_by_parent_ = true;
    if (pending_ordinary_stop_)
      return EndResult::Ending(Wait::ForRequest(*request()));
    if (backoff_ || step_ == Step::kWaitingAssessment || step_ == Step::kWaitingParticipantStops)
      return EndResult::Ended();  // Between two attempts or after terminal result: nothing to cancel.
    // production_ports.py `_cancel` (3512-3517): an operation whose pushed
    // state is already terminal gets no Stop; the node waits for the result
    // already on its way, which decides the outcome.
    if (request().has_value() && PushedTerminal()) {
      ClearDeadline();
      return EndResult::Ending(Wait::ForRequest(*request()));
    }
    return ActionBase::OnEnd(context);
  }

 private:
  // --- The latched state. ---

  /// The submit's latched result (null for a withdrawn one, or none yet).
  [[nodiscard]] const link::SubmitResult *Result() const noexcept {
    return latches_.request->submit_result.get();
  }
  /// The request's last F4 row taken (acted on).
  [[nodiscard]] const link::OperationAssessmentValue *AssessmentFact() const noexcept {
    return latches_.judged->acted.get();
  }
  /// The latest F4 row judged before the judged result (what OnResult will
  /// read): the one judged and not acted on yet, else the acted one.
  [[nodiscard]] const link::OperationAssessmentValue *BeforeResultRow() const noexcept {
    return before_result_judged_ ? latches_.judged->f4[0].get() : AssessmentFact();
  }
  [[nodiscard]] static std::size_t SlotIndex(const FactSlot slot) noexcept {
    switch (slot) {
      case FactSlot::kBeforeResult:
        return 0U;
      case FactSlot::kAfterResult:
        return 1U;
      case FactSlot::kDecided0:
        return 2U;
      case FactSlot::kDecided1:
        break;
    }
    return 3U;
  }
  [[nodiscard]] static std::optional<link::MotionEndedBy> EndedBy(const link::SubmitResult &value) noexcept {
    const auto ended = value.ended_by();
    return ended.has_value() ? std::optional<link::MotionEndedBy>(ended.value()) : std::nullopt;
  }
  /// The terminal error's code of `value` (TerminalFailure's), else `fallback`.
  [[nodiscard]] static std::string_view TerminalCode(const link::SubmitResult *value,
                                                     const std::string_view fallback) noexcept {
    const link::LinkError *error = value != nullptr ? value->terminal_error() : nullptr;
    return error != nullptr && !View(error->code()).empty() ? View(error->code()) : fallback;
  }

  // --- The authored parameters (OD-493: typed; each read where it is a
  // member of the kind, absent otherwise, as the runner read it by name). ---

  template <class Fn>
  [[nodiscard]] auto WithParams(Fn &&fn) const {
    return std::visit(std::forward<Fn>(fn), inputs_.parameters);
  }
  /// `preempted_result: success` (the ordinary moves only).
  [[nodiscard]] bool PreemptedSuccess() const {
    return WithParams([](const auto &p) {
      if constexpr (requires { p.preempted_result; })
        return p.preempted_result == std::optional<link::NodeResultChoice>(link::NodeResultChoice::success);
      else
        return false;
    });
  }
  /// `on_signal` / `on_no_signal` mapped: success, unless authored failure;
  /// unauthored: a trip, or any end of move_until_signal, is success.
  [[nodiscard]] bool MappedSuccess(const bool trip) const {
    const auto mapped = WithParams([trip](const auto &p) -> std::optional<link::NodeResultChoice> {
      if constexpr (requires { p.on_signal; })
        return trip ? p.on_signal : p.on_no_signal;
      else
        return std::nullopt;
    });
    if (!mapped.has_value())
      return trip || kind() == link::NodeParameters::motion_move_until_signal;
    return *mapped == link::NodeResultChoice::success;
  }
  /// The interrupt moves' `stop_pose_key` (typed; none for the others).
  [[nodiscard]] const std::optional<std::string> *StopPoseKey() const {
    return WithParams([](const auto &p) -> const std::optional<std::string> * {
      if constexpr (requires { p.stop_pose_key; })
        return &p.stop_pose_key;
      else
        return nullptr;
    });
  }
  [[nodiscard]] const std::optional<params::FrameReference> *BaseFrame() const {
    return WithParams([](const auto &p) -> const std::optional<params::FrameReference> * {
      if constexpr (requires { p.base_frame; })
        return &p.base_frame;
      else
        return nullptr;
    });
  }
  [[nodiscard]] const std::optional<std::vector<params::MockSignalSimulation>> *MockRows() const {
    return WithParams([](const auto &p) -> const std::optional<std::vector<params::MockSignalSimulation>> * {
      if constexpr (requires { p.mock_simulation; })
        return &p.mock_simulation;
      else
        return nullptr;
    });
  }
  [[nodiscard]] std::optional<std::string_view> StageParameter(const bool success_through) const {
    return WithParams([success_through](const auto &p) -> std::optional<std::string_view> {
      if constexpr (requires { p.success_through_stage_id; }) {
        const auto &stage = success_through ? p.success_through_stage_id : p.stop_entry_stage_id;
        return stage.has_value() ? std::optional<std::string_view>(*stage) : std::nullopt;
      } else {
        return std::nullopt;
      }
    });
  }

  /// The operation's state as the request's last pushed F4 shows it is not
  /// active (production_ports.py `_observation(pushed=True)`, `_cancel`).
  [[nodiscard]] bool PushedTerminal() const {
    const auto snapshot = OperationSnapshotFromFacts(request()->request_id, RequestFacts{AssessmentFact(), nullptr});
    return snapshot.has_value() && snapshot->state != OperationState::kActive;
  }

  /// `node_outcome` is `none` again at each new attempt and each retry
  /// (S2.2 ResetNodeOutcome; v2_owner.py:2553-2569).
  [[nodiscard]] std::optional<NodeFailure> ResetOutcome() {
    auto reset = store().ResetNodeOutcome(attempt_.node_instance_id);
    if (auto *refused = std::get_if<TypedError>(&reset)) {
      // v2_owner.py: the rejected outcome write is the owner's output
      // rejection (`a_rejected_outcome_write_fails_the_node`); the store's
      // refusal (blackboard_write_failed, its only one) is its cause (C18).
      return TypedError::Make(codes::kOwnerOutputRejected, std::nullopt, {.cause = &refused->error()});
    }
    return std::nullopt;
  }

  [[nodiscard]] std::variant<intent::MotionPayload, NodeFailure> Payload() {
    // The builder is shared with the correction preview (RP-11).
    auto built = MotionPayload(binding(), std::string(node_id()), inputs_,
                               NodeKey(KeyPhase::kMove, static_cast<std::uint8_t>(retries_used_)));
    if (auto *failure = std::get_if<NodeFailure>(&built))
      return std::move(*failure);
    auto &parts = std::get<MotionPayloadParts>(built);
    target_ = std::move(parts.target);
    blend_zone_m_ = parts.blend_zone_m;
    blend_recheck_goal_ = parts.blend_recheck_goal;
    return std::move(parts.payload);
  }

  LeafStep Submit(LeafContext &context) {
    // Each automatic retry is one more request of this attempt: its own key
    // (part = the retry's number), planned afresh (R6).
    const intent::OperationIntent operation =
        NodeOperation(binding(), attempt_, NodeKey(KeyPhase::kProgramNode, static_cast<std::uint8_t>(retries_used_)),
                      *target_, "execution.trajectory.execute", payload_);
    accepted_operation_id_.reset();
    const auto mark = shared_.arena.Here();
    link::SubmitCommandIn submit;
    submit.attribution = AttributionOf(link::L1Request::target_submit);
    submit.operation = &OperationIntentInOf(shared_.arena, operation);
    link::SubmitMembersIn members;
    members.submit = &submit;
    const bool blend_requested = blend_zone_m_.value_or(0.0) > 0.0;
    if (blend_requested && context.AllowMotionBlend()) {
      members.blend_zone_m = blend_zone_m_;
      if (blend_recheck_goal_) members.blend_recheck_goal = true;  // OD-671
    }
    members.preparation_id = context.ConsumeMotionPreparation(
        *target_, payload_, retries_used_ == 0U && !IsInterruptMotion(kind()));
    // S5.3 (D30, contract §3.3): the triggers, values fixed at this Start,
    // with this execution's fired indices and travelled distance and time.
    members.triggers = TriggersIn(shared_.arena, inputs_.parameters, carry_.triggers);
    // O4: on the Mock lane an interrupt motion's input script rides with its
    // first Start, as the I/O nodes' (the runner's interrupt adapter;
    // OD-498 (a) G3-2), on the L1 row (BATCH-050-ROWS-2 C7).
    if (IsInterruptMotion(kind()) && retries_used_ == 0U)
      if (const auto *rows = MockRows(); rows != nullptr)
        members.mock_simulation = MockScript(shared_.arena, *rows, carry_, attempt_, binding(), services().mock_lane);
    OutgoingRequest request;
    request.frame = OutgoingRequest::L1{ElementOf(*target_), {link::L1Request::target_submit, &members}};
    request.motion_blend_requested = blend_requested;
    // F4 may follow the result (S1.6 `FactRequestRuleOf`): the run owner
    // keeps the route while the bookkeeping after it runs or a hold waits
    // for the assessment, and releases it.
    request.facts_follow_result = true;
    LeafStep step = SendAndWait(context, request);
    shared_.arena.Rewind(mark);
    return step;
  }

  /// The submit's refusal (Act).
  LeafStep OnRefusal(LeafContext &context, const link::LinkError &error) {
    const std::string_view code = View(error.code());
    if (HeldBeforeAdmission(code))
      return LeafStep::NotStarted(RefusalOf(latches_.request_refusal));
    if (code == codes::kRefusedByPriority) {
      // v2_owner.py `_on_priority_refusal`: refused at Execute (no effect
      // started), it ends like a preempted node: `preempted_result`
      // decides, never held, never retried. The failure names the winner
      // as the Kernel reported it (production_ports.py
      // `a_newcomer_refused_by_priority_names_the_winner`).
      if (PreemptedSuccess())
        return Outcome(context, LeafStep::Succeeded(), "refused_by_priority");
      const auto *winner = error.details_as_kernel_refusal();
      link::ErrorDetailsKernelRefusalIn details;
      const auto text = [](const flatbuffers::String *value) {
        return value != nullptr ? std::optional<std::string_view>(value->string_view()) : std::nullopt;
      };
      if (winner != nullptr) {
        details.winner_operation_id = winner->winner_operation_id();
        details.winner_node_instance_id = text(winner->winner_node_instance_id());
        details.winner_node_attempt_id = winner->winner_node_attempt_id();
      }
      return Outcome(context, Fail(TypedError::Encode(codes::kRefusedByPriority, details)), "refused_by_priority");
    }
    if (code == codes::kRuleHolds || code == "cartesian_path_moving_takeover_refused" ||
        code == codes::kEngineLinkCapacityExceeded || code == "io_device_stalled" ||
        code == codes::kMockSimulationRefused)
      return Outcome(context, Fail(RefusalOf(latches_.request_refusal)), "failed");
    // A transport failure is no refusal (kernel_client.py `execute`: a code
    // in EXECUTION_TRANSPORT_FAILURE_CODES is raised as is, and
    // production_ports.py 2675-2710 records the start as a failed task
    // `operation_admission_outcome_unknown`, the error's text its message).
    if (code == "execution_owner_unavailable" || code == "execution_command_transport_failure" ||
        code == "execution_command_response_invalid")
      return Outcome(context, Fail(Failure(codes::kOperationAdmissionOutcomeUnknown, std::nullopt, {.cause = &error})),
                     "failed");
    // Other admission refusals (kernel_client.py 652
    // KernelOperationAdmissionRejectedError, re-raised by production_ports.py
    // 2663-2675): the runner's `owner_request_failed` with the host's own
    // details unchanged (v2_owner.py 1729-1730 `_record_owner_error`,
    // 299-306; failure_details.py 144 `exception_failure_details`); the
    // host's code is not a member.
    return Outcome(context,
                   Fail(Recoded(RefusalOf(latches_.request_refusal), codes::kOwnerRequestFailed, ErrorReason::owner_refused)),
                   "failed");
  }

  [[nodiscard]] static bool StoppedByLateFailure(const link::SubmitResult &value) noexcept {
    return value.outcome() == link::MotionOutcome::stopped_by_earlier_failure;
  }
  /// A stopped motion's own end. One stopped by an earlier failure names the
  /// node that failed; it is no failure of its own.
  [[nodiscard]] LeafStep StoppedStep(const link::SubmitResult &value) const {
    if (!StoppedByLateFailure(value))
      return LeafStep::Interrupted(InterruptedReason(&value));
    link::NodeAddressIn caused;
    link::ErrorDetailsExecutionAbortIn details;
    if (const link::NodeAddress *by = value.caused_by(); by != nullptr) {
      caused.node_attempt_id = by->node_attempt_id();
      caused.node_instance_id = View(by->node_instance_id());
      details.caused_by = &caused;
    }
    return LeafStep::StoppedByEarlierFailure(TypedError::Encode(codes::kStoppedByEarlierFailure, details));
  }
  /// The outcome key says that an earlier failure stopped the motion; an
  /// interruption writes none.
  LeafStep EndStopped(LeafContext &context, LeafStep step) {
    if (!step.stopped_by_earlier_failure())
      return step;
    const auto *details = step.failure()->error().details_as_execution_abort();
    const link::NodeAddress *by = details != nullptr ? details->caused_by() : nullptr;
    const bool own_trigger = by != nullptr && by->node_attempt_id() == attempt_.node_attempt_id &&
                             View(by->node_instance_id()) == attempt_.node_instance_id;
    return Outcome(context, std::move(step), "stopped_by_earlier_failure", {}, own_trigger);
  }

  LeafStep FinishInterruption(LeafContext &context, const link::SubmitResult &value) {
    // The cause's node fails, not this one: the motion's own retry and
    // `pause_for_operator` do not apply, and its operation is closed before
    // the tree goes on, so the next branch may use the same participant.
    const bool late = StoppedByLateFailure(value);
    if ((late || !IsInterruptMotion(kind())) && request().has_value()) {
      // A motion its parent ended (v2_owner.py `drain_invalidated`,
      // 1909-1980, with `_close_decidable` 560-640): it waits, resident, until
      // the Kernel's current assessment of THIS stopped execution decides
      // its closure (close permission, a settled status, intervention
      // evidence) or a read shows it retired; until then the next branch
      // must not use the participant.
      const link::OperationAssessmentValue *fact = AssessmentFact();
      if (Resident(value, fact)) {
        const link::RecoveryAssessment *current = CurrentInterruptedAssessment(fact);
        const bool close = current != nullptr && current->eligible_close();
        if (StoppedUndecided(fact)) {
          pending_ordinary_stop_ = true;
          step_ = Step::kWaitingAssessment;
          return LeafStep::Running(Wait::ForRequest(*request()));
        }
        if (!late && RetryCollision(current)) return CloseForRetry(context, &value);
        // Decided: an operator hold stays resident for its Resume; an ended
        // child (drain_invalidated) and a Program-requested Stop, fault or
        // collision (`_fail_to_tree`: the run owner records its failure) are
        // closed when closable, unless the node's own `pause_for_operator`
        // holds the failed operation live; the node ends only once the close
        // answers, so the next branch may use the same participant.
        const bool operator_hold =
            current != nullptr && current->recovery_class() == link::RecoveryClass::ordinary_operator_stop;
        const bool program_stop = !ending() && !operator_hold;
        LeafStep final_step = StoppedStep(value);
        if (close && (ending() || late || (program_stop && !capture_.holds_failure))) {
          CloseRequest request;
          BuildClose(request, &value, false);
          ForgetRequest();
          step_ = Step::kDrainingInterruption;
          auto sent = SendAndWait(context, request.out);
          if (!sent.running())
            return EndStopped(context, std::move(final_step));  // An impossible close leaves the operation for Reset.
          drained_interruption_ = std::move(final_step);
          return sent;
        }
      }
    }
    if (!late && ending() && IsInterruptMotion(kind()) && Assessment() != nullptr && CloseEligible())
      SendCloseAfter(context, &value);
    return EndStopped(context, StoppedStep(value));
  }

  /// FinishInterruption's first question: the stopped operation is still
  /// resident (v2_owner.py `_settle` / `_await_settled_assessment`: a result
  /// that names a resident operation waits until the Kernel's assessment of
  /// THIS stopped execution is decided; its class is read only then: the
  /// Kernel first classes every Stopped operation an operator hold and
  /// reclassifies a Program-requested Stop once its attribution settles
  /// (resource_addressed_kernel_status.cpp 735-741), so an early class
  /// cannot decide. An ended child then closes (D4); any other node returns
  /// its result and the run owner records the Stop (E12)).
  [[nodiscard]] bool Resident(const link::SubmitResult &value, const link::OperationAssessmentValue *fact) const {
    const bool retired = fact != nullptr && !fact->resident();
    const auto named = ResidentOf(request()->request_id, RequestFacts{fact, &value});  // no snapshot built (C2)
    const bool resident_named = named.has_value() && *named != std::optional<bool>(false);
    return !retired && (ending() || resident_named);
  }
  /// Its second: the Kernel's assessment of this stopped execution does not
  /// decide its closure yet (no close permission, no settled status, no
  /// intervention evidence).
  [[nodiscard]] static bool StoppedUndecided(const link::OperationAssessmentValue *fact) {
    const link::RecoveryAssessment *current = CurrentInterruptedAssessment(fact);
    const bool close = current != nullptr && current->eligible_close();
    return AssessmentPending(current) ||
           (!close && !(current != nullptr && SettledStatus(current->status())) && !InterventionEvidence(fact));
  }
  /// `RecoveryAssessmentStatus` retry_ready / action_required /
  /// reset_required (execution_recovery_support.cpp; `waiting` and
  /// `unavailable` are not settled).
  [[nodiscard]] static bool SettledStatus(const link::RecoveryAssessmentStatus status) noexcept {
    return status == link::RecoveryAssessmentStatus::retry_ready ||
           status == link::RecoveryAssessmentStatus::action_required ||
           status == link::RecoveryAssessmentStatus::reset_required;
  }
  /// FinishInterruption waits for a later F4 row (pending_ordinary_stop_).
  [[nodiscard]] bool OrdinaryStopWaits(const link::SubmitResult &value,
                                       const link::OperationAssessmentValue *fact) const {
    return (StoppedByLateFailure(value) || !IsInterruptMotion(kind())) && request().has_value() &&
           Resident(value, fact) && StoppedUndecided(fact);
  }
  /// A failed result waits for a decidable assessment (retry budget left)
  /// only while its operation is resident, as OrdinaryStopWaits (OD-503): a
  /// `resident: false` result has no later F4 and is judged at once.
  [[nodiscard]] bool FailureWaits(const link::SubmitResult &value, const link::OperationAssessmentValue *fact) const {
    return HasRetryBudget() && !FailureDecidable(fact) && request().has_value() && value.operation() != nullptr &&
           Resident(value, fact);
  }

  /// Which way the request's (ok) result goes (OnResult, and the wait a
  /// result judged at its arrival enters, OD-470 (au)).
  enum class ResultPath : std::uint8_t {
    kHeld,
    kInterruptRule,
    kInterruptStopFailed,
    kInterrupted,
    kStoppedByEarlierFailure,
    kPreempted,
    kInterruptOther,
    kSucceeded,
    kFailed,
  };
  /// The result's path, in 0.4.2's order (node_actions.cpp:1884-1931).
  [[nodiscard]] ResultPath PathOf(const link::SubmitResult &value) const {
    const link::MotionOutcome outcome = value.outcome();
    if (outcome == link::MotionOutcome::held_before_admission)
      return ResultPath::kHeld;
    // interrupt_outcome.py: a trip the Kernel contained leaves the operation
    // stopped; the rule's outcome (`ended_by` condition, end_reached or a
    // failed rule) is the node's result, before any Stop handling.
    if (IsInterruptMotion(kind())) {
      const auto ended_by = EndedBy(value);
      if (ended_by == link::MotionEndedBy::condition || ended_by == link::MotionEndedBy::end_reached ||
          ended_by == link::MotionEndedBy::rule_failed)
        return ResultPath::kInterruptRule;
      // A trip contained beyond the rule's threshold: the Kernel keeps the
      // row Stopped with its error (motion_interrupt_backend_stop_failed,
      // resource_addressed_kernel_io_rules.cpp), so the host reports
      // `interrupted` without an `ended_by`. It is the rule's failed
      // containment (interrupt_outcome.py: `motion_interrupt_stop_failed`),
      // never an operator hold.
      const link::LinkError *error = value.terminal_error();
      if (outcome == link::MotionOutcome::interrupted && !ended_by.has_value() && error != nullptr &&
          View(error->code()) == codes::kMotionInterruptBackendStopFailed)
        return ResultPath::kInterruptStopFailed;
    }
    if (outcome == link::MotionOutcome::interrupted)
      return ResultPath::kInterrupted;
    if (outcome == link::MotionOutcome::stopped_by_earlier_failure)
      return ResultPath::kStoppedByEarlierFailure;
    if (outcome == link::MotionOutcome::preempted || outcome == link::MotionOutcome::superseded ||
        outcome == link::MotionOutcome::refused_by_priority)
      return ResultPath::kPreempted;
    if (IsInterruptMotion(kind()))
      return ResultPath::kInterruptOther;
    return outcome == link::MotionOutcome::succeeded ? ResultPath::kSucceeded : ResultPath::kFailed;
  }

  // --- OD-470 (au): every F4 row judged at its arrival. ---

  /// What the motion waits for in its F4 rows.
  enum class RowWait : std::uint8_t {
    kNone,
    /// FinishInterruption's: any row, decided by OrdinaryStopWaits.
    kOrdinaryStop,
    /// InterruptResult's: the covered participants no longer stopping.
    kParticipantStops,
    /// InterruptResult's: a settled assessment.
    kSettled,
    /// A failure's: a decidable assessment.
    kFailureDecidable,
  };
  /// The wait as the judged events leave it, before they are acted on, and
  /// the result it holds: the latched result (a view into the latch, stable
  /// until Act; no copy, C2). `from_result`: a result was judged; its wait is
  /// worked out at the first F4 row after it.
  struct JudgedWait {
    bool from_result{false};
    RowWait wait{RowWait::kNone};
    const link::SubmitResult *value{nullptr};
  };

  /// InterruptResult's wait for the result `value` with the F4 row `fact`
  /// (the outcome is the result's). A result that says `resident: false` has
  /// no later F4 and is judged at once, as in FailureWaits.
  [[nodiscard]] RowWait InterruptWait(const link::SubmitResult &value,
                                      const link::OperationAssessmentValue *fact) const {
    if (!request().has_value())
      return RowWait::kNone;
    if (InterruptStopPending(InterruptOperation(value, fact)))
      return RowWait::kParticipantStops;
    if (value.outcome() != link::MotionOutcome::succeeded && !AssessmentSettled(fact) &&
        value.operation() != nullptr && value.resident() != std::optional<bool>(false))
      return RowWait::kSettled;
    return RowWait::kNone;
  }

  /// The wait a result enters (OnResult), with the F4 row `fact` it reads.
  [[nodiscard]] RowWait ResultWait(const link::SubmitResult &value, const link::OperationAssessmentValue *fact) const {
    switch (PathOf(value)) {
      case ResultPath::kInterruptRule:
      case ResultPath::kInterruptStopFailed:
      case ResultPath::kInterruptOther:
        return InterruptWait(value, fact);
      case ResultPath::kInterrupted:
      case ResultPath::kStoppedByEarlierFailure:
        return OrdinaryStopWaits(value, fact) ? RowWait::kOrdinaryStop : RowWait::kNone;
      case ResultPath::kFailed:
        return FailureWaits(value, fact) ? RowWait::kFailureDecidable : RowWait::kNone;
      default:
        return RowWait::kNone;
    }
  }

  /// The wait the acted state is in (OnRequestFact's order), and its result.
  [[nodiscard]] RowWait CurrentWait(const link::SubmitResult *&value) const {
    value = Result();
    if (pending_ordinary_stop_)
      return RowWait::kOrdinaryStop;
    if (step_ == Step::kWaitingParticipantStops && pending_interrupt_)
      return RowWait::kParticipantStops;
    if (step_ == Step::kWaitingAssessment)
      return failed_ ? RowWait::kFailureDecidable : RowWait::kSettled;
    value = nullptr;
    return RowWait::kNone;
  }

  /// Whether the F4 row `row` ends `wait` (OnRequestFact's conditions).
  [[nodiscard]] bool RowDecides(const RowWait wait, const link::SubmitResult *value,
                                const link::OperationAssessmentValue &row) const {
    switch (wait) {
      case RowWait::kOrdinaryStop:
        return value != nullptr && !OrdinaryStopWaits(*value, &row);
      case RowWait::kParticipantStops:
        return value != nullptr && !InterruptStopPending(InterruptOperation(*value, &row));
      case RowWait::kSettled:
        return AssessmentSettled(&row);
      case RowWait::kFailureDecidable:
        return FailureDecidable(&row);
      case RowWait::kNone:
        break;
    }
    return false;
  }

  // --- The descriptors (PendingOfKind; allocation-free). ---

  [[nodiscard]] PendingEffect DescribeFailure(const std::string_view code, const bool sends_close) const {
    PendingEffect effect = Effect(PendingEffectKind::kFailurePending, PendingOutcome::kFailed);
    effect.code = code;
    effect.writes_keys = outcome_key_declared_;
    effect.sends_close = sends_close;
    return effect;
  }
  [[nodiscard]] std::optional<PendingEffect> DescribeResult(const link::SubmitResult *value,
                                                            const link::OperationAssessmentValue *fact) const {
    if (value == nullptr)
      return DescribeFailure(codes::kOperationFailed, IsInterruptMotion(kind()) && CloseEligible(fact));
    switch (PathOf(*value)) {
      case ResultPath::kInterruptRule:
      case ResultPath::kInterruptOther:
        return DescribeInterrupt(value, fact, value->outcome(), EndedBy(*value));
      case ResultPath::kInterruptStopFailed:
        return DescribeInterrupt(value, fact, value->outcome(), link::MotionEndedBy::rule_failed);
      case ResultPath::kInterrupted:
      case ResultPath::kStoppedByEarlierFailure:
        return DescribeInterrupted(value, fact);
      case ResultPath::kPreempted: {
        if (PreemptedSuccess()) {
          PendingEffect effect = Effect(PendingEffectKind::kResultReady, PendingOutcome::kSucceeded);
          effect.writes_keys = outcome_key_declared_;
          return effect;
        }
        return DescribeFailure(value->outcome() == link::MotionOutcome::preempted    ? codes::kMotionPreempted
                               : value->outcome() == link::MotionOutcome::superseded ? codes::kMotionSuperseded
                                                                                     : codes::kRefusedByPriority,
                               false);
      }
      case ResultPath::kHeld: {
        PendingEffect effect = Effect(PendingEffectKind::kResultReady, PendingOutcome::kNotStarted);
        effect.code = codes::kProgramNodeStopFenceActive;
        return effect;
      }
      case ResultPath::kSucceeded: {
        PendingEffect effect = Effect(PendingEffectKind::kResultReady, PendingOutcome::kSucceeded);
        effect.writes_keys = outcome_key_declared_;
        return effect;
      }
      case ResultPath::kFailed:
        break;
    }
    return DescribeFailed(value, fact);
  }
  /// DecideFailure's: a retry is no end (nothing listed).
  [[nodiscard]] std::optional<PendingEffect> DescribeFailed(const link::SubmitResult *value,
                                                            const link::OperationAssessmentValue *fact) const {
    if (RetryEligible(fact))
      return std::nullopt;
    const link::RecoveryAssessment *current = CurrentFailureAssessment(fact);
    return DescribeFailure(TerminalCode(value, codes::kOperationFailed),
                           current != nullptr && current->eligible_close());
  }
  /// FinishInterruption's.
  [[nodiscard]] std::optional<PendingEffect> DescribeInterrupted(const link::SubmitResult *value,
                                                                 const link::OperationAssessmentValue *fact) const {
    PendingEffect effect = Effect(PendingEffectKind::kFailurePending, PendingOutcome::kInterrupted);
    effect.code = codes::kNodeRequestInterrupted;
    if (value == nullptr)
      return effect;
    const bool late = StoppedByLateFailure(*value);
    if (late) {
      effect = Effect(PendingEffectKind::kFailurePending, PendingOutcome::kStoppedByEarlierFailure);
      effect.code = codes::kStoppedByEarlierFailure;
    } else if (const auto snapshot = OperationSnapshotFromFacts(0U, RequestFacts{fact, value});
               snapshot.has_value() && snapshot->state == OperationState::kInterrupted) {
      effect.code = snapshot->reason_code;
    } else {
      effect.code = TerminalCode(value, codes::kNodeRequestInterrupted);
    }
    if ((late || !IsInterruptMotion(kind())) && request().has_value() && Resident(*value, fact) &&
        !StoppedUndecided(fact)) {
      const link::RecoveryAssessment *current = CurrentInterruptedAssessment(fact);
      if (!late && RetryCollision(current)) return std::nullopt;
      const bool operator_hold =
          current != nullptr && current->recovery_class() == link::RecoveryClass::ordinary_operator_stop;
      effect.sends_close = current != nullptr && current->eligible_close() &&
                           (ending() || late || (!operator_hold && !capture_.holds_failure));
    } else if (!late && ending() && IsInterruptMotion(kind())) {
      effect.sends_close = CloseEligible(fact);
    }
    return effect;
  }
  /// InterruptResult's (its rule-row judgment aside).
  [[nodiscard]] std::optional<PendingEffect> DescribeInterrupt(const link::SubmitResult *value,
                                                               const link::OperationAssessmentValue *fact,
                                                               const link::MotionOutcome outcome,
                                                               const std::optional<link::MotionEndedBy> ended_by) const {
    const bool close = outcome != link::MotionOutcome::succeeded && CloseEligible(fact);
    if (const link::RecoveryAssessment *assessment = AssessmentOf(fact);
        assessment != nullptr && !CloseEligible(fact) &&
        assessment->status() == link::RecoveryAssessmentStatus::reset_required)
      return DescribeFailure(codes::kMotionInterruptOperationRetained, false);
    if (ended_by == link::MotionEndedBy::condition || ended_by == link::MotionEndedBy::end_reached) {
      const bool trip = ended_by == link::MotionEndedBy::condition;
      std::optional<PendingEffect> effect = DescribeMapped(value, fact, trip, outcome, true);
      effect->sends_close = close;
      return effect;
    }
    if (ended_by == link::MotionEndedBy::rule_failed) {
      PendingEffect effect = DescribeFailure(codes::kMotionInterruptStopFailed, close);
      effect.kind = PendingEffectKind::kInterruptTriggered;
      effect.trip = PendingTrip::kRuleFailed;
      return effect;
    }
    return DescribeFailure(outcome != link::MotionOutcome::succeeded ? TerminalCode(value, codes::kOperationFailed)
                                                                     : codes::kMotionInterruptResultMissing,
                           close);
  }
  /// FinishInterruptMapped's.
  [[nodiscard]] std::optional<PendingEffect> DescribeMapped(const link::SubmitResult *value,
                                                            const link::OperationAssessmentValue *fact, const bool trip,
                                                            const link::MotionOutcome outcome,
                                                            const bool closed) const {
    static_cast<void>(fact);
    static_cast<void>(outcome);
    const bool success = MappedSuccess(trip);
    PendingEffect effect = success && closed
                               ? Effect(PendingEffectKind::kInterruptTriggered, PendingOutcome::kSucceeded)
                               : DescribeFailure(!success  ? (trip ? codes::kMotionSignalTripMappedFailure
                                                                   : codes::kMotionNoSignalTripMappedFailure)
                                                 : codes::kMotionInterruptOperationRetained,
                                                 false);
    effect.kind = PendingEffectKind::kInterruptTriggered;
    effect.trip = trip ? PendingTrip::kSignalTrip : PendingTrip::kNoSignalTrip;
    effect.writes_keys = outcome_key_declared_ || (closed || !success ? StopPoseWritten(value) : false);
    return effect;
  }
  /// FinishInterruptMapped writes the stop pose.
  [[nodiscard]] bool StopPoseWritten(const link::SubmitResult *value) const {
    const auto *key = StopPoseKey();
    const auto *base = BaseFrame();
    const link::StopPose *stop = value != nullptr ? value->stop_pose() : nullptr;
    return key != nullptr && key->has_value() && base != nullptr && base->has_value() && stop != nullptr &&
           stop->tcp_pose() != nullptr;
  }

  // --- The F4 assessment (typed rows read in place). ---

  /// The assessment an F4 row carries.
  [[nodiscard]] static const link::RecoveryAssessment *AssessmentOf(const link::OperationAssessmentValue *fact) {
    return fact != nullptr ? fact->recovery_assessment() : nullptr;
  }
  /// The pushed assessment of this request's operation (F4).
  [[nodiscard]] const link::RecoveryAssessment *Assessment() const { return AssessmentOf(AssessmentFact()); }

  /// v2_owner.py `_close_eligible`: the Kernel's own close permission on the
  /// current assessment, read first and alone.
  [[nodiscard]] bool CloseEligible() const { return CloseEligible(AssessmentFact()); }
  [[nodiscard]] static bool CloseEligible(const link::OperationAssessmentValue *fact) {
    const link::RecoveryAssessment *assessment = AssessmentOf(fact);
    return assessment != nullptr && !AssessmentPending(assessment) && assessment->eligible_close();
  }

  /// The close of this request's ended operation. Its input views point into
  /// this request (built in place; not moved after BuildClose).
  struct CloseRequest {
    std::string key;
    link::CloseOperationCommandIn command;
    OutgoingRequest out;
  };
  /// `before_retry`: the retry was decided on the current assessment, so the
  /// close names its revision. So does the close of an operation that requires
  /// intervention. Any other is decided on the Kernel's current facts.
  void BuildClose(CloseRequest &close, const link::SubmitResult *value, const bool before_retry) const {
    // The operation's id and revision at its result: the acceptance names
    // the operation, the result's `operation` its current revision.
    // BEHAVIOUR ROW 3: 0.4.1 sent JSON null for an id, revision or
    // assessment member it did not have (no `operation` in the result, no
    // acceptance); the typed command's members are integers: 0 is sent.
    const link::OperationState *operation = value != nullptr ? value->operation() : nullptr;
    const link::RecoveryAssessment *assessment = Assessment();
    close.key = NodeKey(KeyPhase::kProgramClose, static_cast<std::uint8_t>(retries_used_));
    close.command.request_key = close.key;
    close.command.principal_id = "program_runner";
    if (assessment != nullptr && (before_retry || InterventionEvidence(AssessmentFact())))
      close.command.expected_assessment_revision = assessment->assessment_revision();
    close.command.expected_control_command_epoch = assessment != nullptr ? assessment->control_command_epoch() : 0U;
    close.command.expected_execution_id = assessment != nullptr ? assessment->execution_id() : 0U;
    close.command.reason = "Program node finished with a failure";
    close.command.operation_id =
        operation != nullptr ? operation->operation_id() : accepted_operation_id_.value_or(0U);
    close.command.expected_operation_revision = operation != nullptr ? operation->operation_revision() : 0U;
    close.out.frame =
        OutgoingRequest::L1{ElementOf(*target_), {link::L1Request::target_close_operation, &close.command}};
  }
  /// The close as bookkeeping after the node's result (the owner sends it).
  void SendCloseAfter(LeafContext &context, const link::SubmitResult *value) {
    CloseRequest close;
    BuildClose(close, value, false);
    AfterResult(context, close.out);
  }

  /// The close before a retry answered (`_after_close`): accepted, the
  /// retry waits its delay; refused or not accepted, the failure returns
  /// with its operation retained.
  LeafStep AfterRetryClose(LeafContext &context) {
    step_ = Step::kSubmitted;
    const bool closed = refused() == nullptr && close_accepted_;
    if (!closed) {
      if (const auto *result = Result(); result != nullptr && result->rejected_pose() != nullptr)
        history_facts_.rejected_pose = KeepRejectedPose(*result->rejected_pose());
      failed_ = false;
      return Outcome(context, Fail(TerminalFailure(TerminalError(Result()), codes::kOperationFailed)), "failed");
    }
    failed_ = false;
    ++retries_used_;
    retry_wait_started_ = Elapsed(context, true);
    backoff_ = true;
    ForgetRequest();
    SetDeadline(context.ProgramNow() + RetryDelay());
    // The failed submit is still latched here. A collision Stop reports
    // interrupted and carries its cause on the stopped operation.
    const auto *result = Result();
    const auto failure = result != nullptr && result->outcome() == link::MotionOutcome::interrupted
                             ? InterruptedReason(result)
                             : TerminalFailure(TerminalError(result), codes::kOperationFailed);
    context.OnAutomaticRetry(failure, retries_used_, RetryLimit(), result ? result->rejected_pose() : nullptr);
    return Waiting();
  }

  /// The automatic retry's attention check answered: the fresh submit, or
  /// the Kernel's refusal as the node's failure.
  LeafStep AfterAttention(LeafContext &context) {
    step_ = Step::kSubmitted;
    if (refused() != nullptr)
      return Outcome(context, Fail(RefusalOf(latches_.request_refusal)), "failed");
    ForgetRequest();
    // v2_owner.py:2623-2624 (`_begin_attempt(restart_series=False)` -> `super()._update()`):
    // re-resolve blackboard value_sources (e.g. `trial.goal` updated by a sibling)
    // and rebuild the motion payload before submitting the fresh retry.
    if (auto failure = ResolveInputs())
      return Outcome(context, Fail(std::move(*failure)), "failed");
    auto built = Payload();
    if (auto *failure = std::get_if<NodeFailure>(&built))
      return Outcome(context, Fail(std::move(*failure)), "failed");
    payload_ = std::move(std::get<intent::MotionPayload>(built));
    return Submit(context);
  }

  [[nodiscard]] Nanoseconds RetryDelay() const {
    return Seconds(WithParams([](const auto &p) -> double {
      if constexpr (requires { p.automatic_retry_delay_s; })
        return p.automatic_retry_delay_s.value_or(1.0);
      else
        return 1.0;
    }));
  }

  /// The F4 row `fact` settles the assessment (a row judged at its arrival,
  /// OD-470 (au)).
  [[nodiscard]] static bool AssessmentSettled(const link::OperationAssessmentValue *fact) {
    if (fact == nullptr)
      return false;
    // EngineFactPublisher pushes an initial F4 while the operation is still
    // active (`planning` / `executing`, `recovery_assessment: null`). That
    // pre-terminal F4 must not be mistaken for a settled terminal assessment.
    if (const link::OperationState *operation = fact->operation(); operation != nullptr) {
      using S = link::OperationStateName;
      const S state = operation->state();
      if (state == S::queued || state == S::resolving || state == S::planning || state == S::validating ||
          state == S::prepared || state == S::dispatching || state == S::executing || state == S::stopping)
        return false;
    }
    // An operation still resident without an assessment is not judged yet: the
    // Kernel publishes the one of its end. Only a retired one has none to come.
    const link::RecoveryAssessment *assessment = AssessmentOf(fact);
    return assessment != nullptr ? !AssessmentPending(assessment) : !fact->resident();
  }

  /// v2_owner.py `_current_assessment` for a failed execution: the F4
  /// assessment only when it describes this failed attempt (never an
  /// in-flight one or a predecessor still cached while the failure refreshes).
  [[nodiscard]] static const link::RecoveryAssessment *CurrentFailureAssessment(
      const link::OperationAssessmentValue *fact) {
    const link::RecoveryAssessment *assessment = AssessmentOf(fact);
    if (assessment == nullptr || AssessmentPending(assessment) || InFlight(*assessment))
      return nullptr;
    const link::ExecutionState state = assessment->execution_state();
    if (state == link::ExecutionState::Failed || state == link::ExecutionState::InterventionRequired)
      return assessment;
    // A Stop with its own cause (a lost robot state) contained the motion, so
    // its execution is Stopped, while the Kernel ended the operation itself
    // for intervention. That decision is final: no later assessment follows.
    const link::OperationState *operation = fact->operation();
    return state == link::ExecutionState::Stopped && operation != nullptr &&
                   operation->state() == link::OperationStateName::intervention_required
               ? assessment
               : nullptr;
  }

  /// v2_owner.py `_current_assessment` for an interrupted execution: only an
  /// assessment of this stopped execution (`Stopped` / `Interrupted`), never
  /// one still describing it in flight.
  [[nodiscard]] static const link::RecoveryAssessment *CurrentInterruptedAssessment(
      const link::OperationAssessmentValue *fact) {
    const link::RecoveryAssessment *assessment = AssessmentOf(fact);
    if (assessment == nullptr || InFlight(*assessment))
      return nullptr;
    const link::ExecutionState state = assessment->execution_state();
    return state == link::ExecutionState::Stopped || state == link::ExecutionState::Interrupted ? assessment
                                                                                                 : nullptr;
  }
  [[nodiscard]] static bool InFlight(const link::RecoveryAssessment &assessment) {
    const link::MotionRetryEligibility *eligibility = assessment.retry_eligibility();
    return eligibility != nullptr &&
           eligibility->reason() == link::MotionRetryIneligibilityReason::operation_in_flight;
  }

  /// v2_owner.py `_needs_intervention`: the operation or its assessment
  /// shows an unresolved intervention; it is retained, never waited on.
  [[nodiscard]] static bool InterventionEvidence(const link::OperationAssessmentValue *fact) {
    if (fact == nullptr)
      return false;
    if (const link::OperationState *operation = fact->operation();
        operation != nullptr && operation->state() == link::OperationStateName::intervention_required)
      return true;
    const link::RecoveryAssessment *any = AssessmentOf(fact);
    return any != nullptr && any->execution_state() == link::ExecutionState::InterventionRequired;
  }

  /// v2_owner.py `_close_decidable` (560-640) for a failed execution with a
  /// retry budget left (the only case that waits): positive retirement
  /// (`resident: false`), else the Kernel's current assessment of this
  /// failure once settled: close permission, or a settled status
  /// (`RecoveryAssessmentStatus` retry_ready / action_required /
  /// reset_required, execution_recovery_support.cpp; `waiting` and
  /// `unavailable` are not settled). Intervention evidence does not decide
  /// (OD-467): the retry decision (RetryEligible) needs the settled
  /// assessment. A null, predecessor or pending assessment is not yet
  /// decidable: the node waits for the Kernel's republication (OD-214, E6).
  [[nodiscard]] static bool FailureDecidable(const link::OperationAssessmentValue *fact) {
    if (fact == nullptr)
      return false;
    if (!fact->resident())
      return true;
    const link::RecoveryAssessment *current = CurrentFailureAssessment(fact);
    if (current == nullptr)
      return false;
    return current->eligible_close() || SettledStatus(current->status());
  }

  [[nodiscard]] bool HasRetryBudget() const { return retries_used_ < RetryLimit(); }

  [[nodiscard]] std::uint64_t RetryLimit() const {
    if (IsInterruptMotion(kind()))
      return 0U;
    return WithParams([this](const auto &p) -> std::uint64_t {
      if constexpr (requires { p.automatic_retries; p.automatic_retry_delay_s; }) {
        // A relative move retries only against its own reference.
        bool relative = false;
        if constexpr (requires { p.target_mode; })
          relative = p.target_mode == std::optional<link::MotionTargetMode>(link::MotionTargetMode::relative);
        bool referenced = false;
        if constexpr (requires { p.target_reference; })
          referenced = p.target_reference.has_value();
        if (relative && (kind() == link::NodeParameters::motion_move_to_joint_target || !referenced))
          return 0U;
        // A null `automatic_retries` is no budget (the runner read -1).
        if (!p.automatic_retries.has_value())
          return 0U;
        const std::uint64_t budget = *p.automatic_retries;
        if (budget == 0U || budget > 10U)
          return 0U;
        const double delay = p.automatic_retry_delay_s.value_or(1.0);
        return delay >= 0.0 && delay <= 60.0 ? budget : 0U;
      } else {
        return 0U;
      }
    });
  }

  // OD-606 (2): a clean collision Stop is reported as interrupted. Only
  // the current stopped assessment can grant this retry, including against
  // a peer. Judge and Act must agree that no terminal effect is pending.
  [[nodiscard]] bool RetryCollision(const link::RecoveryAssessment *current) const {
    if (ending() || current == nullptr || !current->eligible_close() ||
        current->recovery_class() != link::RecoveryClass::runtime_collision)
      return false;
    const auto *retry = current->retry_eligibility();
    return retry != nullptr && retry->eligible() &&
           retry->cause() == link::MotionRetryCause::collision_stop_nominal && HasRetryBudget();
  }

  LeafStep CloseForRetry(LeafContext &context, const link::SubmitResult *value) {
    failed_ = true;
    step_ = Step::kClosingForRetry;
    CloseRequest close;
    BuildClose(close, value, true);
    ForgetRequest();
    return SendAndWait(context, close.out);
  }

  LeafStep DecideFailure(LeafContext &context, const link::SubmitResult *value) {
    if (RetryEligible(AssessmentFact())) return CloseForRetry(context, value);
    if (value != nullptr && value->rejected_pose() != nullptr)
      history_facts_.rejected_pose = KeepRejectedPose(*value->rejected_pose());
    if (const link::RecoveryAssessment *current = CurrentFailureAssessment(AssessmentFact());
        current != nullptr && current->eligible_close())
      SendCloseAfter(context, value);
    return Outcome(context, Fail(TerminalFailure(TerminalError(value), codes::kOperationFailed)), "failed");
  }
  [[nodiscard]] static const link::LinkError *TerminalError(const link::SubmitResult *value) noexcept {
    return value != nullptr ? value->terminal_error() : nullptr;
  }

  /// v2_owner.py `_retry_limit` and `_retry_for`.
  [[nodiscard]] bool RetryEligible(const link::OperationAssessmentValue *fact) const {
    if (!HasRetryBudget())
      return false;
    // v2_owner.py `_retry_for`: the Kernel's close permission first; a
    // failure it does not let close is retained, never retried.
    // `_close_eligible` reads the current assessment of this failed attempt.
    const link::RecoveryAssessment *assessment = CurrentFailureAssessment(fact);
    if (assessment == nullptr || !assessment->eligible_close())
      return false;
    const link::MotionRetryEligibility *eligibility = assessment->retry_eligibility();
    if (eligibility == nullptr || !eligibility->eligible())
      return false;
    return std::find(kRetryCauses.begin(), kRetryCauses.end(), eligibility->cause()) != kRetryCauses.end();
  }

  // --- Interrupt stage-containment judgment (interrupt_outcome.py:257-381, 428-575) ---

  using ParticipantKey = std::pair<std::uint64_t, std::uint64_t>;
  struct ParticipantStopEntry {
    const link::OperationParticipant *participant{nullptr};
    const link::ParticipantStopObservation *stop{nullptr};
  };
  struct InterruptJudgment {
    enum class Kind : std::uint8_t { kNone, kMapped, kFailed };
    Kind kind{Kind::kNone};
    bool trip{false};
    /// kFailed: the failure's code (a static text), its reason, and the
    /// rule row's own error {code, reason} as cause (read at once).
    std::string_view code{};
    std::optional<ErrorReason> reason{};
    const link::ErrorCodeReason *cause{nullptr};
  };

  /// The operation read carrying per-participant `stop` and `io_rule_outcomes`:
  /// prefers a terminal/stopping F4 `operation` (updated as participants finish
  /// stopping), else the Result's `operation`.
  [[nodiscard]] static const link::OperationState *InterruptOperation(const link::SubmitResult &result_value,
                                                                      const link::OperationAssessmentValue *fact) {
    if (fact != nullptr)
      if (const link::OperationState *operation = fact->operation(); operation != nullptr) {
        using S = link::OperationStateName;
        const S state = operation->state();
        if (state != S::queued && state != S::resolving && state != S::planning && state != S::validating &&
            state != S::prepared && state != S::dispatching && state != S::executing)
          return operation;
      }
    return result_value.operation();
  }

  /// True when `operation` carries per-participant `io_rule_outcomes` or `stop`
  /// facts (real Host wire shape, execution_host_surface_engine.cpp:352-422).
  [[nodiscard]] static bool HasInterruptRuleData(const link::OperationState *operation) {
    if (operation == nullptr || operation->participants() == nullptr || operation->participants()->size() == 0U)
      return false;
    for (const auto *participant : *operation->participants())
      if (participant->io_rule_outcomes() != nullptr || participant->stop() != nullptr)
        return true;
    return false;
  }

  /// interrupt_outcome.py `participant_key` (257-268): both ids at least 1
  /// (the members are typed integers; the rest of the shape is the reader's).
  [[nodiscard]] static std::optional<ParticipantKey> ParticipantKeyOf(const link::OperationParticipant &participant) {
    const link::OperationParticipantId *id = participant.participant_id();
    if (id == nullptr || id->operation_id() < 1U || id->ordinal() < 1U)
      return std::nullopt;
    return ParticipantKey{id->operation_id(), id->ordinal()};
  }

  /// One participant's `stop` (interrupt_outcome.py `participant_stops`):
  /// nullopt when it has none; `malformed` when it breaks the shape (OD-493:
  /// the reader checks the members, phases and classes; the key is left).
  struct CheckedStop {
    ParticipantKey key{};
    const link::ParticipantStopObservation *stop{nullptr};
  };
  [[nodiscard]] static std::optional<CheckedStop> StopOf(const link::OperationParticipant &participant,
                                                         bool &malformed) {
    malformed = false;
    const link::ParticipantStopObservation *stop = participant.stop();
    if (stop == nullptr)
      return std::nullopt;
    const auto key = ParticipantKeyOf(participant);
    malformed = !key.has_value();
    if (malformed)
      return std::nullopt;
    return CheckedStop{*key, stop};
  }

  [[nodiscard]] static std::optional<std::map<ParticipantKey, ParticipantStopEntry>> ParticipantStopsOf(
      const link::OperationState &operation) {
    std::map<ParticipantKey, ParticipantStopEntry> stops;
    if (operation.participants() == nullptr)
      return stops;
    for (const auto *participant : *operation.participants()) {
      bool malformed = false;
      const auto stop = StopOf(*participant, malformed);
      if (malformed)
        return std::nullopt;
      if (stop.has_value())
        stops.insert_or_assign(stop->key, ParticipantStopEntry{participant, stop->stop});
    }
    return stops;
  }

  /// interrupt_outcome.py `interrupt_stop_pending` (302-310): a covered
  /// participant (the last stop of each key, as ParticipantStopsOf keeps)
  /// still `stopping`; none when a stop is malformed. Judged per F4 row, so
  /// it walks the participants in place (no map, C2).
  [[nodiscard]] static bool InterruptStopPending(const link::OperationState *operation) {
    if (operation == nullptr || operation->participants() == nullptr)
      return false;
    const auto &items = *operation->participants();
    bool pending = false;
    for (flatbuffers::uoffset_t i = 0U; i < items.size(); ++i) {
      bool malformed = false;
      const auto stop = StopOf(*items.Get(i), malformed);
      if (malformed)
        return false;
      if (!stop.has_value() || stop->stop->phase() != link::StopPhase::stopping)
        continue;
      // Only the last stop of a key counts.
      bool replaced = false;
      for (flatbuffers::uoffset_t j = i + 1U; j < items.size() && !replaced; ++j) {
        bool later_malformed = false;
        const auto later = StopOf(*items.Get(j), later_malformed);
        replaced = later.has_value() && later->key == stop->key;
      }
      pending = pending || !replaced;
    }
    return pending;
  }

  /// interrupt_outcome.py `_within_one` (334-343).
  [[nodiscard]] static std::optional<bool> WithinOneStage(const std::string_view entry_param,
                                                          const std::string_view threshold,
                                                          const std::vector<std::string> &chain,
                                                          const std::string_view contained) {
    if (chain.empty())
      return std::nullopt;
    const std::string_view entry = entry_param.empty() ? std::string_view(chain.front()) : entry_param;
    const auto index_of = [&](const std::string_view id) -> std::optional<std::size_t> {
      const auto it = std::find(chain.begin(), chain.end(), id);
      if (it == chain.end())
        return std::nullopt;
      return static_cast<std::size_t>(it - chain.begin());
    };
    const auto entry_idx = index_of(entry);
    const auto threshold_idx = index_of(threshold);
    const auto contained_idx = index_of(contained);
    if (!entry_idx.has_value() || !threshold_idx.has_value() || !contained_idx.has_value() ||
        *threshold_idx < *entry_idx || *contained_idx < *entry_idx)
      return std::nullopt;
    return *contained_idx <= *threshold_idx;
  }

  /// interrupt_outcome.py `map_interrupt_result` (428-575). Act only (cold:
  /// it allocates its stop table).
  [[nodiscard]] InterruptJudgment JudgeInterruptOperation(const link::OperationState &operation) const {
    const auto fail = [](const std::string_view code, const std::optional<ErrorReason> reason = std::nullopt,
                         const link::ErrorCodeReason *cause = nullptr) {
      return InterruptJudgment{InterruptJudgment::Kind::kFailed, false, code, reason, cause};
    };
    // _rule_rows (386-405) + _ended_before_completion (417-425): the
    // participants' typed rule rows (shared.fbs IoRuleOutcome, OD-498 (a)
    // G3-4) scoped to this operation; the first and how many.
    using S = link::OperationStateName;
    static constexpr std::array<S, 5> kNotCompleted{S::stopped, S::failed, S::intervention_required, S::interrupted,
                                                    S::cancelled_pre_dispatch};
    const link::IoRuleOutcome *row = nullptr;
    std::size_t rows = 0U;
    bool ended_before_completion = false;
    if (operation.participants() != nullptr)
      for (const auto *participant : *operation.participants()) {
        if (std::find(kNotCompleted.begin(), kNotCompleted.end(), participant->state()) != kNotCompleted.end())
          ended_before_completion = true;
        if (participant->io_rule_outcomes() == nullptr)
          continue;
        for (const link::IoRuleOutcome *outcome : *participant->io_rule_outcomes()) {
          const std::int64_t scoped = outcome->registration()->scope()->operation_id();
          if (scoped < 0 || static_cast<std::uint64_t>(scoped) != operation.operation_id())
            continue;
          if (rows++ == 0U)
            row = outcome;
        }
      }
    if (ended_before_completion &&
        (rows == 0U || (rows == 1U && !row->terminal_cause().has_value() && !row->stop_result().has_value())))
      return InterruptJudgment{InterruptJudgment::Kind::kNone, false};
    if (rows != 1U)
      return fail(codes::kMotionInterruptResultMissing, std::nullopt);

    using Cause = link::IoRuleOutcomeTerminalCause;
    using StopResult = link::StopEventResult;
    const auto cause = row->terminal_cause();
    const auto stop_result = row->stop_result();
    // A row's Stop result is one of the ended ones (interrupt_outcome.py).
    if (stop_result.has_value() && *stop_result != StopResult::stopped &&
        *stop_result != StopResult::stopped_escalated && *stop_result != StopResult::some_failed)
      return fail(codes::kMotionInterruptResultInvalid);
    const auto is_cause = [&](const Cause value) { return cause.has_value() && *cause == value; };
    const auto is_stop = [&](const StopResult value) { return stop_result.has_value() && *stop_result == value; };

    const auto stops = ParticipantStopsOf(operation);
    if (!stops.has_value())
      return fail(codes::kMotionInterruptResultInvalid);
    if (is_cause(Cause::stopped) || std::any_of(stops->begin(), stops->end(), [](const auto &entry) {
          return entry.second.stop->attribution_class() == link::StopAttributionClass::operator_;
        }))
      return InterruptJudgment{InterruptJudgment::Kind::kNone, false};

    const link::IoRuleOutcomeEvidence &evidence = *row->evidence();
    const bool has_trip = evidence.trip() != nullptr;
    const bool has_losses = evidence.source_losses()->size() != 0U;
    const bool has_eval_error = evidence.evaluation_error() != nullptr;

    // _interrupt_stages (313-331): every covered participant stopped under an
    // interrupt plan with program_own or rule attribution.
    const auto interrupt_stages = [&]() -> bool {
      if (stops->empty())
        return false;
      for (const auto &[key, entry] : *stops) {
        static_cast<void>(key);
        const link::StopAttributionClass attribution = entry.stop->attribution_class();
        if (entry.stop->phase() != link::StopPhase::stopped ||
            (attribution != link::StopAttributionClass::program_own && attribution != link::StopAttributionClass::rule) ||
            entry.stop->mode() != link::StopMode::interrupt)
          return false;
      }
      return true;
    };

    // Nominal entry-stage containment (interrupt_outcome.py:511-514).
    if (is_cause(Cause::signal_trip) && has_trip && is_stop(StopResult::stopped)) {
      if (!interrupt_stages())
        return fail(codes::kInterruptFault);
      return InterruptJudgment{InterruptJudgment::Kind::kMapped, true};
    }
    // Source loss (interrupt_outcome.py:515-523).
    if (has_losses)
      return fail(codes::kInterruptSourceUnavailable);
    // signal_trip without trip evidence or without stopped_escalated (524-529).
    if (is_cause(Cause::signal_trip) && (!has_trip || !is_stop(StopResult::stopped_escalated)))
      return fail(codes::kMotionInterruptResultInvalid);
    // Natural completion without trip (530-531).
    if (is_cause(Cause::no_signal_trip))
      return InterruptJudgment{InterruptJudgment::Kind::kMapped, false};
    // Escalated trip containment judgment against success_through_stage_id (532-562).
    if ((is_cause(Cause::signal_trip) || is_cause(Cause::failed)) && has_trip && is_stop(StopResult::stopped_escalated) &&
        !has_eval_error) {
      if (!interrupt_stages())
        return fail(codes::kInterruptFault);
      const auto threshold = StageParameter(true);
      if (!threshold.has_value() || threshold->empty())
        return fail(codes::kMotionInterruptStopFailed, ErrorReason::stopped_after_threshold);
      const std::string_view entry_param = StageParameter(false).value_or(std::string_view());
      bool all_within = true;
      for (const auto &[key, entry] : *stops) {
        static_cast<void>(key);
        const flatbuffers::String *stage = entry.stop->containing_stage_id();
        const std::vector<std::string> *chain = binding().StopChain(*entry.participant);
        if (chain == nullptr || stage == nullptr)
          return fail(codes::kMotionInterruptContainingStageUnproven);
        const auto within = WithinOneStage(entry_param, *threshold, *chain, View(stage));
        if (!within.has_value())
          return fail(codes::kMotionInterruptContainingStageUnproven);
        all_within = all_within && *within;
      }
      if (all_within)
        return InterruptJudgment{InterruptJudgment::Kind::kMapped, true};
      return fail(codes::kMotionInterruptStopFailed, ErrorReason::stopped_after_threshold);
    }
    // Remaining failure / missing terminal cause (563-575).
    if (!cause.has_value())
      return fail(codes::kMotionInterruptResultMissing, std::nullopt);
    // Not an allowed contained trip: the rule's own error is the cause (E-1).
    const link::ErrorCodeReason *row_error = row->error();
    if (row_error != nullptr && View(row_error->code()).empty())
      row_error = nullptr;
    return fail(codes::kMotionInterruptStopFailed, ErrorReason::not_allowed_trip, row_error);
  }

  /// interrupt_outcome.py: per-participant stage-containment judgment when the
  /// operation carries `io_rule_outcomes` / `stop` facts (real Host wire), else
  /// `ended_by` condition/end_reached mapped by `on_signal` / `on_no_signal`;
  /// the stop pose written to `stop_pose_key` (D27). `ended_by` is the
  /// result's, or `rule_failed` for a failed containment (PathOf).
  LeafStep InterruptResult(LeafContext &context, const link::MotionOutcome outcome,
                           const std::optional<link::MotionEndedBy> ended_by) {
    const link::SubmitResult &value = *Result();
    // v2_owner.py:2923-2958 (`_await_participant_stops`, interrupt_outcome.py:302-310):
    // while any covered participant is still `stopping`, stay RUNNING and wait
    // for the next pushed F4 operation update.
    const link::OperationState *interrupt_op = InterruptOperation(value, AssessmentFact());
    // v2_owner.py:2988-2993 & 3015-3018: a stopped interrupt motion mapped to
    // success must wait for a settled assessment and for `close_operation` to
    // complete before returning Succeeded(), so the next motion on the same
    // robot never hits `participant_engine_busy`.
    if (const RowWait wait = InterruptWait(value, AssessmentFact()); wait != RowWait::kNone) {
      pending_interrupt_ = true;
      pending_interrupt_outcome_ = outcome;
      pending_ended_by_ = ended_by;
      step_ = wait == RowWait::kParticipantStops ? Step::kWaitingParticipantStops : Step::kWaitingAssessment;
      return LeafStep::Running(Wait::ForRequest(*request()));
    }
    // BEHAVIOUR ROW 5 (no change): 0.4.1 also held a status
    // `intervention_required`, which RecoveryAssessmentStatus does not have
    // (the Kernel never sent it): only `reset_required` is read.
    if (const link::RecoveryAssessment *assessment = Assessment();
        assessment != nullptr && !CloseEligible() &&
        assessment->status() == link::RecoveryAssessmentStatus::reset_required) {
      return Outcome(context,
                     Fail(Failure(codes::kMotionInterruptOperationRetained, ErrorReason::retained_for_intervention)),
                     "failed");
    }
    const bool completed = outcome == link::MotionOutcome::succeeded;
    if (HasInterruptRuleData(interrupt_op)) {
      const InterruptJudgment judgment = JudgeInterruptOperation(*interrupt_op);
      if (judgment.kind == InterruptJudgment::Kind::kNone)
        return LeafStep::Interrupted(InterruptedReason(&value));
      if (judgment.kind == InterruptJudgment::Kind::kFailed) {
        // A completed operation is retired by the Kernel itself (OD-450).
        if (!completed && CloseEligible())
          SendCloseAfter(context, &value);
        // The rule row's error {code, reason} as cause (a cause has no
        // details, OD-547 (3)).
        link::ErrorCauseIn row_cause;
        ErrorParts parts;
        if (judgment.cause != nullptr) {
          row_cause.code = View(judgment.cause->code());
          if (const auto reason = judgment.cause->reason(); reason.has_value())
            row_cause.reason = *reason;
          parts.cause = &row_cause;
        }
        return Outcome(context, Fail(Failure(judgment.code, judgment.reason, parts)), "failed");
      }
      // Mapped signal_trip or no_signal_trip.
      if (!completed && MappedSuccess(judgment.trip) && CloseEligible())
        return CloseForInterrupt(context, outcome, ended_by, judgment.trip);
      // A completed operation is retired by the Kernel itself (OD-450).
      if (!completed && CloseEligible())
        SendCloseAfter(context, &value);
      return FinishInterruptMapped(context, judgment.trip, true);
    }
    if (ended_by == link::MotionEndedBy::condition || ended_by == link::MotionEndedBy::end_reached) {
      const bool trip = ended_by == link::MotionEndedBy::condition;
      if (!completed && MappedSuccess(trip) && CloseEligible())
        return CloseForInterrupt(context, outcome, ended_by, trip);
    }
    // A completed operation is retired by the Kernel itself (OD-450).
    if (!completed && CloseEligible())
      SendCloseAfter(context, &value);
    return FinishInterruptResult(context, outcome, ended_by, true);
  }

  /// A mapped success closes the stopped operation first (its answer
  /// decides: AfterInterruptClose).
  LeafStep CloseForInterrupt(LeafContext &context, const link::MotionOutcome outcome,
                             const std::optional<link::MotionEndedBy> ended_by, const bool trip) {
    pending_interrupt_ = true;
    pending_interrupt_outcome_ = outcome;
    pending_ended_by_ = ended_by;
    pending_interrupt_trip_ = trip;
    step_ = Step::kClosingForInterrupt;
    CloseRequest close;
    BuildClose(close, Result(), false);
    ForgetRequest();
    return SendAndWait(context, close.out);
  }

  /// The pending interrupt result again, its wait over.
  LeafStep TakePendingInterrupt(LeafContext &context) {
    pending_interrupt_ = false;
    const link::MotionOutcome outcome = pending_interrupt_outcome_;
    const std::optional<link::MotionEndedBy> ended_by = pending_ended_by_;
    pending_ended_by_.reset();
    return InterruptResult(context, outcome, ended_by);
  }

  LeafStep AfterInterruptClose(LeafContext &context) {
    step_ = Step::kSubmitted;
    const bool closed = refused() == nullptr && close_accepted_;
    const link::MotionOutcome outcome = pending_interrupt_outcome_;
    const std::optional<link::MotionEndedBy> ended_by = pending_ended_by_;
    const std::optional<bool> trip = pending_interrupt_trip_;
    pending_interrupt_ = false;
    pending_ended_by_.reset();
    pending_interrupt_trip_.reset();
    if (trip.has_value())
      return FinishInterruptMapped(context, *trip, closed);
    return FinishInterruptResult(context, outcome, ended_by, closed);
  }

  LeafStep FinishInterruptResult(LeafContext &context, const link::MotionOutcome outcome,
                                 const std::optional<link::MotionEndedBy> ended_by, const bool closed) {
    const link::SubmitResult &value = *Result();
    if (ended_by == link::MotionEndedBy::rule_failed) {
      // interrupt_outcome.py: a trip not contained as authored is the
      // interrupt Stop's failure; the Kernel's code is its cause (its
      // message and details kept; the engine's own failure).
      const link::LinkError *terminal = value.terminal_error();
      return Outcome(context,
                     Fail(Failure(codes::kMotionInterruptStopFailed, ErrorReason::terminal_failed,
                                  terminal != nullptr ? ErrorParts{.cause = terminal} : ErrorParts{})),
                     "failed");
    }
    const bool known_end = ended_by == link::MotionEndedBy::condition || ended_by == link::MotionEndedBy::end_reached;
    if (outcome != link::MotionOutcome::succeeded && !known_end)
      return Outcome(context, Fail(TerminalFailure(value.terminal_error(), codes::kOperationFailed)), "failed");
    // A completed interrupt motion names its rule's outcome; without it the
    // result is missing (interrupt_outcome.py), never a success by default.
    if (!known_end)
      return Outcome(context,
                     Fail(Failure(codes::kMotionInterruptResultMissing)),
                     "failed");
    return FinishInterruptMapped(context, ended_by == link::MotionEndedBy::condition, closed);
  }

  LeafStep FinishInterruptMapped(LeafContext &context, const bool trip, const bool closed) {
    const bool success = MappedSuccess(trip);
    if (success && !closed)
      return Outcome(context,
                     Fail(Failure(codes::kMotionInterruptOperationRetained, ErrorReason::stopped_not_closed)),
                     "failed");
    std::vector<KeyWrite> writes;
    // The host's TCP pose is forward kinematics in the motion's base frame
    // (S1.7c); the key gets a `stored_pose`, as Get frame pose writes it
    // (OD-412 (2)), expressed in that base frame (a Program value).
    if (StopPoseWritten(Result())) {
      const params::FrameReference &base = **BaseFrame();
      const link::PoseValue &tcp = *Result()->stop_pose()->tcp_pose();
      const link::PositionM &position = *tcp.position_m();
      const link::Quaternion &orientation = *tcp.orientation();
      writes.push_back(KeyWrite{
          **StopPoseKey(),
          Obj({{"frame_ref", Obj({{"kind", Str("target_frame")},
                                  {"frame", Obj({{"component_id", Str(base.component_id)},
                                                 {"frame_id", Str(base.frame_id)}})}})},
               {"position_m",
                CanonicalValue(CanonicalValue::Array{Num(position.x_m()), Num(position.y_m()), Num(position.z_m())})},
               {"orientation", Obj({{"xyzw", CanonicalValue(CanonicalValue::Array{
                                                 Num(orientation.x()), Num(orientation.y()), Num(orientation.z()),
                                                 Num(orientation.w())})}})}})});
    }
    LeafStep step = success ? LeafStep::Succeeded()
                            : Fail(Failure(trip ? codes::kMotionSignalTripMappedFailure
                                                : codes::kMotionNoSignalTripMappedFailure));
    return Outcome(context, std::move(step), trip ? "signal_trip" : "no_signal_trip", std::move(writes));
  }

  /// A stopped motion's reason (0.4.1 InterruptedReason): the operation
  /// projected as the runner observed a stopped operation
  /// (OperationSnapshotFromFacts with the request's acted F4 row):
  /// `operation_<state>` with the Stop's `stop_event_id` and an operator
  /// Stop's authored failure policy (arm operation_stop), or the typed cause
  /// of a Program or collision Stop itself, its own code kept
  /// (StopCauseFailure); a result with no such operation: its own terminal
  /// error, else `node_request_interrupted` (UnprojectedInterruptFailure).
  /// The engine's own failure. Act only (cold).
  [[nodiscard]] NodeFailure InterruptedReason(const link::SubmitResult *value) const {
    if (value == nullptr)
      return Failure(codes::kNodeRequestInterrupted, ErrorReason::request_interrupted);
    if (const auto snapshot = OperationSnapshotFromFacts(0U, RequestFacts{AssessmentFact(), value});
        snapshot.has_value() && snapshot->state == OperationState::kInterrupted) {
      if (snapshot->cause != nullptr)
        return StopCauseFailure(*snapshot->cause);
      const std::string_view code = snapshot->reason_code;
      if (engine_link::ArmOf(code) != link::ErrorDetails::operation_stop)
        return TypedError::Make(code);
      link::ErrorDetailsOperationStopIn stop;
      if (snapshot->stop_event_id.has_value() && *snapshot->stop_event_id > 0)
        stop.stop_event_id = static_cast<std::uint64_t>(*snapshot->stop_event_id);
      if (snapshot->pause_for_operator_stop) {
        stop.authored_failure_policy = "pause_for_operator";
        stop.authored_failure_policy_parameter = kOperatorStopPolicy;
      }
      return TypedError::Encode(code, stop);
    }
    return UnprojectedInterruptFailure(value->terminal_error());
  }

  /// S5.3 (D30 b): the fired triggers and the travelled segment of this
  /// Start's result join the execution's progress (contract §3.3).
  void KeepTriggerProgress(const link::SubmitResult &value) {
    if (ended_by_parent_)
      return;
    if (const auto *entries = value.triggers())
      for (const link::TriggerEntry *entry : *entries)
        if (entry->fired() && entry->index() < kMaxMotionTriggers)
          carry_.triggers.fired = static_cast<std::uint8_t>(carry_.triggers.fired | (1U << entry->index()));
    if (const link::TriggerTravelled *travelled = value.travelled()) {
      carry_.triggers.travelled_distance_m += travelled->distance_m();
      carry_.triggers.travelled_time_s += travelled->time_s();
    }
  }

  /// The result with `node_outcome.<id>` and the other keys, in one step.
  /// OD-622: the node's execution ends when its parent receives this result
  /// (success, a failure not held for intervention, or stopped by an earlier
  /// failure): its trigger progress resets, so a loop or a Retry decorator
  /// entering it again starts a new execution. A failure held for the
  /// operator (`pause_for_operator`) is still the same execution: an
  /// operator Retry keeps the fired triggers and the travelled distance.
  /// `own_trigger`: the motion was stopped because its own trigger failed,
  /// which is this node's failure.
  LeafStep Outcome(LeafContext &context, LeafStep step, const std::string_view outcome,
                   std::vector<KeyWrite> writes = {}, const bool own_trigger = false) {
    if (!(step.failed() || own_trigger) || !capture_.holds_failure)
      carry_.triggers.Reset();
    if (store().program().Find(NodeOutcomeKey(attempt_.node_instance_id)) != nullptr)
      writes.push_back(KeyWrite{NodeOutcomeKey(attempt_.node_instance_id), Str(outcome)});
    return Finish(context, std::move(step), std::move(writes));
  }

  std::optional<TargetBinding> target_;
  intent::MotionPayload payload_;
  std::optional<double> blend_zone_m_;
  bool blend_recheck_goal_{false};
  std::optional<NodeFailure> committed_outcome_reset_failure_;
  std::uint64_t retries_used_{0U};
  bool backoff_{false};
  Nanoseconds retry_wait_started_{0};
  /// Which of the leaf's own requests is out: the motion, the close before
  /// a retry, or the retry's attention check.
  enum class Step : std::uint8_t {
    kSubmitted,
    kWaitingAssessment,
    kWaitingParticipantStops,
    kClosingForRetry,
    kCheckingAttention,
    kClosingForInterrupt,
    kDrainingInterruption,
  };
  Step step_{Step::kSubmitted};
  /// The latched submit result waits as a failure (a decidable assessment,
  /// or the close before its retry).
  bool failed_{false};
  /// The latched submit result waits in FinishInterruption.
  bool pending_ordinary_stop_{false};
  std::optional<LeafStep> drained_interruption_;
  /// The latched submit result waits in InterruptResult, with its outcome
  /// and `ended_by` (a failed containment's `rule_failed`).
  bool pending_interrupt_{false};
  link::MotionOutcome pending_interrupt_outcome_{link::MotionOutcome::succeeded};
  std::optional<link::MotionEndedBy> pending_ended_by_;
  std::optional<bool> pending_interrupt_trip_;
  /// OD-470 (au): the wait as judged events not acted on yet leave it.
  std::optional<JudgedWait> judged_wait_;
  /// The wait the latest decided F4 row ended, and its slot (PendingOfKind).
  RowWait decided_wait_{RowWait::kNone};
  std::optional<std::size_t> decided_slot_;
  /// The F4 row in LeafLatches::f4[0] was judged before the result and not
  /// acted on yet.
  bool before_result_judged_{false};
  /// The acceptance's operation id; the close's `accepted`.
  std::optional<std::uint64_t> accepted_operation_id_;
  bool close_accepted_{false};
  /// `node_outcome.<id>` is declared (read at Begin, for PendingOfKind).
  bool outcome_key_declared_{false};
  /// OnEnd ran: the execution ended at the parent (OD-622).
  bool ended_by_parent_{false};
};


/// `motion.set_tcp` (production_ports.py `_start` set_tcp branch): one
/// immediate step; it completes by itself (E4, C).
class SetTcpAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    const auto &parameters = Params<params::MotionSetTcpParameters>();
    auto target = binding().Target(parameters.target);
    if (auto *failure = std::get_if<NodeFailure>(&target))
      return Fail(std::move(*failure));
    auto selector = TcpSelector(parameters.tcp, Read("active_tcp"));
    if (auto *failure = std::get_if<NodeFailure>(&selector))
      return Fail(std::move(*failure));
    const auto &bound = std::get<TargetBinding>(target);
    const intent::OperationIntent operation =
        NodeOperation(binding(), attempt_, NodeKey(KeyPhase::kProgramNode), bound, "execution.trajectory.execute",
                      intent::SetTcpPayload{std::move(std::get<intent::TcpSelector>(selector))});
    const auto mark = shared_.arena.Here();
    link::SubmitCommandIn submit;
    submit.attribution = AttributionOf(link::L1Request::target_submit);
    submit.operation = &OperationIntentInOf(shared_.arena, operation);
    link::SubmitMembersIn members;
    members.submit = &submit;
    OutgoingRequest request;
    request.frame = OutgoingRequest::L1{ElementOf(bound), {link::L1Request::target_submit, &members}};
    LeafStep step = SendAndWait(context, request);
    shared_.arena.Rewind(mark);
    return step;
  }

  /// Judged at arrival: an outcome other than `succeeded` keeps the result's
  /// `terminal_error`, else its `error` (0.4.1 TerminalFailure's order; a
  /// result without `outcome` succeeded: the schema's default).
  void LatchResult(LeafContext &, const LinkFrame &frame) override {
    const link::L1ResultFrame *result = frame.l1_result();
    const link::SubmitResult *submit = result != nullptr ? result->value_as_target_submit() : nullptr;
    failed_ = submit != nullptr && submit->outcome() != link::MotionOutcome::succeeded;
    if (failed_)
      KeepError(latches_.result_error, submit->terminal_error() != nullptr ? submit->terminal_error() : submit->error());
  }

  LeafStep OnResult(LeafContext &) override {
    // The active TCP afterwards reaches the store as the pushed fact F7
    // (an input, OD-406), never as this node's write.
    if (const link::LinkError *error = refused()) {
      if (HeldBeforeAdmission(View(error->code())))
        return LeafStep::NotStarted(RefusalOf(latches_.request_refusal));
      return Fail(RefusalOf(latches_.request_refusal));
    }
    // OD-450: Set TCP leaves nothing resident to retire.
    if (!failed_)
      return LeafStep::Succeeded();
    return Fail(TerminalFailure(FailedBody(), codes::kOperationFailed));
  }

  /// The result judged and not acted on yet (decision 143).
  std::optional<PendingEffect> PendingOfKind() const override {
    if (!result_judged())
      return std::nullopt;
    if (!failed_)
      return Effect(PendingEffectKind::kResultReady, PendingOutcome::kSucceeded);
    PendingEffect effect = Effect(PendingEffectKind::kFailurePending, PendingOutcome::kFailed);
    const link::LinkError *body = FailedBody();
    effect.code = body != nullptr && !View(body->code()).empty() ? View(body->code()) : codes::kOperationFailed;
    return effect;
  }

 private:
  /// The failed result's kept error (null: none).
  [[nodiscard]] const link::LinkError *FailedBody() const { return latches_.result_error.get(); }

  bool failed_{false};
};


/// A stopped gripper command's reason (0.4.1 `InterruptedReason`): the
/// operation projected as the runner observed a stopped operation
/// (OperationSnapshotFromFacts with the latest F4 row and the submit's
/// result). A Program or collision Stop's typed cause is the failure
/// itself, its own code kept (StopCauseFailure); the state's own reason is
/// `operation_<state>` with the Stop's `stop_event_id` and authored failure
/// policy (arm operation_stop). A result with no such operation: its own
/// terminal error, else `node_request_interrupted`
/// (UnprojectedInterruptFailure). The engine's own failure.
/// Act only (cold).
[[nodiscard]] NodeFailure CommandInterruptedReason(const link::OperationAssessmentValue *assessment,
                                                   const link::SubmitResult *submit) {
  RequestFacts facts;
  facts.assessment = assessment;
  facts.result = submit;
  if (const auto snapshot = OperationSnapshotFromFacts(0U, facts);
      snapshot.has_value() && snapshot->state == OperationState::kInterrupted) {
    if (snapshot->cause != nullptr)
      return StopCauseFailure(*snapshot->cause);
    const std::string_view code = snapshot->reason_code;
    if (engine_link::ArmOf(code) != link::ErrorDetails::operation_stop)
      return TypedError::Make(code);
    link::ErrorDetailsOperationStopIn stop;
    if (snapshot->stop_event_id.has_value() && *snapshot->stop_event_id > 0)
      stop.stop_event_id = static_cast<std::uint64_t>(*snapshot->stop_event_id);
    if (snapshot->pause_for_operator_stop) {
      stop.authored_failure_policy = "pause_for_operator";
      stop.authored_failure_policy_parameter = kOperatorStopPolicy;
    }
    return TypedError::Encode(code, stop);
  }
  return UnprojectedInterruptFailure(submit != nullptr ? submit->terminal_error() : nullptr);
}

/// production_ports.py `pneumatic_plan`: the logical position is the open
/// or closed alias nearest the request, of the gripper's coordinate kind
/// and within its limits. True: closed.
[[nodiscard]] std::variant<bool, NodeFailure> PneumaticCloses(const GripperBinding &gripper,
                                                              const params::GripperCommandPositionParameters &parameters) {
  const auto open = gripper.named_positions.find("open");
  const auto closed = gripper.named_positions.find("closed");
  if (open == gripper.named_positions.end() || closed == gripper.named_positions.end())
    return Failure(codes::kOwnerRequestFailed, ErrorReason::gripper_preset_invalid);
  auto resolved = GripperPosition(gripper, parameters.position);
  if (auto *failure = std::get_if<NodeFailure>(&resolved))
    return std::move(*failure);
  const intent::CoordinatePosition &position = std::get<intent::CoordinatePosition>(resolved);
  if (position.index() != open->second.index() || closed->second.index() != open->second.index())
    return Unbound("position", ProblemKind::mismatch);
  const double wanted = PositionValue(position);
  if (wanted < gripper.min_position || wanted > gripper.max_position)
    return Unbound("position", ProblemKind::out_of_range);
  return !(std::fabs(wanted - PositionValue(open->second)) < std::fabs(wanted - PositionValue(closed->second)));
}

/// The input views of one pneumatic `gripper_command`, valid while this
/// object and the arena views made with it are unchanged.
struct PneumaticViews {
  std::optional<intent::OperationIntent> logical;
  link::TargetReferenceIn reference;
  link::SubmitCommandIn logical_operation;
  link::GripperCommandMembersIn members;
};

/// The pneumatic command of `gripper` (D22, O3): one `gripper_command` to the
/// gripper element, closing (`close`) or opening, its dwell's `remaining`
/// Program time (O17) and the logical submit the element records the
/// position with; views in `views` and `arena`.
[[nodiscard]] OutgoingRequest PneumaticCommand(const CapturedBinding &binding, const NodeAttempt &attempt,
                                               const std::string &request_key, const TargetBinding &bound,
                                               const GripperBinding &gripper,
                                               const params::GripperCommandPositionParameters &parameters,
                                               const bool close, const Nanoseconds remaining,
                                               link_input::Arena &arena, PneumaticViews &views) {
  const auto open = gripper.named_positions.find("open");
  const auto closed = gripper.named_positions.find("closed");
  // The logical command (production_ports.py `pneumatic_plan`: the node's
  // parameters with the open or closed alias) is today's gripper `submit`,
  // built as the servo command is; the element submits it after the
  // valves and inputs to record the logical position (contract §3.1).
  // `logical = {**inputs.parameters, "position": ...}`: the node's own
  // authored duration and `wait_for_duration` (absent: 0.0 and false).
  views.logical.emplace(NodeOperation(
      binding, attempt, request_key, bound, "tool.gripper.command",
      ServoPayload(gripper, close ? closed->second : open->second, parameters.max_effort,
                   parameters.completion_timeout_s.value_or(5.0), parameters.command_duration_s.value_or(0.0),
                   parameters.wait_for_duration.value_or(false))));
  // The authored `required_inputs` rows (absent: none).
  const std::size_t rows = parameters.required_inputs.has_value() ? parameters.required_inputs->size() : 0U;
  auto *required = arena.Make<link::PneumaticRequiredInputIn>(rows);
  for (std::size_t i = 0U; i < rows; ++i) {
    required[i].input = link::EnumNamePneumaticInputKind((*parameters.required_inputs)[i].input);
    required[i].value = (*parameters.required_inputs)[i].value;
  }
  views.reference = link::TargetReferenceIn{};
  views.reference.component_id = bound.component_id;
  views.reference.command_target_id = bound.command_target_id;
  // The logical submit's attribution is the internal one (0.4.1:
  // {assurance: unverified, principal_id: null, transport: internal}).
  views.logical_operation = link::SubmitCommandIn{};
  views.logical_operation.attribution = AttributionOf(link::L1Request::target_submit);
  views.logical_operation.operation = &OperationIntentInOf(arena, *views.logical);
  views.members = link::GripperCommandMembersIn{};
  views.members.target = &views.reference;
  views.members.position = close ? link::PneumaticPosition::close : link::PneumaticPosition::open;
  views.members.remaining_dwell_s = static_cast<double>(remaining) / 1e9;
  views.members.required_inputs = {required, rows};
  views.members.logical_operation = &views.logical_operation;
  OutgoingRequest request;
  request.frame = OutgoingRequest::L1{ElementOf(bound), {link::L1Request::target_gripper_command, &views.members}};
  return request;
}

/// The input views of one servo gripper `submit`, valid while this object
/// and the arena views made with it are unchanged.
struct ServoViews {
  std::optional<intent::OperationIntent> operation;
  link::SubmitCommandIn submit;
  link::SubmitMembersIn members;
};

/// The servo command of `gripper` to `position` (O16): today's `submit`
/// with capability command `gripper_position`, its grasp confirmation part
/// of the one request; views in `views` and `arena`. Its pushed assessment
/// (F4) may follow its result, as a motion's.
[[nodiscard]] OutgoingRequest ServoCommand(const CapturedBinding &binding, const NodeAttempt &attempt,
                                           const std::string &request_key, const TargetBinding &bound,
                                           const GripperBinding &gripper,
                                           const params::GripperCommandPositionParameters &parameters,
                                           const intent::CoordinatePosition &position, link_input::Arena &arena,
                                           ServoViews &views) {
  views.operation.emplace(NodeOperation(
      binding, attempt, request_key, bound, "tool.gripper.command",
      ServoPayload(gripper, position, parameters.max_effort, parameters.completion_timeout_s.value_or(5.0),
                   parameters.command_duration_s.value_or(0.0), parameters.wait_for_duration.value_or(false),
                   parameters.part_held ? &*parameters.part_held : nullptr)));
  views.submit = link::SubmitCommandIn{};
  views.submit.attribution = AttributionOf(link::L1Request::target_submit);
  views.submit.operation = &OperationIntentInOf(arena, *views.operation);
  views.members = link::SubmitMembersIn{};
  views.members.submit = &views.submit;
  OutgoingRequest request;
  request.frame = OutgoingRequest::L1{ElementOf(bound), {link::L1Request::target_submit, &views.members}};
  request.facts_follow_result = true;
  return request;
}

/// `gripper.command_position`: a servo gripper is a small robot (`submit`
/// capability_command, its grasp confirmation part of the one request,
/// O16); a pneumatic gripper is one `gripper_command` to the gripper element
/// (D22, O3), whose dwell after a Stop resumes with its remaining Program
/// time, sent as `remaining_dwell_s` (O17). Both open something (E4, O).
class GripperCommandAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    // S5.1: a command the arm carried (pneumatic or servo) was sent at A's
    // commit (D35).
    if (auto pass = TakeCommitPass(carry_); pass.has_value() && pass->sent.has_value())
      return LeafStep::Succeeded();
    const auto &parameters = Params<params::GripperCommandPositionParameters>();
    auto target = binding().Target(parameters.target);
    if (auto *failure = std::get_if<NodeFailure>(&target))
      return Fail(std::move(*failure));
    const auto &bound = std::get<TargetBinding>(target);
    // Every Program gripper command reads the descriptor (production_ports.py
    // `_gripper_payload` with `capture_timing`), a numeric position too.
    auto descriptor = binding().Gripper(bound, true);
    if (auto *failure = std::get_if<NodeFailure>(&descriptor))
      return Fail(std::move(*failure));
    const auto &gripper = std::get<GripperBinding>(descriptor);
    if (gripper.pneumatic)
      return Pneumatic(context, bound, gripper, parameters);
    auto position = GripperPosition(gripper, parameters.position);
    if (auto *failure = std::get_if<NodeFailure>(&position))
      return Fail(std::move(*failure));
    const auto mark = shared_.arena.Here();
    ServoViews views;
    const OutgoingRequest request =
        ServoCommand(binding(), attempt_, NodeKey(KeyPhase::kProgramNode), bound, gripper, parameters,
                     std::get<intent::CoordinatePosition>(position), shared_.arena, views);
    LeafStep sent = SendAndWait(context, request);
    shared_.arena.Rewind(mark);
    return sent;
  }

  /// The result's outcome and valves (scalars); a result that does not
  /// succeed keeps what Act reads: a servo submit whole (the Stop's reason
  /// reads its operation; OD-511), a command result its error.
  void LatchResult(LeafContext &, const LinkFrame &frame) override {
    const link::L1ResultFrame *result = frame.l1_result();
    outcome_ = Outcome::kOther;
    valves_written_ = true;  // a servo submit has no valves (0.4.1: absent counts as written)
    if (const link::SubmitResult *submit = result != nullptr ? result->value_as_target_submit() : nullptr) {
      outcome_ = submit->outcome() == link::MotionOutcome::succeeded     ? Outcome::kSucceeded
                 : submit->outcome() == link::MotionOutcome::interrupted ? Outcome::kInterrupted
                                                                         : Outcome::kOther;
      latches_.request->KeepResult(frame.message(), *result);  // OD-513 (14): kept once
    } else if (const link::GripperCommandResult *command =
                   result != nullptr ? result->value_as_target_gripper_command() : nullptr) {
      outcome_ = command->outcome() == link::GripperCommandOutcome::succeeded     ? Outcome::kSucceeded
                 : command->outcome() == link::GripperCommandOutcome::interrupted ? Outcome::kInterrupted
                                                                                  : Outcome::kOther;
      valves_written_ = command->valves_written() > 0U;
      if (outcome_ != Outcome::kSucceeded)
        KeepError(latches_.result_error, command->error());
    }
  }

  /// The latest F4 row before the result (0.4.1 `RequestFact`: what the
  /// result's resume had seen); one after the result is not read.
  void LatchRequestFact(const LinkFrame &fact, const FactSlot slot) override {
    if (slot != FactSlot::kBeforeResult)
      return;
    if (const link::OperationAssessmentValue *row = AssessmentRowOf(fact); row == nullptr || !latches_.judged->f4[0].SetCopy(*row))
      latches_.judged->f4[0].Clear();
  }

  LeafStep OnResult(LeafContext &context) override {
    if (const link::LinkError *refusal = refused()) {
      if (HeldBeforeAdmission(View(refusal->code())))
        return LeafStep::NotStarted(RefusalOf(latches_.request_refusal));
      return Fail(RefusalOf(latches_.request_refusal));
    }
    if (outcome_ == Outcome::kInterrupted) {
      // O17: only a hold resumes the dwell's remainder; a command its
      // parent ended (Program Stop, a finished Parallel) owes none, and its
      // next attempt runs the full dwell
      // (`program_stop_invalidates_dwell_and_retry_has_fresh_attempt`).
      // A Stop before the first valve write prevented it (OD-434): no
      // dwell ran, so none is counted (`valves_written` 0).
      if (ending())
        carry_.dwell_elapsed.reset();
      else if (dwell_.has_value() && valves_written_)
        RememberDwell(context);
      return LeafStep::Interrupted(
          CommandInterruptedReason(latches_.judged->f4[0].get(), latches_.request->submit_result.get()));
    }
    carry_.dwell_elapsed.reset();  // The command ended: no dwell is owed.
    // OD-450 (1): servo and pneumatic commands succeed on the command's
    // result; the Kernel retires the completed operation itself.
    if (outcome_ == Outcome::kSucceeded)
      return LeafStep::Succeeded();
    // The result's terminal error (0.4.1 TerminalFailure: `terminal_error`,
    // else `error`); a withdrawn result has none.
    const link::LinkError *error = latches_.result_error.get();
    if (const link::SubmitResult *submit = latches_.request->submit_result.get())
      error = submit->terminal_error() != nullptr ? submit->terminal_error() : submit->error();
    return Fail(TerminalFailure(error, codes::kOperationFailed));
  }

 private:
  enum class Outcome : std::uint8_t { kSucceeded, kInterrupted, kOther };

  /// production_ports.py `pneumatic_plan` (PneumaticCloses, PneumaticCommand).
  LeafStep Pneumatic(LeafContext &context, const TargetBinding &bound, const GripperBinding &gripper,
                     const params::GripperCommandPositionParameters &parameters) {
    if (parameters.part_held)
      return Fail(Unbound("part_held", ProblemKind::unsupported));
    auto close = PneumaticCloses(gripper, parameters);
    if (auto *failure = std::get_if<NodeFailure>(&close))
      return Fail(std::move(*failure));
    const double authored = parameters.command_duration_s.value_or(gripper.default_dwell_s);
    if (authored < 0.0)
      return Fail(Unbound("command_duration_s", ProblemKind::out_of_range));
    dwell_ = Seconds(authored);
    dwell_count_ = parameters.dwell_while_held == link::WhileHeldTime::count;
    // O17: after a Stop the dwell resumes with its remaining Program time;
    // with `dwell_while_held: count` the time since the cancel counts too.
    Nanoseconds remaining = *dwell_;
    if (carry_.dwell_elapsed.has_value()) {
      Nanoseconds ran = *carry_.dwell_elapsed;
      if (dwell_count_)
        ran += std::max<Nanoseconds>(context.ProgramNow() - carry_.dwell_cancelled_at, 0);
      remaining = std::max<Nanoseconds>(*dwell_ - ran, 0);
    }
    accepted_at_.reset();
    const auto mark = shared_.arena.Here();
    PneumaticViews views;
    const OutgoingRequest request = PneumaticCommand(binding(), attempt_, NodeKey(KeyPhase::kProgramNode), bound,
                                                     gripper, parameters, std::get<bool>(close), remaining,
                                                     shared_.arena, views);
    LeafStep sent = SendAndWait(context, request);
    shared_.arena.Rewind(mark);
    return sent;
  }

  /// The dwell that ran before the confirmed cancel, measured on the
  /// Program clock from the command's acceptance.
  // TODO(S1.7b): when the cancelled result reports the dwell it ran, that
  // figure replaces this measurement.
  void RememberDwell(LeafContext &context) {
    const Nanoseconds since = accepted_at_.has_value() ? context.ProgramNow() - *accepted_at_ : 0;
    carry_.dwell_elapsed = carry_.dwell_elapsed.value_or(0) + std::max<Nanoseconds>(since, 0);
    carry_.dwell_cancelled_at = context.ProgramNow();
  }

  // The acceptance starts the element's work (valves, then the dwell).
  void OnAccepted(LeafContext &context) override {
    if (!accepted_at_.has_value())
      accepted_at_ = context.ProgramNow();
  }

  std::optional<Nanoseconds> dwell_;
  bool dwell_count_{false};
  std::optional<Nanoseconds> accepted_at_;
  /// The latched result's scalars (Judge: no allocation).
  Outcome outcome_{Outcome::kOther};
  bool valves_written_{true};
};

// ---------------------------------------------------------------------------
// Stop, reset, recovery, groups (contract §3.1).
// ---------------------------------------------------------------------------

/// The selection Stop (program_runtime.py:1584-1621; kernel_client.py
/// `stop_program_selection`: the selection is the command's `request`), its
/// input views over its own members: built in place, sent at once.
struct SelectionStopRequest {
  SelectionStopRequest(const std::optional<std::vector<std::string>> &group_ids, const NodeAttempt &attempt,
                       std::string request_key)
      : key(std::move(request_key)) {
    if (group_ids.has_value())
      for (const auto &group : *group_ids)
        groups.emplace_back(group);
    context.request_key = key;
    context.source_label = "program_selection_control";
    selection.schema_version = link::ProgramExecutionSelectionSchema::v3;
    selection.program_run_id = attempt.program_run_id;
    selection.group_ids = {groups.data(), groups.size()};
    selection.request_context = &context;
    selection.stopped_by_node_instance_id = attempt.node_instance_id;
    command.attribution = AttributionOf(link::L1Request::run_stop_program_selection);
    command.request = &selection;
    request.frame = OutgoingRequest::L1{{}, {link::L1Request::run_stop_program_selection, &command}};
  }
  SelectionStopRequest(const SelectionStopRequest &) = delete;
  SelectionStopRequest &operator=(const SelectionStopRequest &) = delete;

  std::string key;
  std::vector<std::string_view> groups;
  link::RequestContextIn context;
  link::ProgramExecutionSelectionRequestIn selection;
  link::StopProgramSelectionCommandIn command;
  OutgoingRequest request;
};

/// 0.4.2 TargetControl's offered recovery action as the request's action
/// (the same names).
[[nodiscard]] link::RecoveryAction RecoveryActionOf(const link::OfferedRecoveryAction action) noexcept {
  switch (action) {
    case link::OfferedRecoveryAction::retry_motion_from_current_state:
      return link::RecoveryAction::retry_motion_from_current_state;
    case link::OfferedRecoveryAction::acknowledge_and_continue:
      return link::RecoveryAction::acknowledge_and_continue;
    case link::OfferedRecoveryAction::retry_after_scene_repair:
      return link::RecoveryAction::retry_after_scene_repair;
    case link::OfferedRecoveryAction::replan_from_stopped_state:
      return link::RecoveryAction::replan_from_stopped_state;
  }
  return link::RecoveryAction::unknown;
}

/// Each ordered edge of a fact frame (OD-470 (bp) 145, form A: its first
/// `edge_count` entries), in order.
template <class Visit>
void ForEachFactEdge(const link::L1FactFrame &frame, Visit &&visit) {
  const auto *edges = frame.edges();
  if (edges == nullptr)
    return;
  const std::uint32_t count = std::min<std::uint32_t>(frame.edge_count(), edges->size());
  for (std::uint32_t i = 0U; i < count; ++i)
    if (!visit(*edges->Get(i)))
      return;
}

/// `kernel.stop_operation`, `kernel.cell_stop`, `kernel.reset_operation`,
/// `recovery.apply_offered_action` and `motion.stop_groups`: one request
/// that completes by itself; a Stop is never withdrawn (E4, C).
class ControlAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    // Each request's input views live for this call (Send encodes at once).
    const std::string request_key = NodeKey(KeyPhase::kProgramControl);
    link::RequestContextIn request_context;
    request_context.request_key = request_key;
    request_context.source_label = "manyforge_behavior";
    if (kind() == link::NodeParameters::kernel_cell_stop) {
      link::FullStopIntentIn intent;
      intent.request_context = &request_context;
      link::CellStopCommandIn members;
      members.attribution = AttributionOf(link::L1Request::cell_cell_stop);
      members.request = &intent;
      OutgoingRequest request;
      request.frame = OutgoingRequest::L1{{}, {link::L1Request::cell_cell_stop, &members}};
      return SendAndWait(context, request);
    }
    if (kind() == link::NodeParameters::motion_stop_groups) {
      run_scope_key_ = RunScopeFactKey(attempt_.program_run_id);
      // OD-470 (au): the `run_scope` rows are judged from the request on, so
      // none between the result and its Act is missed.
      AlsoWaitFor(run_scope_key_);
      // The selection's `accepted` frame is latched whole (its selected
      // indices are read in place): no bound is derivable yet (latch_bounds
      // STOP note), so latching it may allocate.
      const SelectionStopRequest stop(Params<params::MotionStopGroupsParameters>().groups, attempt_,
                                      minter().Next());
      return SendAndWait(context, stop.request);
    }
    const std::optional<params::TargetReference> *reference = nullptr;
    if (const auto *stop = std::get_if<params::KernelStopOperationParameters>(&inputs_.parameters))
      reference = &stop->target;
    else if (const auto *reset = std::get_if<params::KernelResetOperationParameters>(&inputs_.parameters))
      reference = &reset->target;
    else
      reference = &Params<params::RecoveryApplyOfferedActionParameters>().target;
    auto target = binding().Target(*reference);
    if (auto *failure = std::get_if<NodeFailure>(&target))
      return Fail(std::move(*failure));
    const TargetBinding &bound = std::get<TargetBinding>(target);
    // The element is the target: "the target's current" operation is the
    // host's to name (contract §3.1; no pre-read, D17). `query` is the
    // runner's operation query (production_ports.py 4328-4333): the element
    // resolves it to the operation and its revision and sends today's
    // command (execution_host_engine_elements.cpp `TargetControl`).
    link::TargetReferenceIn query_target;
    query_target.component_id = bound.component_id;
    query_target.command_target_id = bound.command_target_id;
    link::OperationQueryIn query;
    query.schema_version = link::ProgramOperationQuerySchema::v3;
    query.program_binding_id = binding().program_binding_id();
    query.program_run_id = attempt_.program_run_id;
    query.target = &query_target;
    OutgoingRequest request;
    if (kind() == link::NodeParameters::kernel_stop_operation) {
      link::TargetStopMembersIn members;
      members.query = &query;
      members.request_context = &request_context;
      members.reason = "Program Stop node";
      request.frame = OutgoingRequest::L1{ElementOf(bound), {link::L1Request::target_stop, &members}};
      return SendAndWait(context, request);
    }
    if (kind() == link::NodeParameters::kernel_reset_operation) {
      link::NodeAddressIn scope;
      scope.node_instance_id = attempt_.node_instance_id;
      scope.node_attempt_id = attempt_.node_attempt_id;
      link::TargetResetMembersIn members;
      members.query = &query;
      members.request_context = &request_context;
      members.reason = "kernel.reset_operation";
      members.execution_scope = &scope;
      request.frame = OutgoingRequest::L1{ElementOf(bound), {link::L1Request::target_reset, &members}};
      return SendAndWait(context, request);
    }
    // recovery.apply_offered_action: the offer's freshness is checked at the
    // element at the press (R11): it reads the current assessment and
    // refuses an action it does not offer (production_ports.py 4436-4446).
    const auto &action = Params<params::RecoveryApplyOfferedActionParameters>().recovery_action;
    link::TargetRecoveryMembersIn members;
    members.query = &query;
    members.request_key = request_key;
    // Required by the catalog, refused at Apply when absent (OD-498 (a) C-4).
    members.action = RecoveryActionOf(*action);
    members.principal_id = "program_runner";
    members.reason = "Program recovery node";
    request.frame =
        OutgoingRequest::L1{ElementOf(bound), {link::L1Request::target_apply_operation_recovery_query, &members}};
    return SendAndWait(context, request);
  }

  /// The selection's acceptance (`stop_program_selection`'s accepted
  /// frame: its hold revision and selected node indices), kept whole and
  /// read in place by the scope judgements.
  void LatchAccepted(const LinkFrame &accepted) override {
    if (kind() != link::NodeParameters::motion_stop_groups)
      return;
    const auto *frame = accepted.l1_accepted();
    const auto *selection = frame != nullptr ? frame->value_as_run_stop_program_selection() : nullptr;
    if (selection == nullptr) return;
    selection_held_ = true;
    const auto revision = selection->hold_revision();
    hold_revision_ = revision ? std::optional<std::uint64_t>(*revision) : std::nullopt;
    // Reserved at run open to the run's node count (no allocation).
    latches_.selected_nodes.assign(selection->selected_node_indices()->begin(),
                                   selection->selected_node_indices()->end());
  }

  /// The result's verdict (scalars); a failure that names the result's own
  /// content (a reset's error, a rejected recovery) latches it whole.
  void LatchResult(LeafContext &context, const LinkFrame &frame) override {
    const link::L1ResultFrame *result = frame.l1_result();
    switch (kind()) {
      case link::NodeParameters::kernel_stop_operation:
      case link::NodeParameters::kernel_cell_stop: {
        // 0.4.1 also took a top-level `result` of stopped,
        // stopped_escalated or no_effect: no Stop result carries one (the
        // host's `contained` is `stop_status.result != some_failed`).
        const link::StopResult *stop = result == nullptr                   ? nullptr
                                       : result->value_as_target_stop() != nullptr ? result->value_as_target_stop()
                                                                                  : result->value_as_cell_cell_stop();
        contained_ = stop != nullptr && stop->contained().value_or(false);
        return;
      }
      case link::NodeParameters::kernel_reset_operation: {
        const link::ResetResult *reset = result != nullptr ? result->value_as_target_reset() : nullptr;
        succeeded_ = reset != nullptr && reset->outcome() == link::ControlOutcome::succeeded;
        if (!succeeded_)
          KeepError(latches_.result_error, reset != nullptr ? reset->error() : nullptr);
        return;
      }
      case link::NodeParameters::recovery_apply_offered_action: {
        const link::ApplyOperationRecoveryReply *reply =
            result != nullptr ? result->value_as_target_apply_operation_recovery_query() : nullptr;
        // 0.4.1's shape check (`accepted` a bool, `resulting_assessment` an
        // object, else "headless recovery action has no exact owner
        // result") holds by the schema: both members are required.
        recovery_shaped_ = reply != nullptr;
        succeeded_ = reply != nullptr && reply->result()->accepted();
        if (recovery_shaped_ && !succeeded_)
          latches_.result_failure.Latch(frame);
        return;
      }
      default:
        break;
    }
    // motion.stop_groups: the result is judged; the scope current now, and
    // each row until it is acted on, is judged against the selection
    // (OD-470 (au)).
    predicted_ = true;
    if (verdict_ == ScopeVerdict::kWaiting)
      verdict_ = Evaluate(LatestScope(context));
  }

  LeafStep OnResult(LeafContext &context) override {
    if (refused() != nullptr)
      return Fail(RefusalOf(latches_.request_refusal));
    switch (kind()) {
      case link::NodeParameters::kernel_stop_operation:
      case link::NodeParameters::kernel_cell_stop:
        if (contained_)
          return LeafStep::Succeeded();
        // OD-495 (2) list: a Stop result `unknown` carries the Kernel's
        // `error`; it is not part of this failure (no member for it).
        return Fail(Failure(codes::kStopNotContained));
      case link::NodeParameters::kernel_reset_operation: {
        // The host answers at the control's end (production_ports.py
        // 4446-4473): `succeeded` once retired, else its typed failure
        // (`operation_reset_failed`, `operation_control_superseded`) or an
        // unknown outcome.
        if (succeeded_)
          return LeafStep::Succeeded();
        return Fail(TerminalFailure(latches_.result_error.get(), codes::kOperationResetFailed));
      }
      case link::NodeParameters::recovery_apply_offered_action:
        return RecoveryStep();
      default:
        break;
    }
    // motion.stop_groups (nodes/operator.py:240-258): decide from the run's
    // F3 Stop scope (`run_scope`) once `hold_revision` reaches the accepted
    // revision: any selected node in `faulted_node_indices` fails
    // `motion_group_stop_failed`; any selected node still in
    // `stopping_node_indices` keeps waiting for the next F3.
    // OD-495 (2) list: the selection Stop's result (`unknown` with the
    // Kernel's `error`) is not read; the scope decides.
    ForgetRequest();
    predicted_ = false;
    // A row judged since the result (or the scope when the result was
    // judged) that decided: the first decision (OD-470 (au)).
    if (verdict_ != ScopeVerdict::kWaiting) {
      const ScopeVerdict verdict = verdict_;
      verdict_ = ScopeVerdict::kWaiting;
      waiting_scope_ = false;
      return StepOf(verdict);
    }
    const ScopeVerdict verdict = Evaluate(LatestScope(context));
    waiting_scope_ = verdict == ScopeVerdict::kWaiting;
    if (waiting_scope_)
      return LeafStep::Running(Wait::ForFact(run_scope_key_));
    return StepOf(verdict);
  }

  /// OD-470 (au): every `run_scope` row is judged at its arrival, also while
  /// the tree is not scheduled: each of its ordered edges in order (a
  /// selected node's first entry into faulted, with the row's hold
  /// revision, S2-HANDBACK-W2 item 7), then its latest value. While the
  /// selection's result waits to be acted on, the rows are judged and the
  /// result acts on the decision; afterwards a decision is acted on at
  /// once. The first that decides is kept and never replaced. Without
  /// allocating (C2).
  Judgement JudgeOther(LeafContext &context, const RunEvent &event) override {
    if (kind() != link::NodeParameters::motion_stop_groups)
      return ActionBase::JudgeOther(context, event);
    const auto *frame = std::get_if<LinkFrame>(&event);
    const link::L1FactFrame *fact = frame != nullptr ? frame->l1_fact() : nullptr;
    const link::RunScopeFact *scope = fact != nullptr ? fact->fact_as_run_scope() : nullptr;
    if (scope == nullptr || scope->subject()->program_run_id() != attempt_.program_run_id)
      return ActionBase::JudgeOther(context, event);
    if (verdict_ != ScopeVerdict::kWaiting)
      return Judgement::kNothing;
    if (!predicted_ && !waiting_scope_)
      return Judgement::kNothing;  // before the result: OnResult reads the scope then
    verdict_ = JudgeRow(*fact, scope->value());
    if (predicted_)
      return Judgement::kNothing;  // The result, kept, acts on the decision (OnResult).
    return verdict_ != ScopeVerdict::kWaiting ? Judgement::kDecidedMark : Judgement::kNothing;
  }

  LeafStep OnJudged(LeafContext &, const bool decided) override {
    if (!decided || verdict_ == ScopeVerdict::kWaiting)
      return Unchanged();
    const ScopeVerdict verdict = verdict_;
    verdict_ = ScopeVerdict::kWaiting;
    waiting_scope_ = false;
    return StepOf(verdict);
  }

  LeafStep OnOther(LeafContext &, const RunEvent &) override { return Unchanged(); }

  LeafStep Unchanged() const override {
    if (kind() != link::NodeParameters::motion_stop_groups || !waiting_scope_)
      return Waiting();
    return LeafStep::Running(Wait::ForFact(run_scope_key_));
  }

 private:
  /// What a `run_scope` row decides for the selection.
  enum class ScopeVerdict : std::uint8_t { kWaiting, kSucceeded, kFaulted, kNoHoldRevision };

  [[nodiscard]] static LeafStep StepOf(const ScopeVerdict verdict) {
    switch (verdict) {
      case ScopeVerdict::kNoHoldRevision:
        return Fail(Failure(codes::kOwnerRequestFailed, ErrorReason::stop_selection_hold_revision_missing));
      case ScopeVerdict::kFaulted:
        return Fail(Failure(codes::kMotionGroupStopFailed));
      case ScopeVerdict::kSucceeded:
      case ScopeVerdict::kWaiting:
        break;
    }
    return LeafStep::Succeeded();
  }

  /// recovery.apply_offered_action: today's reply carries {result:
  /// {accepted, resulting_assessment}} (kernel_client.py `recover`).
  [[nodiscard]] LeafStep RecoveryStep() const {
    if (!recovery_shaped_)
      return Fail(Failure(codes::kOwnerRequestFailed, ErrorReason::recovery_result_missing));
    if (succeeded_)
      return LeafStep::Succeeded();
    // BEHAVIOUR ROW 3 (C8): the owner's refusal in the reply (its
    // `result.error`) is the cause, whole; the reply's assessment stays in
    // the run's F4 rows and History. Cold path.
    const auto frame = latches_.result_failure.frame();
    const auto *reply = frame->l1_result()->value_as_target_apply_operation_recovery_query();
    const link::LinkError *refusal =
        reply != nullptr && reply->result() != nullptr ? reply->result()->error() : nullptr;
    return Fail(Failure(codes::kRecoveryRejected, std::nullopt,
                        refusal != nullptr ? ErrorParts{.cause = refusal} : ErrorParts{}));
  }

  [[nodiscard]] const link::RunScopeValue *LatestScope(const LeafContext &context) const {
    const KeptFact *latest = context.LatestFact(run_scope_key_);
    return latest != nullptr ? latest->as<link::RunScopeValue>() : nullptr;
  }

  /// The resulting hold revision of the accepted selection, when it has a run scope.
  [[nodiscard]] std::optional<std::uint64_t> HoldRevision() const noexcept {
    return selection_held_ ? hold_revision_ : std::nullopt;
  }

  /// A node index the accepted selection holds.
  [[nodiscard]] bool Selected(const std::uint64_t index) const noexcept {
    const std::vector<std::uint64_t> &indices = latches_.selected_nodes;
    return selection_held_ && std::find(indices.begin(), indices.end(), index) != indices.end();
  }

  [[nodiscard]] bool AnySelectedIn(const flatbuffers::Vector<std::uint64_t> *indices) const noexcept {
    return indices != nullptr &&
           std::any_of(indices->begin(), indices->end(), [this](const std::uint64_t index) { return Selected(index); });
  }

  /// The `run_scope` value against the accepted selection: decided once
  /// `hold_revision` reaches the accepted revision (nodes/operator.py:240-258).
  /// Memory only, no allocation.
  [[nodiscard]] ScopeVerdict Evaluate(const link::RunScopeValue *value) const noexcept {
    const std::optional<std::uint64_t> hold = HoldRevision();
    if (!hold.has_value())
      return ScopeVerdict::kNoHoldRevision;
    const link::ProgramExecutionScope *scope = value != nullptr ? value->scope() : nullptr;
    if (scope == nullptr || scope->hold_revision() < *hold)
      return ScopeVerdict::kWaiting;
    if (AnySelectedIn(scope->faulted_node_indices()))
      return ScopeVerdict::kFaulted;
    if (AnySelectedIn(scope->stopping_node_indices()))
      return ScopeVerdict::kWaiting;
    return ScopeVerdict::kSucceeded;
  }

  /// One F3 delivery: its ordered edges, each as the row it was first seen
  /// in was judged (a selected node's entry into faulted, member 0, at a
  /// row whose hold revision, the edge's value, reaches the accepted one
  /// decides kFaulted; its entry into stopping, member 1, decides nothing),
  /// then its latest value. No allocation.
  [[nodiscard]] ScopeVerdict JudgeRow(const link::L1FactFrame &frame, const link::RunScopeValue *value) const {
    const std::optional<std::uint64_t> hold = HoldRevision();
    if (!hold.has_value())
      return ScopeVerdict::kNoHoldRevision;
    ScopeVerdict verdict = ScopeVerdict::kWaiting;
    ForEachFactEdge(frame, [&](const link::FactEdge &edge) {
      if (edge.member() == 0U && static_cast<std::uint64_t>(edge.value()) >= *hold && Selected(edge.element()))
        verdict = ScopeVerdict::kFaulted;
      return verdict == ScopeVerdict::kWaiting;
    });
    return verdict != ScopeVerdict::kWaiting ? verdict : Evaluate(value);
  }

  FactKey run_scope_key_;
  /// The accepted selection's scalars (its nodes: LeafLatches::selected_nodes).
  bool selection_held_{false};
  std::optional<std::uint64_t> hold_revision_;
  bool waiting_scope_{false};
  /// The selection's result is judged and not acted on yet.
  bool predicted_{false};
  /// The `run_scope` decision judged and not acted on yet.
  ScopeVerdict verdict_{ScopeVerdict::kWaiting};
  /// The latched result's verdicts (Judge: scalars only).
  bool contained_{false};
  bool succeeded_{false};
  bool recovery_shaped_{false};
};

/// `operator.request_choice` (operator.py OperatorRequestChoice): the
/// question is engine-local, opened on entry and withdrawn when the node is
/// ended early (model §2.1); with `hold_motion` its groups' selection Stop is
/// sent at once and never withdrawn. The answer is a Command addressed to
/// the attempt (`answer_operator_question` {option_id}), checked by S2.4.
class OperatorChoiceAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;
  ~OperatorChoiceAction() override {
    if (open_ && services().questions != nullptr)
      services().questions->Close(attempt_);
  }

 protected:
  LeafStep Begin(LeafContext &context) override {
    const auto &parameters = Params<params::OperatorRequestChoiceParameters>();
    if (parameters.hold_motion.has_value() && !parameters.hold_motion->empty()) {
      const SelectionStopRequest stop(parameters.hold_motion, attempt_, minter().Next());
      LeafStep sent = SendAndWait(context, stop.request);
      if (!sent.running())
        return sent;
      stop_pending_ = true;
    }
    if (services().questions != nullptr) {
      // The question as 0.4.1 opened it (the authored values; null when
      // absent), its groups (operator.py `hold_motion_group_ids`).
      CanonicalValue::Array options;
      if (parameters.options.has_value())
        for (const auto &option : *parameters.options)
          options.push_back(Obj({{"option_id", Str(option.option_id)},
                                 {"label", Str(option.label)},
                                 {"result", Str(link::EnumNameNodeResultChoice(option.result))}}));
      CanonicalValue::Array groups;
      if (parameters.hold_motion.has_value())
        for (const auto &group : *parameters.hold_motion)
          groups.push_back(Str(group));
      services().questions->Open(
          attempt_,
          {{"message", parameters.message.has_value() ? Str(*parameters.message) : CanonicalValue()},
           {"severity", parameters.severity.has_value()
                            ? Str(link::EnumNameOperatorRequestChoiceSeverity(*parameters.severity))
                            : CanonicalValue()},
           {"options", parameters.options.has_value() ? CanonicalValue(std::move(options)) : CanonicalValue()},
           {"hold_motion_group_ids", CanonicalValue(std::move(groups))}});
      open_ = true;
    }
    return Asking();
  }

  LeafStep OnResult(LeafContext &context) override {
    stop_pending_ = false;
    // OD-495 (2) list: the selection Stop's result (`unknown` with the
    // Kernel's `error`) is not read.
    if (refused() != nullptr)
      return Fail(RefusalOf(latches_.request_refusal));
    if (ending())
      return LeafStep::Interrupted(Failure(codes::kNodeRequestInterrupted, ErrorReason::question_withdrawn));
    return Decide(context);
  }

  /// OD-470 (au): each answer is judged at its arrival, also while the tree
  /// is not scheduled: the first answer naming an option is kept (as the
  /// option's index, no copy); a later one changes nothing.
  Judgement JudgeOther(LeafContext &context, const RunEvent &event) override {
    const auto *command = std::get_if<Command>(&event);
    if (command == nullptr)
      return ActionBase::JudgeOther(context, event);
    if (command->name != "answer_operator_question" || answer_.has_value() || judged_answer_.has_value())
      return Judgement::kNothing;
    const CanonicalValue *chosen = Find(command->members, "option_id");
    const auto &options = Params<params::OperatorRequestChoiceParameters>().options;
    if (chosen == nullptr || !chosen->is_string() || !options.has_value())
      return Judgement::kNothing;
    for (std::size_t index = 0U; index < options->size(); ++index)
      if ((*options)[index].option_id == chosen->as_string())
        judged_answer_ = index;
    // S2.4 refuses an unknown option before it gets here.
    return judged_answer_.has_value() ? Judgement::kDecidedMark : Judgement::kNothing;
  }

  LeafStep OnJudged(LeafContext &context, const bool decided) override {
    if (!decided || !judged_answer_.has_value())
      return Asking();
    answer_ = judged_answer_;
    judged_answer_.reset();
    if (open_ && services().questions != nullptr)
      services().questions->Close(attempt_);
    open_ = false;
    return Decide(context);
  }
  /// The answer judged and not acted on yet (decision 143): the node's
  /// result once its selection Stop's result is in.
  std::optional<PendingEffect> PendingOfKind() const override {
    if (!judged_answer_.has_value() || stop_pending_)
      return std::nullopt;
    const auto &parameters = Params<params::OperatorRequestChoiceParameters>();
    const bool success = (*parameters.options)[*judged_answer_].result == link::NodeResultChoice::success;
    PendingEffect effect = success ? Effect(PendingEffectKind::kResultReady, PendingOutcome::kSucceeded)
                                   : Effect(PendingEffectKind::kFailurePending, PendingOutcome::kFailed);
    if (!success)
      effect.code = codes::kOperatorChoiceFailed;
    effect.writes_keys = parameters.output_key.has_value() && !parameters.output_key->empty();
    return effect;
  }

  EndResult OnEnd(LeafContext &) override {
    if (open_ && services().questions != nullptr)
      services().questions->Close(attempt_);
    open_ = false;
    // The selection Stop completes by itself (C); the question is withdrawn.
    if (stop_pending_ && request().has_value())
      return EndResult::Ending(Wait::ForRequest(*request()));
    return EndResult::Ended();
  }
  LeafStep Unchanged() const override { return Asking(); }
  LeafStep OnOther(LeafContext &, const RunEvent &) override { return Asking(); }

 private:
  [[nodiscard]] LeafStep Asking() const {
    Wait wait = Wait::ForCommand();
    if (stop_pending_ && request().has_value())
      wait = wait.Or(Wait::ForRequest(*request()));
    return LeafStep::Running(wait);
  }

  LeafStep Decide(LeafContext &context) {
    if (!answer_.has_value() || stop_pending_)
      return Asking();
    const auto &parameters = Params<params::OperatorRequestChoiceParameters>();
    const params::OperatorChoiceOption &option = (*parameters.options)[*answer_];
    link::ErrorDetailsProgramNodeIn details;
    details.option_id = option.option_id;
    LeafStep step = option.result == link::NodeResultChoice::success
                        ? LeafStep::Succeeded()
                        : Fail(TypedError::Encode(codes::kOperatorChoiceFailed, details));
    if (!parameters.output_key.has_value() || parameters.output_key->empty())
      return step;
    return Finish(context, std::move(step), {KeyWrite{*parameters.output_key, Str(option.option_id)}});
  }

  /// The index of the option answered and acted on.
  std::optional<std::size_t> answer_;
  /// The index of the option answered, judged and not acted on yet (OD-470 (au)).
  std::optional<std::size_t> judged_answer_;
  bool open_{false};
  bool stop_pending_{false};
};

// ---------------------------------------------------------------------------
// Planner, simulator, model (O).
// ---------------------------------------------------------------------------

/// A finite authored triple (`FiniteVector<3>`'s problems): its length, else
/// a non-finite number.
[[nodiscard]] std::optional<ProblemKind> TripleProblem(const params::InlineVector<double, 3> &values) {
  if (values.size() != 3U)
    return ProblemKind::cardinality;
  for (const double value : values)
    if (!std::isfinite(value))
      return ProblemKind::not_finite;
  return std::nullopt;
}


/// A double triple's view (its storage the caller's).
[[nodiscard]] link::Seq<double> TripleIn(const params::InlineVector<double, 3> &values) {
  return {values.begin(), values.size()};
}

/// `planning.plan_pick_sequence` / `plan_place_sequence` (v2_owner.py
/// PickPlacePlanningAdapter; production_ports.py `_pick_place_intent`,
/// `_pick_synthesis`, `_phase_motion_payload`, `_cartesian_motion`,
/// `_phase_operation`, `_validated_planning_result`,
/// `_portable_pick_place_planning_output`): one planning job (`plan_pick` /
/// `plan_place` {intent}), its result pushed (no read); cancelled when ended
/// early; released after the result (bookkeeping). The pick's
/// before-planning scene latch is the host's (OD-420 (A)).
class PlanningAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    const std::optional<NodeFailure> failure =
        kind() == link::NodeParameters::planning_plan_place_sequence
            ? Prepare(Params<params::PlanningPlanPlaceSequenceParameters>())
            : Prepare(Params<params::PlanningPlanPickSequenceParameters>());
    if (failure.has_value())
      return Fail(*failure);
    return Plan(context);
  }

  /// The job's judgement (no allocation): the scalars compared in place; a
  /// result whose failure or output reads the job again at Act is latched.
  void LatchResult(LeafContext &, const LinkFrame &frame) override {
    verdict_ = Judge(frame);
    if (verdict_ == Verdict::kFailed || verdict_ == Verdict::kNoFeasible || verdict_ == Verdict::kPlanned)
      latches_.result_failure.Latch(frame);
  }

  LeafStep OnResult(LeafContext &context) override {
    if (const link::LinkError *refusal = refused()) {
      if (HeldBeforeAdmission(View(refusal->code())))
        return LeafStep::NotStarted(RefusalOf(latches_.request_refusal));
      return Fail(RefusalOf(latches_.request_refusal));
    }
    const Verdict verdict = verdict_;
    verdict_ = Verdict::kNone;
    if (verdict == Verdict::kJobChanged)
      return Fail(Failure(codes::kOwnerRequestFailed, ErrorReason::planning_identity_changed));
    link::ReleasePlanningJobCommandIn release;
    release.job_id = sequence_id_;
    OutgoingRequest after;
    after.frame = OutgoingRequest::L1{{}, {link::L1Request::planner_release_planning_job, &release}};
    AfterResult(context, after);
    switch (verdict) {
      case Verdict::kCancelled:
        if (ending())
          return LeafStep::Interrupted(Failure(codes::kNodeRequestInterrupted, ErrorReason::planning_cancelled));
        // Cancelled by another hand: the node plans again (v2_owner.py:2255-2259).
        ForgetRequest();
        return Plan(context);
      case Verdict::kFailedWithoutCode:
        return Fail(Failure(codes::kOwnerRequestFailed, ErrorReason::planning_failure_untyped));
      case Verdict::kFailed: {
        // OD-495 (2): the job's typed error whole (its producer kept).
        return Fail(TypedError::CopyOf(*LatchedJob()->error()));
      }
      case Verdict::kResponseChanged:
        return Fail(Failure(codes::kOwnerRequestFailed, ErrorReason::planning_identity_changed));
      case Verdict::kNoFeasible:
        return NoFeasible(*LatchedJob()->planning_result());
      case Verdict::kPlanned:
        return Done(context, *LatchedJob()->planning_result()->plan());
      case Verdict::kNone:
      case Verdict::kJobChanged:
      case Verdict::kNotDone:
        break;
    }
    return Fail(Failure(codes::kOwnerRequestFailed, ErrorReason::planning_identity_changed));
  }

 private:
  enum class Verdict : std::uint8_t {
    kNone,
    kJobChanged,
    kCancelled,
    kFailedWithoutCode,
    kFailed,
    kNotDone,
    kResponseChanged,
    kNoFeasible,
    kPlanned,
  };

  template <class P>
  static constexpr bool kPick = std::is_same_v<P, params::PlanningPlanPickSequenceParameters>;

  /// The planning job of a plan_pick / plan_place result.
  [[nodiscard]] static const link::PlanningJob *JobOf(const LinkFrame &frame) noexcept {
    const link::L1ResultFrame *result = frame.l1_result();
    if (result == nullptr)
      return nullptr;
    const link::PlanningJobResult *value = result->value_as_planner_plan_pick();
    if (value == nullptr)
      value = result->value_as_planner_plan_place();
    return value != nullptr ? value->planning_job() : nullptr;
  }
  [[nodiscard]] const link::PlanningJob *LatchedJob() const noexcept {
    return JobOf(*latches_.result_failure.frame());
  }

  /// The job's public identity and state, then `_validated_planning_result`.
  [[nodiscard]] Verdict Judge(const LinkFrame &frame) const noexcept {
    const link::PlanningJob *job = JobOf(frame);
    if (job == nullptr || View(job->job_id()) != sequence_id_ || job->kind() != kind_)
      return Verdict::kJobChanged;
    switch (job->state()) {
      case link::PlanningJobState::cancelled:
        return Verdict::kCancelled;
      case link::PlanningJobState::failed:
        return job->error() == nullptr || View(job->error()->code()).empty() ? Verdict::kFailedWithoutCode
                                                                              : Verdict::kFailed;
      case link::PlanningJobState::done:
        break;
      case link::PlanningJobState::accepted:
      case link::PlanningJobState::planning:
        return Verdict::kNotDone;
    }
    const link::PickPlacePlanningResult *planning = job->planning_result();
    if (planning == nullptr || View(planning->schema_version()) != "manyforge.pick_place_planning_result.v1" ||
        View(planning->sequence_id()) != sequence_id_ || planning->kind() != kind_ ||
        View(planning->selected_object_id()) != selected_ ||
        (planning->status() == link::PickPlacePlanningStatus::planned) != (planning->plan() != nullptr))
      return Verdict::kResponseChanged;
    return planning->status() == link::PickPlacePlanningStatus::planned ? Verdict::kPlanned : Verdict::kNoFeasible;
  }

  /// The planning request from the prepared intent (again after a cancel by
  /// another hand): its views made here and rewound after the Send.
  LeafStep Plan(LeafContext &context) {
    const auto mark = shared_.arena.Here();
    link::FrameReferenceIn carrier;
    carrier.component_id = carrier_.component_id;
    carrier.frame_id = carrier_.frame_id;
    const link::OperationIntentIn &approach = OperationIntentInOf(shared_.arena, operations_[0]);
    const link::OperationIntentIn &descend = OperationIntentInOf(shared_.arena, operations_[1]);
    const link::OperationIntentIn &tool = OperationIntentInOf(shared_.arena, operations_[2]);
    const link::OperationIntentIn &retreat = OperationIntentInOf(shared_.arena, operations_[3]);
    OutgoingRequest request;
    link::PickOffsetEnvelopeIn pick_envelope;
    link::PickOffsetEnvelopeIn approach_envelope;
    link::VerticalPlaneIn plane;
    link::PickSynthesisIn synthesis;
    link::PickPlanningIntentIn pick;
    link::PlanPickCommandIn pick_command;
    link::PlacePlanningIntentIn place;
    link::PlanPlaceCommandIn place_command;
    if (kind_ == link::PickPlaceKind::pick) {
      const params::PickSynthesisParameter &authored = *synthesis_;
      for (auto [in, envelope] : {std::pair{&pick_envelope, &authored.pick_offset_envelope},
                                  std::pair{&approach_envelope, &authored.approach_offset_envelope}}) {
        in->position_min_m = TripleIn(envelope->position_min_m);
        in->position_max_m = TripleIn(envelope->position_max_m);
        in->orientation_rpy_min_deg = TripleIn(envelope->orientation_rpy_min_deg);
        in->orientation_rpy_max_deg = TripleIn(envelope->orientation_rpy_max_deg);
      }
      synthesis.pick_offset_envelope = &pick_envelope;
      synthesis.approach_offset_envelope = &approach_envelope;
      if (pick_reference_.has_value())
        synthesis.pick_offset_reference = MotionReferenceInOf(shared_.arena, *pick_reference_);
      if (approach_reference_.has_value())
        synthesis.approach_offset_reference = MotionReferenceInOf(shared_.arena, *approach_reference_);
      synthesis.base_tool_orientation_rpy_deg = {base_tool_rpy_.data(), base_tool_rpy_.size()};
      synthesis.translation_step_m =
          authored.translation_step_m.value_or(params::PickSynthesisParameter::kTranslationStepMDefault);
      synthesis.rotation_step_deg =
          authored.rotation_step_deg.value_or(params::PickSynthesisParameter::kRotationStepDegDefault);
      synthesis.force_vertical_pick =
          authored.force_vertical_pick.value_or(params::PickSynthesisParameter::kForceVerticalPickDefault);
      if (authored.vertical_plane) {
        plane.include_straight_down = authored.vertical_plane->include_straight_down;
        plane.max_roll_deg = authored.vertical_plane->max_roll_deg;
        plane.roll_step_deg = authored.vertical_plane->roll_step_deg;
        synthesis.vertical_plane = &plane;
      }
      synthesis.min_tcp_z_m = authored.min_tcp_z_m;
      synthesis.maximum_candidate_count =
          authored.maximum_candidate_count.value_or(params::PickSynthesisParameter::kMaximumCandidateCountDefault);
      synthesis.search_strategy =
          authored.search_strategy.value_or(params::PickSynthesisParameter::kSearchStrategyDefault);
      pick.sequence_id = sequence_id_;
      pick.selected_object_id = selected_;
      if (runtime_object_.has_value())
        pick.selected_runtime_object_id = *runtime_object_;
      pick.carrier_frame = &carrier;
      pick.synthesis = &synthesis;
      pick.approach_operation = &approach;
      pick.descend_operation = &descend;
      pick.tool_operation = &tool;
      pick.retreat_operation = &retreat;
      pick_command.attribution = AttributionOf(link::L1Request::planner_plan_pick);
      pick_command.intent = &pick;
      request.frame = OutgoingRequest::L1{{}, {link::L1Request::planner_plan_pick, &pick_command}};
    } else {
      place.sequence_id = sequence_id_;
      place.selected_object_id = selected_;
      place.carrier_frame = &carrier;
      place.approach_operation = &approach;
      place.descend_operation = &descend;
      place.tool_operation = &tool;
      place.retreat_operation = &retreat;
      place_command.attribution = AttributionOf(link::L1Request::planner_plan_place);
      place_command.intent = &place;
      request.frame = OutgoingRequest::L1{{}, {link::L1Request::planner_plan_place, &place_command}};
    }
    LeafStep step = SendAndWait(context, request);
    shared_.arena.Rewind(mark);
    return step;
  }

  /// `_pick_synthesis`: the authored envelopes checked, the offset
  /// references resolved, the base tool orientation defaulted.
  [[nodiscard]] std::optional<NodeFailure> Synthesis(const params::PlanningPlanPickSequenceParameters &p) {
    if (!p.synthesis.has_value())
      return Unbound("synthesis", ProblemKind::wrong_type);
    const params::PickSynthesisParameter &synthesis = *p.synthesis;
    for (const auto &[name, envelope] :
         {std::pair<std::string_view, const params::PickOffsetEnvelope *>{"pick_offset_envelope",
                                                                          &synthesis.pick_offset_envelope},
          std::pair<std::string_view, const params::PickOffsetEnvelope *>{"approach_offset_envelope",
                                                                          &synthesis.approach_offset_envelope}})
      for (const auto &[key, values] :
           {std::pair<std::string_view, const params::InlineVector<double, 3> *>{"position_min_m",
                                                                                 &envelope->position_min_m},
            std::pair<std::string_view, const params::InlineVector<double, 3> *>{"position_max_m",
                                                                                 &envelope->position_max_m},
            std::pair<std::string_view, const params::InlineVector<double, 3> *>{"orientation_rpy_min_deg",
                                                                                 &envelope->orientation_rpy_min_deg},
            std::pair<std::string_view, const params::InlineVector<double, 3> *>{"orientation_rpy_max_deg",
                                                                                 &envelope->orientation_rpy_max_deg}})
        if (auto problem = TripleProblem(*values))
          return Unbound("synthesis." + std::string(name) + "." + std::string(key), *problem);
    std::set<std::string_view> objects;
    for (const auto &[name, authored, resolved] :
         {std::tuple<std::string_view, const std::optional<params::MotionReferenceParameter> *,
                     std::optional<intent::MotionReference> *>{"pick_offset_reference",
                                                               &synthesis.pick_offset_reference, &pick_reference_},
          std::tuple<std::string_view, const std::optional<params::MotionReferenceParameter> *,
                     std::optional<intent::MotionReference> *>{
              "approach_offset_reference", &synthesis.approach_offset_reference, &approach_reference_}}) {
      auto reference = binding().MotionReference(*authored, p.base_frame, "synthesis." + std::string(name));
      if (auto *failure = std::get_if<NodeFailure>(&reference))
        return std::move(*failure);
      *resolved = std::move(std::get<std::optional<intent::MotionReference>>(reference));
      if (const auto *object = resolved->has_value() ? std::get_if<intent::RuntimeObjectReference>(&**resolved)
                                                     : nullptr)
        objects.insert(object->runtime_object_id);
    }
    if (objects.size() > 1U)
      return Unbound("synthesis.pick_offset_reference", ProblemKind::mismatch);
    if (!objects.empty())
      runtime_object_ = std::string(*objects.begin());
    const params::InlineVector<double, 3> &rpy = synthesis.base_tool_orientation_rpy_deg.value_or(
        params::PickSynthesisParameter::kBaseToolOrientationRpyDegDefault);
    if (synthesis.base_tool_orientation_rpy_deg.has_value())
      if (auto problem = TripleProblem(rpy))
        return Unbound("base_tool_orientation_rpy_deg", *problem);
    std::copy(rpy.begin(), rpy.end(), base_tool_rpy_.begin());
    synthesis_ = &synthesis;
    return std::nullopt;
  }

  /// `_cartesian_motion`.
  [[nodiscard]] static intent::MotionSpec CartesianMotion(const intent::Pose &from, const intent::Pose &to) {
    return intent::CartesianPath{{from, to},
                                 0.005,
                                 0.05,
                                 std::nullopt,
                                 0.5,
                                 0.5,
                                 2.5,
                                 link::CartesianFallbackPolicy::fail_closed,
                                 {0.0, 0.0}};
  }

  /// `_phase_motion_payload`.
  template <class P>
  [[nodiscard]] std::variant<intent::MotionPayload, NodeFailure> PhaseMotion(
      const P &p, const link::SequenceCollisionRuleLeg leg, const KeyPhase move_phase, intent::MotionSpec motion,
      const intent::TcpSelector &tcp, const bool bind_runtime_object) const {
    using Options = params::PickMotionOptions;
    const Options options = p.motion_options.value_or(Options{});
    const std::span<const params::SequenceCollisionRule> authored =
        p.collision_rules.has_value() ? std::span<const params::SequenceCollisionRule>(*p.collision_rules)
                                      : std::span<const params::SequenceCollisionRule>();
    auto rules = binding().CollisionRules(authored, leg);
    if (auto *failure = std::get_if<NodeFailure>(&rules))
      return std::move(*failure);
    const double velocity =
        leg == link::SequenceCollisionRuleLeg::approach
            ? options.approach_velocity_scale.value_or(Options::kApproachVelocityScaleDefault)
        : leg == link::SequenceCollisionRuleLeg::descend
            ? options.descend_velocity_scale.value_or(Options::kDescendVelocityScaleDefault)
            : options.retreat_velocity_scale.value_or(Options::kRetreatVelocityScaleDefault);
    intent::MotionPayload payload;
    payload.move_id = NodeKey(move_phase);
    payload.base_frame = FrameOf(p.base_frame.value_or(params::FrameReference{}));
    payload.tcp_endpoint = tcp;
    payload.tolerances = {options.joint_position_tol_rad.value_or(Options::kJointPositionTolRadDefault),
                          options.translation_tol_m.value_or(Options::kTranslationTolMDefault),
                          options.rotation_tol_rad.value_or(Options::kRotationTolRadDefault)};
    payload.speed_profile = {velocity, options.acceleration_scale.value_or(Options::kAccelerationScaleDefault),
                             options.max_tcp_linear_speed_mps};
    payload.timeouts = {options.planning_timeout_s.value_or(Options::kPlanningTimeoutSDefault),
                        options.execution_timeout_s.value_or(Options::kExecutionTimeoutSDefault)};
    payload.cache_mode = options.cache_mode.value_or(Options::kCacheModeDefault);
    payload.planner = Planner(p.planner);
    payload.target_mode = link::MotionTargetMode::absolute;
    payload.motion = std::move(motion);
    payload.collision_rules = std::move(std::get<std::vector<intent::CollisionRule>>(rules));
    if (bind_runtime_object && runtime_object_.has_value())
      payload.runtime_object_bindings.push_back({*runtime_object_, selected_});
    return payload;
  }

  /// `_phase_operation`: each leg is its own operation of a child span.
  [[nodiscard]] intent::OperationIntent PhaseOperation(const std::string_view phase, const KeyPhase key_phase,
                                                       const TargetBinding &target, const std::string_view capability,
                                                       intent::OperationPayload payload) const {
    const std::string child = std::to_string(attempt_.node_attempt_id) + ":" + std::string(phase);
    return OperationIntent(binding(), attempt_, NodeKey(key_phase), target, capability, std::move(payload),
                           ActionSpan(attempt_, child, attempt_.node_instance_id + "/" + std::string(phase),
                                      attempt_.node_attempt_id));
  }

  /// `_pick_place_intent`: the intent's typed members, kept for the request
  /// (and its repeat after a cancel by another hand).
  template <class P>
  [[nodiscard]] std::optional<NodeFailure> Prepare(const P &p) {
    auto arm = binding().Target(p.target);
    if (auto *failure = std::get_if<NodeFailure>(&arm))
      return std::move(*failure);
    if (!std::get<TargetBinding>(arm).capabilities.contains("execution.trajectory.execute"))
      return Unbound("target", ProblemKind::missing);
    auto tool = binding().Target(p.tool_target);
    if (auto *failure = std::get_if<NodeFailure>(&tool))
      return std::move(*failure);
    if (!std::get<TargetBinding>(tool).capabilities.contains("tool.gripper.command"))
      return Unbound("tool_target", ProblemKind::missing);
    if (!p.selected_object_id.has_value() || p.selected_object_id->empty())
      return Unbound("selected_object_id", ProblemKind::wrong_type);
    selected_ = *p.selected_object_id;
    kind_ = kPick<P> ? link::PickPlaceKind::pick : link::PickPlaceKind::place;
    sequence_id_ = NodeKey(KeyPhase::kPickPlaceSequence);
    const intent::Pose identity_pose{{1.0, 0.0, 0.0, 0.0}, {0.0, 0.0, 0.0}};
    intent::MotionSpec approach;
    intent::MotionSpec descend;
    intent::MotionSpec retreat;
    if constexpr (kPick<P>) {
      approach = intent::PoseGoal{identity_pose, {}, {}, {}, {}, {}, {}, {}};
      descend = CartesianMotion(identity_pose, identity_pose);
      retreat = CartesianMotion(identity_pose, identity_pose);
      if (auto failure = Synthesis(p))
        return failure;
    } else {
      if (!binding().IsBaseFrame(p.place_pose.has_value() ? p.place_pose->frame_ref : std::nullopt, p.base_frame))
        return Unbound("place_pose.frame_ref", ProblemKind::mismatch);
      if (!p.place_pose.has_value())
        return Unbound("place_pose", ProblemKind::wrong_type);
      auto typed = TypedPose(*p.place_pose);
      if (std::holds_alternative<std::string>(typed))
        return Unbound("place_pose", ProblemKind::invalid_value);
      const intent::Pose &place_pose = std::get<intent::Pose>(typed);
      const params::InlineVector<double, 3> offset =
          p.approach_offset_m.value_or(params::InlineVector<double, 3>{0.0, 0.0, 0.05});
      if (auto problem = TripleProblem(offset))
        return Unbound("approach_offset_m", *problem);
      const intent::PositionM &at = place_pose.position_m;
      const intent::Pose approach_pose{place_pose.orientation,
                                       {at.x_m + offset[0], at.y_m + offset[1], at.z_m + offset[2]}};
      approach = intent::PoseGoal{approach_pose, {}, {}, {}, {}, {}, {}, {}};
      descend = CartesianMotion(approach_pose, place_pose);
      retreat = CartesianMotion(place_pose, approach_pose);
    }
    auto tcp = TcpSelector(p.tcp_endpoint, Read("active_tcp"));
    if (auto *failure = std::get_if<NodeFailure>(&tcp))
      return std::move(*failure);
    const intent::TcpSelector &tcp_endpoint = std::get<intent::TcpSelector>(tcp);
    auto approach_payload = PhaseMotion(p, link::SequenceCollisionRuleLeg::approach,
                                        KeyPhase::kPickPlaceApproachMove, std::move(approach), tcp_endpoint, false);
    if (auto *failure = std::get_if<NodeFailure>(&approach_payload))
      return std::move(*failure);
    auto descend_payload = PhaseMotion(p, link::SequenceCollisionRuleLeg::descend, KeyPhase::kPickPlaceDescendMove,
                                       std::move(descend), tcp_endpoint, true);
    if (auto *failure = std::get_if<NodeFailure>(&descend_payload))
      return std::move(*failure);
    auto retreat_payload = PhaseMotion(p, link::SequenceCollisionRuleLeg::retreat, KeyPhase::kPickPlaceRetreatMove,
                                       std::move(retreat), tcp_endpoint, false);
    if (auto *failure = std::get_if<NodeFailure>(&retreat_payload))
      return std::move(*failure);
    // The planning preflight reads the descriptor only for a named preset
    // (production_ports.py `_gripper_payload`, its existing read scope).
    const bool named = p.tool_position.has_value() &&
                       std::holds_alternative<params::CoordinatePositionParameterNamedPreset>(p.tool_position->value);
    auto gripper = binding().Gripper(std::get<TargetBinding>(tool), named);
    if (auto *failure = std::get_if<NodeFailure>(&gripper))
      return std::move(*failure);
    const GripperBinding &descriptor = std::get<GripperBinding>(gripper);
    auto position = GripperPosition(descriptor, p.tool_position);
    if (auto *failure = std::get_if<NodeFailure>(&position))
      return std::move(*failure);
    const intent::CoordinatePosition &resolved = std::get<intent::CoordinatePosition>(position);
    tool_position_ = intent::CoordinatePositionJson(resolved);
    const params::PartHeld *range = nullptr;
    if constexpr (kPick<P>) {
      if (p.tool_part_held) range = &*p.tool_part_held;
    }
    const auto &arm_target = std::get<TargetBinding>(arm);
    carrier_ = p.carrier_frame_ref.value_or(params::FrameReference{});
    operations_ = {
        PhaseOperation("approach", KeyPhase::kPickPlaceApproach, arm_target, "execution.trajectory.execute",
                       std::move(std::get<intent::MotionPayload>(approach_payload))),
        PhaseOperation("descend", KeyPhase::kPickPlaceDescend, arm_target, "execution.trajectory.execute",
                       std::move(std::get<intent::MotionPayload>(descend_payload))),
        PhaseOperation("tool", KeyPhase::kPickPlaceTool, std::get<TargetBinding>(tool), "tool.gripper.command",
                       ServoPayload(descriptor, resolved, p.tool_max_effort, p.tool_completion_timeout_s.value_or(5.0),
                                    p.tool_command_duration_s.value_or(0.0), false, range)),
        PhaseOperation("retreat", KeyPhase::kPickPlaceRetreat, arm_target, "execution.trajectory.execute",
                       std::move(std::get<intent::MotionPayload>(retreat_payload)))};
    if constexpr (kPick<P>)
      policy_ = p.no_feasible_plan_policy.value_or(link::ConditionFailurePolicy::pause_for_operator);
    base_frame_ = p.base_frame;
    output_key_ = p.output_key.value_or(std::string());
    return std::nullopt;
  }

  /// `no_feasible_candidate` (a pick carries its authored
  /// `no_feasible_plan_policy` for the failure pause, OD-411 R4). Its cause:
  /// first concrete collision in search order, otherwise the last failure.
  [[nodiscard]] LeafStep NoFeasible(const link::PickPlacePlanningResult &result) {
    // Copy diagnostics from the same checked sample as the selected pair.
    // Inconclusive checks are diagnostic only and never establish a blocker.
    const auto keep_check = [](link::ErrorDetailsOperationStopIn &out, const link::LinkError &error,
                               const link::BlockingPair *pair) {
      const auto *path = error.details_as_collision();
      if (!pair) out.contact_rule_violation = ErrorReason::collision_validation_inconclusive;
      if (!path) return;
      const auto *result = path->collision_result();
      const auto sample = path->first_failing_waypoint();
      if (sample && *sample >= 0) out.checked_sample_index = *sample;
      if (result && result->waypoint_index() && sample && *result->waypoint_index() != *sample)
        return;
      const auto *rule = path->contact_rule();
      if (!rule) return;
      if (pair) {
        const auto a = View(rule->contact_body_a());
        const auto b = View(rule->contact_body_b());
        if (!((a == pair->a && b == pair->b) || (a == pair->b && b == pair->a))) return;
      }
      const auto reason = rule->contact_rule_violation();
      if (reason && (pair || *reason == ErrorReason::missing_signed_clearance ||
                     *reason == ErrorReason::missing_contact_release_clearance ||
                     *reason == ErrorReason::missing_grasp_contact_clearance))
        out.contact_rule_violation = *reason;
      if (rule->collision_rule_id()) out.collision_rule_id = rule->collision_rule_id()->string_view();
      if (const auto fraction = rule->sample_fraction(); fraction && *fraction >= 0 && *fraction <= 1)
        out.sample_fraction = *fraction;
    };
    if (const auto *evidence = result.pick_evidence())
      history_facts_.pick_evidence = KeepPickEvidence(*evidence);
    if (const auto *pose = result.rejected_pose())
      history_facts_.rejected_pose = KeepRejectedPose(*pose);
    ErrorCauseRef cause;
    const link::PickCandidateStageReport *last_stage = nullptr;
    std::uint64_t last_index = 0;
    link::ErrorDetailsOperationStopIn details;
    for (const link::PickCandidateReport *report : *result.reports()) {
      for (const link::PickCandidateStageReport *stage : *report->stages()) {
        if (stage->error() == nullptr) continue;
        const auto *error = stage->error();
        // An invariant failure at attachment ends the search. Keep the
        // earlier blocking pair and its pose as evidence, not as the cause.
        if ((stage->stage() == link::PickCandidateStage::candidate_attach ||
             stage->stage() == link::PickCandidateStage::candidate_detach) &&
            error->code()->string_view() == codes::kInvariantViolation) {
          const auto *inner = error->cause();
          cause = inner && inner->reason().has_value() ? ErrorCauseRef(inner) : ErrorCauseRef(error);
          break;
        }
        if (details.candidate_index.has_value()) continue;
        cause = error;
        last_stage = stage;
        last_index = report->candidate_index();
        const auto pair = link::FirstBlockingPair(*error);
        if (!pair) continue;
        // The lean cause omits these fields. Keep them on the owning error.
        keep_check(details, *error, &*pair);
        details.collision_body_a = pair->a;
        details.collision_body_b = pair->b;
        details.classification = pair->classification;
        details.penetration_depth_m = pair->depth_m;
        details.max_penetration_m = pair->limit_m;
        details.signed_clearance_m = pair->distance_m;
        details.required_clearance_m = pair->clearance_m;
        details.candidate_index = report->candidate_index();
        details.failure_stage = link::EnumNamePickCandidateStage(stage->stage());
        break;
      }
    }
    if (!details.candidate_index && last_stage && cause.error == last_stage->error() &&
        cause.error->reason() == ErrorReason::collision_validation_inconclusive) {
      keep_check(details, *cause.error, nullptr);
      details.failure_stage = link::EnumNamePickCandidateStage(last_stage->stage());
      if (kind_ == link::PickPlaceKind::pick) details.candidate_index = last_index;
    }
    // A later timeout must never overwrite an earlier blocking pair.
    if (!details.candidate_index && last_stage && cause.error == last_stage->error() &&
        cause.error->code()->string_view() == codes::kPlanningTimeout) {
      details.failure_stage = link::EnumNamePickCandidateStage(last_stage->stage());
      if (kind_ == link::PickPlaceKind::pick) details.candidate_index = last_index;
      if (const auto *timing = cause.error->details_as_planning_job()) {
        details.planning_elapsed_ns = timing->planning_elapsed_ns();
        details.planning_budget_ns = timing->planning_budget_ns();
      }
    }
    details.sequence_id = sequence_id_;
    if (kind_ == link::PickPlaceKind::pick) {
      details.authored_failure_policy = link::EnumNameConditionFailurePolicy(policy_);
      details.authored_failure_policy_parameter = "no_feasible_plan_policy";
    }
    return Fail(TypedError::Encode(codes::kNoFeasibleCandidate, details, {.cause = cause}));
  }

  /// Planned: `_portable_pick_place_planning_output` at `output_key`.
  LeafStep Done(LeafContext &context, const link::PickPlacePlan &plan) {
    auto output = PortableOutput(plan);
    if (auto *failure = std::get_if<NodeFailure>(&output))
      return Fail(std::move(*failure));
    return Finish(context, LeafStep::Succeeded(), {KeyWrite{output_key_, std::move(std::get<CanonicalValue>(output))}});
  }

  /// `_portable_pick_place_planning_output`: the plan as the Program value
  /// the key holds.
  [[nodiscard]] std::variant<CanonicalValue, NodeFailure> PortableOutput(const link::PickPlacePlan &plan) const {
    const CanonicalValue base_frame =
        base_frame_.has_value()
            ? Obj({{"component_id", Str(base_frame_->component_id)}, {"frame_id", Str(base_frame_->frame_id)}})
            : CanonicalValue();
    const auto stored_pose = [&](const link::Pose &pose) {
      const link::PositionM &p = *pose.position_m();
      const link::Quaternion &q = *pose.orientation();
      return Obj({{"frame_ref", Obj({{"kind", Str("target_frame")}, {"frame", base_frame}})},
                  {"position_m", CanonicalValue(CanonicalValue::Array{Num(p.x_m()), Num(p.y_m()), Num(p.z_m())})},
                  {"orientation",
                   Obj({{"xyzw", CanonicalValue(CanonicalValue::Array{Num(q.x()), Num(q.y()), Num(q.z()), Num(q.w())})}})}});
    };
    const link::PoseGoal *approach = plan.approach_motion_as_pose_goal();
    if (approach == nullptr)
      return Failure(codes::kOwnerRequestFailed, ErrorReason::planning_result_invalid);
    const link::CartesianPath *descend = plan.descend_motion_as_cartesian_path();
    const link::CartesianPath *retreat = plan.retreat_motion_as_cartesian_path();
    if (descend == nullptr || retreat == nullptr)
      return Failure(codes::kOwnerRequestFailed, ErrorReason::planning_result_invalid);
    if (descend->waypoints()->size() < 2U || retreat->waypoints()->size() < 2U)
      return Failure(codes::kOwnerRequestFailed, ErrorReason::planning_result_invalid);
    const auto path = [&](const link::CartesianPath &motion) {
      CanonicalValue::Array poses;
      poses.reserve(motion.waypoints()->size());
      for (const link::Pose *waypoint : *motion.waypoints())
        poses.push_back(stored_pose(*waypoint));
      return poses;
    };
    CanonicalValue::Array descend_path = path(*descend);
    CanonicalValue::Array retreat_path = path(*retreat);
    CanonicalValue pick = descend_path.back();
    CanonicalValue retreat_pose = retreat_path.back();
    return Obj({{"approach_pose", stored_pose(*approach->goal())},
                {"descend_path", CanonicalValue(std::move(descend_path))},
                {"pick_pose", std::move(pick)},
                {"retreat_path", CanonicalValue(std::move(retreat_path))},
                {"retreat_pose", std::move(retreat_pose)},
                {"selected_object_id", Str(selected_)},
                {"tool_position", tool_position_}});
  }

  link::PickPlaceKind kind_{link::PickPlaceKind::pick};
  std::string sequence_id_;
  std::string selected_;
  std::optional<std::string> runtime_object_;
  params::FrameReference carrier_;
  /// approach, descend, tool, retreat.
  std::array<intent::OperationIntent, 4U> operations_;
  /// The pick's authored synthesis (the attempt's parameters) and what was
  /// resolved of it.
  const params::PickSynthesisParameter *synthesis_{nullptr};
  std::optional<intent::MotionReference> pick_reference_;
  std::optional<intent::MotionReference> approach_reference_;
  std::array<double, 3U> base_tool_rpy_{};
  link::ConditionFailurePolicy policy_{link::ConditionFailurePolicy::pause_for_operator};
  std::optional<params::FrameReference> base_frame_;
  std::string output_key_;
  CanonicalValue tool_position_;
  /// The result's judgement, not acted on yet.
  Verdict verdict_{Verdict::kNone};
};

/// program_simulation_port.py `_text`: a string of 1 to 4096 bytes with no
/// whitespace and no control character.
[[nodiscard]] bool SimulationIdentifierText(const std::string_view text) noexcept {
  if (text.empty() || text.size() > 4096U)
    return false;
  // Python's `str.isspace` and `ord(c) < 32`, per code point (canonical
  // strings are valid UTF-8).
  for (std::size_t index = 0U; index < text.size();) {
    const auto lead = static_cast<unsigned char>(text[index]);
    const std::size_t length = lead < 0x80U ? 1U : lead < 0xE0U ? 2U : lead < 0xF0U ? 3U : 4U;
    std::uint32_t point = length == 1U ? lead : length == 2U ? (lead & 0x1FU) : length == 3U ? (lead & 0x0FU) : (lead & 0x07U);
    for (std::size_t next = 1U; next < length && index + next < text.size(); ++next)
      point = (point << 6U) | (static_cast<unsigned char>(text[index + next]) & 0x3FU);
    index += length;
    if (point < 32U || point == 0x20U || point == 0x85U || point == 0xA0U || point == 0x1680U ||
        (point >= 0x2000U && point <= 0x200AU) || point == 0x2028U || point == 0x2029U || point == 0x202FU ||
        point == 0x205FU || point == 0x3000U)
      return false;
  }
  return true;
}

/// `simulation.*` (contract §3.1, §5.9; O13, OD-416, OD-427): one request to
/// the host's simulator element with the members the runner's simulator
/// port handed its client (program_simulation_port.py `_prepare`): reset {},
/// set state {state}, step {steps}, set entity pose {entity, pose: {frame_id,
/// position_m, orientation_xyzw | orientation_rpy_deg}}, the entity and the
/// frame resolved here from the run's SimulationRunContext. A refusal of the
/// port's checks is the node's failure as the port raised it
/// (`owner_request_failed`), or `simulation_cell_frame_unavailable`. Ended
/// early: `cancel`; the host lets the call settle and answers `interrupted`.
///
/// A reset's known success is reported only after its follow-ups
/// (production_ports.py `SimulationResetPoseSourceTaskPort`), once and never
/// after a cancel: the Active TCP reset (the run element's
/// `reset_active_tcp`; a failure is `active_tcp_reset_failed`), then, with the
/// Manager's liveness socket, the between-nodes scene latch at the Manager
/// (`scene_runtime_owner_read`, then `scene_runtime_latch_between_nodes`
/// fenced by its runtime identity; a failure is `pose_source_apply_failed`
/// with `details.reason`). The follow-ups complete by themselves once
/// started, as the port ran them in one step.
class SimulationAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    switch (kind()) {
      case link::NodeParameters::simulation_reset: {
        // The follow-ups' identity is copied into this room (C2).
        for (std::string *text : {&identity_.graph_revision, &identity_.retained_bundle_id})
          text->reserve(kIdentityCapacity);
        link::SimulationResetMembersIn members;
        return Request(context, link::L1Request::simulator_simulation_reset, &members);
      }
      case link::NodeParameters::simulation_set_state: {
        const auto &state = Params<params::SimulationSetStateParameters>().state;
        if (!state.has_value())
          return Fail(Unbound("state", ProblemKind::missing));
        link::SimulationSetStateMembersIn members;
        members.state = *state;
        return Request(context, link::L1Request::simulator_simulation_set_state, &members);
      }
      case link::NodeParameters::simulation_step: {
        const auto &steps = Params<params::SimulationStepParameters>().steps;
        if (!steps.has_value())
          return Fail(Unbound("steps", ProblemKind::missing));
        link::SimulationStepMembersIn members;
        members.steps = *steps;
        return Request(context, link::L1Request::simulator_simulation_step, &members);
      }
      case link::NodeParameters::simulation_set_entity_pose:
        return EntityPose(context);
      default:
        break;
    }
    return Fail(Failure(codes::kOwnerRequestFailed, ErrorReason::simulator_node_unsupported));
  }

  /// Each phase's result judged in place (no allocation): the scalars and
  /// the identity copied into reserved room; a terminal error latched.
  void LatchResult(LeafContext &, const LinkFrame &frame) override {
    verdict_ = Verdict::kOk;
    switch (phase_) {
      case Phase::kRequest: {
        const link::SimulationResult *result = SimulationResultOf(frame);
        if (result != nullptr && result->outcome() != link::SimulationOutcome::succeeded) {
          verdict_ = result->outcome() == link::SimulationOutcome::interrupted ? Verdict::kInterrupted
                                                                                : Verdict::kFailed;
          KeepError(latches_.result_error, result->terminal_error());
        }
        return;
      }
      case Phase::kActiveTcp:
        return;
      case Phase::kOwnerRead:
        verdict_ = JudgeOwnerRead(frame);
        return;
      case Phase::kLatch:
        verdict_ = JudgeLatch(frame);
        return;
    }
  }

  LeafStep OnResult(LeafContext &context) override {
    const Verdict verdict = verdict_;
    verdict_ = Verdict::kOk;
    switch (phase_) {
      case Phase::kRequest:
        break;
      case Phase::kActiveTcp:
        if (refused() != nullptr) {
          // The refusal under `active_tcp_reset_failed`: the host's error
          // whole as the cause (C18, E-1), the engine's own code.
          return Fail(Recoded(RefusalOf(latches_.request_refusal), codes::kActiveTcpResetFailed));
        }
        return Latch(context);
      case Phase::kOwnerRead:
        if (const link::LinkError *refusal = refused())
          return LatchRefused(true, *refusal);
        if (verdict == Verdict::kDisagree)
          return LatchFailed("deployment", ProblemKind::mismatch);
        return LatchBetweenNodes(context);
      case Phase::kLatch:
        if (const link::LinkError *refusal = refused())
          return LatchRefused(false, *refusal);
        return OnLatch(verdict);
    }
    if (const link::LinkError *refusal = refused()) {
      // A Start the element held before admission (a Stop's fence) is not
      // started, as every other Start (E4 row 1).
      if (HeldBeforeAdmission(View(refusal->code())))
        return LeafStep::NotStarted(RefusalOf(latches_.request_refusal));
      return Fail(RefusalOf(latches_.request_refusal));
    }
    if (verdict == Verdict::kInterrupted)
      return LeafStep::Interrupted(InterruptedFailure());
    if (verdict == Verdict::kFailed)
      return Fail(TerminalFailure(latches_.result_error.get(), codes::kSimulationControlFailed));
    if (kind() != link::NodeParameters::simulation_reset)
      return LeafStep::Succeeded();
    // The known reset's follow-ups, once (`_finish_reset`).
    phase_ = Phase::kActiveTcp;
    link::ResetActiveTcpCommandIn members;
    members.attribution = AttributionOf(link::L1Request::run_reset_active_tcp);
    OutgoingRequest request;
    request.frame = OutgoingRequest::L1{{}, {link::L1Request::run_reset_active_tcp, &members}};
    return SendAndWait(context, request);
  }
  EndResult OnEnd(LeafContext &context) override {
    // A started follow-up completes and its result is the node's.
    if (phase_ != Phase::kRequest && request().has_value())
      return EndResult::Ending(Wait::ForRequest(*request()));
    return ActionBase::OnEnd(context);
  }
  std::string_view LostRequestCode() const noexcept override {
    switch (phase_) {
      case Phase::kRequest:
        break;
      case Phase::kActiveTcp:
        return codes::kActiveTcpResetFailed;
      case Phase::kOwnerRead:
      case Phase::kLatch:
        return codes::kPoseSourceApplyFailed;
    }
    return codes::kOwnerRequestFailed;
  }

 private:
  enum class Phase : std::uint8_t { kRequest, kActiveTcp, kOwnerRead, kLatch };
  /// A result's judgement (the follow-ups' identity checks).
  enum class Verdict : std::uint8_t {
    kOk,
    kInterrupted,
    kFailed,
    kDisagree,
    kOtherRuntime,
    kOtherDeployment,
    kOtherLineage,
  };

  /// The room of an identity text (common.fbs TextCapacity `identity`, C16).
  static constexpr std::size_t kIdentityCapacity = link::catalog::kIdentityBytes;

  /// The Manager's runtime identity as its owner read gave it.
  struct RuntimeIdentity {
    std::uint64_t deployment_generation{0U};
    std::string graph_revision;
    std::uint64_t program_generation{0U};
    std::string retained_bundle_id;
    std::uint64_t runtime_generation{0U};
  };

  template <class Members>
  [[nodiscard]] LeafStep Request(LeafContext &context, const link::L1Request row, const Members *members) {
    OutgoingRequest request;
    request.frame = OutgoingRequest::L1{{}, {row, members}};
    return SendAndWait(context, request);
  }

  [[nodiscard]] static const link::SimulationResult *SimulationResultOf(const LinkFrame &frame) noexcept {
    const link::L1ResultFrame *result = frame.l1_result();
    if (result == nullptr)
      return nullptr;
    for (const link::SimulationResult *value :
         {result->value_as_simulator_simulation_reset(), result->value_as_simulator_simulation_set_state(),
          result->value_as_simulator_simulation_step(), result->value_as_simulator_simulation_set_entity_pose()})
      if (value != nullptr)
        return value;
    return nullptr;
  }

  /// `interrupted`: the host's terminal error when it names a code (as the
  /// engine's own failure), else the cancelled request.
  [[nodiscard]] NodeFailure InterruptedFailure() const {
    const link::LinkError *error = latches_.result_error.get();
    if (error == nullptr || View(error->code()).empty())
      return Failure(codes::kNodeRequestInterrupted, ErrorReason::simulator_request_cancelled);
    NodeFailure failure = TerminalFailure(error, codes::kNodeRequestInterrupted);
    failure.SetProducer(kEngineProducer);
    return failure;
  }

  /// The port's `_prepare` and `_pose_for_simulator` for the entity pose,
  /// then its request.
  [[nodiscard]] LeafStep EntityPose(LeafContext &context) {
    const auto &p = Params<params::SimulationSetEntityPoseParameters>();
    if (!p.pose.has_value() || !p.scene_resource_id.has_value())
      return Fail(Unbound("parameters", ProblemKind::missing));
    const SimulationRunContext *bound = services().simulation;
    if (bound == nullptr)
      return Fail(Failure(codes::kOwnerRequestFailed, ErrorReason::simulation_context_unbound));
    const std::string &resource = *p.scene_resource_id;
    if (!SimulationIdentifierText(std::string_view(resource)))
      return Fail(Unbound("scene_resource_id", ProblemKind::invalid_identifier));
    if (!bound->declared_scene_resources.contains(resource))
      return Fail(Unbound("scene_resource_id", ProblemKind::unknown_reference));
    const params::StoredPose &pose = *p.pose;
    std::string_view frame_id;
    if (std::holds_alternative<params::CellFrameReference>(pose.frame_ref.value)) {
      if (!bound->cell_frame_id.has_value())
        return Fail(Failure(codes::kSimulationCellFrameUnavailable));
      frame_id = *bound->cell_frame_id;
    } else if (const auto *target = std::get_if<params::ComponentFrameReference>(&pose.frame_ref.value)) {
      const std::string &component = target->frame.component_id;
      const std::string &frame_name = target->frame.frame_id;
      if (!SimulationIdentifierText(std::string_view(component)))
        return Fail(Unbound("frame.component_id", ProblemKind::invalid_identifier));
      if (!SimulationIdentifierText(std::string_view(frame_name)))
        return Fail(Unbound("frame.frame_id", ProblemKind::invalid_identifier));
      const auto found = bound->target_frames.find({component, frame_name});
      if (found == bound->target_frames.end())
        return Fail(Unbound("frame", ProblemKind::unknown_reference));
      frame_id = found->second;
    } else {
      const std::string &id = std::get<params::SceneResourceReference>(pose.frame_ref.value).scene_resource_id;
      if (!SimulationIdentifierText(std::string_view(id)))
        return Fail(Unbound("pose.frame_ref.scene_resource_id", ProblemKind::invalid_identifier));
      if (!bound->declared_scene_resources.contains(id))
        return Fail(Unbound("pose.frame_ref", ProblemKind::unknown_reference));
      const auto found = bound->scene_entities.find(id);
      if (found == bound->scene_entities.end())
        return Fail(Failure(codes::kOwnerRequestFailed, ErrorReason::simulator_entity_unmapped));
      frame_id = found->second;
    }
    link::SimulatorPoseIn simulator_pose;
    simulator_pose.frame_id = frame_id;
    simulator_pose.position_m = {pose.position_m.begin(), pose.position_m.size()};
    if (pose.orientation.xyzw.has_value())
      simulator_pose.orientation_xyzw = link::Seq<double>{pose.orientation.xyzw->begin(), pose.orientation.xyzw->size()};
    else if (pose.orientation.rpy_deg.has_value())
      simulator_pose.orientation_rpy_deg =
          link::Seq<double>{pose.orientation.rpy_deg->begin(), pose.orientation.rpy_deg->size()};
    else
      return Fail(Unbound("pose", ProblemKind::missing));
    const auto entity = bound->scene_entities.find(resource);
    if (entity == bound->scene_entities.end())
      return Fail(Failure(codes::kOwnerRequestFailed, ErrorReason::simulator_entity_unmapped));
    link::SimulationSetEntityPoseMembersIn members;
    members.entity = entity->second;
    members.pose = &simulator_pose;
    return Request(context, link::L1Request::simulator_simulation_set_entity_pose, &members);
  }

  /// After the Active TCP reset: the scene latch, or the reset's success.
  [[nodiscard]] LeafStep Latch(LeafContext &context) {
    if (services().simulation == nullptr || !services().simulation->scene_latch)
      return LeafStep::Succeeded();
    phase_ = Phase::kOwnerRead;
    link::SceneSceneRuntimeOwnerReadCommandIn members;
    OutgoingRequest request;
    request.frame = OutgoingRequest::L2{{}, {link::L2Request::scene_scene_runtime_owner_read, &members}};
    return SendAndWait(context, request);
  }

  /// The owner read's identity against the captured deployment, copied.
  [[nodiscard]] Verdict JudgeOwnerRead(const LinkFrame &frame) {
    const link::L2ResultFrame *result = frame.l2_result();
    const link::SceneSceneRuntimeOwnerReadResult *read =
        result != nullptr ? result->value_as_scene_scene_runtime_owner_read() : nullptr;
    if (read == nullptr)
      return Verdict::kDisagree;
    const link::SceneRuntimeIdentity &identity = *read->runtime_identity();
    const CapturedIdentity &run = binding().IntentIdentity();
    if (View(identity.retained_bundle_id()) != run.expected_retained_bundle_id ||
        View(identity.graph_revision()) != run.expected_graph_revision)
      return Verdict::kDisagree;
    identity_.deployment_generation = identity.deployment_generation();
    identity_.graph_revision.assign(View(identity.graph_revision()));
    identity_.program_generation = identity.program_generation();
    identity_.retained_bundle_id.assign(View(identity.retained_bundle_id()));
    identity_.runtime_generation = identity.runtime_generation();
    return Verdict::kOk;
  }

  /// The latch at the Manager, fenced by the identity read.
  [[nodiscard]] LeafStep LatchBetweenNodes(LeafContext &context) {
    phase_ = Phase::kLatch;
    link::SceneRuntimeIdentityIn identity;
    identity.deployment_generation = identity_.deployment_generation;
    identity.graph_revision = identity_.graph_revision;
    identity.program_generation = identity_.program_generation;
    identity.retained_bundle_id = identity_.retained_bundle_id;
    identity.runtime_generation = identity_.runtime_generation;
    link::SceneSceneRuntimeLatchBetweenNodesCommandIn members;
    members.expected_runtime_identity = &identity;
    OutgoingRequest request;
    request.frame = OutgoingRequest::L2{{}, {link::L2Request::scene_scene_runtime_latch_between_nodes, &members}};
    return SendAndWait(context, request);
  }

  /// The latch's answer: the same runtime, started from the captured
  /// deployment, its Scene lineage kept.
  [[nodiscard]] Verdict JudgeLatch(const LinkFrame &frame) const {
    const link::L2ResultFrame *result = frame.l2_result();
    const link::SceneSceneRuntimeLatchBetweenNodesResult *latch =
        result != nullptr ? result->value_as_scene_scene_runtime_latch_between_nodes() : nullptr;
    if (latch == nullptr)
      return Verdict::kOtherRuntime;
    const link::SceneRuntimeIdentity &identity = *latch->runtime_identity();
    if (identity.deployment_generation() != identity_.deployment_generation ||
        View(identity.graph_revision()) != identity_.graph_revision ||
        identity.program_generation() != identity_.program_generation ||
        View(identity.retained_bundle_id()) != identity_.retained_bundle_id ||
        identity.runtime_generation() != identity_.runtime_generation)
      return Verdict::kOtherRuntime;
    const CapturedIdentity &run = binding().IntentIdentity();
    const link::ProjectionRevision &initial = *latch->initial_projection_revision();
    const link::ProjectionRevision &projection = *latch->projection_revision();
    if (View(initial.retained_bundle_id()) != run.expected_retained_bundle_id ||
        View(initial.graph_revision()) != run.expected_graph_revision)
      return Verdict::kOtherDeployment;
    const link::SceneRevision &initial_scene = *initial.scene_revision();
    const link::SceneRevision &scene = *projection.scene_revision();
    if (View(projection.retained_bundle_id()) != View(initial.retained_bundle_id()) ||
        View(projection.graph_revision()) != View(initial.graph_revision()) ||
        View(scene.scene_id()) != View(initial_scene.scene_id()) || scene.revision_id() < initial_scene.revision_id())
      return Verdict::kOtherLineage;
    return Verdict::kOk;
  }

  [[nodiscard]] static LeafStep OnLatch(const Verdict verdict) {
    switch (verdict) {
      case Verdict::kOtherRuntime:
        return LatchFailed("runtime_identity", ProblemKind::mismatch);
      case Verdict::kOtherDeployment:
        return LatchFailed("deployment", ProblemKind::mismatch);
      case Verdict::kOtherLineage:
        return LatchFailed("scene_revision", ProblemKind::mismatch);
      case Verdict::kOk:
      case Verdict::kInterrupted:
      case Verdict::kFailed:
      case Verdict::kDisagree:
        break;
    }
    return LeafStep::Succeeded();
  }

  /// production_ports.py `latch_between_nodes`'s failure: the answer does not
  /// fit the captured deployment, `problem` at `path`.
  [[nodiscard]] static LeafStep LatchFailed(const std::string_view path, const ProblemKind problem) {
    const std::string at(path);
    link::ValidationProblemIn finding;
    finding.path = at;
    finding.problem = problem;
    link::ErrorDetailsApplyIn details;
    details.phase = link::ErrorDetailsApplyPhase::latch;
    details.problem = &finding;
    return Fail(TypedError::Encode(codes::kPoseSourceApplyFailed, ErrorReason::scene_runtime_latch_failed, details));
  }
  /// The Manager's typed refusal on the `phase`'s request, its error whole as
  /// the cause (C18).
  [[nodiscard]] static LeafStep LatchRefused(const bool identity_read, const link::LinkError &error) {
    link::ErrorDetailsApplyIn details;
    details.phase =
        identity_read ? link::ErrorDetailsApplyPhase::identity_read : link::ErrorDetailsApplyPhase::latch;
    return Fail(TypedError::Encode(codes::kPoseSourceApplyFailed, ErrorReason::latch_refused, details,
                                   {.cause = &error}));
  }
  Phase phase_{Phase::kRequest};
  RuntimeIdentity identity_;
  /// The result's judgement, not acted on yet.
  Verdict verdict_{Verdict::kOk};
};

/// OD-567: a single device exchange. Apply binds the operation and its
/// ordered fields, so only the attempt's input values remain to be resolved.
class DataExchangeAction final : public ActionBase {
 public:
  DataExchangeAction(NodeActionFactory::Shared &shared, const LeafCapture &capture,
                     NodeCarry &carry, LeafLatches &latches, E4Class)
      : ActionBase(shared, capture, carry, latches,
                   capture.data_exchange && capture.data_exchange->cancellable
                       ? E4Class::kOpensSomething : E4Class::kCompletesByItself) {}

 protected:
  LeafStep Begin(LeafContext &context) override {
    latches_.data_exchange_result.Clear();
    if (!capture_.data_exchange.has_value())
      return Fail(Unbound("target", ProblemKind::missing));
    const auto &bound = *capture_.data_exchange;
    const auto &parameters = Params<params::DataExchangeParameters>();
    const auto mark = shared_.arena.Here();
    const std::size_t count = bound.inputs.size();
    if ((parameters.inputs.has_value() ? parameters.inputs->entries.size() : 0U) != count)
      return Fail(Unbound("inputs", ProblemKind::cardinality));
    auto *rows = shared_.arena.Make<link::DataExchangeValueIn>(count);
    for (std::size_t i = 0U; i < count; ++i) {
      const auto &input = bound.inputs[i];
      rows[i].index = input.index;
      if (!EncodeInput(rows[i], input.type, parameters.inputs->entries[i].value)) {
        shared_.arena.Rewind(mark);
        return Fail(Unbound("inputs." + input.name, ProblemKind::wrong_type));
      }
    }
    const link::DataExchangeMembersIn members{bound.operation_index, {rows, count}};
    link::ElementIn element;
    element.component_id = bound.component_id;
    OutgoingRequest request;
    request.frame = OutgoingRequest::L1{element, {link::L1Request::data_exchange_exchange, &members}};
    LeafStep sent = SendAndWait(context, request);
    shared_.arena.Rewind(mark);
    if (sent.running() && services().waits != nullptr) {
      WaitObservation wait;
      wait.kind = WaitObservation::Kind::kDataExchange;
      wait.component_id = bound.component_id;
      wait.operation = bound.operation;
      services().waits->Observed(attempt_, std::move(wait));
    }
    return sent;
  }

  EndResult OnEnd(LeafContext &context) override {
    if (result_judged() && request().has_value())
      return EndResult::Ending(Wait::ForRequest(*request()));
    return ActionBase::OnEnd(context);
  }

  void LatchResult(LeafContext &, const LinkFrame &frame) override {
    const auto *envelope = frame.l1_result();
    const auto *result = envelope != nullptr ? envelope->value_as_data_exchange_exchange() : nullptr;
    if (result != nullptr)
      static_cast<void>(latches_.data_exchange_result.SetCopy(*result));
  }

  LeafStep OnResult(LeafContext &context) override {
    if (const auto *error = refused())
      return Fail(TypedError::Make(codes::kDataExchangeFailed, ErrorReason::data_exchange_not_performed,
                                   {.cause = error}));
    const auto *result = latches_.data_exchange_result.get();
    if (result == nullptr)
      return InvalidResult();
    switch (result->outcome()) {
      case link::DataExchangeOutcome::completed:
        return Complete(context, *result->outputs());
      case link::DataExchangeOutcome::not_performed:
        return Failed(ErrorReason::data_exchange_not_performed, result->error());
      case link::DataExchangeOutcome::effect_unknown:
        return Failed(ErrorReason::data_exchange_effect_unknown, result->error());
      case link::DataExchangeOutcome::cancelled:
        if (result->stop_requested())
          return LeafStep::Interrupted(Failure(codes::kNodeRequestInterrupted, ErrorReason::request_interrupted));
        return Failed(ErrorReason::data_exchange_cancelled, result->error());
      default:
        return InvalidResult();
    }
  }

 private:
  [[nodiscard]] static LeafStep Failed(const ErrorReason reason, const link::LinkError *cause) {
    return Fail(TypedError::Make(codes::kDataExchangeFailed, reason, {.cause = cause}));
  }

  [[nodiscard]] static LeafStep InvalidResult() {
    const auto cause = TypedError::Make(codes::kDataExchangeResultInvalid);
    return Failed(ErrorReason::data_exchange_effect_unknown, &cause.error());
  }

  [[nodiscard]] bool EncodeInput(link::DataExchangeValueIn &out, const link::ProgramValueType type,
                                 const params::ProgramValue &input) {
    const auto &value = input.value;
    switch (type) {
      case link::ProgramValueType::bool_:
        if (const auto *item = std::get_if<params::BoolValue>(&value)) {
          out.bool_value = item->value;
          return true;
        }
        break;
      case link::ProgramValueType::int64:
        if (const auto *item = std::get_if<params::Int64Value>(&value)) {
          out.int64_value = item->value;
          return true;
        }
        break;
      case link::ProgramValueType::float64:
        if (const auto *item = std::get_if<params::Float64Value>(&value)) {
          out.float64_value = item->value;
          return true;
        }
        if (const auto *item = std::get_if<params::Int64Value>(&value)) {
          out.float64_value = static_cast<double>(item->value);
          return true;
        }
        break;
      case link::ProgramValueType::string_:
        if (const auto *item = std::get_if<params::TextValue>(&value)) {
          auto *text = shared_.arena.Make<link::DataExchangeStringIn>(1U);
          text->value = item->value;
          out.string_value = text;
          return true;
        }
        break;
      case link::ProgramValueType::stored_pose:
        if (const auto *item = std::get_if<params::StoredPose>(&value)) {
          out.pose_value = PoseInput(*item);
          return out.pose_value != nullptr;
        }
        break;
      default:
        break;
    }
    return false;
  }

  [[nodiscard]] const link::StoredPoseIn *PoseInput(const params::StoredPose &pose) {
    auto *in = shared_.arena.Make<link::StoredPoseIn>(1U);
    if (std::holds_alternative<params::CellFrameReference>(pose.frame_ref.value)) {
      in->frame_ref = {link::PoseFrameRef::cell_frame, shared_.arena.Make<link::CellFrameReferenceIn>(1U)};
    } else if (const auto *target = std::get_if<params::ComponentFrameReference>(&pose.frame_ref.value)) {
      auto *frame = shared_.arena.Make<link::FrameReferenceIn>(1U);
      frame->component_id = target->frame.component_id;
      frame->frame_id = target->frame.frame_id;
      auto *reference = shared_.arena.Make<link::ComponentFrameReferenceIn>(1U);
      reference->frame = frame;
      in->frame_ref = {link::PoseFrameRef::target_frame, reference};
    } else {
      return nullptr;
    }
    in->position_m = {pose.position_m.begin(), pose.position_m.size()};
    auto *orientation = shared_.arena.Make<link::PoseOrientationIn>(1U);
    if (pose.orientation.xyzw.has_value())
      orientation->xyzw = link::Seq<double>{pose.orientation.xyzw->begin(), pose.orientation.xyzw->size()};
    if (pose.orientation.rpy_deg.has_value())
      orientation->rpy_deg = link::Seq<double>{pose.orientation.rpy_deg->begin(), pose.orientation.rpy_deg->size()};
    in->orientation = orientation;
    return in;
  }

  [[nodiscard]] static std::optional<CanonicalValue> DecodeOutput(const link::DataExchangeValue &row,
                                                                  const link::ProgramValueType type) {
    switch (type) {
      case link::ProgramValueType::bool_:
        if (const auto value = row.bool_value())
          return Bool(*value);
        break;
      case link::ProgramValueType::int64:
        if (const auto value = row.int64_value()) {
          constexpr std::int64_t kMaxExact = 9'007'199'254'740'991;
          if (*value >= -kMaxExact && *value <= kMaxExact)
            return IntegerValue(*value);
        }
        break;
      case link::ProgramValueType::float64:
        if (const auto value = row.float64_value(); value && std::isfinite(*value))
          return Num(*value);
        break;
      case link::ProgramValueType::string_:
        if (const auto *value = row.string_value())
          return Str(View(value->value()));
        break;
      case link::ProgramValueType::stored_pose:
        if (const auto *value = row.pose_value())
          return Obj(JsonObjectOf(value, "StoredPose"));
        break;
      default:
        break;
    }
    return std::nullopt;
  }

  LeafStep Complete(LeafContext &context,
                    const flatbuffers::Vector<flatbuffers::Offset<link::DataExchangeValue>> &outputs) {
    std::vector<KeyWrite> writes;
    const auto &bound = capture_.data_exchange->outputs;
    writes.reserve(bound.size());
    for (const auto &output : bound) {
      const auto row = std::find_if(outputs.begin(), outputs.end(), [&output](const auto *value) {
        return value->index() == output.index;
      });
      if (row == outputs.end()) {
        writes.push_back({output.key, std::nullopt});
      } else {
        auto value = DecodeOutput(**row, output.type);
        if (!value.has_value())
          return InvalidResult();
        writes.push_back({output.key, std::move(value)});
      }
    }
    return Finish(context, LeafStep::Succeeded(), std::move(writes));
  }
};

/// `assistant.*` (contract §3.1, §5.10; OD-416 D1): one request to the
/// stateless model receiver on L3, carrying what the model port bound per run
/// (model_requests.hpp). Today's model port behaviour runs at the receiver:
/// the parse retry, the confidence gate, the snapshot image, the audit
/// committed before the answer (OD-425 (4)) and the author's `timeout_s`,
/// counted there from the request as the port counted it (§5.10; the audit
/// records `timeout`, not `cancelled`). A failure is the receiver's typed
/// refusal, its details carrying the authored failure policy (R22). Ended
/// early: `cancel`, and the receiver answers `interrupted`.
class ModelAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    static const ModelRunContext kNoContract{};
    const ModelRunContext &run = services().model != nullptr ? *services().model : kNoContract;
    // The request's views are made in the run's arena (they point into the
    // attempt's parameters and reads and the run's context) and rewound
    // after the Send, which encodes at once.
    const auto mark = shared_.arena.Here();
    OutgoingRequest request;
    request.frame =
        OutgoingRequest::L3{link::L3ElementIn{}, run.Request(shared_.arena, inputs_.parameters, inputs_.blackboard)};
    LeafStep step = SendAndWait(context, request);
    shared_.arena.Rewind(mark);
    return step;
  }

  /// The answer judged in place; an interrupted one or one whose output is
  /// written is latched (its texts and its output are read at Act).
  void LatchResult(LeafContext &, const LinkFrame &frame) override {
    const Answer answer = AnswerOf(frame);
    verdict_ = answer.interrupted                         ? Verdict::kInterrupted
               : answer.output && OutputKey() != nullptr ? Verdict::kOutput
                                                          : Verdict::kSucceeded;
    if (verdict_ != Verdict::kSucceeded)
      latches_.result_failure.Latch(frame);
  }

  LeafStep OnResult(LeafContext &context) override {
    if (refused() != nullptr)
      return Fail(RefusalOf(latches_.request_refusal));
    const Verdict verdict = verdict_;
    verdict_ = Verdict::kSucceeded;
    if (verdict == Verdict::kSucceeded)
      return LeafStep::Succeeded();
    const Answer answer = AnswerOf(*latches_.result_failure.frame());
    if (verdict == Verdict::kInterrupted) {
      // The model provider's own text is the outside text (OD-516 (3.5));
      // the peer's `reason_code` is the code it named, else this node's own.
      const std::string_view outside =
          answer.external_text != nullptr ? View(answer.external_text->text()) : std::string_view();
      if (answer.reason_code.empty())
        return LeafStep::Interrupted(TypedError::Make(codes::kModelRequestCancelled,
                                                      ErrorReason::assistant_task_cancelled,
                                                      {.external_text = outside}));
      return LeafStep::Interrupted(TypedError::Make(answer.reason_code, std::nullopt, {.external_text = outside}));
    }
    // The output, a Program value (the result table's one JSON edge).
    const Object value = JsonObjectOf(answer.table, answer.table_name);
    const CanonicalValue *output = Find(value, "output");
    if (output == nullptr)
      return LeafStep::Succeeded();
    // The answer's `metadata` (digests, confidence, latency, snapshot
    // source): the runner kept it only in the in-memory value record's
    // `meta` (v2_owner.py `_write_output`, orchestration_values.py
    // `read_bundle`, read by tests only) and, for a persistent output key,
    // passed it to the register edit, which keeps none of these fields. Its
    // durable facts are in the audit record already committed on M5.
    // TODO(S2.2, S2.5): KeyWrite and the attempt record (batch v3) have no
    // member for it; see S2.6-REPORT §6.
    return Finish(context, LeafStep::Succeeded(), {KeyWrite{*OutputKey(), *output}});
  }

 private:
  enum class Verdict : std::uint8_t { kSucceeded, kInterrupted, kOutput };

  /// What the node reads of its kind's result table (the three share their
  /// members: output, outcome, reason_code, external_text).
  struct Answer {
    const void *table{nullptr};
    std::string_view table_name;
    bool interrupted{false};
    bool output{false};
    std::string_view reason_code;
    const link::ExternalText *external_text{nullptr};
  };
  template <class Result>
  [[nodiscard]] static Answer AnswerOf(const Result *result, const std::string_view table_name) noexcept {
    const auto outcome = result->outcome();
    return {result,
            table_name,
            outcome.has_value() && outcome.value() == link::ModelOutcome::interrupted,
            result->output() != nullptr,
            View(result->reason_code()),
            result->external_text()};
  }
  [[nodiscard]] static Answer AnswerOf(const LinkFrame &frame) noexcept {
    const link::L3ResultFrame *result = frame.l3_result();
    if (result == nullptr)
      return {};
    if (const auto *query = result->value_as_model_assistant_query_model())
      return AnswerOf(query, "ModelAssistantQueryModelResult");
    if (const auto *build = result->value_as_model_assistant_build_scene_selection())
      return AnswerOf(build, "ModelAssistantBuildSceneSelectionResult");
    return AnswerOf(result->value_as_model_assistant_validate_scene_selection(),
                    "ModelAssistantValidateSceneSelectionResult");
  }

  /// The authored `output_key`; null when absent.
  [[nodiscard]] const std::string *OutputKey() const noexcept {
    const std::optional<std::string> *key = nullptr;
    if (const auto *query = std::get_if<params::AssistantQueryModelParameters>(&inputs_.parameters))
      key = &query->output_key;
    else if (const auto *build = std::get_if<params::AssistantBuildSceneSelectionParameters>(&inputs_.parameters))
      key = &build->output_key;
    else if (const auto *validate =
                 std::get_if<params::AssistantValidateSceneSelectionParameters>(&inputs_.parameters))
      key = &validate->output_key;
    return key != nullptr && key->has_value() ? &**key : nullptr;
  }

  /// The answer's judgement, not acted on yet.
  Verdict verdict_{Verdict::kSucceeded};
};

/// Perception (OD-459, OD-465, OD-466): one request to the bound component.
/// The host owns the part list and the Observe commit boundary. The base
/// handles cancellation for Observe and waits for completion for Select and
/// Mark.
class PerceptionAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    const auto &parameters = inputs_.parameters;
    const auto *observe = std::get_if<params::PerceptionObservePartsParameters>(&parameters);
    const auto *select = std::get_if<params::PerceptionSelectNextPartParameters>(&parameters);
    const auto &target_ref = observe != nullptr  ? observe->target
                             : select != nullptr ? select->target
                                                 : Params<params::PerceptionMarkPartFailedParameters>().target;
    auto target = binding().Target(target_ref);
    if (auto *failure = std::get_if<NodeFailure>(&target))
      return Fail(std::move(*failure));
    const auto &component = std::get<TargetBinding>(target).component_id;

    if (observe != nullptr) {
      link::ObserveMembersIn members;
      if (observe->best_effort.value_or(false)) {
        const auto budget = observe->best_effort_budget_s;
        if (!budget.has_value())
          return Fail(Unbound("best_effort_budget_s", ProblemKind::missing));
        if (!(*budget > 0.0))
          return Fail(Unbound("best_effort_budget_s", ProblemKind::out_of_range));
        members.best_effort_budget_s = budget;
      }
      return Request(context, component, link::L1Request::perception_observe, &members);
    }
    if (select != nullptr) {
      const link::SelectPartMembersIn members;
      return Request(context, component, link::L1Request::perception_select_part, &members);
    }
    const CanonicalValue *part = Read("part_key");
    if (part == nullptr || !part->is_string() || part->as_string().empty())
      return Fail(Unbound("part_key", ProblemKind::invalid_identifier));
    link::MarkPartMembersIn members;
    members.part_key = part->as_string();
    return Request(context, component, link::L1Request::perception_mark_part, &members);
  }

  void LatchResult(LeafContext &, const LinkFrame &frame) override {
    valid_ = false;
    const auto *result = frame.l1_result();
    if (result == nullptr)
      return;
    switch (kind()) {
      case link::NodeParameters::perception_observe_parts:
        if (const auto *observe = result->value_as_perception_observe())
          valid_ = LatchObservation(*observe);
        break;
      case link::NodeParameters::perception_select_next_part:
        if (const auto *select = result->value_as_perception_select_part())
          valid_ = LatchPart(*select);
        break;
      case link::NodeParameters::perception_mark_part_failed:
        valid_ = result->value_as_perception_mark_part() != nullptr;
        break;
      default:
        break;
    }
  }

  LeafStep OnResult(LeafContext &context) override {
    if (refused() != nullptr && View(refused()->code()) == codes::kPerceptionCameraUnavailable)
      return LeafStep::NotStarted(RefusalOf(latches_.request_refusal));
    if (refused() != nullptr)
      return Fail(RefusalOf(latches_.request_refusal));
    if (!valid_)
      return Fail(Failure(codes::kOwnerResultInvalid, ErrorReason::perception_answer_malformed));

    if (const auto *observe = std::get_if<params::PerceptionObservePartsParameters>(&inputs_.parameters)) {
      if (outcome_ == link::ObserveOutcome::interrupted)
        return LeafStep::Interrupted(Failure(codes::kNodeRequestInterrupted, ErrorReason::request_interrupted));
      return Finish(
          context, LeafStep::Succeeded(),
          {KeyWrite{observe->outcome_key.value_or(std::string()), Str(link::EnumNameObserveOutcome(outcome_))}});
    }
    if (const auto *select = std::get_if<params::PerceptionSelectNextPartParameters>(&inputs_.parameters)) {
      std::vector<KeyWrite> writes{
          {select->part_key.value_or(std::string()), Str(std::string_view(part_key_.data(), part_key_size_))},
          {select->part_pose_key.value_or(std::string()), StoredPoseJson(part_pose_)}};
      if (select->part_class_key.has_value())
        writes.push_back({*select->part_class_key, Str(std::string_view(part_class_.data(), part_class_size_))});
      if (select->part_score_key.has_value())
        writes.push_back({*select->part_score_key, Num(part_score_)});
      return Finish(context, LeafStep::Succeeded(), std::move(writes));
    }
    return LeafStep::Succeeded();
  }

 private:
  LeafStep Request(LeafContext &context, const std::string_view component, const link::L1Request command,
                   const void *members) {
    link::ElementIn element;
    element.component_id = component;
    OutgoingRequest request;
    request.frame = OutgoingRequest::L1{element, {command, members}};
    return SendAndWait(context, request);
  }

  [[nodiscard]] bool LatchObservation(const link::ObserveResult &observe) {
    outcome_ = observe.outcome();
    const auto count = observe.parts_observed();
    const auto revision = observe.scene_revision_id();
    if (outcome_ == link::ObserveOutcome::interrupted)
      return !count.has_value() && !revision.has_value();
    if (outcome_ != link::ObserveOutcome::observed && outcome_ != link::ObserveOutcome::empty &&
        outcome_ != link::ObserveOutcome::nothing_recognised)
      return false;
    // The safe count range and outcome agreement of the approved contract.
    constexpr std::uint64_t kMaxSafeCount = 9'007'199'254'740'991;
    return count.has_value() && *count <= kMaxSafeCount && revision.has_value() && *revision > 0U &&
           *revision <= kMaxSafeCount && (outcome_ == link::ObserveOutcome::observed) == (*count > 0U);
  }

  /// Copy only the typed values needed at Act. Storage follows the schema's
  /// text and fixed pose capacities, so judging the frame needs no allocation.
  [[nodiscard]] bool LatchPart(const link::SelectPartResult &part) {
    const auto key = View(part.part_key());
    const auto name = View(part.part_class());
    const auto &pose = *part.part_pose();
    const auto *position = pose.position_m();
    const auto *xyzw = pose.orientation()->xyzw();
    if (key.empty() || key.size() > part_key_.size() || name.size() > part_class_.size() ||
        pose.frame_ref_type() != link::PoseFrameRef::cell_frame || position->size() != 3U || xyzw == nullptr ||
        xyzw->size() != 4U || pose.orientation()->rpy_deg() != nullptr || !std::isfinite(part.part_score()))
      return false;
    const auto finite = [](const double value) { return std::isfinite(value); };
    if (!std::all_of(position->begin(), position->end(), finite) || !std::all_of(xyzw->begin(), xyzw->end(), finite))
      return false;
    std::copy(key.begin(), key.end(), part_key_.begin());
    std::copy(name.begin(), name.end(), part_class_.begin());
    part_key_size_ = key.size();
    part_class_size_ = name.size();
    part_pose_.frame_ref.value = params::CellFrameReference{};
    part_pose_.position_m = {position->Get(0), position->Get(1), position->Get(2)};
    part_pose_.orientation.xyzw =
        params::InlineVector<double, 4>{xyzw->Get(0), xyzw->Get(1), xyzw->Get(2), xyzw->Get(3)};
    part_score_ = part.part_score();
    return true;
  }

  bool valid_{false};
  link::ObserveOutcome outcome_{link::ObserveOutcome::interrupted};
  std::array<char, static_cast<std::size_t>(link::TextCapacity::identity)> part_key_;
  std::array<char, static_cast<std::size_t>(link::TextCapacity::text)> part_class_;
  std::size_t part_key_size_{0U};
  std::size_t part_class_size_{0U};
  params::StoredPose part_pose_;
  double part_score_{0.0};
};

// ---------------------------------------------------------------------------
// The kind table.
// ---------------------------------------------------------------------------

struct KindRow {
  link::NodeParameters kind{link::NodeParameters::NONE};
  E4Class e4{E4Class::kEngineLocal};
  std::unique_ptr<LeafAction> (*make)(NodeActionFactory::Shared &, const LeafCapture &, NodeCarry &, LeafLatches &,
                                      E4Class){nullptr};
};

template <typename Action>
std::unique_ptr<LeafAction> Make(NodeActionFactory::Shared &shared, const LeafCapture &capture, NodeCarry &carry,
                                 LeafLatches &latches, const E4Class e4) {
  return std::make_unique<Action>(shared, capture, carry, latches, e4);
}

constexpr E4Class C = E4Class::kCompletesByItself;
constexpr E4Class O = E4Class::kOpensSomething;
constexpr E4Class L = E4Class::kEngineLocal;

// Contract §3.1, in the catalog order.
const std::array<KindRow, 52> kKinds{{
    {link::NodeParameters::timer, L, &Make<TimerAction>},
    {link::NodeParameters::motion_move_to_joint_target, O, &Make<MotionAction>},
    {link::NodeParameters::motion_move_to_pose, O, &Make<MotionAction>},
    {link::NodeParameters::motion_follow_cartesian_path, O, &Make<MotionAction>},
    {link::NodeParameters::motion_move_until_signal, O, &Make<MotionAction>},
    {link::NodeParameters::motion_probe_search, O, &Make<MotionAction>},
    {link::NodeParameters::motion_set_tcp, C, &Make<SetTcpAction>},
    {link::NodeParameters::scene_add_object, C, &Make<SceneAction>},
    {link::NodeParameters::scene_upsert_object, C, &Make<SceneAction>},
    {link::NodeParameters::scene_remove_object, C, &Make<SceneAction>},
    {link::NodeParameters::scene_update_object_pose, C, &Make<SceneAction>},
    {link::NodeParameters::scene_attach_carried_object, C, &Make<SceneAction>},
    {link::NodeParameters::scene_detach_carried_object, C, &Make<SceneAction>},
    {link::NodeParameters::scene_get_object_pose, C, &Make<SceneAction>},
    {link::NodeParameters::scene_check_object, C, &Make<SceneAction>},
    {link::NodeParameters::logic_check_condition, L, &Make<CheckConditionAction>},
    {link::NodeParameters::logic_set_value, C, &Make<SetValueAction>},
    {link::NodeParameters::logic_check_value, L, &Make<CheckValueAction>},
    {link::NodeParameters::logic_wait_for_value, O, &Make<WaitForValueAction>},
    {link::NodeParameters::io_set_output, C, &Make<SetOutputAction>},
    {link::NodeParameters::data_exchange, C, &Make<DataExchangeAction>},
    {link::NodeParameters::io_set_outputs, C, &Make<SetOutputsAction>},
    {link::NodeParameters::io_get_input, C, &Make<ReadInputAction>},
    {link::NodeParameters::io_check_input, C, &Make<ReadInputAction>},
    {link::NodeParameters::io_wait_for_input, O, &Make<WaitForInputAction>},
    {link::NodeParameters::io_clear_outside_change, C, &Make<KernelCallAction>},
    {link::NodeParameters::rules_set_active, C, &Make<KernelCallAction>},
    {link::NodeParameters::gripper_command_position, O, &Make<GripperCommandAction>},
    {link::NodeParameters::gripper_check_status, C, &Make<GripperStatusAction>},
    {link::NodeParameters::gripper_wait_for_status, L, &Make<GripperWaitAction>},
    {link::NodeParameters::model_get_frame_pose, C, &Make<FramePoseAction>},
    {link::NodeParameters::geometry_check_pose_distance, C, &Make<GeometryAction>},
    {link::NodeParameters::geometry_offset_pose, C, &Make<GeometryAction>},
    {link::NodeParameters::geometry_check_pose_bounds, C, &Make<GeometryAction>},
    {link::NodeParameters::kernel_stop_operation, C, &Make<ControlAction>},
    {link::NodeParameters::kernel_cell_stop, C, &Make<ControlAction>},
    {link::NodeParameters::kernel_reset_operation, C, &Make<ControlAction>},
    {link::NodeParameters::simulation_reset, O, &Make<SimulationAction>},
    {link::NodeParameters::simulation_set_state, O, &Make<SimulationAction>},
    {link::NodeParameters::simulation_step, O, &Make<SimulationAction>},
    {link::NodeParameters::simulation_set_entity_pose, O, &Make<SimulationAction>},
    {link::NodeParameters::assistant_query_model, O, &Make<ModelAction>},
    {link::NodeParameters::assistant_build_scene_selection, O, &Make<ModelAction>},
    {link::NodeParameters::assistant_validate_scene_selection, O, &Make<ModelAction>},
    {link::NodeParameters::planning_plan_pick_sequence, O, &Make<PlanningAction>},
    {link::NodeParameters::planning_plan_place_sequence, O, &Make<PlanningAction>},
    {link::NodeParameters::operator_request_choice, O, &Make<OperatorChoiceAction>},
    {link::NodeParameters::motion_stop_groups, C, &Make<ControlAction>},
    {link::NodeParameters::recovery_apply_offered_action, C, &Make<ControlAction>},
    {link::NodeParameters::perception_observe_parts, O, &Make<PerceptionAction>},
    {link::NodeParameters::perception_select_next_part, C, &Make<PerceptionAction>},
    {link::NodeParameters::perception_mark_part_failed, C, &Make<PerceptionAction>},
}};

/// kKinds by kind (F4: identity by index, the parameters' union tag); a
/// kind that is no leaf of the catalog has no row.
const std::array<const KindRow *, link::params::kKindCount + 1U> kRowOfKind = [] {
  std::array<const KindRow *, link::params::kKindCount + 1U> rows{};
  for (const auto &row : kKinds)
    rows[static_cast<std::size_t>(row.kind)] = &row;
  return rows;
}();

[[nodiscard]] const KindRow *RowOf(const link::NodeParameters kind) noexcept {
  const auto index = static_cast<std::size_t>(kind);
  return index < kRowOfKind.size() ? kRowOfKind[index] : nullptr;
}

[[nodiscard]] const KindRow *RowOf(const std::string_view node_id) noexcept {
  const auto kind = link::params::KindOf(node_id);
  return kind.has_value() ? RowOf(*kind) : nullptr;
}

}  // namespace

bool SimulationIdentifierText(const CanonicalValue *value) noexcept {
  return value != nullptr && value->is_string() && SimulationIdentifierText(std::string_view(value->as_string()));
}


// The motion operation's target and payload (production_ports.py
// `program_motion_participant`), shared by MotionAction and the correction
// preview (node_preview.cpp, RP-11).
namespace {

/// One motion kind's payload (OD-493: its typed parameters; a member the
/// kind does not have is absent, as the runner read it by name).
template <class P>
[[nodiscard]] std::variant<MotionPayloadParts, NodeFailure> MotionPayloadOf(const CapturedBinding &binding,
                                                                            const P &p, const AttemptInputs &inputs,
                                                                            const std::string &move_id) {
  const auto found_tcp = inputs.blackboard.find("active_tcp");
  const CanonicalValue *active_tcp = found_tcp == inputs.blackboard.end() ? nullptr : &found_tcp->second;
  auto target_found = binding.Target(p.target);
  if (auto *failure = std::get_if<NodeFailure>(&target_found))
    return std::move(*failure);
  const TargetBinding target = std::get<TargetBinding>(target_found);
  if (target.capabilities.count("execution.trajectory.execute") == 0U)
    return Unbound("target", ProblemKind::missing);
  if (auto refused = binding.RequireCapturedFrame(p.base_frame, "base_frame"))
    return std::move(*refused);
  auto tcp = TcpSelector(p.tcp_endpoint, active_tcp);
  if (auto *failure = std::get_if<NodeFailure>(&tcp))
    return std::move(*failure);
  // An absent `target_mode` (the interrupt moves) is absolute; a null one is
  // no mode (the runner read its text).
  link::MotionTargetMode mode = link::MotionTargetMode::absolute;
  if constexpr (requires { p.target_mode; }) {
    if (!p.target_mode.has_value())
      return Unbound("target_mode", ProblemKind::unsupported);
    mode = *p.target_mode;
  }
  const std::optional<params::MotionReferenceParameter> none;
  const auto reference = [&](const std::optional<params::MotionReferenceParameter> &value,
                             const std::string_view name) {
    return binding.MotionReference(value, p.base_frame, name);
  };
  auto target_reference = [&] {
    if constexpr (requires { p.target_reference; })
      return reference(p.target_reference, "target_reference");
    else
      return reference(none, "target_reference");
  }();
  if (auto *failure = std::get_if<NodeFailure>(&target_reference))
    return std::move(*failure);
  auto offset_reference = [&] {
    if constexpr (requires { p.offset_reference; })
      return reference(p.offset_reference, "offset_reference");
    else
      return reference(none, "offset_reference");
  }();
  if (auto *failure = std::get_if<NodeFailure>(&offset_reference))
    return std::move(*failure);
  auto motion = MotionSpec(p);
  if (auto *failure = std::get_if<NodeFailure>(&motion))
    return std::move(*failure);
  const std::span<const params::CollisionRuleParameter> authored_rules =
      p.collision_rules.has_value() ? std::span<const params::CollisionRuleParameter>(*p.collision_rules)
                                    : std::span<const params::CollisionRuleParameter>();
  auto rules = binding.CollisionRules(authored_rules);
  if (auto *failure = std::get_if<NodeFailure>(&rules))
    return std::move(*failure);
  // The numbers are the catalog's (schema-checked, defaults filled).
  intent::MotionPayload payload;
  payload.move_id = move_id;
  payload.base_frame = p.base_frame.has_value() ? FrameOf(*p.base_frame) : intent::FrameReference{};
  payload.tcp_endpoint = std::move(std::get<intent::TcpSelector>(tcp));
  payload.tolerances = {p.joint_position_tol_rad.value_or(0.0), p.translation_tol_m.value_or(0.0),
                        p.rotation_tol_rad.value_or(0.0)};
  payload.speed_profile = {p.velocity_scale.value_or(0.0), p.acceleration_scale.value_or(0.0),
                           p.max_tcp_linear_speed_mps};
  // R7: counted by the element from this Start, never from a prepare.
  payload.timeouts = {p.planning_timeout_s.value_or(0.0), p.execution_timeout_s.value_or(0.0)};
  payload.cache_mode = p.cache_mode.value_or(link::MotionCacheMode::default_);
  if constexpr (requires { p.planner; }) {
    payload.planner = Planner(p.planner);
  }
  payload.target_mode = mode;
  payload.target_reference = std::move(std::get<std::optional<intent::MotionReference>>(target_reference));
  payload.offset_reference = std::move(std::get<std::optional<intent::MotionReference>>(offset_reference));
  payload.motion = std::move(std::get<intent::MotionSpec>(motion));
  payload.collision_rules = std::move(std::get<std::vector<intent::CollisionRule>>(rules));
  // A map from joint name to its three limits (`per_joint_dynamics_limits`,
  // each optional: OD-470 (bm) 141 (B)).
  if constexpr (requires { p.per_joint_dynamics_limits; })
    if (p.per_joint_dynamics_limits.has_value())
      for (const auto &entry : p.per_joint_dynamics_limits->entries)
        payload.per_joint_dynamics_limits.push_back(
            {entry.name,
             // OD-470 (bm) 141 (B): an unset limit goes out as an explicit null.
             {entry.value.max_velocity_rad_s, entry.value.max_acceleration_rad_s2, entry.value.max_jerk_rad_s3}});
  // The goal frame: only when the goal is not stated in the base frame (the
  // joint target has none).
  if constexpr (!std::is_same_v<P, params::MotionMoveToJointTargetParameters>) {
    std::optional<std::optional<params::PoseFrameRef>> first;
    const auto same_frame = [&](const std::optional<params::PoseFrameRef> &frame) {
      std::optional<params::PoseFrameRef> normalized =
          binding.IsBaseFrame(frame, p.base_frame) ? std::nullopt : frame;
      if (first.has_value() && !(*first == normalized))
        return false;
      first = std::move(normalized);
      return true;
    };
    if constexpr (std::is_same_v<P, params::MotionFollowCartesianPathParameters>) {
      if (p.path.has_value())
        for (const auto &waypoint : *p.path)
          if (!same_frame(waypoint.frame_ref))
            return Unbound("path", ProblemKind::mismatch);
    } else if constexpr (std::is_same_v<P, params::MotionMoveToPoseParameters>) {
      if (p.goal.has_value())
        static_cast<void>(same_frame(p.goal->frame_ref));
    } else {
      if (p.goal.has_value())
        static_cast<void>(same_frame(std::optional<params::PoseFrameRef>(p.goal->frame_ref)));
    }
    if (first.has_value() && first->has_value()) {
      if (mode != link::MotionTargetMode::absolute)
        return Unbound("goal.frame_ref", ProblemKind::mismatch);
      auto resolved = binding.Frame(**first, "goal.frame_ref");
      if (auto *failure = std::get_if<NodeFailure>(&resolved))
        return std::move(*failure);
      payload.goal_frame_reference = std::move(std::get<intent::MotionReference>(resolved));
    }
  }
  std::map<std::string_view, std::string_view> runtime_references;
  const auto collect = [&](const std::optional<intent::MotionReference> &reference,
                           const std::string_view path) {
    if (reference) {
      if (const auto *object = std::get_if<intent::RuntimeObjectReference>(&*reference))
        runtime_references.try_emplace(object->runtime_object_id, path);
    }
  };
  collect(payload.target_reference, "target_reference.runtime_object_id");
  collect(payload.offset_reference, "offset_reference.runtime_object_id");
  collect(payload.goal_frame_reference, "goal.frame_ref.runtime_object_id");
  for (const auto &[key, path] : runtime_references) {
    const auto value = inputs.blackboard.find(key);
    if (value == inputs.blackboard.end() || !value->second.is_string() || value->second.as_string().empty())
      return Unbound(path, ProblemKind::missing);
    payload.runtime_object_bindings.push_back({std::string(key), value->second.as_string()});
  }
  std::optional<double> blend_zone_m;
  bool blend_recheck_goal = false;
  if constexpr (requires { p.blend_zone_m; })
    blend_zone_m = p.blend_zone_m;
  if constexpr (requires { p.blend_recheck_goal; })
    blend_recheck_goal = p.blend_recheck_goal.value_or(false);
  return MotionPayloadParts{target, std::move(payload), blend_zone_m, blend_recheck_goal};
}

}  // namespace

std::variant<MotionPayloadParts, NodeFailure> MotionPayload(const CapturedBinding &binding, const std::string &,
                                                            const AttemptInputs &inputs, const std::string &move_id) {
  // The kind is the parameters' arm (F4: by index); `node_id` names the
  // same kind.
  return std::visit(
      [&](const auto &p) -> std::variant<MotionPayloadParts, NodeFailure> {
        using P = std::decay_t<decltype(p)>;
        if constexpr (std::is_same_v<P, params::MotionMoveToJointTargetParameters> ||
                      std::is_same_v<P, params::MotionMoveToPoseParameters> ||
                      std::is_same_v<P, params::MotionFollowCartesianPathParameters> ||
                      std::is_same_v<P, params::MotionMoveUntilSignalParameters> ||
                      std::is_same_v<P, params::MotionProbeSearchParameters>) {
          return MotionPayloadOf(binding, p, inputs, move_id);
        } else {
          // No motion kind (its callers pass only these): the runner's
          // refusal of a node without a `target`.
          auto target = binding.Target(std::nullopt);
          if (auto *failure = std::get_if<NodeFailure>(&target))
            return std::move(*failure);
          return Unbound("target", ProblemKind::missing);
        }
      },
      inputs.parameters);
}

intent::OperationIntent OperationOf(const CapturedBinding &binding, const std::string &request_key,
                                    const RunId program_run_id, intent::OperationIntentParticipant participant) {
  const CapturedIdentity &identity = binding.IntentIdentity();
  intent::OperationIntent operation;
  operation.request_context = {request_key, "manyforge_behavior"};
  operation.program_revision = identity.program_revision;
  operation.program_binding_id = identity.program_binding_id;
  operation.program_run_id = program_run_id;
  operation.expected_graph_revision = identity.expected_graph_revision;
  operation.expected_retained_bundle_id = identity.expected_retained_bundle_id;
  operation.participants.push_back(std::move(participant));
  return operation;
}

intent::Pose IntentPose(const PoseParts &pose) {
  const auto &q = pose.orientation;  // x, y, z, w
  return intent::Pose{{q[3], q[0], q[1], q[2]}, {pose.position[0], pose.position[1], pose.position[2]}};
}

namespace {

/// The branches that can be in flight at once (RunImage::branch_capacity:
/// the root's and one per child of each Parallel), each leaf's by node
/// instance id. One leaf per branch is pending at a time (D4 b).
void AssignBranches(const NodeSpec &node, const std::size_t branch, std::size_t &branches,
                    std::map<std::string, std::size_t, std::less<>> &branch_of, std::size_t &nodes) {
  ++nodes;
  if (node.kind == NodeKind::kLeaf) {
    branch_of.emplace(node.node_instance_id, branch);
    return;
  }
  for (const NodeSpec &child : node.children)
    AssignBranches(child, node.kind == NodeKind::kParallel ? branches++ : branch, branches, branch_of, nodes);
}

}  // namespace

NodeActionFactory::NodeActionFactory(NodeActionServices services, RunnerKeyMinter &keys,
                                     std::map<std::string, LeafCapture, std::less<>> leaves, const NodeSpec &root)
    : shared_(std::make_unique<Shared>(keys)) {
  shared_->services = services;
  shared_->leaves = std::move(leaves);
  // The run's latch arena (DESIGN-042-typed-judge.md §5), reserved here, at
  // run open from the run's capacities (OD-505 (72) A, C16; OD-507); nothing
  // is reserved per attempt.
  std::size_t branches = 1U;
  std::size_t nodes = 0U;
  AssignBranches(root, 0U, branches, shared_->branch_of, nodes);
  shared_->latches.resize(branches);
  const std::size_t refusal = latch_bounds::RefusalFrameBytes();
  const std::size_t frame_result = latch_bounds::FrameResultBytes();
  for (LeafLatches &latches : shared_->latches) {
    latches.request_refusal.Reserve(refusal);
    latches.cancel_refusal.Reserve(refusal);
    latches.frame_result.Reserve(frame_result, latch_bounds::kErrorOffsets);
    latches.result_error.Reserve(latch_bounds::ResultErrorBytes(), latch_bounds::kErrorOffsets);
    latches.result_failure.Reserve(latch_bounds::kTerminalErrorBytes);
  }
  // OD-513 (14): a branch that reaches a motion or gripper kind has its
  // judged rows in the run owner's store, reserved whole at the schema's
  // maxima at the widest of its nodes' bounds (OD-511); one that reaches
  // motion.stop_groups, its selection's nodes.
  if (services.rows != nullptr)
    services.rows->ReserveJudged(branches);
  std::vector<std::optional<operation_rows::RowBound>> judged(branches);
  // Each captured leaf's branch, as NewAttempt picks it (branch 0 for a leaf
  // outside the tree).
  std::vector<std::pair<std::size_t, std::size_t>> exchange_bounds(branches);
  for (const auto &[id, capture] : shared_->leaves) {
    const KindRow *row = RowOf(capture.inputs.kind);
    const auto branch = shared_->branch_of.find(id);
    LeafLatches &latches = shared_->latches[branch != shared_->branch_of.end() ? branch->second : 0U];
    if (row != nullptr && row->kind == link::NodeParameters::motion_stop_groups)
      latches.selected_nodes.reserve(nodes);
    if (capture.data_exchange.has_value()) {
      const std::size_t slot = branch != shared_->branch_of.end() ? branch->second : 0U;
      link::catalog::RuntimeCapacities limits{};
      limits.program_value_list_items = capture.data_exchange->max_fields;
      limits.data_exchange_text_bytes = capture.data_exchange->max_text_bytes;
      auto &[bytes, offsets] = exchange_bounds[slot];
      bytes = std::max(bytes, link::catalog::DataExchangeResultMaxWireBytes(limits) +
                                 link::Encoder::kFinishOverhead);
      offsets = std::max(offsets, limits.program_value_list_items + latch_bounds::kErrorOffsets);
    }
    if (row == nullptr || (row->make != &Make<MotionAction> && row->make != &Make<GripperCommandAction>) ||
        services.rows == nullptr)
      continue;
    auto &widest = judged[branch != shared_->branch_of.end() ? branch->second : 0U];
    const operation_rows::RowBound own = services.rows->RowBoundOf(id);
    widest = widest.has_value() ? operation_rows::Widest(*widest, own) : own;
  }
  for (std::size_t slot = 0U; slot < branches; ++slot) {
    if (const auto &[bytes, offsets] = exchange_bounds[slot]; bytes != 0U)
      shared_->latches[slot].data_exchange_result.Reserve(bytes, offsets);
    if (judged[slot].has_value()) {
      shared_->latches[slot].judged = &services.rows->JudgedRowsOf(slot);
      shared_->latches[slot].judged->Reserve(services.capacities, *judged[slot]);
    }
  }
}

NodeActionFactory::~NodeActionFactory() = default;

std::variant<std::unique_ptr<LeafAction>, NodeFailure> NodeActionFactory::NewAttempt(const NodeSpec &leaf,
                                                                                     const NodeAttempt &) {
  const auto capture = shared_->leaves.find(leaf.node_instance_id);
  const KindRow *row = capture != shared_->leaves.end() ? RowOf(capture->second.inputs.kind) : nullptr;
  if (row == nullptr || capture->second.inputs.node_id() != leaf.node_id) {
    link::HistNullableStringIdentityIn instance;
    instance.value = leaf.node_instance_id;
    const std::string path = leaf.node_instance_id + ".kind";
    link::ValidationProblemIn finding;
    finding.path = path;
    finding.problem = ProblemKind::unsupported;
    link::ErrorDetailsProgramNodeIn details;
    details.node_instance_id = &instance;
    details.problem = &finding;
    return TypedError::Encode(codes::kProgramCaptureResolutionFailed, ErrorReason::node_kind_unsupported, details);
  }
  NodeCarry &carry = shared_->carry[leaf.node_instance_id];
  const auto branch = shared_->branch_of.find(leaf.node_instance_id);
  LeafLatches &latches = shared_->latches[branch != shared_->branch_of.end() ? branch->second : 0U];
  // OD-513 (14): this attempt's request rows (D4 b: the branch's pending leaf).
  latches.request = shared_->services.rows != nullptr ? shared_->services.rows->RequestRowsOf(leaf.node_instance_id) : nullptr;
  return row->make(*shared_, capture->second, carry, latches, row->e4);
}

NodeCarry *NodeActionFactory::CarryOf(const std::string_view node_instance_id) {
  if (shared_->leaves.find(node_instance_id) == shared_->leaves.end()) return nullptr;
  const auto found = shared_->carry.find(node_instance_id);
  if (found != shared_->carry.end()) return &found->second;
  return &shared_->carry.emplace(std::string(node_instance_id), NodeCarry{}).first->second;
}

namespace {

/// The input views a node's arm effect or confirm item points into
/// (NodeCarry::views), with the inputs they were resolved from.
struct RequestViews {
  AttemptInputs inputs;
  OutputWriteViews output;
  link::SignalReferenceIn signal;
  link::IoWatchConditionIn io_condition;
  link::ConfirmIoSourceIn io_source;
  ComparisonInputs comparison;
  ConditionViews condition;
  link::ConfirmKeySourceIn key_source;
  KernelCallViews kernel;
  std::optional<TargetBinding> target;
  PneumaticViews pneumatic;
  ServoViews servo;
  link_input::Arena arena{kGapArenaBytes};
  /// O9: a published key write prepared at the arm, committed when the tree
  /// passes the node (TakeGapWrite), and its frame for the publisher's
  /// answer (GapAnswerOf).
  std::optional<PreparedWrite> write;
  std::optional<PublicationFrame> published;
  PublicationRequest publication;
};

[[nodiscard]] RequestViews &ViewsOf(NodeCarry &carry) {
  if (carry.views == nullptr)
    carry.views = std::make_shared<RequestViews>();
  return *static_cast<RequestViews *>(carry.views.get());
}

/// A node of a gap the arm cannot carry (model §2.5), or a value that is
/// not taken ahead: its timing's action is not available for its kind.
[[nodiscard]] NodeFailure NotPassable(const std::string_view node) {
  return Unbound("node[" + std::string(node) + "].timing", ProblemKind::unsupported);
}

std::optional<PreparedWrite> TakeGapWrite(NodeCarry &carry) {
  if (carry.views == nullptr)
    return std::nullopt;
  RequestViews &views = ViewsOf(carry);
  std::optional<PreparedWrite> write = std::move(views.write);
  views.write.reset();
  return write;
}

/// The kinds whose value can be taken ahead (catalog `decide_ahead`; spec
/// 410 §4.11): decisions (their result held) and reads (their answer held,
/// their key written when the tree passes them).
[[nodiscard]] bool AheadDecision(const link::NodeParameters kind) noexcept {
  using K = link::NodeParameters;
  return kind == K::logic_check_condition || kind == K::logic_check_value || kind == K::io_check_input ||
         kind == K::gripper_check_status || kind == K::scene_check_object ||
         kind == K::geometry_check_pose_distance || kind == K::geometry_check_pose_bounds;
}
[[nodiscard]] bool AheadRead(const link::NodeParameters kind) noexcept {
  using K = link::NodeParameters;
  return kind == K::io_get_input || kind == K::scene_get_object_pose || kind == K::model_get_frame_pose;
}

/// The run owner's context for a node's reserved attempt as an early
/// evaluation sees it (TakeAhead, AheadAnswerOf): it keeps the request the
/// node's Begin sent; with `send` false it sends nothing (an answer taken
/// ahead is judged, never read again).
class AheadContext final : public LeafContext {
 public:
  AheadContext(LeafContext &run, const bool send) : run_(run), send_(send) {}
  const NodeAttempt &attempt() const override { return run_.attempt(); }
  const NodeSpec &spec() const override { return run_.spec(); }
  Nanoseconds ProgramNow() const override { return run_.ProgramNow(); }
  std::variant<RequestRef, NodeFailure> Send(const OutgoingRequest &request) override {
    tried_ = true;
    if (!send_)
      return NotPassable(run_.attempt().node_instance_id);
    auto sent = run_.Send(request);
    if (const auto *ref = std::get_if<RequestRef>(&sent))
      sent_ = *ref;
    return sent;
  }
  const KeptFact *LatestFact(const FactKey &key) const override { return run_.LatestFact(key); }
  void ReleaseRequest(const RequestRef request) override { run_.ReleaseRequest(request); }
  [[nodiscard]] const std::optional<RequestRef> &sent() const { return sent_; }
  /// The node's Begin tried to send its read (sent or refused).
  [[nodiscard]] bool tried() const { return tried_; }

 private:
  LeafContext &run_;
  bool send_{true};
  bool tried_{false};
  std::optional<RequestRef> sent_;
};

/// The node's leaf entered once outside the tree, with latches of its own
/// (the branch's pending leaf keeps the branch's): its early read sent, or
/// its answer taken ahead judged (AheadAction::SendOrReplay).
[[nodiscard]] LeafStep EnterAhead(NodeActionFactory::Shared &shared, const LeafCapture &capture, NodeCarry &carry,
                                  AheadContext &context) {
  const KindRow *row = RowOf(capture.inputs.kind);
  LeafLatches latches;
  const std::unique_ptr<LeafAction> action = row->make(shared, capture, carry, latches, row->e4);
  return action->Enter(context);
}

/// The key a `logic.check_condition`'s condition is read from (its value
/// source), or nullopt for a literal condition or another source.
[[nodiscard]] std::optional<std::string> ConditionKey(const AttemptInputRequest &request) {
  for (const SourcedParameter &source : request.value_sources)
    if (source.path == "condition")
      return source.kind == SourceKind::kBlackboardKey ? std::optional<std::string>(source.reference) : std::nullopt;
  return std::nullopt;
}

/// OD-651: a `confirm_at_blend` node's confirm item source, read by the
/// host once when B is sent (contract §3.4; only conditions the host's rule
/// evaluator handles, O7): an input's level (`io`), or a key's comparison
/// (`key`; model §2.5: the keys a confirmed decision reads are published to
/// the host, CapturedProgram::confirm_keys; `interrupt_state.<rule>` a
/// rule's state). Views into `views`, resolved from `overlay` as the arm's
/// effects are. Nullopt: nothing the host can read (a literal condition, a
/// gripper status, a pose check).
[[nodiscard]] std::optional<link::UnionIn<link::ArmConfirmSource>> ConfirmSourceOf(
    const NodeActionServices &services, const AttemptInputRequest &request, RequestViews &views,
    const KeyValues *overlay) {
  using K = link::NodeParameters;
  auto resolved = ResolveAttemptInputs(*services.store, *services.rules, request, overlay);
  if (std::holds_alternative<NodeFailure>(resolved))
    return std::nullopt;
  views.inputs = std::move(std::get<AttemptInputs>(resolved));
  const params::Parameters &parameters = views.inputs.parameters;
  switch (request.kind) {
    case K::io_check_input:
    case K::io_get_input:
    case K::io_wait_for_input: {
      const std::optional<params::SignalReference> *signal = nullptr;
      std::optional<bool> expected;
      if (const auto *check = std::get_if<params::IoCheckInputParameters>(&parameters)) {
        signal = &check->signal;
        expected = check->expected_value;
      } else if (const auto *get = std::get_if<params::IoGetInputParameters>(&parameters)) {
        signal = &get->signal;
        expected = true;  // the read's value is whether the input is set
      } else {
        const auto &wait = std::get<params::IoWaitForInputParameters>(parameters);
        signal = &wait.signal;
        expected = wait.expected_value;
      }
      if (!signal->has_value() || !expected.has_value() || services.binding->RequireSignal(*signal, false))
        return std::nullopt;
      views.signal = link::SignalReferenceIn{};
      views.signal.component_id = (*signal)->component_id;
      views.signal.signal_name = (*signal)->signal_name;
      views.io_condition = link::IoWatchConditionIn{};
      views.io_condition.kind = link::IoWatchConditionKind::level;
      views.io_condition.expected_value = *expected;
      views.io_source = link::ConfirmIoSourceIn{};
      views.io_source.signal = &views.signal;
      views.io_source.condition = &views.io_condition;
      return link::UnionIn<link::ArmConfirmSource>{link::ArmConfirmSource::io, &views.io_source};
    }
    case K::logic_check_value:
      views.comparison = ComparisonOf(std::get<params::LogicCheckValueParameters>(parameters), *services.store);
      break;
    case K::logic_wait_for_value:
      views.comparison = ComparisonOf(std::get<params::LogicWaitForValueParameters>(parameters), *services.store);
      break;
    case K::logic_check_condition: {
      auto key = ConditionKey(request);
      if (!key.has_value())
        return std::nullopt;
      views.comparison = ComparisonInputs{std::move(*key), "bool", link::ComparisonOperator::eq, CanonicalValue(true),
                                          std::nullopt};
      break;
    }
    default:
      return std::nullopt;
  }
  // The host compares as the node does (Compare's checks on the operand).
  if (views.comparison.key.empty() ||
      std::holds_alternative<ComparisonProblem>(Compare(views.comparison.type, views.comparison.value,
                                                        views.comparison.op, views.comparison.value,
                                                        views.comparison.tolerance, true)))
    return std::nullopt;
  views.key_source = link::ConfirmKeySourceIn{};
  views.key_source.key = views.comparison.key;
  views.key_source.condition = &ConditionIn(views.comparison, views.condition);
  return link::UnionIn<link::ArmConfirmSource>{link::ArmConfirmSource::key, &views.key_source};
}

}  // namespace

std::variant<NodeActionFactory::GapMemberRequest, NodeFailure> NodeActionFactory::GapMemberOf(
    const NodeAttempt &attempt, const std::optional<std::variant<bool, CanonicalValue>> &prepared,
    const KeyValues *overlay) {
  using K = link::NodeParameters;
  const auto found = shared_->leaves.find(attempt.node_instance_id);
  if (found == shared_->leaves.end())
    return NotPassable(attempt.node_instance_id);
  const AttemptInputRequest &request = found->second.inputs;
  NodeCarry &carry = *CarryOf(attempt.node_instance_id);
  const auto &services = shared_->services;
  GapMemberRequest out;
  out.member.attempt = attempt;
  // Model §2.5: "a value taken by decide ahead needs nothing at the commit".
  if (carry.ahead.has_value()) {
    // OD-626: a decision taken ahead that fails (or a read held as failed,
    // OD-627) is passed with its result at the commit as one that succeeds:
    // the look-ahead's route already leads from it to B (LookAheadRoute).
    if (!carry.ahead->step.has_value() && carry.ahead->answer.empty())
      return NotPassable(attempt.node_instance_id);  // its read not answered yet
    out.member.kind = GapMemberKind::kDecidedAhead;
    return out;
  }
  // An effect's values are fixed at the arm, from the values now (contract
  // §3.4); its views live in the node's carry until its next request.
  const auto resolve = [&]() -> std::variant<RequestViews *, NodeFailure> {
    auto resolved = ResolveAttemptInputs(*services.store, *services.rules, request, overlay);
    if (auto *failure = std::get_if<NodeFailure>(&resolved))
      return std::move(*failure);
    RequestViews &views = ViewsOf(carry);
    views.inputs = std::move(std::get<AttemptInputs>(resolved));
    return &views;
  };
  const auto effect = [&](std::variant<OutgoingRequest, NodeFailure> built) -> std::variant<GapMemberRequest, NodeFailure> {
    if (auto *failure = std::get_if<NodeFailure>(&built))
      return std::move(*failure);
    out.member.kind = GapMemberKind::kEffect;
    out.effect = std::move(std::get<OutgoingRequest>(built));
    return std::move(out);
  };
  switch (request.kind) {
    case K::io_set_output:
    case K::io_set_outputs: {
      auto resolved = resolve();
      if (auto *failure = std::get_if<NodeFailure>(&resolved))
        return std::move(*failure);
      RequestViews &views = *std::get<RequestViews *>(resolved);
      return effect(request.kind == K::io_set_output
          ? OutputWrite(*services.binding, std::get<params::IoSetOutputParameters>(views.inputs.parameters), views.output)
          : OutputsWrite(*services.binding, std::get<params::IoSetOutputsParameters>(views.inputs.parameters), views.output));
    }
    case K::rules_set_active:
    case K::io_clear_outside_change: {
      auto resolved = resolve();
      if (auto *failure = std::get_if<NodeFailure>(&resolved))
        return std::move(*failure);
      RequestViews &views = *std::get<RequestViews *>(resolved);
      return effect(KernelCall(*services.binding, views.inputs.parameters, views.kernel));
    }
    case K::gripper_command_position: {
      auto resolved = resolve();
      if (auto *failure = std::get_if<NodeFailure>(&resolved))
        return std::move(*failure);
      RequestViews &views = *std::get<RequestViews *>(resolved);
      const auto &parameters = std::get<params::GripperCommandPositionParameters>(views.inputs.parameters);
      auto target = services.binding->Target(parameters.target);
      if (auto *failure = std::get_if<NodeFailure>(&target))
        return std::move(*failure);
      const TargetBinding &bound = views.target.emplace(std::move(std::get<TargetBinding>(target)));
      auto descriptor = services.binding->Gripper(bound, true);
      if (auto *failure = std::get_if<NodeFailure>(&descriptor))
        return std::move(*failure);
      const GripperBinding &gripper = std::get<GripperBinding>(descriptor);
      const std::string request_key =
          ProgramKey(attempt.program_run_id, attempt.node_attempt_id, static_cast<std::uint16_t>(KeyPhase::kProgramNode))
              .value_or(std::string());
      // Contract §3.4 `ArmEffectBody`: a servo gripper's `submit` with
      // capability command `gripper_position` (the only `target_submit` an
      // arm carries; its grasp confirmation stays in it, O16).
      if (!gripper.pneumatic) {
        auto position = GripperPosition(gripper, parameters.position);
        if (auto *failure = std::get_if<NodeFailure>(&position))
          return std::move(*failure);
        views.arena.Reset();
        return effect(ServoCommand(*services.binding, attempt, request_key, bound, gripper, parameters,
                                   std::get<intent::CoordinatePosition>(position), views.arena, views.servo));
      }
      // A pneumatic `gripper_command`; a dwell owed from a Stop (O17) runs
      // at the node's entry.
      if (carry.dwell_elapsed.has_value())
        return NotPassable(attempt.node_instance_id);
      auto close = PneumaticCloses(gripper, parameters);
      if (auto *failure = std::get_if<NodeFailure>(&close))
        return std::move(*failure);
      const double authored = parameters.command_duration_s.value_or(gripper.default_dwell_s);
      if (authored < 0.0)
        return Unbound("command_duration_s", ProblemKind::out_of_range);
      views.arena.Reset();
      return effect(PneumaticCommand(
          *services.binding, attempt, request_key, bound, gripper, parameters, std::get<bool>(close), Seconds(authored), views.arena, views.pneumatic));
    }
    case K::logic_set_value: {
      const auto &key = std::get<params::LogicSetValueParameters>(request.parameters).key;
      if (!key.has_value() || !services.store->Published(*key)) {
        out.member.kind = GapMemberKind::kEngineLocal;
        return out;
      }
      // O9: a key a host reads is published with its write, the arm's
      // `values_publish_program_bbkeys` effect; the write is prepared now
      // (value fixed) and committed when the tree passes the node.
      auto resolved = resolve();
      if (auto *failure = std::get_if<NodeFailure>(&resolved))
        return std::move(*failure);
      RequestViews &views = *std::get<RequestViews *>(resolved);
      if (views.write.has_value())
        services.store->Abandon(*views.write);  // an earlier arm's, never committed
      views.write.reset();
      views.published.reset();
      const auto &p = std::get<params::LogicSetValueParameters>(views.inputs.parameters);
      WriteOrigin origin;
      origin.value_source = "program_node";
      origin.program_run_id = attempt.program_run_id;
      origin.node_instance_id = attempt.node_instance_id;
      origin.node_attempt_id = attempt.node_attempt_id;
      origin.node_id = std::string(request.node_id());
      auto prepared_write = services.store->PrepareResultWrite(
          {KeyWrite{*key, p.value.has_value() ? ProgramValueJson(*p.value) : CanonicalValue()}}, std::move(origin));
      if (auto *failure = std::get_if<NodeFailure>(&prepared_write))
        return std::move(*failure);
      PreparedWrite &write = std::get<PreparedWrite>(prepared_write);
      if (!write.frame.has_value()) {
        // No publication needed now (the source does not exist yet): the
        // write runs on A's commit result.
        services.store->Abandon(write);
        out.member.kind = GapMemberKind::kEngineLocal;
        return out;
      }
      views.published = *write.frame;
      views.publication.Reserve(write.frame->rows.size());
      out.member.kind = GapMemberKind::kEffect;
      out.effect = views.publication.Build(*write.frame);
      views.write = std::move(write);
      return out;
    }
    case K::geometry_offset_pose: {
      // A published output key would need its pose computed at the arm
      // (not built): the node runs at its entry.
      const auto &key = std::get<params::GeometryOffsetPoseParameters>(request.parameters).output_key;
      if (key.has_value() && services.store->Published(*key))
        return NotPassable(attempt.node_instance_id);
      out.member.kind = GapMemberKind::kEngineLocal;
      return out;
    }
    case K::logic_check_condition:
      if (request.value_sources.empty()) {
        out.member.kind = GapMemberKind::kEngineLocal;  // a literal cannot change
        return out;
      }
      [[fallthrough]];
    case K::logic_check_value:
    case K::io_check_input:
    case K::logic_wait_for_value:
    case K::io_wait_for_input: {
      auto source = ConfirmSourceOf(services, request, ViewsOf(carry), overlay);
      if (!source.has_value())
        return NotPassable(attempt.node_instance_id);
      out.member.kind = GapMemberKind::kConfirmed;
      out.source = *source;
      // OD-626: a decision expects the result B's route was prepared with
      // (`prepared`; false: the route its failure gives); a wait passes only
      // if met when B is sent.
      const bool *result = prepared.has_value() ? std::get_if<bool>(&*prepared) : nullptr;
      const bool wait = request.kind == K::logic_wait_for_value || request.kind == K::io_wait_for_input;
      out.member.confirm = ConfirmExpectation{wait || result == nullptr || *result};
      return out;
    }
    case K::io_get_input: {
      // D39, OD-651: a read feeding B confirms the value B was prepared
      // with, read once at its preparation (an input's level; a boolean has
      // no tolerance to apply).
      if (!prepared.has_value())
        return NotPassable(attempt.node_instance_id);
      auto source = ConfirmSourceOf(services, request, ViewsOf(carry), overlay);
      if (!source.has_value())
        return NotPassable(attempt.node_instance_id);
      out.member.kind = GapMemberKind::kConfirmed;
      out.source = *source;
      if (const bool *result = std::get_if<bool>(&*prepared))
        out.member.confirm = ConfirmExpectation{*result};
      else
        out.member.confirm = ConfirmExpectation{ConfirmExpectation::Read{std::get<CanonicalValue>(*prepared)}};
      return out;
    }
    default:
      return NotPassable(attempt.node_instance_id);
  }
}

std::optional<bool> NodeActionFactory::DecideNow(LeafContext &context) {
  using K = link::NodeParameters;
  const std::string &node = context.attempt().node_instance_id;
  const auto found = shared_->leaves.find(node);
  // L2: only the decisions on values held here; a kind that needs a read is
  // not entered at all (its Begin would have effects, e.g. a Mock start).
  const K kind = found != shared_->leaves.end() ? found->second.inputs.kind : K::NONE;
  if (kind != K::logic_check_value && kind != K::logic_check_condition && kind != K::geometry_check_pose_distance &&
      kind != K::geometry_check_pose_bounds)
    return std::nullopt;
  NodeCarry &carry = *CarryOf(node);
  // Nothing held is taken or changed: the node's Begin reads the carry.
  std::optional<AheadValue> ahead = std::move(carry.ahead);
  std::optional<CommitPass> pass = std::move(carry.commit_pass);
  carry.ahead.reset();
  carry.commit_pass.reset();
  AheadContext probe(context, false);
  const LeafStep step = EnterAhead(*shared_, found->second, carry, probe);
  carry.ahead = std::move(ahead);
  carry.commit_pass = std::move(pass);
  if (step.running() || probe.tried())
    return std::nullopt;  // needs a read: not known without one
  return step.succeeded();
}

std::variant<ValueWrites, NodeFailure> NodeActionFactory::GapWriteOf(const NodeAttempt &attempt,
                                                                     const KeyValues *overlay) {
  const auto found = shared_->leaves.find(attempt.node_instance_id);
  if (found == shared_->leaves.end())
    return NotPassable(attempt.node_instance_id);
  // A value taken ahead: the values its answer gives (judged on arrival);
  // L4: none for a read held as failed (OD-627: it writes nothing).
  if (const NodeCarry *carry = CarryOf(attempt.node_instance_id);
      carry != nullptr && carry->ahead.has_value() && (!carry->ahead->answer.empty() || carry->ahead->step.has_value()))
    return carry->ahead->writes;
  if (found->second.inputs.kind != link::NodeParameters::logic_set_value)
    return NotPassable(attempt.node_instance_id);
  const auto &services = shared_->services;
  // As the leaf resolves it on A's commit result (its inputs cannot change
  // before then, look_ahead.cpp GapNotThereYet).
  auto resolved = ResolveAttemptInputs(*services.store, *services.rules, found->second.inputs, overlay);
  if (auto *failure = std::get_if<NodeFailure>(&resolved))
    return std::move(*failure);
  const auto &p = std::get<params::LogicSetValueParameters>(std::get<AttemptInputs>(resolved).parameters);
  if (!p.key.has_value())
    return NotPassable(attempt.node_instance_id);
  return ValueWrites{{*p.key, p.value.has_value() ? ProgramValueJson(*p.value) : CanonicalValue()}};
}

std::optional<bool> NodeActionFactory::DecideWith(const std::string_view node, const KeyValues &overlay) {
  using K = link::NodeParameters;
  const auto found = shared_->leaves.find(node);
  if (found == shared_->leaves.end())
    return std::nullopt;
  const AttemptInputRequest &request = found->second.inputs;
  if (request.kind != K::logic_check_value && request.kind != K::logic_check_condition)
    return std::nullopt;
  const auto &services = shared_->services;
  // As the leaf evaluates it at its entry, on `overlay` in place of the
  // store's values (a failure to resolve or compare fails the node).
  auto resolved = ResolveAttemptInputs(*services.store, *services.rules, request, &overlay);
  const auto *inputs = std::get_if<AttemptInputs>(&resolved);
  if (inputs == nullptr)
    return false;
  if (request.kind == K::logic_check_condition)
    return std::get<params::LogicCheckConditionParameters>(inputs->parameters).condition.value_or(false);
  const auto key = inputs->blackboard.find("key");
  const auto verdict = CheckValueVerdict(request.node_id(), std::get<params::LogicCheckValueParameters>(inputs->parameters),
                                         *services.store, key != inputs->blackboard.end() ? &key->second : nullptr);
  const bool *matched = std::get_if<bool>(&verdict);
  return matched != nullptr && *matched;
}

std::optional<NodeFailure> NodeActionFactory::GapAnswerOf(const NodeAttempt &attempt, const LinkFrame &answer) {
  using K = link::NodeParameters;
  const auto found = shared_->leaves.find(attempt.node_instance_id);
  const K kind = found != shared_->leaves.end() ? found->second.inputs.kind : K::NONE;
  if (kind == K::logic_set_value) {
    // The publication's answer is the publisher's (ActionBase::OnFrameResult):
    // a refused or superseded frame still committed (S2.2 §6, point 5).
    NodeCarry &carry = *CarryOf(attempt.node_instance_id);
    RequestViews &views = ViewsOf(carry);
    const auto &services = shared_->services;
    ValuePublisher *publisher = services.store->publisher();
    if (views.published.has_value() && publisher != nullptr && answer.l1_result() != nullptr) {
      std::vector<PublicationFrame> to_send;
      static_cast<void>(publisher->OnResult(*views.published, *answer.l1_result(), to_send));
      for (auto &frame : to_send)
        if (services.frames != nullptr)
          services.frames->SendFrame(*publisher, std::move(frame));
    }
    views.published.reset();
    return std::nullopt;
  }
  if (answer.refusal() != nullptr)
    return RefusalOf(answer);
  if (kind == K::gripper_command_position) {
    const link::L1ResultFrame *result = answer.l1_result();
    // A servo gripper's `submit` (O16): succeeded, else its terminal error
    // (an interrupted one has no attempt to resume in: a late failure, D33).
    if (const auto *submit = result != nullptr ? result->value_as_target_submit() : nullptr) {
      if (submit->outcome() == link::MotionOutcome::succeeded)
        return std::nullopt;
      return TerminalFailure(submit->terminal_error() != nullptr ? submit->terminal_error() : submit->error(),
                             codes::kOperationFailed);
    }
    const auto *command = result != nullptr ? result->value_as_target_gripper_command() : nullptr;
    if (command != nullptr && command->outcome() == link::GripperCommandOutcome::succeeded)
      return std::nullopt;
    // An interrupted command is the node's failure here: its dwell's
    // remainder (O17) has no attempt to resume in (late failure, D33).
    return TerminalFailure(command != nullptr ? command->error() : nullptr, codes::kOperationFailed);
  }
  if (kind == K::rules_set_active || kind == K::io_clear_outside_change)
    return std::nullopt;  // an ok result is the node's success (KernelCallAction)
  return OutputWriteVerdict(kind, answer.l1_result());
}

std::optional<std::pair<std::string, CanonicalValue>> NodeActionFactory::GuardValueOf(const std::string_view key) {
  const auto &services = shared_->services;
  const KeyDeclaration *declaration = services.store->program().Find(key);
  if (declaration == nullptr)
    return std::nullopt;
  const std::string &type = declaration->type;
  auto read = services.store->Read(key);
  auto *value = std::get_if<CanonicalValue>(&read);
  if (value == nullptr)
    return std::nullopt;
  const bool comparable = (type == "bool" && value->is_bool()) ||
                          ((type == "int64" || type == "float64") && value->is_number()) ||
                          (type == "string" && value->is_string());
  if (!comparable)
    return std::nullopt;  // no host comparison for this type: not guarded
  return std::pair{type, std::move(*value)};
}

link::UnionIn<link::ArmConfirmSource> NodeActionFactory::GuardSourceIn(const ArmedGap::Guard &guard,
                                                                       link_input::Arena &arena) {
  // H2 (D32): `key == its value at the arm`, in the arm's arena (one per
  // guard; the arm is encoded right after).
  const ComparisonInputs comparison{guard.key, guard.type, link::ComparisonOperator::eq, guard.value, std::nullopt};
  auto *views = arena.Make<ConditionViews>(1U);
  const link::WatchValueConditionIn &condition = ConditionIn(comparison, *views);
  if (condition.value.type == link::ComparisonValue::text_value)
    views->text.value = arena.Copy(views->text.value);  // `comparison` ends here
  auto *source = arena.Make<link::ConfirmKeySourceIn>(1U);
  source->key = arena.Copy(guard.key);
  source->condition = &condition;
  return {link::ArmConfirmSource::key, source};
}

std::variant<std::monostate, RequestRef, NodeFailure> NodeActionFactory::TakeAhead(LeafContext &context) {
  const std::string &node = context.attempt().node_instance_id;
  const auto found = shared_->leaves.find(node);
  if (found == shared_->leaves.end())
    return NotPassable(node);
  const link::NodeParameters kind = found->second.inputs.kind;
  const bool decision = AheadDecision(kind);
  if (!decision && !AheadRead(kind))
    return NotPassable(node);
  NodeCarry &carry = *CarryOf(node);
  if (carry.ahead.has_value())
    return std::monostate{};  // D24: taken once; not read again
  // The node's own Begin, under the reserved attempt: the request it would
  // send at its entry, now (contract O4).
  AheadContext ahead(context, true);
  LeafStep step = EnterAhead(*shared_, found->second, carry, ahead);
  carry.ahead.reset();  // Begin found none held
  if (ahead.sent().has_value()) {
    carry.ahead.emplace();
    carry.ahead->taken_at = context.ProgramNow();
    carry.ahead->read = ahead.sent();
    return *ahead.sent();
  }
  // OD-627: a read refused at its send is the node's result, held and
  // recorded when the tree reaches the node (one read; its Fallback or
  // Retry decides).
  if (ahead.tried() && step.failed()) {
    carry.ahead.emplace();
    carry.ahead->taken_at = context.ProgramNow();
    carry.ahead->step = std::move(step);
    return std::monostate{};
  }
  // A kind that failed before its read: nothing is held; the node is
  // evaluated at its entry.
  if (step.running() || !decision || ahead.tried())
    return step.failed() ? NodeFailure(*step.failure()) : NotPassable(node);
  // Decided at once (Program values, a pose comparison in one frame).
  carry.ahead.emplace();
  carry.ahead->taken_at = context.ProgramNow();
  carry.ahead->step = std::move(step);
  return std::monostate{};
}

void NodeActionFactory::AheadAnswerOf(LeafContext &context, const RequestRef read, const LinkFrame &answer) {
  const std::string &node = context.attempt().node_instance_id;
  const auto found = shared_->leaves.find(node);
  NodeCarry *carry = CarryOf(node);
  if (carry == nullptr || !carry->ahead.has_value() || carry->ahead->read != read)
    return;  // discarded (a Stop) or no longer this node's read
  // OD-627: a refused read is the node's result, held and recorded when the
  // tree reaches the node; it is not read again.
  if (answer.refusal() != nullptr) {
    const Nanoseconds taken_at = carry->ahead->taken_at;
    carry->ahead.emplace();
    carry->ahead->taken_at = taken_at;
    carry->ahead->step = LeafStep::Failed(RefusalOf(answer));
    return;
  }
  carry->ahead->read.reset();
  carry->ahead->answer.assign(answer.message());
  carry->ahead->answer_link = answer.link();
  const Nanoseconds taken_at = carry->ahead->taken_at;
  if (!AheadDecision(found->second.inputs.kind)) {
    // A read is judged now on its answer (OD-626: the look-ahead routes by
    // its result and its values) without writing anything: its answer is
    // judged again, and its keys written, when the tree passes it (E3). A
    // read that fails holds that failure (OD-627).
    std::string kept = carry->ahead->answer;
    const LinkId link = carry->ahead->answer_link;
    std::vector<KeyWrite> writes;
    shared_->judged_writes = &writes;
    AheadContext judge(context, false);
    LeafStep step = EnterAhead(*shared_, found->second, *carry, judge);
    shared_->judged_writes = nullptr;
    carry->ahead.emplace();
    carry->ahead->taken_at = taken_at;
    if (step.failed()) {
      carry->ahead->step = std::move(step);
      return;
    }
    carry->ahead->answer = std::move(kept);
    carry->ahead->answer_link = link;
    for (KeyWrite &write : writes)
      if (write.value.has_value())
        carry->ahead->writes.emplace_back(std::move(write.key), std::move(*write.value));
    return;
  }
  // A decision is decided now, on the answer (B's route depends on it).
  AheadContext judge(context, false);
  LeafStep step = EnterAhead(*shared_, found->second, *carry, judge);
  carry->ahead.emplace();
  carry->ahead->taken_at = taken_at;
  carry->ahead->step = std::move(step);
}

std::optional<link::Seq<link::TriggerRequestIn>> NodeActionFactory::MotionTriggers(
    const std::string_view node, const AttemptInputs &inputs, link_input::Arena &arena) {
  NodeCarry *carry = CarryOf(node);
  if (carry == nullptr)
    return std::nullopt;
  return TriggersIn(arena, inputs.parameters, carry->triggers);
}

const link::MockIoNodeStartIn *NodeActionFactory::MotionMockScript(
    const std::string_view node, const NodeAttempt &attempt, const AttemptInputs &inputs,
    link_input::Arena &arena) {
  const auto *p = std::get_if<params::MotionMoveUntilSignalParameters>(&inputs.parameters);
  NodeCarry *carry = CarryOf(node);
  if (p == nullptr || carry == nullptr)
    return nullptr;
  return MockScript(arena, p->mock_simulation, *carry, attempt, *shared_->services.binding,
                    shared_->services.mock_lane);
}

std::optional<ResolvedMotionPreparation> NodeActionFactory::ResolveMotionPreparation(
    const std::string_view node_instance_id) const {
  const auto found = shared_->leaves.find(node_instance_id);
  if (found == shared_->leaves.end())
    return std::nullopt;
  const auto &request = found->second.inputs;
  const KindRow *row = RowOf(request.kind);
  if (row == nullptr || row->make != &Make<MotionAction>)
    return std::nullopt;
  const auto &services = shared_->services;
  auto inputs = ResolveAttemptInputs(*services.store, *services.rules, request);
  auto *resolved = std::get_if<AttemptInputs>(&inputs);
  if (resolved == nullptr)
    return std::nullopt;
  auto motion = MotionPayload(*services.binding, std::string(request.node_id()), *resolved, {});
  auto *parts = std::get_if<MotionPayloadParts>(&motion);
  if (parts == nullptr)
    return std::nullopt;
  return ResolvedMotionPreparation{std::move(parts->target), std::move(parts->payload), std::move(*resolved),
                                   parts->blend_zone_m, parts->blend_recheck_goal};
}

intent::OperationIntent NodeActionFactory::MotionArmIntent(
    const NodeAttempt &attempt, const ResolvedMotionPreparation &resolved) const {
  auto payload = resolved.payload;
  payload.move_id = ProgramKey(attempt.program_run_id, attempt.node_attempt_id,
      static_cast<std::uint16_t>(KeyPhase::kMove)).value_or(std::string());
  const auto key = ProgramKey(attempt.program_run_id, attempt.node_attempt_id,
      static_cast<std::uint16_t>(KeyPhase::kProgramNode)).value_or(std::string());
  return NodeOperation(*shared_->services.binding, attempt, key, resolved.target,
                       "execution.trajectory.execute", std::move(payload));
}

intent::OperationIntent NodeActionFactory::MotionPreparationIntent(
    const RunId run, const ResolvedMotionPreparation &resolved,
    const std::string &preparation_key) const {
  auto payload = resolved.payload;
  payload.move_id = preparation_key;
  return OperationOf(*shared_->services.binding, preparation_key, run,
                     intent::OperationIntentParticipant{
                         {resolved.target.component_id, resolved.target.command_target_id},
                         "execution.trajectory.execute", std::nullopt,
                         std::move(payload), std::nullopt});
}

bool NodeActionFactory::KeepsOperationRows(const std::string_view node_id) {
  const KindRow *row = RowOf(node_id);
  return row != nullptr && (row->make == &Make<MotionAction> || row->make == &Make<GripperCommandAction>);
}

std::optional<E4Class> NodeActionFactory::ClassOf(const std::string_view node_id) {
  const KindRow *row = RowOf(node_id);
  if (row == nullptr)
    return std::nullopt;
  return row->e4;
}

const std::vector<std::string_view> &NodeActionFactory::LeafKinds() {
  static const std::vector<std::string_view> kinds = [] {
    std::vector<std::string_view> ids;
    for (const auto &row : kKinds)
      ids.push_back(link::params::NodeIdOf(row.kind));
    return ids;
  }();
  return kinds;
}

}  // namespace manyforge::program_engine
