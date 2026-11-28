#include "manyforge_program_engine/node_actions.hpp"

#include "manyforge_program_engine/pose_math.hpp"
#include "manyforge_program_engine/stop_outcome.hpp"
#include "node_action_base.hpp"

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
#include <vector>

namespace manyforge::program_engine {
namespace {

// ---------------------------------------------------------------------------
// Shared pieces.
// ---------------------------------------------------------------------------

constexpr std::string_view kQuerySchema = "manyforge.target_observation_query.v3";

[[nodiscard]] const Object *ValueOf(const el::Result &result) {
  return result.ok() ? &std::get<Object>(result.outcome) : nullptr;
}

[[nodiscard]] Nanoseconds Seconds(const double seconds) {
  const double ns = seconds * 1e9;
  if (!std::isfinite(ns) || ns <= 0.0)
    return 0;
  if (ns >= static_cast<double>(std::numeric_limits<Nanoseconds>::max() / 2))
    return std::numeric_limits<Nanoseconds>::max() / 2;
  return static_cast<Nanoseconds>(ns);
}

/// The binding's refusal (a ProductionPortError of the runner).
[[nodiscard]] NodeFailure Unbound(std::string message) {
  return Failure(codes::kOwnerRequestFailed, std::move(message));
}

[[nodiscard]] LeafStep Fail(NodeFailure failure) { return LeafStep::Failed(std::move(failure)); }

/// The member `terminal_error` (or `error`) of a result value as a failure.
[[nodiscard]] NodeFailure TerminalFailure(const Object &value, const std::string_view fallback) {
  const CanonicalValue *error = Find(value, "terminal_error");
  if (error == nullptr || !error->is_object())
    error = Find(value, "error");
  if (error != nullptr && error->is_object()) {
    const std::string code = TextOf(error->find_object_member("code"));
    if (!code.empty()) {
      Object details;
      if (const CanonicalValue *d = error->find_object_member("details"); d != nullptr && d->is_object())
        details = d->as_object();
      std::string message = DescribeOwnerFailure(TextOf(error->find_object_member("message")), details);
      std::string producer = TextOf(error->find_object_member("producer"));
      if (producer.empty())
        producer = "owner";
      return NodeFailure{code, std::move(message), std::move(details), std::move(producer)};
    }
  }
  return NodeFailure{std::string(fallback), "the request failed", {}, "owner"};
}

/// The participant's `action_span` (kernel_client.py `ActionSpan.as_request`;
/// attempt ids as text, P-21 (a)).
[[nodiscard]] CanonicalValue ActionSpan(const NodeAttempt &attempt, const std::string &span_id,
                                        const std::string &node_instance_id,
                                        const std::optional<std::uint64_t> parent) {
  return Obj({{"action_source", Str("program_node")},
              {"action_span_id", Str(span_id)},
              {"program_run_id", Count(attempt.program_run_id)},
              {"node_instance_id", Str(node_instance_id)},
              {"node_attempt_id", Str(span_id)},
              {"parent_node_attempt_id",
               parent.has_value() ? Str(std::to_string(*parent)) : CanonicalValue()}});
}

/// The operation intent of one participant (production_ports.py
/// `_operation_intent` and `_phase_operation`, kernel_client.py
/// `_operation_wire`).
[[nodiscard]] Object OperationIntent(const CapturedBinding &binding, const NodeAttempt &attempt,
                                     const std::string &request_key, const TargetBinding &target,
                                     std::string_view capability, CanonicalValue payload,
                                     CanonicalValue action_span) {
  Object intent = binding.IntentIdentity();
  intent.emplace_back("request_context",
                      Obj({{"request_key", Str(request_key)},
                           {"source_label", Str("manyforge_behavior")}}));
  intent.emplace_back("program_run_id", Count(attempt.program_run_id));
  intent.emplace_back("expected_scene_revision", CanonicalValue());
  intent.emplace_back(
      "participants",
      CanonicalValue(CanonicalValue::Array{Obj(
          {{"target", target.reference},
           {"required_capability_id", Str(capability)},
           {"action_span", std::move(action_span)},
           {"execution_scope", Obj({{"node_instance_id", Str(attempt.node_instance_id)},
                                    {"node_attempt_id", Count(attempt.node_attempt_id)}})},
           {"payload", std::move(payload)}})}));
  return intent;
}

/// A node's own operation (`_start`): its span is the attempt.
[[nodiscard]] Object NodeOperation(const CapturedBinding &binding, const NodeAttempt &attempt,
                                   const std::string &request_key, const TargetBinding &target,
                                   std::string_view capability, CanonicalValue payload) {
  return OperationIntent(binding, attempt, request_key, target, capability, std::move(payload),
                         ActionSpan(attempt, std::to_string(attempt.node_attempt_id),
                                    attempt.node_instance_id, std::nullopt));
}

/// `_named_gripper_position` / the requested position: a named preset is
/// the descriptor's alias, anything else is sent as authored.
[[nodiscard]] std::variant<CanonicalValue, NodeFailure> GripperPosition(const GripperBinding &gripper,
                                                                        const CanonicalValue *position) {
  if (position == nullptr || !position->is_object())
    return Unbound("position must be an object");
  if (TextOf(position->find_object_member("kind")) != "named_preset")
    return *position;
  const std::string name = TextOf(position->find_object_member("name"));
  if (position->as_object().size() != 2U || (name != "open" && name != "closed"))
    return Unbound("gripper named preset must be the open or closed alias");
  const auto found = gripper.named_positions.find(name);
  if (found == gripper.named_positions.end()) {
    const auto refused = gripper.named_refusals.find(name);
    return Unbound(refused != gripper.named_refusals.end() ? refused->second
                                                           : "gripper named preset must be the open or closed alias");
  }
  return found->second;
}

/// The servo `capability_command` payload (production_ports.py
/// `_gripper_payload`).
[[nodiscard]] std::variant<CanonicalValue, NodeFailure> ServoPayload(
    const GripperBinding &gripper, const CanonicalValue *position, const CanonicalValue *effort,
    const CanonicalValue &completion_timeout_s, const CanonicalValue &command_duration_s,
    const bool wait_for_duration) {
  auto resolved = GripperPosition(gripper, position);
  if (auto *failure = std::get_if<NodeFailure>(&resolved))
    return std::move(*failure);
  CanonicalValue::Array caller_options{
      Obj({{"option_id", Str("command_duration_s")}, {"value_s", command_duration_s}})};
  if (wait_for_duration)
    caller_options.push_back(Obj({{"option_id", Str("wait_for_duration")}, {"value_bool", Bool(true)}}));
  return Obj({{"kind", Str("capability_command")},
              {"command_schema_id", Str(gripper.command_schema_id)},
              {"command_schema_revision", Str(gripper.command_schema_revision)},
              {"command_value", Obj({{"kind", Str("gripper_position")},
                                     {"position", std::move(std::get<CanonicalValue>(resolved))},
                                     {"max_effort", effort != nullptr ? *effort : CanonicalValue()}})},
              {"completion_timeout_s", completion_timeout_s},
              {"caller_options", CanonicalValue(std::move(caller_options))}});
}

/// The Mock lane's input script of an I/O node (O4): the rows of
/// `mock_simulation` sorted by signal, with the node's start index.
[[nodiscard]] std::optional<CanonicalValue> MockScript(const ActionBase &, const CanonicalValue *rows,
                                                       NodeCarry &carry, const NodeAttempt &attempt,
                                                       const CapturedBinding &binding,
                                                       const bool mock_lane) {
  // Off the Mock lane authored rows are ignored and the node runs normally:
  // today's host acknowledges such a start with every row `inactive`
  // (host_io_signal_runtime.hpp, `profile != "mock"`), so the runner's script
  // never changed a non-Mock input.
  if (!mock_lane || rows == nullptr || !rows->is_array() || rows->as_array().empty())
    return std::nullopt;
  CanonicalValue::Array signals = rows->as_array();
  std::sort(signals.begin(), signals.end(), [](const CanonicalValue &a, const CanonicalValue &b) {
    const auto key = [](const CanonicalValue &row) {
      const CanonicalValue *signal = row.is_object() ? row.find_object_member("signal") : nullptr;
      return std::pair(TextOf(signal != nullptr ? signal->find_object_member("component_id") : nullptr),
                       TextOf(signal != nullptr ? signal->find_object_member("signal_name") : nullptr));
    };
    return key(a) < key(b);
  });
  // An omitted `change` is an explicit null (production_ports.py
  // `mock_simulation.request`: canonical selector order).
  for (auto &row : signals) {
    if (!row.is_object() || row.find_object_member("change") != nullptr)
      continue;
    Object fields = row.as_object();
    fields.emplace_back("change", CanonicalValue());
    row = CanonicalValue(std::move(fields));
  }
  ++carry.mock_start_index;
  // Today's `start_mock_io_node_simulation` request: the node attempt's
  // occurrence, its decimal start index (a new one per attempt) and rows.
  return Obj({{"schema_version", Str("manyforge.mock_io_node_start.v3")},
              {"program_binding_id", Str(binding.program_binding_id())},
              {"claim_generation", Count(binding.claim_generation())},
              {"program_run_id", Count(attempt.program_run_id)},
              {"node_instance_id", Str(attempt.node_instance_id)},
              {"node_attempt_id", Count(attempt.node_attempt_id)},
              {"node_start_index", Str(std::to_string(carry.mock_start_index))},
              {"signals", CanonicalValue(std::move(signals))}});
}

// --- Comparison (nodes/logic.py `comparison_supported`, `compare_values`). ---

[[nodiscard]] std::variant<bool, std::string> Compare(const std::string_view type,
                                                      const CanonicalValue &actual,
                                                      const std::string_view op,
                                                      const CanonicalValue &expected,
                                                      const std::optional<double> tolerance) {
  const bool numeric = type == "int64" || type == "float64";
  const bool equality = op == "==" || op == "!=";
  const bool ordering = op == "<" || op == "<=" || op == ">" || op == ">=";
  if (type != "bool" && type != "float64" && type != "int64" && type != "string")
    return std::string(type) + " keys cannot be compared; use Check pose distance for poses";
  if (!equality && !ordering)
    return "operator '" + std::string(op) + "' is unsupported";
  if (!numeric && !equality)
    return std::string(type) + " keys support only == and !=";
  if (tolerance.has_value() && (!numeric || !equality))
    return std::string("tolerance applies only to == and != on numeric keys");
  if (!numeric) {
    const bool same = type == "bool" ? actual.is_bool() && expected.is_bool()
                                     : actual.is_string() && expected.is_string();
    if (!same)
      return "compared values are not both " + std::string(type);
    return (actual == expected) == (op == "==");
  }
  if (!actual.is_number() || !expected.is_number())
    return std::string("compared values are not both finite numbers");
  const double a = actual.as_number();
  const double b = expected.as_number();
  if (type == "int64" && (!IsExactInteger(actual) || !IsExactInteger(expected)))
    return std::string("compared values are not both int64");
  if (equality) {
    const bool equal = tolerance.has_value() ? std::fabs(a - b) <= *tolerance : a == b;
    return equal == (op == "==");
  }
  if (op == "<")
    return a < b;
  if (op == "<=")
    return a <= b;
  if (op == ">")
    return a > b;
  return a >= b;
}

// ---------------------------------------------------------------------------
// Engine-local kinds (E4: L).
// ---------------------------------------------------------------------------

/// `timer` (v2_pure.py ProgramTimer): a Program-clock deadline; held time
/// paused (`duration_while_held: pause`) or counted.
class TimerAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    duration_ = Seconds(NumberOf(Param("duration_s")).value_or(0.0));
    pause_ = TextOf(Param("duration_while_held")) != "count";
    if (TimeLimitReached(context, duration_, pause_))
      return LeafStep::Succeeded();
    return Waiting();
  }
  LeafStep OnResult(LeafContext &, const el::Result &) override { return Waiting(); }
  LeafStep OnOther(LeafContext &context, const RunEvent &event) override {
    if (std::holds_alternative<DeadlineReached>(event) && TimeLimitReached(context, duration_, pause_))
      return LeafStep::Succeeded();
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
    if (BoolOf(Param("condition")).value_or(false))
      return LeafStep::Succeeded();
    return Fail(PlainFailure("condition is not true"));
  }
  LeafStep OnResult(LeafContext &, const el::Result &) override { return Waiting(); }
};

/// The comparison of `logic.check_value` and `logic.wait_for_value`.
struct ComparisonInputs {
  std::string key;
  std::string type;
  std::string op;
  CanonicalValue value;
  std::optional<double> tolerance;
};

[[nodiscard]] ComparisonInputs ComparisonOf(const ActionBase &, const CanonicalValue *key,
                                            const CanonicalValue *op, const CanonicalValue *value,
                                            const CanonicalValue *tolerance, const ValueStore &store) {
  ComparisonInputs inputs;
  inputs.key = TextOf(key);
  const KeyDeclaration *declaration = store.program().Find(inputs.key);
  inputs.type = declaration != nullptr ? declaration->type : std::string();
  inputs.op = op != nullptr ? TextOf(op) : std::string("==");
  inputs.value = value != nullptr ? *value : CanonicalValue();
  inputs.tolerance = NumberOf(tolerance);
  return inputs;
}

/// `logic.check_value` (v2_pure.py LogicCheckValue): the key read in the
/// attempt's snapshot (its parameter `key` is a blackboard read).
class CheckValueAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &) override {
    const auto inputs = ComparisonOf(*this, Param("key"), Param("operator"), Param("value"),
                                     Param("tolerance"), store());
    const CanonicalValue *actual = Read("key");
    if (actual == nullptr)
      return Fail(PlainFailure("comparison_failed: blackboard key has no value"));
    const auto matched = Compare(inputs.type, *actual, inputs.op, inputs.value, inputs.tolerance);
    if (const auto *problem = std::get_if<std::string>(&matched))
      return Fail(PlainFailure("comparison_failed: " + *problem));
    if (std::get<bool>(matched))
      return LeafStep::Succeeded();
    return Fail(PlainFailure("value does not match"));
  }
  LeafStep OnResult(LeafContext &, const el::Result &) override { return Waiting(); }
};

/// `logic.set_value` (v2_pure.py LogicSetValue; D23): the key is written at
/// the result; through the host's answer when a host rule reads it (then C).
class SetValueAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    const CanonicalValue *value = Param("value");
    return Finish(context, LeafStep::Succeeded(),
                  {KeyWrite{TextOf(Param("key")), value != nullptr ? *value : CanonicalValue()}});
  }
  LeafStep OnResult(LeafContext &, const el::Result &) override { return Waiting(); }
};

/// The host-written keys a wait is evaluated at (contract §3.1:
/// `watch_value` to the rules element for `interrupt_state.<rule>`). The
/// active TCP key and a grasp-lost key are not: the run owner writes them
/// into the store from every pushed F7 and carried-object-lost fact, in
/// arrival order (OD-406 inputs), and the store's watch evaluates each write
/// and keeps a met condition (OD-422 (2)).
[[nodiscard]] std::optional<Object> HostWatchElement(const std::string &key) {
  if (IsInterruptStateKey(key))
    return Element("rules");
  return std::nullopt;
}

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
    comparison_ = ComparisonOf(*this, Param("key"), Param("operator"), Param("value"),
                               Param("tolerance"), store());
    const auto supported = Supported();
    if (const auto *problem = std::get_if<std::string>(&supported))
      return Fail(PlainFailure("comparison_failed: " + *problem));
    if (const CanonicalValue *timeout = Param("timeout_s"); timeout != nullptr && timeout->is_number())
      timeout_ = Seconds(timeout->as_number());
    pause_ = TextOf(Param("timeout_while_held")) != "count";
    if (timeout_.has_value() && TimeLimitReached(context, *timeout_, pause_))
      return Fail(TimedOut());
    return Arm(context);
  }

  /// OD-423: a wait pauses with a Halt and is evaluated again on the current
  /// value at the resume (a level wait: met now completes it).
  bool PausesWithHalt() const override { return true; }

  /// v2_pure.py's feedback: `wait_timed_out: '<key>' did not match within
  /// <timeout_s:g> s`.
  [[nodiscard]] NodeFailure TimedOut() const {
    std::array<char, 32> seconds{};
    const double limit = NumberOf(Param("timeout_s")).value_or(0.0);
    static_cast<void>(std::snprintf(seconds.data(), seconds.size(), "%g", limit));
    return PlainFailure("wait_timed_out: '" + comparison_.key + "' did not match within " +
                        std::string(seconds.data()) + " s");
  }
  LeafStep ResumeAfterHalt(LeafContext &context) override {
    if (matched_ || timed_out_ || ending())
      return Pending();
    if (watch_.has_value()) {
      store().Unwatch(*watch_);
      watch_.reset();
      return Arm(context);
    }
    if (request().has_value()) {
      // The paused host watch is cancelled as bookkeeping; a new one is
      // evaluated at the host on the current value (R7: a level already met
      // is matched right after its `accepted`).
      AfterResult(context, request()->link, *HostWatchElement(comparison_.key), "cancel",
                  {{"target_request_id", Count(request()->request_id)}});
      ForgetRequest();
      return Arm(context);
    }
    return Pending();
  }

 private:
  /// The watch on the current value: at the host for its keys, else in the
  /// store (evaluated at once on the value now, then at each write).
  LeafStep Arm(LeafContext &context) {
    if (auto element = HostWatchElement(comparison_.key)) {
      Object condition{{"operator", Str(comparison_.op)}, {"value", comparison_.value}};
      if (comparison_.tolerance.has_value())
        condition.emplace_back("tolerance", Num(*comparison_.tolerance));
      return SendAndWait(context, LinkId::kExecutionHost, std::move(*element), "watch_value",
                         {{"key", Str(comparison_.key)},
                          {"condition", Obj(std::move(condition))},
                          {"trigger", Str("level")}});
    }
    const ComparisonInputs comparison = comparison_;
    auto watch = store().Watch(
        comparison_.key,
        [comparison, waits = services().waits, attempt = attempt_](
            const ValueObservation &seen) -> std::variant<bool, NodeFailure> {
          if (waits != nullptr && !seen.failure.has_value()) {  // the read, for display
            Object observed{{"kind", Str("key")}, {"key", Str(comparison.key)}};
            if (seen.value.has_value())
              observed.emplace_back("value", *seen.value);
            waits->Observed(attempt, std::move(observed));
          }
          if (seen.failure.has_value())
            return *seen.failure;
          if (!seen.value.has_value())
            return false;  // A key without a value keeps the wait waiting.
          const auto matched = Compare(comparison.type, *seen.value, comparison.op,
                                       comparison.value, comparison.tolerance);
          if (const auto *problem = std::get_if<std::string>(&matched))
            return PlainFailure("comparison_failed: " + *problem);
          return std::get<bool>(matched);
        });
    if (auto *failure = std::get_if<ReadFailure>(&watch))
      return Fail(ReadFailureOf(*failure));
    watch_ = std::get<ValueWatchId>(watch);
    return Pending();
  }

 protected:
  LeafStep OnResult(LeafContext &, const el::Result &result) override {
    // The host watch's result after its release: a match crossing the
    // release is the real result (ordering R7).
    if (matched_)
      return LeafStep::Succeeded();
    if (!result.ok())
      return Fail(RefusalOf(std::get<el::LinkError>(result.outcome)));
    if (timed_out_)
      return Fail(TimedOut());
    return LeafStep::Interrupted(InterruptedReason(ValueOf(result), "the wait was released"));
  }

  LeafStep OnRequestFact(LeafContext &context, const el::Fact &fact) override {
    if (fact.fact != el::kFactWatchMatched)
      return Waiting();
    matched_ = true;
    if (ending() || timed_out_)
      return Waiting();  // The release's result follows (R7).
    AfterResult(context, request()->link, *HostWatchElement(comparison_.key), "cancel",
                {{"target_request_id", Count(request()->request_id)}});
    return LeafStep::Succeeded();
  }

  LeafStep OnOther(LeafContext &context, const RunEvent &event) override {
    if (const auto *met = std::get_if<ValueMet>(&event); met != nullptr && watch_ == met->watch_id) {
      store().Unwatch(*watch_);
      watch_.reset();
      if (met->failure.has_value())
        return Fail(NodeFailure(*met->failure));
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
    return Pending();
  }

  EndResult OnEnd(LeafContext &context) override {
    if (watch_.has_value()) {
      store().Unwatch(*watch_);
      watch_.reset();
      return EndResult::Ended();
    }
    return ActionBase::OnEnd(context);
  }

 private:
  [[nodiscard]] std::variant<bool, std::string> Supported() const {
    const CanonicalValue probe = comparison_.value;
    return Compare(comparison_.type, probe, comparison_.op, comparison_.value, comparison_.tolerance);
  }
  [[nodiscard]] LeafStep Pending() const {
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
/// runner's `_expressed_in`, production_ports.py `express_pose`).
class GeometryAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    if (node_id() == "geometry.check_pose_distance") {
      const CanonicalValue *a = Read("pose_key_a");
      const CanonicalValue *b = Read("pose_key_b");
      if (a == nullptr || b == nullptr || !a->is_object())
        return Fail(PlainFailure("pose_comparison_failed: pose snapshot is absent"));
      first_ = *a;
      const CanonicalValue *frame = a->find_object_member("frame_ref");
      return Express(context, *b, frame != nullptr ? *frame : CanonicalValue());
    }
    if (node_id() == "geometry.check_pose_bounds") {
      const CanonicalValue *pose = Param("pose");
      const CanonicalValue *frame = Param("frame_ref");
      if (pose == nullptr || frame == nullptr)
        return Fail(PlainFailure("pose_bounds_failed: pose or frame_ref is absent"));
      return Express(context, *pose, *frame);
    }
    // geometry.offset_pose: the offset's axes are `offset_frame`'s, read in
    // the pose's frame (an identity pose of offset_frame expressed there).
    const CanonicalValue *pose = Param("pose");
    const CanonicalValue *frame = Param("offset_frame");
    if (pose == nullptr || !pose->is_object())
      return Fail(PlainFailure("pose_offset_failed: pose is absent"));
    if (frame == nullptr || frame->is_null())
      return Decide(context, std::nullopt);
    const CanonicalValue *pose_frame = pose->find_object_member("frame_ref");
    const CanonicalValue identity = Obj(
        {{"frame_ref", *frame},
         {"position_m", CanonicalValue(CanonicalValue::Array{Num(0.0), Num(0.0), Num(0.0)})},
         {"orientation",
          Obj({{"xyzw", CanonicalValue(CanonicalValue::Array{Num(0.0), Num(0.0), Num(0.0), Num(1.0)})}})}});
    return Express(context, identity, pose_frame != nullptr ? *pose_frame : CanonicalValue());
  }

  LeafStep OnResult(LeafContext &context, const el::Result &result) override {
    if (!result.ok()) {
      NodeFailure failure = RefusalOf(std::get<el::LinkError>(result.outcome));
      if (failure.code.empty())
        failure.code = std::string(codes::kFrameTransformFailed);
      return Fail(std::move(failure));
    }
    const Object &value = *ValueOf(result);
    const CanonicalValue *observation = Find(value, "target_observation");
    const CanonicalValue *pose =
        observation != nullptr && observation->is_object() ? observation->find_object_member("value") : nullptr;
    const CanonicalValue *position = pose != nullptr && pose->is_object() ? pose->find_object_member("position_m") : nullptr;
    const CanonicalValue *orientation =
        pose != nullptr && pose->is_object() ? pose->find_object_member("orientation") : nullptr;
    if (position == nullptr || orientation == nullptr || !position->is_object() || !orientation->is_object())
      return Fail(Failure(codes::kFrameTransformFailed, "the frame transform answer is malformed"));
    const auto number = [](const CanonicalValue *object, const std::string_view name) {
      return NumberOf(object->find_object_member(name)).value_or(std::nan(""));
    };
    auto unit = NormalizeQuaternion({number(orientation, "x"), number(orientation, "y"),
                                     number(orientation, "z"), number(orientation, "w")});
    const std::array<double, 3> xyz{number(position, "x_m"), number(position, "y_m"),
                                    number(position, "z_m")};
    if (std::holds_alternative<std::string>(unit) || !std::isfinite(xyz[0]) ||
        !std::isfinite(xyz[1]) || !std::isfinite(xyz[2]))
      return Fail(Failure(codes::kFrameTransformFailed, "the frame transform answer is malformed"));
    const auto &q = std::get<Quaternion>(unit);
    CanonicalValue expressed = Obj(
        {{"frame_ref", target_frame_},
         {"position_m", CanonicalValue(CanonicalValue::Array{Num(xyz[0]), Num(xyz[1]), Num(xyz[2])})},
         {"orientation",
          Obj({{"xyzw", CanonicalValue(CanonicalValue::Array{Num(q[0]), Num(q[1]), Num(q[2]), Num(q[3])})}})}});
    return Decide(context, std::move(expressed));
  }

 private:
  /// `pose` in `frame`: unchanged when it already is, else one transform.
  LeafStep Express(LeafContext &context, const CanonicalValue &pose, const CanonicalValue &frame) {
    const CanonicalValue *own = pose.is_object() ? pose.find_object_member("frame_ref") : nullptr;
    if (own != nullptr && *own == frame)
      return Decide(context, pose);
    target_frame_ = frame;
    auto wire = WirePose(pose);
    if (auto *problem = std::get_if<std::string>(&wire))
      return Fail(PlainFailure(std::string(Feedback()) + ": " + *problem));
    auto source = binding().Frame(own != nullptr ? *own : CanonicalValue(), "pose.frame_ref");
    if (auto *failure = std::get_if<NodeFailure>(&source))
      return Fail(std::move(*failure));
    auto target = binding().Frame(frame, "target_frame");
    if (auto *failure = std::get_if<NodeFailure>(&target))
      return Fail(std::move(*failure));
    return SendAndWait(
        context, LinkId::kExecutionHost, Element("frames"), "query_target",
        {{"query", Obj({{"schema_version", Str(kQuerySchema)},
                        {"program_binding_id", Str(binding().program_binding_id())},
                        {"kind", Str("frame_transform")},
                        {"pose", std::move(std::get<CanonicalValue>(wire))},
                        {"source_frame", std::move(std::get<CanonicalValue>(source))},
                        {"target_frame", std::move(std::get<CanonicalValue>(target))}})}});
  }

  [[nodiscard]] std::string_view Feedback() const {
    if (node_id() == "geometry.check_pose_distance")
      return "pose_comparison_failed";
    if (node_id() == "geometry.check_pose_bounds")
      return "pose_bounds_failed";
    return "pose_offset_failed";
  }

  /// The arithmetic, once the poses share a frame.
  LeafStep Decide(LeafContext &context, std::optional<CanonicalValue> expressed) {
    if (node_id() == "geometry.check_pose_distance") {
      auto distance = DistanceBetween(first_, *expressed);
      if (auto *problem = std::get_if<std::string>(&distance))
        return Fail(PlainFailure("pose_comparison_failed: " + *problem));
      const auto &d = std::get<PoseDistance>(distance);
      if (d.translation_m <= NumberOf(Param("translation_threshold_m")).value_or(-1.0) &&
          d.rotation_rad <= NumberOf(Param("rotation_threshold_rad")).value_or(-1.0))
        return LeafStep::Succeeded();
      return Fail(PlainFailure("poses are farther apart than the thresholds"));
    }
    if (node_id() == "geometry.check_pose_bounds") {
      auto inside = WithinBounds(expressed->find_object_member("position_m"), Param("min_position_m"),
                                 Param("max_position_m"), BoolOf(Param("inclusive")).value_or(true));
      if (auto *problem = std::get_if<std::string>(&inside))
        return Fail(PlainFailure("pose_bounds_failed: " + *problem));
      if (std::get<bool>(inside))
        return LeafStep::Succeeded();
      return Fail(PlainFailure("pose is outside the bounds"));
    }
    std::optional<Quaternion> axes;
    if (expressed.has_value()) {
      auto parts = StoredPoseParts(*expressed);
      if (auto *problem = std::get_if<std::string>(&parts))
        return Fail(PlainFailure("pose_offset_failed: " + *problem));
      axes = std::get<PoseParts>(parts).orientation;
    }
    const CanonicalValue *offset = Param("offset");
    auto result = OffsetPose(*Param("pose"), offset != nullptr ? *offset : CanonicalValue(),
                             axes.has_value() ? &*axes : nullptr);
    if (auto *problem = std::get_if<std::string>(&result))
      return Fail(PlainFailure("pose_offset_failed: " + *problem));
    return Finish(context, LeafStep::Succeeded(),
                  {KeyWrite{TextOf(Param("output_key")), std::move(std::get<CanonicalValue>(result))}});
  }

  CanonicalValue first_;
  CanonicalValue target_frame_;
};

// ---------------------------------------------------------------------------
// I/O, rules, frames, gripper status (contract §3.1).
// ---------------------------------------------------------------------------

[[nodiscard]] std::string SignalComponent(const CanonicalValue *signal) {
  return TextOf(signal != nullptr && signal->is_object() ? signal->find_object_member("component_id") : nullptr);
}
[[nodiscard]] std::string SignalName(const CanonicalValue *signal) {
  return TextOf(signal != nullptr && signal->is_object() ? signal->find_object_member("signal_name") : nullptr);
}

/// `io.set_output` (production_ports.py `_set_io_output`; kernel_client.py
/// `set_io_output`): one write, its device's real result, never re-sent.
class SetOutputAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    const CanonicalValue *signal = Param("signal");
    if (auto refused = binding().RequireSignal(signal != nullptr ? *signal : CanonicalValue(), true))
      return Fail(std::move(*refused));
    const CanonicalValue *value = Param("value");
    if (value == nullptr || !value->is_bool())
      return Fail(Unbound("set_output value must be boolean"));
    return SendAndWait(context, LinkId::kExecutionHost, IoElement(SignalComponent(signal)),
                       "set_io_output",
                       {{"request", Obj({{"signal_id", Str(SignalComponent(signal) + "/" + SignalName(signal))},
                                         {"value", *value},
                                         {"origin", Str("program")}})}});
  }
  LeafStep OnResult(LeafContext &, const el::Result &result) override {
    if (!result.ok())
      return Fail(RefusalOf(std::get<el::LinkError>(result.outcome)));
    const Object &value = *ValueOf(result);
    // execution_host_surface.cpp `SetIoOutputResponse` wraps the write result
    // under `result` (kernel_client.py:1026-1028).
    const CanonicalValue *nested = Find(value, "result");
    if (nested == nullptr || !nested->is_object())
      return Fail(Failure(codes::kOwnerRequestFailed, "set_io_output reply omitted its result object"));
    const Object &body = nested->as_object();
    if (TextOf(Find(body, "outcome")) == "succeeded")
      return LeafStep::Succeeded();
    return Fail(TerminalFailure(body, codes::kOwnerRequestFailed));
  }
};

/// `io.set_outputs` (OD-432): several outputs of ONE I/O device in one request,
/// applied by the device in one command; one result for all (E3, E4).
class SetOutputsAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    const CanonicalValue *rows = Param("outputs");
    if (rows == nullptr || !rows->is_array() || rows->as_array().empty())
      return Fail(Unbound("set_outputs names no output"));
    CanonicalValue::Array outputs;
    std::string component;
    for (const auto &row : rows->as_array()) {
      const CanonicalValue *signal = row.is_object() ? row.find_object_member("signal") : nullptr;
      const CanonicalValue *value = row.is_object() ? row.find_object_member("value") : nullptr;
      if (auto refused = binding().RequireSignal(signal != nullptr ? *signal : CanonicalValue(), true))
        return Fail(std::move(*refused));
      if (value == nullptr || !value->is_bool())
        return Fail(Unbound("set_outputs values must be boolean"));
      const std::string id = SignalComponent(signal) + "/" + SignalName(signal);
      if (component.empty())
        component = SignalComponent(signal);
      else if (SignalComponent(signal) != component)
        return Fail(Failure(codes::kIoOutputsSeveralDevices, "set_outputs names outputs of more than one device"));
      for (const auto &seen : outputs)
        if (TextOf(seen.find_object_member("signal_id")) == id)
          return Fail(Failure(codes::kIoOutputNamedTwice, "set_outputs names an output twice"));
      outputs.push_back(Obj({{"signal_id", Str(id)}, {"value", *value}}));
    }
    return SendAndWait(context, LinkId::kExecutionHost, IoElement(component), "set_io_outputs",
                       {{"request", Obj({{"outputs", CanonicalValue(std::move(outputs))},
                                         {"origin", Str("program")}})}});
  }
  LeafStep OnResult(LeafContext &, const el::Result &result) override {
    if (!result.ok())
      return Fail(RefusalOf(std::get<el::LinkError>(result.outcome)));
    const CanonicalValue *nested = Find(*ValueOf(result), "result");
    if (nested == nullptr || !nested->is_object())
      return Fail(Failure(codes::kOwnerRequestFailed, "set_io_outputs reply omitted its result object"));
    const Object &body = nested->as_object();
    if (TextOf(Find(body, "outcome")) == "succeeded")
      return LeafStep::Succeeded();
    return Fail(TerminalFailure(body, codes::kOwnerRequestFailed));
  }
};

/// `io.get_input` and `io.check_input` (production_ports.py
/// `_read_io_input`): one read of a fresh value; on the Mock lane the
/// node's input script rides with it (O4).
class ReadInputAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    const CanonicalValue *signal = Param("signal");
    if (auto refused = binding().RequireSignal(signal != nullptr ? *signal : CanonicalValue(), false))
      return Fail(std::move(*refused));
    Object members{{"query", Obj({{"schema_version", Str(kQuerySchema)},
                                  {"program_binding_id", Str(binding().program_binding_id())},
                                  {"kind", Str("io_signal")},
                                  {"signal", *signal}})}};
    if (auto script = MockScript(*this, Param("mock_simulation"), carry_, attempt_, binding(),
                                 services().mock_lane))
      members.emplace_back("mock_simulation", std::move(*script));
    return SendAndWait(context, LinkId::kExecutionHost, IoElement(SignalComponent(signal)),
                       "query_target", std::move(members));
  }
  LeafStep OnResult(LeafContext &context, const el::Result &result) override {
    if (!result.ok())
      return Fail(RefusalOf(std::get<el::LinkError>(result.outcome)));
    const CanonicalValue *observation = Find(*ValueOf(result), "target_observation");
    // production_ports.py: the observation echoes the query exactly, else it
    // crossed the captured query.
    const CanonicalValue *signal_param = Param("signal");
    const auto echoes = [&](const char *member, const CanonicalValue &expected) {
      const CanonicalValue *got = observation->find_object_member(member);
      return got != nullptr && *got == expected;
    };
    if (observation == nullptr || !observation->is_object() ||
        !echoes("schema_version", Str("manyforge.target_observation.v3")) ||
        !echoes("program_binding_id", Str(binding().program_binding_id())) || !echoes("kind", Str("io_signal")) ||
        !echoes("signal", signal_param != nullptr ? *signal_param : CanonicalValue()))
      return Fail(Unbound("native I/O observation crossed the captured query"));
    const CanonicalValue *value = observation->find_object_member("value");
    const CanonicalValue *quality = value != nullptr && value->is_object() ? value->find_object_member("quality") : nullptr;
    const CanonicalValue *read = value != nullptr && value->is_object() ? value->find_object_member("value") : nullptr;
    if (TextOf(quality) != "fresh" || read == nullptr || !read->is_bool()) {
      const CanonicalValue *signal = Param("signal");
      return Fail(Failure(codes::kIoInputUnavailable,
                          "input is '" + TextOf(quality) + "'; only a fresh value can be read",
                          {{"reason", Str("io_input_unavailable")},
                           {"reference_type", Str("signal")},
                           {"reference", signal != nullptr ? *signal : CanonicalValue()}}));
    }
    if (node_id() == "io.get_input")
      return Finish(context, LeafStep::Succeeded(), {KeyWrite{TextOf(Param("output_key")), *read}});
    const auto expected = BoolOf(Param("expected_value"));
    if (!expected.has_value())
      return Fail(Unbound("check_input expected_value must be boolean"));
    if (read->as_bool() == *expected)
      return LeafStep::Succeeded();
    return Fail(Failure(codes::kIoInputNotMatched,
                        std::string("input is ") + (read->as_bool() ? "true" : "false") + ", expected " +
                            (*expected ? "true" : "false")));
  }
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
    const CanonicalValue *signal = Param("signal");
    if (auto refused = binding().RequireSignal(signal != nullptr ? *signal : CanonicalValue(), false))
      return Fail(std::move(*refused));
    const std::string trigger = Param("edge") != nullptr ? TextOf(Param("edge")) : std::string("level");
    if (trigger != "level" && trigger != "edge")
      return Fail(Failure(codes::kIoWatchConditionUnsupported, "edge must be level or edge"));
    if (const CanonicalValue *timeout = Param("timeout_s"); timeout != nullptr && timeout->is_number()) {
      timeout_ = Seconds(timeout->as_number());
      SetDeadline(context.ProgramNow() + *timeout_);
    }
    pause_ = TextOf(Param("timeout_while_held")) != "count";
    const CanonicalValue *expected = Param("expected_value");
    Object request{{"schema_version", Str("manyforge.io_watch_request.v4")},
                   {"program_binding_id", Str(binding().program_binding_id())},
                   {"claim_generation", Count(binding().claim_generation())},
                   {"program_run_id", Count(attempt_.program_run_id)},
                   {"node_instance_id", Str(attempt_.node_instance_id)},
                   {"node_attempt_id", Count(attempt_.node_attempt_id)},
                   {"signal", *signal},
                   {"condition", Obj({{"kind", Str("level")},
                                      {"expected_value", expected != nullptr ? *expected : CanonicalValue()}})},
                   {"trigger", Str(trigger)}};
    Object members{{"request", Obj(std::move(request))}};
    // The watch registered again after a Halt keeps the attempt's running
    // script (the Halt paused it): it carries none.
    members_ = members;
    if (auto script = MockScript(*this, Param("mock_simulation"), carry_, attempt_, binding(),
                                 services().mock_lane)) {
      members.emplace_back("mock_simulation", std::move(*script));
      scripted_ = true;
    }
    element_ = IoElement(SignalComponent(signal));
    return SendAndWait(context, LinkId::kExecutionHost, element_, "register_io_watch", std::move(members));
  }

  /// OD-423: the watch pauses with a Halt. At the resume the paused watch is
  /// released (bookkeeping) and a new one registered with the same trigger:
  /// a level watch is matched at once when the input holds now (R7); an edge
  /// watch needs an edge after the resume.
  bool PausesWithHalt() const override { return true; }
  LeafStep ResumeAfterHalt(LeafContext &context) override {
    if (matched_ || timed_out_ || ending() || !request().has_value())
      return Waiting();
    // The attempt's input script keeps running (the Halt paused it): the
    // element keeps it for the watch registered again.
    Object release = Release();
    if (scripted_)
      release.emplace_back("keep_mock_simulation", CanonicalValue(true));
    AfterResult(context, request()->link, element_, "release_io_watch", std::move(release));
    ForgetRequest();
    return SendAndWait(context, LinkId::kExecutionHost, element_, "register_io_watch", members_);
  }

  LeafStep OnRequestFact(LeafContext &context, const el::Fact &fact) override {
    if (fact.fact != el::kFactWatchMatched)
      return Waiting();
    if (!ending() && !timed_out_ && timeout_.has_value() && Elapsed(context, pause_) >= *timeout_) {
      // A match taken after `timeout_s` ran out is late: the wait fails now
      // and its watch is released once, after the result (bookkeeping;
      // `a_match_returned_after_the_deadline_times_out_and_releases`,
      // `a_sent_registration_answered_after_the_timeout_fails_and_releases`).
      timed_out_ = true;
      ClearDeadline();
      AfterResult(context, request()->link, element_, "release_io_watch", Release());
      return Fail(Failure(codes::kIoWaitTimeout, "the input read completed after timeout_s"));
    }
    matched_ = true;
    if (ending() || timed_out_)
      return Waiting();  // The release's result follows (R7).
    AfterResult(context, request()->link, element_, "release_io_watch", Release());
    return LeafStep::Succeeded();
  }

  LeafStep OnResult(LeafContext &, const el::Result &result) override {
    if (!result.ok()) {
      // A refused registration keeps the host's code and details
      // (`a_host_refused_registration_sends_no_scope_release`). The
      // registered watch's refusal fails the wait with its reason
      // (`actual_stale_generation_refusal_fails_the_wait_with_its_reason`:
      // `stale_generation` with reason `io_watch_generation_stale`, refused
      // after the registration); the host's code stays as its cause.
      NodeFailure failure = RefusalOf(std::get<el::LinkError>(result.outcome));
      const CanonicalValue *reason = Find(failure.details, "reason");
      if (accepted().has_value() && failure.code != codes::kMockSimulationRefused && reason != nullptr &&
          reason->is_string() && !reason->as_string().empty() && reason->as_string() != failure.code) {
        std::string code = reason->as_string();  // copied before the details grow
        failure.details.emplace_back("cause_code", Str(failure.code));
        failure.code = std::move(code);
      }
      return Fail(std::move(failure));
    }
    if (timed_out_)
      return Fail(Failure(codes::kIoWaitTimeout, "the input did not match within timeout_s"));
    if (matched_)
      return LeafStep::Succeeded();
    if (ending())
      return LeafStep::Interrupted(InterruptedReason(ValueOf(result), "the watch was released"));
    return Fail(Failure(codes::kIoWatchReleased, "the watch was released"));
  }

  LeafStep OnOther(LeafContext &context, const RunEvent &event) override {
    if (std::holds_alternative<DeadlineReached>(event) && timeout_.has_value() && !timed_out_ &&
        !matched_ && TimeLimitReached(context, *timeout_, pause_)) {
      timed_out_ = true;
      if (!SendOnElement(context, "release_io_watch", Release()))
        return Fail(Failure(codes::kIoWaitTimeout, "the input did not match within timeout_s"));
    }
    return Waiting();
  }

  EndResult OnEnd(LeafContext &context) override {
    ClearDeadline();
    if (!request().has_value())
      return EndResult::Ended();
    if (!SendOnElement(context, "release_io_watch", Release()))
      return EndResult::Ending(Wait::ForRequest(*request()));
    return EndResult::Ending(Wait::ForRequest(*request()));
  }

 private:
  /// The registration the `accepted` named, or the attempt's scope.
  [[nodiscard]] Object Release() const {
    if (accepted().has_value())
      if (const CanonicalValue *registration = Find(*accepted(), "registration"))
        return {{"registration", *registration}};
    return {{"target_request_id", Count(request()->request_id)}};
  }

  Object element_;
  Object members_;
  std::optional<Nanoseconds> timeout_;
  bool pause_{true};
  bool matched_{false};
  bool timed_out_{false};
  bool scripted_{false};
};

/// `io.clear_outside_change` and `rules.set_active`: one Kernel call.
class KernelCallAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    if (node_id() == "rules.set_active") {
      const CanonicalValue *active = Param("active");
      return SendAndWait(context, LinkId::kExecutionHost, Element("rules"), "set_rule_active",
                         {{"rule_id", Str(TextOf(Param("rule_id")))},
                          {"active", active != nullptr ? *active : CanonicalValue()}});
    }
    const CanonicalValue *signal = Param("signal");
    if (auto refused = binding().RequireSignal(signal != nullptr ? *signal : CanonicalValue(), true))
      return Fail(std::move(*refused));
    return SendAndWait(context, LinkId::kExecutionHost, IoElement(SignalComponent(signal)),
                       "clear_outside_change",
                       {{"controllable_component_id", Str(SignalComponent(signal))},
                        {"signal_name", Str(SignalName(signal))}});
  }
  LeafStep OnResult(LeafContext &, const el::Result &result) override {
    if (!result.ok())
      return Fail(RefusalOf(std::get<el::LinkError>(result.outcome)));
    return LeafStep::Succeeded();
  }
};

/// gripper `expected_state` → the Kernel's command state
/// (production_ports.py:4862-4866).
[[nodiscard]] std::string GripperState(const std::string &expected) {
  if (expected == "moving")
    return "executing";
  if (expected == "reached")
    return "completed";
  return expected;  // idle, failed
}

/// `gripper.check_status`: one status read (`query_target` gripper_status).
class GripperStatusAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    const CanonicalValue *target_ref = Param("target");
    auto target = binding().Target(target_ref != nullptr ? *target_ref : CanonicalValue());
    if (auto *failure = std::get_if<NodeFailure>(&target))
      return Fail(std::move(*failure));
    return SendAndWait(context, LinkId::kExecutionHost, TargetElement("gripper", std::get<TargetBinding>(target)),
                       "query_target",
                       {{"query", Obj({{"schema_version", Str(kQuerySchema)},
                                       {"program_binding_id", Str(binding().program_binding_id())},
                                       {"target", std::get<TargetBinding>(target).reference},
                                       {"kind", Str("gripper_status")}})}});
  }
  LeafStep OnResult(LeafContext &, const el::Result &result) override {
    if (!result.ok())
      return Fail(RefusalOf(std::get<el::LinkError>(result.outcome)));
    const CanonicalValue *observation = Find(*ValueOf(result), "target_observation");
    const CanonicalValue *value =
        observation != nullptr && observation->is_object() ? observation->find_object_member("value") : nullptr;
    const std::string state =
        TextOf(value != nullptr && value->is_object() ? value->find_object_member("state") : nullptr);
    if (state == GripperState(TextOf(Param("expected_state"))))
      return LeafStep::Succeeded();
    return Fail(Failure(codes::kGripperStatusNotMatched, "the gripper is " + state));
  }
};

/// F18 `gripper_status` (contract §4, OD-422 (1)): pushed by the gripper
/// runtime on every status change, subject {component_id,
/// command_target_id}, value {state, revision, command_id, generation,
/// grasp_confirmed}.
[[nodiscard]] FactKey GripperStatusFactKey(const TargetBinding &target) {
  return MakeFactKey(std::string(el::kFactGripperStatus),
                     {{"component_id", Str(target.component_id)},
                      {"command_target_id", Str(target.command_target_id)}});
}

[[nodiscard]] std::string CommandState(const Object *status) {
  return status != nullptr ? TextOf(Find(*status, "state")) : std::string();
}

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
    const CanonicalValue *target_ref = Param("target");
    auto target = binding().Target(target_ref != nullptr ? *target_ref : CanonicalValue());
    if (auto *failure = std::get_if<NodeFailure>(&target))
      return Fail(std::move(*failure));
    fact_ = GripperStatusFactKey(std::get<TargetBinding>(target));
    expected_ = GripperState(TextOf(Param("expected_state")));
    timeout_ = Seconds(NumberOf(Param("timeout_s")).value_or(0.0));
    pause_ = TextOf(Param("timeout_while_held")) != "count";
    // A status already met answers at once.
    if (const auto step = Judge(context.LatestFact(*fact_)))
      return *step;
    if (TimeLimitReached(context, timeout_, pause_))
      return TimedOut();
    return Pending();
  }
  LeafStep OnResult(LeafContext &, const el::Result &) override { return Pending(); }
  LeafStep OnOther(LeafContext &context, const RunEvent &event) override {
    if (const auto *frame = std::get_if<LinkFrame>(&event))
      if (const auto *fact = std::get_if<el::Fact>(&frame->frame);
          fact != nullptr && MakeFactKey(fact->fact, fact->subject) == *fact_) {
        // A status taken after the time ran out cannot report a late
        // success (`slow_read_cannot_report_late_success`).
        if (Elapsed(context, pause_) >= timeout_) {
          ClearDeadline();
          return TimedOut();
        }
        // Each fact in arrival order: a brief match is kept (D8).
        if (const auto step = Judge(&fact->value))
          return *step;
      }
    if (std::holds_alternative<DeadlineReached>(event) && TimeLimitReached(context, timeout_, pause_))
      return TimedOut();
    return Pending();
  }
  EndResult OnEnd(LeafContext &) override { return EndResult::Ended(); }

  /// OD-423: the statuses pushed during a Halt are disregarded; at the
  /// resume the latest status is judged (a state wait is a level wait).
  bool PausesWithHalt() const override { return true; }
  LeafStep ResumeAfterHalt(LeafContext &context) override {
    if (const auto step = Judge(context.LatestFact(*fact_)))
      return *step;
    return Pending();
  }

 private:
  [[nodiscard]] std::optional<LeafStep> Judge(const Object *status) {
    if (status == nullptr)
      return std::nullopt;
    auto scope = ScopeOf(*status);
    if (!scope.has_value())
      return Fail(Failure(codes::kGripperWaitSourceUnavailable,
                          "the gripper status omitted its command and source identity"));
    if (!scope_.has_value())
      scope_ = std::move(*scope);
    else if (*scope != *scope_)
      return Fail(Failure(codes::kGripperWaitStale, "The captured command or source was replaced."));
    const std::string state = CommandState(status);
    if (state.empty())
      return std::nullopt;
    if (services().waits != nullptr) {  // the read, for display
      Object observed{{"kind", Str("gripper")}, {"state", Str(state)}};
      if (const CanonicalValue *target = Param("target"); target != nullptr && target->is_object())
        if (const CanonicalValue *component = target->find_object_member("component_id");
            component != nullptr && component->is_string())
          observed.emplace_back("component_id", *component);
      services().waits->Observed(attempt_, std::move(observed));
    }
    if (state == expected_)
      return LeafStep::Succeeded();
    if (state == "failed")
      return Fail(Failure(codes::kGripperStatusNotMatched, "the gripper command failed"));
    return std::nullopt;
  }
  [[nodiscard]] LeafStep Pending() const {
    Wait wait = Wait::ForFact(*fact_);
    if (deadline().has_value())
      wait = wait.Or(Wait::Until(*deadline()));
    return LeafStep::Running(wait);
  }
  [[nodiscard]] static LeafStep TimedOut() {
    return Fail(Failure(codes::kGripperWaitTimeout, "the gripper did not reach the state within timeout_s"));
  }

  /// F18's scope members, in the runner's order (production_ports.py).
  [[nodiscard]] static std::optional<CanonicalValue::Array> ScopeOf(const Object &status) {
    CanonicalValue::Array scope;
    for (const char *member : {"command_id", "generation", "source_id", "source_revision", "source_epoch",
                               "active_control_configuration_id", "active_control_configuration_generation"}) {
      const CanonicalValue *value = Find(status, member);
      if (value == nullptr)
        return std::nullopt;
      scope.push_back(*value);
    }
    return scope;
  }

  std::optional<FactKey> fact_;
  std::optional<CanonicalValue::Array> scope_;
  std::string expected_;
  Nanoseconds timeout_{0};
  bool pause_{true};
};

/// `model.get_frame_pose` (production_ports.py invoke `frame_pose`): one
/// read; the pose written to `output_key` at the result.
class FramePoseAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    const CanonicalValue *target_ref = Param("target");
    auto target = binding().Target(target_ref != nullptr ? *target_ref : CanonicalValue());
    if (auto *failure = std::get_if<NodeFailure>(&target))
      return Fail(std::move(*failure));
    const CanonicalValue *frame = Param("frame");
    return SendAndWait(context, LinkId::kExecutionHost, Element("frames"), "query_target",
                       {{"query", Obj({{"schema_version", Str(kQuerySchema)},
                                       {"program_binding_id", Str(binding().program_binding_id())},
                                       {"target", std::get<TargetBinding>(target).reference},
                                       {"kind", Str("frame_pose")},
                                       {"frame", frame != nullptr ? *frame : CanonicalValue()}})}});
  }
  LeafStep OnResult(LeafContext &context, const el::Result &result) override {
    if (!result.ok())
      return Fail(RefusalOf(std::get<el::LinkError>(result.outcome)));
    const CanonicalValue *observation = Find(*ValueOf(result), "target_observation");
    const CanonicalValue *value =
        observation != nullptr && observation->is_object() ? observation->find_object_member("value") : nullptr;
    const CanonicalValue *position = value != nullptr && value->is_object() ? value->find_object_member("position_m") : nullptr;
    const CanonicalValue *orientation =
        value != nullptr && value->is_object() ? value->find_object_member("orientation") : nullptr;
    if (position == nullptr || orientation == nullptr || !position->is_object() || !orientation->is_object())
      return Fail(Failure(codes::kOwnerResultInvalid, "the frame pose answer is malformed"));
    const auto member = [](const CanonicalValue *object, const std::string_view name) {
      const CanonicalValue *found = object->find_object_member(name);
      return found != nullptr ? *found : CanonicalValue();
    };
    // The runner's shape: cell frame, position list, xyzw (not normalized).
    CanonicalValue pose = Obj(
        {{"frame_ref", Obj({{"kind", Str("cell_frame")}})},
         {"position_m", CanonicalValue(CanonicalValue::Array{member(position, "x_m"), member(position, "y_m"),
                                                             member(position, "z_m")})},
         {"orientation", Obj({{"xyzw", CanonicalValue(CanonicalValue::Array{
                                           member(orientation, "x"), member(orientation, "y"),
                                           member(orientation, "z"), member(orientation, "w")})}})}});
    return Finish(context, LeafStep::Succeeded(), {KeyWrite{TextOf(Param("output_key")), std::move(pose)}});
  }
};

// ---------------------------------------------------------------------------
// Scene (L2; contract §3.1 scene rows, §5.6; O14).
// ---------------------------------------------------------------------------

/// The attach's content identity (production_ports.py
/// `_carried_object_attachment_id`).
[[nodiscard]] std::string AttachmentId(const RunId run, const std::string &resource,
                                       const std::string &component, const std::string &target) {
  std::string bytes = std::to_string(run);
  for (const std::string *part : {&resource, &component, &target}) {
    bytes.push_back('\0');
    bytes += *part;
  }
  const std::string digest = content_identity::sha256_digest(bytes);  // "sha256:<hex>"
  return "carried-object:" + digest.substr(digest.find(':') + 1U);
}

/// The scene nodes: one `scene_commit` (add, upsert, remove, update pose,
/// attach, detach) or one `scene_pose_query` (get object pose). The
/// admission generation (F8) and the scene revision (F17) are the latest
/// pushed facts, not pre-reads. A commit completes by itself (E4, C).
class SceneAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    const CanonicalValue *resource = Param("scene_resource_id");
    const std::string resource_id = TextOf(resource);
    const Object *revision = context.LatestFact(SceneRevisionFactKey());
    const CanonicalValue *projection = revision != nullptr ? Find(*revision, "projection_revision") : nullptr;
    if (node_id() == "scene.get_object_pose") {
      // executable_node_resolver.py `FramedObjectPoseQuery` (399-440): the
      // Scene owner answers in the cell frame; any other declared frame is one
      // `frame_transform` query of the object's own frame on the `frames`
      // element.
      const CanonicalValue *frame = Param("frame");
      const bool cell_frame =
          frame == nullptr || frame->is_null() ||
          (frame->is_object() && frame->as_object().size() == 1U &&
           TextOf(frame->find_object_member("kind")) == "cell_frame");
      if (!cell_frame) {
        pose_via_frames_ = true;
        pose_frame_ = *frame;
        const CanonicalValue object_frame =
            Obj({{"kind", Str("scene_resource")}, {"scene_resource_id", Str(resource_id)}});
        auto source = binding().Frame(object_frame, "scene_resource_id");
        if (auto *failure = std::get_if<NodeFailure>(&source))
          return Fail(std::move(*failure));
        auto target = binding().Frame(*frame, "frame");
        if (auto *failure = std::get_if<NodeFailure>(&target))
          return Fail(std::move(*failure));
        const CanonicalValue identity =
            Obj({{"position_m", Obj({{"x_m", Num(0.0)}, {"y_m", Num(0.0)}, {"z_m", Num(0.0)}})},
                 {"orientation", Obj({{"x", Num(0.0)}, {"y", Num(0.0)}, {"z", Num(0.0)}, {"w", Num(1.0)}})}});
        return SendAndWait(
            context, LinkId::kExecutionHost, Element("frames"), "query_target",
            {{"query", Obj({{"schema_version", Str(kQuerySchema)},
                            {"program_binding_id", Str(binding().program_binding_id())},
                            {"kind", Str("frame_transform")},
                            {"pose", identity},
                            {"source_frame", std::move(std::get<CanonicalValue>(source))},
                            {"target_frame", std::move(std::get<CanonicalValue>(target))}})}});
      }
      if (projection == nullptr)
        return Fail(Failure(codes::kSceneProgramRequestFailed, "the scene revision has not been pushed yet"));
      pose_via_frames_ = false;
      pose_frame_ = Obj({{"kind", Str("cell_frame")}});
      // production_ports.py:6648-6651 & manager_daemon.cpp:1713-1721:
      // `scene_pose_query` takes exactly `expected_projection_revision` and
      // `scene_resource_ids`.
      return SendAndWait(context, LinkId::kManager, Element("scene"), "scene_pose_query",
                         {{"expected_projection_revision", *projection},
                          {"scene_resource_ids", CanonicalValue(CanonicalValue::Array{Str(resource_id)})}});
    }
    if (projection == nullptr)
      return Fail(Failure(codes::kSceneProgramRequestFailed, "the scene revision has not been pushed yet"));
    const Object &captured = binding().IntentIdentity();
    const auto crossed = [&](const std::string_view expected_name, const std::string_view actual_name) {
      const std::string expected = TextOf(Find(captured, expected_name));
      return !expected.empty() && (!projection->is_object() ||
                                   TextOf(projection->find_object_member(actual_name)) != expected);
    };
    if (crossed("expected_retained_bundle_id", "retained_bundle_id") ||
        crossed("expected_graph_revision", "graph_revision")) {
      return Fail(Failure(codes::kSceneProgramRequestFailed,
                          "logical-scene owner and captured Program deployment disagree"));
    }
    Object operation;
    std::string owner_api = "scene.transaction";
    if (node_id() == "scene.add_object" || node_id() == "scene.upsert_object" ||
        node_id() == "scene.update_object_pose") {
      const CanonicalValue *pose = Param("pose");
      auto placed = binding().ScenePose(pose != nullptr ? *pose : CanonicalValue(), "pose");
      if (auto *failure = std::get_if<NodeFailure>(&placed))
        return Fail(std::move(*failure));
      const Object &pose_and_frame = std::get<Object>(placed);
      const CanonicalValue *wire_pose = Find(pose_and_frame, "pose");
      const CanonicalValue *frame_ref = Find(pose_and_frame, "frame_ref");
      if (node_id() == "scene.update_object_pose") {
        operation = {{"kind", Str("update_object_pose")},
                     {"scene_resource_id", Str(resource_id)},
                     {"pose", wire_pose != nullptr ? *wire_pose : CanonicalValue()},
                     {"frame_ref", frame_ref != nullptr ? *frame_ref : CanonicalValue()},
                     {"provider_evidence", CanonicalValue()},
                     {"expected_attached", CanonicalValue()}};
      } else {
        const CanonicalValue *shape = Param("shape");
        auto wire_shape = binding().SceneShape(shape != nullptr ? *shape : CanonicalValue());
        if (auto *failure = std::get_if<NodeFailure>(&wire_shape))
          return Fail(std::move(*failure));
        operation = {{"kind", Str(node_id() == "scene.add_object" ? "add_object" : "upsert_object")},
                     {"scene_resource_id", Str(resource_id)},
                     {"shape", std::move(std::get<CanonicalValue>(wire_shape))},
                     {"pose", wire_pose != nullptr ? *wire_pose : CanonicalValue()},
                     {"frame_ref", frame_ref != nullptr ? *frame_ref : CanonicalValue()}};
      }
    } else if (node_id() == "scene.remove_object") {
      operation = {{"kind", Str("remove_object")}, {"scene_resource_id", Str(resource_id)}};
    } else if (node_id() == "scene.attach_carried_object") {
      owner_api = "scene.carried_attachment";
      auto attach = AttachOperation(context, resource_id);
      if (auto *failure = std::get_if<NodeFailure>(&attach))
        return Fail(std::move(*failure));
      operation = std::move(std::get<Object>(attach));
    } else {
      // Detach: the resource's unique attachment, from the attachments F17
      // carries at the revision the commit names (production_ports.py:6903-6945).
      owner_api = "scene.carried_attachment";
      auto detach = DetachOperation(*revision, resource_id);
      if (auto *failure = std::get_if<NodeFailure>(&detach))
        return Fail(std::move(*failure));
      operation = std::move(std::get<Object>(detach));
    }
    const Object *cell = context.LatestFact(CellFactKey());
    const CanonicalValue *generation = cell != nullptr ? Find(*cell, "admission_generation") : nullptr;
    Object body{{"request_context", Obj({{"request_key", Str(minter().Next())},
                                         {"source_label", Str("manyforge.behavior.program_scene")}})},
                {"attribution", Obj({{"assurance", Str("unverified")},
                                     {"principal_id", CanonicalValue()},
                                     {"transport", Str("http")}})},
                {"expected_projection_revision", *projection},
                {"operation", Obj(std::move(operation))},
                {"expected_admission_generation", generation != nullptr ? *generation : CanonicalValue()},
                {"program_reset_scene_authorization", CanonicalValue()}};
    if (services().evidence != nullptr)
      if (auto evidence = services().evidence->ProgramNodeEvidence(attempt_, owner_api))
        body.emplace_back("program_node_evidence", Obj(std::move(*evidence)));
    return SendAndWait(context, LinkId::kManager, Element("scene"), "scene_commit",
                       {{"transaction", Obj(std::move(body))}});
  }

  LeafStep OnResult(LeafContext &context, const el::Result &result) override {
    if (!result.ok()) {
      const auto &error = std::get<el::LinkError>(result.outcome);
      if (HeldBeforeAdmission(error.code))
        return LeafStep::NotStarted(RefusalOf(error));
      if (node_id() != "scene.get_object_pose") {
        const std::string status = TextOf(Find(error.details, "projection_status"));
        if ((status == "not_attempted" || status == "rejected_rollback_proven") &&
            HeldBeforeAdmission(TextOf(Find(error.details, "reason"))))
          return LeafStep::NotStarted(RefusalOf(error));
        return Fail(CommitRefusal(error));
      }
      NodeFailure failure = RefusalOf(error);
      if (pose_via_frames_ && failure.code.empty())
        failure.code = std::string(codes::kFrameTransformFailed);
      return Fail(std::move(failure));
    }
    if (node_id() != "scene.get_object_pose")
      return LeafStep::Succeeded();
    const Object &value = *ValueOf(result);
    if (pose_via_frames_) {
      const CanonicalValue *observation = Find(value, "target_observation");
      const CanonicalValue *pose =
          observation != nullptr && observation->is_object() ? observation->find_object_member("value") : nullptr;
      const CanonicalValue *position = pose != nullptr && pose->is_object() ? pose->find_object_member("position_m") : nullptr;
      const CanonicalValue *orientation =
          pose != nullptr && pose->is_object() ? pose->find_object_member("orientation") : nullptr;
      if (position == nullptr || orientation == nullptr || !position->is_object() || !orientation->is_object())
        return Fail(Failure(codes::kFrameTransformFailed, "the frame transform answer is malformed"));
      const auto number = [](const CanonicalValue *object, const std::string_view name) {
        return NumberOf(object->find_object_member(name)).value_or(std::nan(""));
      };
      auto unit = NormalizeQuaternion({number(orientation, "x"), number(orientation, "y"),
                                       number(orientation, "z"), number(orientation, "w")});
      const std::array<double, 3> xyz{number(position, "x_m"), number(position, "y_m"),
                                      number(position, "z_m")};
      if (std::holds_alternative<std::string>(unit) || !std::isfinite(xyz[0]) ||
          !std::isfinite(xyz[1]) || !std::isfinite(xyz[2]))
        return Fail(Failure(codes::kFrameTransformFailed, "the frame transform answer is malformed"));
      const auto &q = std::get<Quaternion>(unit);
      CanonicalValue expressed = Obj(
          {{"frame_ref", pose_frame_},
           {"position_m", CanonicalValue(CanonicalValue::Array{Num(xyz[0]), Num(xyz[1]), Num(xyz[2])})},
           {"orientation",
            Obj({{"xyzw", CanonicalValue(CanonicalValue::Array{Num(q[0]), Num(q[1]), Num(q[2]), Num(q[3])})}})}});
      return Finish(context, LeafStep::Succeeded(), {KeyWrite{TextOf(Param("output_key")), std::move(expressed)}});
    }
    // manager_daemon.cpp `ScenePoseResponse` (2008-2026):
    // `{poses: [{scene_resource_id, pose_in_cell: {position_m: {x,y,z}, orientation_xyzw: [x,y,z,w]}}],
    //   projection_revision: ...}` (production_ports.py:6657-6684).
    const CanonicalValue *poses = Find(value, "poses");
    if (poses == nullptr || !poses->is_array() || poses->as_array().size() != 1U ||
        !poses->as_array().front().is_object())
      return Fail(Failure(codes::kSceneProgramRequestFailed, "the scene object has no pose"));
    const CanonicalValue &row = poses->as_array().front();
    if (TextOf(row.find_object_member("scene_resource_id")) != TextOf(Param("scene_resource_id")))
      return Fail(Failure(codes::kSceneProgramRequestFailed, "scene pose reply named another resource"));
    const CanonicalValue *pose_in_cell = row.find_object_member("pose_in_cell");
    const CanonicalValue *position =
        pose_in_cell != nullptr && pose_in_cell->is_object() ? pose_in_cell->find_object_member("position_m") : nullptr;
    const CanonicalValue *orientation =
        pose_in_cell != nullptr && pose_in_cell->is_object() ? pose_in_cell->find_object_member("orientation_xyzw") : nullptr;
    if (position == nullptr || !position->is_object() || orientation == nullptr || !orientation->is_array() ||
        orientation->as_array().size() != 4U)
      return Fail(Failure(codes::kSceneProgramRequestFailed, "the scene object pose is malformed"));
    const auto number = [](const CanonicalValue *object, const std::string_view name) {
      return NumberOf(object->find_object_member(name)).value_or(std::nan(""));
    };
    const auto &q_arr = orientation->as_array();
    auto unit = NormalizeQuaternion({NumberOf(&q_arr[0]).value_or(std::nan("")),
                                     NumberOf(&q_arr[1]).value_or(std::nan("")),
                                     NumberOf(&q_arr[2]).value_or(std::nan("")),
                                     NumberOf(&q_arr[3]).value_or(std::nan(""))});
    const std::array<double, 3> xyz{number(position, "x"), number(position, "y"), number(position, "z")};
    if (std::holds_alternative<std::string>(unit) || !std::isfinite(xyz[0]) ||
        !std::isfinite(xyz[1]) || !std::isfinite(xyz[2]))
      return Fail(Failure(codes::kSceneProgramRequestFailed, "the scene object pose is malformed"));
    const auto &q = std::get<Quaternion>(unit);
    CanonicalValue expressed = Obj(
        {{"frame_ref", Obj({{"kind", Str("cell_frame")}})},
         {"position_m", CanonicalValue(CanonicalValue::Array{Num(xyz[0]), Num(xyz[1]), Num(xyz[2])})},
         {"orientation",
          Obj({{"xyzw", CanonicalValue(CanonicalValue::Array{Num(q[0]), Num(q[1]), Num(q[2]), Num(q[3])})}})}});
    return Finish(context, LeafStep::Succeeded(), {KeyWrite{TextOf(Param("output_key")), std::move(expressed)}});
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
  /// production_ports.py `_scene_result` / `_send_commit`: only a refusal
  /// the owner proved without effect (projection status `not_attempted` or
  /// `rejected_rollback_proven`, carried in the refusal's details by the
  /// Manager's reply) keeps the owner's code. Any other refusal (an
  /// uncertain projection, a transport or request failure) leaves the
  /// outcome unknown: `scene_program_request_failed`, its typed cause the
  /// reason, as a lost reply.
  [[nodiscard]] static NodeFailure CommitRefusal(const el::LinkError &error) {
    const std::string status = TextOf(Find(error.details, "projection_status"));
    Object details;
    for (const auto &[name, value] : error.details)
      if (name != "projection_status")
        details.emplace_back(name, value);
    if (status == "not_attempted" || status == "rejected_rollback_proven")
      return NodeFailure{error.code, error.message, std::move(details), error.producer};
    return Failure(codes::kSceneProgramRequestFailed,
                   "Scene transaction delivery/outcome is unconfirmed: " + error.code,
                   {{"outcome", Str("unknown")}, {"reason", Str(error.code)}});
  }

  std::variant<Object, NodeFailure> DetachOperation(const Object &revision, const std::string &resource_id) {
    const CanonicalValue *target_ref = Param("target");
    auto target_found = binding().Target(target_ref != nullptr ? *target_ref : CanonicalValue());
    if (auto *failure = std::get_if<NodeFailure>(&target_found))
      return std::move(*failure);
    const auto &target = std::get<TargetBinding>(target_found);
    const CanonicalValue *attachments = Find(revision, "attachments");
    const CanonicalValue *match = nullptr;
    std::size_t matches = 0U;
    if (attachments != nullptr && attachments->is_array())
      for (const auto &row : attachments->as_array())
        if (row.is_object() && TextOf(row.find_object_member("scene_resource_id")) == resource_id) {
          match = &row;
          ++matches;
        }
    if (matches != 1U)
      return Unbound("scene resource has no unique carried-object attachment");
    if (TextOf(match->find_object_member("controllable_component_id")) != target.component_id ||
        TextOf(match->find_object_member("command_target_id")) != target.command_target_id)
      return Unbound("carried-object attachment belongs to another target");
    const std::string id = TextOf(match->find_object_member("carried_object_attachment_id"));
    const std::string attachment_revision = TextOf(match->find_object_member("carried_object_attachment_revision"));
    if (id.empty() || attachment_revision.empty())
      return Unbound("carried-object attachment has no identity");
    return Object{{"kind", Str("detach_carried_object_at_current_pose")},
                  {"carried_object_attachment_id", Str(id)},
                  {"expected_carried_object_attachment_revision", Str(attachment_revision)},
                  {"expected_scene_resource_id", Str(resource_id)},
                  {"expected_controllable_component_id", Str(target.component_id)},
                  {"expected_command_target_id", Str(target.command_target_id)}};
  }

  /// The attach operation; with the carrier frame `active_tcp` the holder
  /// frame is the latest pushed active-TCP fact's (F7, O14).
  std::variant<Object, NodeFailure> AttachOperation(LeafContext &context, const std::string &resource_id) {
    const CanonicalValue *target_ref = Param("target");
    auto target_found = binding().Target(target_ref != nullptr ? *target_ref : CanonicalValue());
    if (auto *failure = std::get_if<NodeFailure>(&target_found))
      return std::move(*failure);
    const auto &target = std::get<TargetBinding>(target_found);
    const CanonicalValue *selector = Param("carrier_frame");
    const CanonicalValue *explicit_frame = Param("carrier_frame_ref");
    if ((selector != nullptr) == (explicit_frame != nullptr))
      return Unbound("requires exactly one carrier frame selector");
    CanonicalValue frame;
    if (selector != nullptr) {
      if (!selector->is_object() || selector->as_object().size() != 1U ||
          TextOf(selector->find_object_member("kind")) != "active_tcp")
        return Unbound("invalid carrier frame selector");
      const Object *tcp = context.LatestFact(ActiveTcpFactKey(target.component_id));
      const CanonicalValue *entry = tcp != nullptr ? Find(*tcp, "entry") : nullptr;
      const CanonicalValue *holder =
          entry != nullptr && entry->is_object() ? entry->find_object_member("frame") : nullptr;
      if (holder == nullptr || !holder->is_object())
        return Unbound("the robot has no active TCP to hold the object");
      // TODO(S1.6): the entry's frame members are {component_id, frame_id},
      // as `resolve_attach_active_tcp` answered.
      frame = *holder;
    } else {
      frame = *explicit_frame;
    }
    const CanonicalValue *bodies = Param("touch_bodies");
    auto carrier = binding().Carrier(target, frame, explicit_frame != nullptr,
                                     bodies != nullptr ? *bodies : CanonicalValue());
    if (auto *failure = std::get_if<NodeFailure>(&carrier))
      return std::move(*failure);
    const auto &resolved = std::get<CarrierResolution>(carrier);
    CanonicalValue::Array roles;
    for (const auto &role : resolved.touch_body_roles)
      roles.push_back(Str(role));
    Object operation{
        {"kind", Str("attach_carried_object")},
        {"carried_object_attachment_id",
         Str(AttachmentId(attempt_.program_run_id, resource_id, target.component_id, target.command_target_id))},
        {"scene_resource_id", Str(resource_id)},
        {"controllable_component_id", Str(target.component_id)},
        {"command_target_id", Str(target.command_target_id)},
        {"frame_role_id", Str(resolved.frame_role_id)},
        {"touch_body_roles", CanonicalValue(std::move(roles))},
        {"expected_component_attachment_revisions", CanonicalValue(CanonicalValue::Array{})}};
    if (!resolved.own)
      operation.emplace_back("carrier_component_id", Str(resolved.carrier_component_id));
    // on_grasp_lost only when it differs from the defaults (R24, kept).
    if (const CanonicalValue *lost = Param("on_grasp_lost"); lost != nullptr && lost->is_object()) {
      const CanonicalValue defaults = Obj({{"raise_alarm", Bool(true)},
                                           {"stop_motion", Bool(true)},
                                           {"set_key", CanonicalValue()},
                                           {"detach", Bool(true)}});
      Object merged = defaults.as_object();
      for (const auto &[name, value] : lost->as_object())
        for (auto &[known, slot] : merged)
          if (known == name)
            slot = value;
      if (!(Obj(merged) == defaults))
        operation.emplace_back("on_grasp_lost", Obj(std::move(merged)));
    }
    if (Param("grasp_lost_translation_m") != nullptr || Param("grasp_lost_rotation_rad") != nullptr) {
      const CanonicalValue *t = Param("grasp_lost_translation_m");
      const CanonicalValue *r = Param("grasp_lost_rotation_rad");
      operation.emplace_back("grasp_lost_bound",
                             Obj({{"translation_m", t != nullptr ? *t : CanonicalValue()},
                                  {"rotation_rad", r != nullptr ? *r : CanonicalValue()}}));
    }
    return operation;
  }

  bool pose_via_frames_{false};
  CanonicalValue pose_frame_;
};

// ---------------------------------------------------------------------------
// Motion, Set TCP, gripper command (robot and gripper elements).
// ---------------------------------------------------------------------------

constexpr std::array<std::string_view, 2> kRetryCauses{"planning_no_effect", "collision_stop_nominal"};

[[nodiscard]] bool IsInterruptMotion(const std::string_view node_id) {
  return node_id == "motion.move_until_signal" || node_id == "motion.probe_search";
}

/// production_ports.py `_motion_spec`.
[[nodiscard]] std::variant<CanonicalValue, NodeFailure> MotionSpec(const std::string &node_id, const Object &p) {
  const auto get = [&](const std::string_view name) {
    const CanonicalValue *value = Find(p, name);
    return value != nullptr ? *value : CanonicalValue();
  };
  const auto steps = [&](Object &motion) {
    for (const std::string_view name : {"max_translation_step_m", "max_rotation_step_rad", "max_angular_speed_rad_s",
                                        "max_linear_acceleration_mps2", "max_angular_acceleration_rad_s2"})
      motion.emplace_back(std::string(name), get(name));
    if (const CanonicalValue *timing = Find(p, "cartesian_timing"); timing != nullptr && !timing->is_null())
      motion.emplace_back("speed_mode", *timing);
  };
  if (node_id == "motion.move_to_joint_target") {
    const CanonicalValue *goals = Find(p, "goal");
    if (goals == nullptr || !goals->is_array())
      return Unbound("goal must be a list");
    CanonicalValue::Array names;
    CanonicalValue::Array positions;
    for (const auto &goal : goals->as_array()) {
      if (!goal.is_object())
        return Unbound("goal entries must be objects");
      const CanonicalValue *name = goal.find_object_member("joint_name");
      const CanonicalValue *position = goal.find_object_member("position_rad");
      if (name == nullptr || !name->is_string() || position == nullptr || !position->is_number())
        return Unbound("goal entries need joint_name and position_rad");
      names.push_back(*name);
      positions.push_back(*position);
    }
    return Obj({{"kind", Str("joint_goal")},
                {"joint_names", CanonicalValue(std::move(names))},
                {"positions_rad", CanonicalValue(std::move(positions))}});
  }
  if (node_id == "motion.follow_cartesian_path") {
    const CanonicalValue *path = Find(p, "path");
    if (path == nullptr || !path->is_array())
      return Unbound("path must be a list");
    CanonicalValue::Array waypoints;
    CanonicalValue::Array radii;
    for (const auto &waypoint : path->as_array()) {
      auto wire = WirePose(waypoint);
      if (auto *problem = std::get_if<std::string>(&wire))
        return Unbound("path: " + *problem);
      waypoints.push_back(std::move(std::get<CanonicalValue>(wire)));
      const CanonicalValue *own = waypoint.find_object_member("blend_radius_m");
      radii.push_back(own != nullptr ? *own : get("blend_radius_m"));
    }
    Object motion{{"kind", Str("cartesian_path")}, {"waypoints", CanonicalValue(std::move(waypoints))}};
    steps(motion);
    motion.emplace_back("fallback_policy", get("fallback_policy"));
    motion.emplace_back("blend_radii_m", CanonicalValue(std::move(radii)));
    return Obj(std::move(motion));
  }
  // move_to_pose and the interrupt moves: a pose goal.
  const CanonicalValue *goal = Find(p, "goal");
  auto wire = WirePose(goal != nullptr ? *goal : CanonicalValue());
  if (auto *problem = std::get_if<std::string>(&wire))
    return Unbound("goal: " + *problem);
  Object motion{{"kind", Str("pose_goal")}, {"goal", std::move(std::get<CanonicalValue>(wire))}};
  const std::string type = Find(p, "motion_type") != nullptr ? TextOf(Find(p, "motion_type")) : "joint";
  if (type == "linear") {
    motion.emplace_back("motion_type", Str("linear"));
    steps(motion);
  } else if (type != "joint") {
    return Unbound("pose motion_type is unsupported");
  }
  return Obj(std::move(motion));
}

/// program.py `_IDENTIFIER_RE` (`^[a-z][a-z0-9_.-]*$`) or, `catalog`,
/// `_CATALOG_IDENTIFIER_RE` (`^[A-Za-z0-9][A-Za-z0-9_.-]*$`), at most 128.
[[nodiscard]] bool SelectorIdentifier(const CanonicalValue *value, const bool catalog) {
  if (value == nullptr || !value->is_string())
    return false;
  const std::string &text = value->as_string();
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

/// program.py `_program_closed`: the closed object's missing, then unknown
/// fields, in its message form (`['a', 'b']`).
[[nodiscard]] std::optional<NodeFailure> SelectorClosed(const Object &value, const std::set<std::string> &required,
                                                        const std::string &path) {
  std::vector<std::string> missing;
  std::vector<std::string> unknown;
  for (const auto &name : required)
    if (Find(value, name) == nullptr)
      missing.push_back(name);
  for (const auto &[name, member] : value)
    if (!required.contains(name))
      unknown.push_back(name);
  std::sort(unknown.begin(), unknown.end());
  const auto listed = [](const std::vector<std::string> &names) {
    std::string text = "[";
    for (std::size_t i = 0; i < names.size(); ++i)
      text += (i == 0 ? "'" : ", '") + names[i] + "'";
    return text + "]";
  };
  if (!missing.empty())
    return Unbound(path + ": is missing required fields " + listed(missing));
  if (!unknown.empty())
    return Unbound(path + ": contains unknown fields " + listed(unknown));
  return std::nullopt;
}

/// program.py `motion_tcp_selection(direct_references=True)`, the strict
/// selector check the runner made on the frozen selector at the Start.
[[nodiscard]] std::optional<NodeFailure> CheckTcpSelector(const CanonicalValue &selector) {
  const std::string path = "parameters.tcp_endpoint";
  if (!selector.is_object())
    return Unbound(path + ": must be a mapping");
  const Object &value = selector.as_object();
  const std::string kind = TextOf(Find(value, "kind"));
  static const std::map<std::string, std::set<std::string>> kFields{
      {"current", {"kind"}}, {"default_of_target", {"kind", "target"}}, {"entry", {"kind", "target", "frame"}}};
  const auto fields = kFields.find(kind);
  if (fields == kFields.end())
    return Unbound(path + ".kind: has an unsupported TCP selector kind");
  if (auto failure = SelectorClosed(value, fields->second, path))
    return failure;
  for (const auto &name : fields->second) {
    if (name == "kind")
      continue;
    const std::string field_path = path + "." + name;
    const std::string member = name == "target" ? "command_target_id" : "frame_id";
    const CanonicalValue *row = Find(value, name);
    if (!row->is_object())
      return Unbound(field_path + ": must be a mapping");
    if (auto failure = SelectorClosed(row->as_object(), {"component_id", member}, field_path))
      return failure;
    if (!SelectorIdentifier(Find(row->as_object(), "component_id"), false))
      return Unbound(field_path + ".component_id: must be a Deployment component ID");
    if (!SelectorIdentifier(Find(row->as_object(), member), true))
      return Unbound(field_path + "." + member + ": must be a catalog feature ID");
  }
  return std::nullopt;
}

/// production_ports.py `_tcp_selector_payload`: `current` is the attempt's
/// active TCP (the derived key's snapshot value). An absent selector is
/// `current`, as the runner defaulted it; a present one is checked first.
[[nodiscard]] std::variant<CanonicalValue, NodeFailure> TcpSelector(const CanonicalValue *selector,
                                                                    const CanonicalValue *active_tcp) {
  if (selector != nullptr)
    if (auto failure = CheckTcpSelector(*selector))
      return std::move(*failure);
  const std::string kind = selector != nullptr ? TextOf(selector->find_object_member("kind")) : std::string("current");
  if (kind == "current") {
    if (active_tcp == nullptr || !active_tcp->is_object())
      return Unbound("the active TCP has no value");
    const CanonicalValue *target = active_tcp->find_object_member("target");
    const CanonicalValue *frame = active_tcp->find_object_member("frame");
    if (target == nullptr || frame == nullptr || active_tcp->as_object().size() != 2U)
      return Unbound("active TCP has invalid entry shape");
    return Obj({{"kind", Str("entry")}, {"target", *target}, {"frame", *frame}});
  }
  return *selector;
}

/// The motion kinds (v2_owner.py MotionTaskAdapter and
/// InterruptMotionTaskAdapter; production_ports.py
/// `program_motion_participant`): one `submit`, opened (E4, O). Kept: the
/// outcome mapping (preempted, superseded, refused_by_priority by
/// `preempted_result`), automatic retries (R6) and `node_outcome`. New:
/// held before admission is not started (E4), `stopped_by_earlier_failure`
/// (A2, D33), the stop pose of the interrupt moves written to `stop_pose_key`
/// (D27). The authored planning and execution timeouts travel in the payload
/// and count from this Start (R7).
class MotionAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    // `node_outcome` is `none` at each new attempt (S2.2 ResetNodeOutcome).
    if (auto failure = ResetOutcome())
      return Fail(std::move(*failure));
    auto built = Payload();
    if (auto *failure = std::get_if<NodeFailure>(&built))
      return Fail(std::move(*failure));
    payload_ = std::move(std::get<CanonicalValue>(built));
    return Submit(context);
  }

  LeafStep OnResult(LeafContext &context, const el::Result &result) override {
    if (step_ == Step::kClosingForRetry)
      return AfterRetryClose(context, result);
    if (step_ == Step::kCheckingAttention)
      return AfterAttention(context, result);
    if (step_ == Step::kClosingForInterrupt)
      return AfterInterruptClose(context, result);
    if (step_ == Step::kDrainingInterruption)
      return std::move(*drained_interruption_);
    if (!result.ok()) {
      const auto &error = std::get<el::LinkError>(result.outcome);
      if (HeldBeforeAdmission(error.code))
        return LeafStep::NotStarted(RefusalOf(error));
      if (error.code == codes::kRefusedByPriority) {
        // v2_owner.py `_on_priority_refusal`: refused at Execute (no effect
        // started), it ends like a preempted node: `preempted_result`
        // decides, never held, never retried. The failure names the winner
        // as the Kernel reported it (production_ports.py
        // `a_newcomer_refused_by_priority_names_the_winner`).
        if (TextOf(Param("preempted_result")) == "success")
          return Outcome(context, LeafStep::Succeeded(), "refused_by_priority");
        Object winner;
        for (const std::string_view name : {"winner_operation_id", "winner_node_instance_id", "winner_node_attempt_id"})
          if (const CanonicalValue *value = Find(error.details, name))
            winner.emplace_back(std::string(name), *value);
        std::string node = TextOf(Find(error.details, "winner_node_instance_id"));
        if (node.empty())
          node = "unknown";
        return Outcome(context,
                       Fail(Failure(codes::kRefusedByPriority,
                                    "refused by the higher-priority motion of node " + node, std::move(winner))),
                       "refused_by_priority");
      }
      if (error.code == codes::kRuleHolds || error.code == "cartesian_path_moving_takeover_refused" ||
          error.code == codes::kEngineLinkCapacityExceeded || error.code == "io_device_stalled" ||
          error.code == codes::kMockSimulationRefused)
        return Outcome(context, Fail(RefusalOf(error)), "failed");
      // A transport failure is no refusal (kernel_client.py `execute`: a code
      // in EXECUTION_TRANSPORT_FAILURE_CODES is raised as is, and
      // production_ports.py 2675-2710 records the start as a failed task
      // `operation_admission_outcome_unknown`, the error's text its message).
      if (error.code == "execution_owner_unavailable" || error.code == "execution_command_transport_failure" ||
          error.code == "execution_command_response_invalid")
        return Outcome(context, Fail(Failure("operation_admission_outcome_unknown", error.message)), "failed");
      // Other admission refusals (kernel_client.py 652
      // KernelOperationAdmissionRejectedError, re-raised by production_ports.py
      // 2663-2675): the runner's `owner_request_failed` with the host's own
      // details unchanged (v2_owner.py 1729-1730 `_record_owner_error`,
      // 299-306; failure_details.py 144 `exception_failure_details`); the
      // host's code is not a member.
      NodeFailure failure = RefusalOf(error);
      failure.code = std::string(codes::kOwnerRequestFailed);
      return Outcome(context, Fail(std::move(failure)), "failed");
    }
    const Object &value = *ValueOf(result);
    const std::string outcome = TextOf(Find(value, "outcome"));
    if (outcome == "held_before_admission")
      return LeafStep::NotStarted(Failure(codes::kProgramNodeStopFenceActive, "held before admission"));
    // interrupt_outcome.py: a trip the Kernel contained leaves the operation
    // stopped; the rule's outcome (`ended_by` condition, end_reached or a
    // failed rule) is the node's result, before any Stop handling.
    if (IsInterruptMotion(node_id())) {
      const std::string ended_by = TextOf(Find(value, "ended_by"));
      if (ended_by == "condition" || ended_by == "end_reached" || ended_by == "rule_failed")
        return InterruptResult(context, value, outcome);
      // A trip contained beyond the rule's threshold: the Kernel keeps the
      // row Stopped with its error (motion_interrupt_backend_stop_failed,
      // resource_addressed_kernel_io_rules.cpp), so the host reports
      // `interrupted` without an `ended_by`. It is the rule's failed
      // containment (interrupt_outcome.py: `motion_interrupt_stop_failed`),
      // never an operator hold.
      const CanonicalValue *error = Find(value, "terminal_error");
      if (outcome == "interrupted" && ended_by.empty() && error != nullptr && error->is_object() &&
          TextOf(error->find_object_member("code")) == codes::kMotionInterruptBackendStopFailed) {
        Object failed = value;
        std::erase_if(failed, [](const auto &member) { return member.first == "ended_by"; });
        failed.emplace_back("ended_by", Str("rule_failed"));
        return InterruptResult(context, failed, outcome);
      }
    }
    if (outcome == "interrupted")
      return FinishInterruption(context, value);
    if (outcome == "stopped_by_earlier_failure") {
      const CanonicalValue *caused_by = Find(value, "caused_by");
      return LeafStep::StoppedByEarlierFailure(
          Failure(codes::kStoppedByEarlierFailure, "stopped because an earlier node failed",
                  {{"caused_by", caused_by != nullptr ? *caused_by : CanonicalValue()}}));
    }
    if (outcome == "preempted" || outcome == "superseded" || outcome == "refused_by_priority") {
      const std::string code = outcome == "preempted"    ? std::string(codes::kMotionPreempted)
                               : outcome == "superseded" ? std::string(codes::kMotionSuperseded)
                                                         : std::string(codes::kRefusedByPriority);
      // `preempted_result` decides; never held, never retried.
      if (TextOf(Param("preempted_result")) == "success")
        return Outcome(context, LeafStep::Succeeded(), outcome);
      // The failure names the operation that won (production_ports.py
      // `a_newcomer_refused_by_priority_names_the_winner`) when the result
      // carries it.
      Object details;
      for (const std::string_view name : {"by", "winner"})
        if (const CanonicalValue *winner = Find(value, name); winner != nullptr && !winner->is_null())
          details.emplace_back(std::string(name), *winner);
      return Outcome(context, Fail(Failure(code, "the motion was " + outcome, std::move(details))), outcome);
    }
    if (IsInterruptMotion(node_id()))
      return InterruptResult(context, value, outcome);
    if (outcome == "succeeded") {
      Acknowledge(context, value);
      return Outcome(context, LeafStep::Succeeded(), "completed");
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
    if (HasRetryBudget() && !FailureDecidable() && request().has_value() &&
        Find(value, "operation") != nullptr) {
      failed_ = value;
      step_ = Step::kWaitingAssessment;
      return LeafStep::Running(Wait::ForRequest(*request()));
    }
    return DecideFailure(context, value);
  }

  LeafStep FinishInterruption(LeafContext &context, const Object &value) {
    if (!IsInterruptMotion(node_id()) && request().has_value()) {
      // A motion its parent ended (v2_owner.py `drain_invalidated`,
      // 1909-1980, with `_close_decidable` 560-640): it waits, resident, until
      // the Kernel's current assessment of THIS stopped execution decides
      // its closure (close permission, a settled status, intervention
      // evidence) or a read shows it retired; until then the next branch
      // must not use the participant.
      const Object *fact = RequestFact(el::kFactOperationAssessment);
      const bool retired = fact != nullptr && BoolOf(Find(*fact, "resident")) == std::optional<bool>(false);
      // v2_owner.py `_settle` / `_await_settled_assessment`: a result that
      // names a resident operation waits until the Kernel's assessment of
      // THIS stopped execution is decided. Its class is read only then: the
      // Kernel first classes every Stopped operation an operator hold and
      // reclassifies a Program-requested Stop once its attribution settles
      // (resource_addressed_kernel_status.cpp 735-741), so an early class
      // cannot decide. An ended child then closes (D4); any other node
      // returns its result and the run owner records the Stop (E12).
      const auto named = OperationSnapshotFromFacts(request()->request_id, fact, &value);
      const bool resident_named = named.has_value() && named->resident != std::optional<bool>(false);
      if (!retired && (ending() || resident_named)) {
        const Object *current = CurrentInterruptedAssessment();
        const bool close = current != nullptr && BoolOf(Find(*current, "eligible_close")).value_or(false);
        const std::string status = current != nullptr ? TextOf(Find(*current, "status")) : std::string();
        const bool settled = status == "retry_ready" || status == "action_required" || status == "reset_required";
        if (!close && !settled && !InterventionEvidence(fact)) {
          pending_ordinary_stop_ = value;
          step_ = Step::kWaitingAssessment;
          return LeafStep::Running(Wait::ForRequest(*request()));
        }
        // Decided: an operator hold stays resident for its Resume; an ended
        // child (drain_invalidated) and a Program-requested Stop, fault or
        // collision (`_fail_to_tree`: the run owner records its failure) are
        // closed when closable, unless the node's own `pause_for_operator`
        // holds the failed operation live; the node ends only once the close
        // answers, so the next branch may use the same participant.
        const bool operator_hold =
            current != nullptr && TextOf(Find(*current, "recovery_class")) == "ordinary_operator_stop";
        const bool program_stop = !ending() && !operator_hold;
        const NodeFailure reason =
            InterruptedReason(&value, "the motion was stopped", RequestFact(el::kFactOperationAssessment));
        LeafStep final_step = LeafStep::Interrupted(reason);
        if (close && (ending() || (program_stop && !capture_.holds_failure))) {
          Object members = CloseMembers(value);
          ForgetRequest();
          step_ = Step::kDrainingInterruption;
          auto sent = SendAndWait(context, LinkId::kExecutionHost, TargetElement("robot", *target_),
                                  "apply_operation_recovery", std::move(members));
          if (!sent.running())
            return final_step;  // An impossible close leaves the operation for Reset.
          drained_interruption_ = std::move(final_step);
          return sent;
        }
      }
    }
    if (ending() && IsInterruptMotion(node_id())) {
      if (Assessment() == nullptr)
        Acknowledge(context, value);
      else if (CloseEligible())
        AfterResult(context, LinkId::kExecutionHost, TargetElement("robot", *target_),
                    "apply_operation_recovery", CloseMembers(value));
    }
    return LeafStep::Interrupted(
        InterruptedReason(&value, "the motion was stopped", RequestFact(el::kFactOperationAssessment)));
  }

  LeafStep OnRequestFact(LeafContext &context, const el::Fact &fact) override {
    if (pending_ordinary_stop_.has_value() && fact.fact == el::kFactOperationAssessment) {
      Object value = std::move(*pending_ordinary_stop_);
      pending_ordinary_stop_.reset();
      step_ = Step::kSubmitted;
      return FinishInterruption(context, value);
    }
    if (step_ == Step::kWaitingParticipantStops && fact.fact == el::kFactOperationAssessment &&
        pending_interrupt_.has_value() && !InterruptStopPending(InterruptOperation(*pending_interrupt_))) {
      step_ = Step::kSubmitted;
      Object interrupt = std::move(*pending_interrupt_);
      std::string outcome = std::move(pending_interrupt_outcome_);
      pending_interrupt_.reset();
      pending_interrupt_outcome_.clear();
      return InterruptResult(context, interrupt, outcome);
    }
    if (step_ == Step::kWaitingAssessment && fact.fact == el::kFactOperationAssessment &&
        (failed_.has_value() ? FailureDecidable() : AssessmentSettled())) {
      step_ = Step::kSubmitted;
      if (pending_interrupt_.has_value()) {
        Object interrupt = std::move(*pending_interrupt_);
        std::string outcome = std::move(pending_interrupt_outcome_);
        pending_interrupt_.reset();
        pending_interrupt_outcome_.clear();
        return InterruptResult(context, interrupt, outcome);
      }
      if (failed_.has_value()) {
        Object failure = std::move(*failed_);
        failed_.reset();
        return DecideFailure(context, failure);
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
      return SendAndWait(
          context, LinkId::kExecutionHost, Element("run"), "check_program_node_motion_attention",
          {{"request",
            Obj({{"schema_version", Str("manyforge.program_node_motion_attention_check.v2")},
                 {"program_run_id", Count(attempt_.program_run_id)},
                 {"node_instance_id", Str(attempt_.node_instance_id)},
                 {"request_context",
                  Obj({{"request_key",
                        Str(NodeKey(KeyPhase::kAutomaticRetry, static_cast<std::uint8_t>(retries_used_)))},
                       {"source_label", Str("program_recovery_control")}})}})}});
    }
    return Waiting();
  }

  EndResult OnEnd(LeafContext &context) override {
    if (pending_ordinary_stop_.has_value())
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
  /// The operation's state as the request's last pushed F4 shows it is not
  /// active (production_ports.py `_observation(pushed=True)`, `_cancel`).
  [[nodiscard]] bool PushedTerminal() const {
    const auto snapshot = OperationSnapshotFromFacts(request()->request_id, RequestFact(el::kFactOperationAssessment),
                                                     nullptr);
    return snapshot.has_value() && snapshot->state != OperationState::kActive;
  }

  /// `node_outcome` is `none` again at each new attempt and each retry
  /// (S2.2 ResetNodeOutcome; v2_owner.py:2553-2569).
  [[nodiscard]] std::optional<NodeFailure> ResetOutcome() {
    auto reset = store().ResetNodeOutcome(attempt_.node_instance_id);
    if (auto *refused = std::get_if<TypedError>(&reset)) {
      // v2_owner.py: the rejected outcome write is the owner's output
      // rejection (`a_rejected_outcome_write_fails_the_node`); the store's
      // code is its cause.
      NodeFailure failure(*refused);
      failure.details.emplace_back("cause_code", Str(failure.code));
      failure.code = std::string(codes::kOwnerOutputRejected);
      return failure;
    }
    return std::nullopt;
  }

  [[nodiscard]] std::variant<CanonicalValue, NodeFailure> Payload() {
    // The builder is shared with the correction preview (RP-11).
    auto built = MotionPayload(binding(), node_id(), inputs_,
                               NodeKey(KeyPhase::kMove, static_cast<std::uint8_t>(retries_used_)));
    if (auto *failure = std::get_if<NodeFailure>(&built))
      return std::move(*failure);
    auto &parts = std::get<MotionPayloadParts>(built);
    target_ = std::move(parts.target);
    return std::move(parts.payload);
  }

  LeafStep Submit(LeafContext &context) {
    // Each automatic retry is one more request of this attempt: its own key
    // (part = the retry's number), planned afresh (R6).
    Object intent = NodeOperation(binding(), attempt_,
                                  NodeKey(KeyPhase::kProgramNode, static_cast<std::uint8_t>(retries_used_)),
                                    *target_, "execution.trajectory.execute", payload_);
    // TODO(S4.x, S5.3): `preparation_id` and `triggers[]` join here.
    // F4 may follow the result (S1.6 `FactRequestRuleOf`): the run owner
    // keeps the route while the bookkeeping after it runs or a hold waits
    // for the assessment, and releases it.
    Object members{{"operation", Obj(std::move(intent))}};
    // O4: on the Mock lane an interrupt motion's input script rides with its
    // Start, as the I/O nodes' (the runner's interrupt adapter).
    if (IsInterruptMotion(node_id()) && retries_used_ == 0U)
      if (auto script = MockScript(*this, Param("mock_simulation"), carry_, attempt_, binding(),
                                   services().mock_lane))
        members.emplace_back("mock_simulation", std::move(*script));
    return SendAndWait(context, LinkId::kExecutionHost, TargetElement("robot", *target_), "submit",
                       std::move(members), true);
  }

  /// The operation's id and revision at its result: the acceptance names
  /// the operation, the result's `operation` its current revision.
  [[nodiscard]] std::pair<CanonicalValue, CanonicalValue> OperationOf(const Object &value) const {
    const CanonicalValue *operation = Find(value, "operation");
    const Object *read = operation != nullptr && operation->is_object() ? &operation->as_object() : nullptr;
    const CanonicalValue *id = read != nullptr ? Find(*read, "operation_id") : nullptr;
    if (id == nullptr && accepted().has_value())
      id = Find(*accepted(), "operation_id");
    const CanonicalValue *revision = read != nullptr ? Find(*read, "operation_revision") : nullptr;
    return {id != nullptr ? *id : CanonicalValue(), revision != nullptr ? *revision : CanonicalValue()};
  }

  /// Bookkeeping after a succeeded result (production_ports.py
  /// `_acknowledge_task`): today's `acknowledge_completed` of the operation
  /// at its completed revision, under the start's key with its
  /// acknowledgement part (request_keys.py Part 9).
  void Acknowledge(LeafContext &context, const Object &value) {
    auto [id, revision] = OperationOf(value);
    const std::string key = NodeKey(KeyPhase::kProgramNode, static_cast<std::uint8_t>(retries_used_));
    AfterResult(context, LinkId::kExecutionHost, TargetElement("robot", *target_), "acknowledge_completed",
                {{"request", Obj({{"request_context", Obj({{"request_key", Str(WithKeyPart(key, 9U).value_or(key))},
                                                           {"source_label", Str("manyforge_behavior")}})},
                                  {"operation_id", std::move(id)},
                                  {"expected_operation_revision", std::move(revision)},
                                  {"reason", Str("Program node consumed completed evidence")}})}});
  }

  /// The pushed assessment of this request's operation (F4).
  [[nodiscard]] const Object *Assessment() const {
    const Object *fact = RequestFact(el::kFactOperationAssessment);
    const CanonicalValue *recovery = fact != nullptr ? Find(*fact, "recovery_assessment") : nullptr;
    return recovery != nullptr && recovery->is_object() ? &recovery->as_object() : nullptr;
  }

  /// v2_owner.py `_close_eligible`: the Kernel's own close permission on the
  /// current assessment, read first and alone.
  [[nodiscard]] bool CloseEligible() const {
    const Object *assessment = Assessment();
    return assessment != nullptr && BoolOf(Find(*assessment, "eligible_close")).value_or(false);
  }

  /// production_ports.py `_close_task`: today's `apply_operation_recovery`
  /// `close_operation` fenced on the current assessment.
  [[nodiscard]] Object CloseMembers(const Object &value) const {
    auto [id, revision] = OperationOf(value);
    const Object *assessment = Assessment();
    const auto field = [&](const std::string_view name) {
      const CanonicalValue *found = assessment != nullptr ? Find(*assessment, name) : nullptr;
      return found != nullptr ? *found : CanonicalValue();
    };
    return {{"operation_id", std::move(id)},
            {"expected_operation_revision", std::move(revision)},
            {"request", Obj({{"request_key", Str(NodeKey(KeyPhase::kProgramClose, static_cast<std::uint8_t>(retries_used_)))},
                             {"action", Str("close_operation")},
                             {"principal_id", Str("program_runner")},
                             {"expected_assessment_revision", field("assessment_revision")},
                             {"expected_control_command_epoch", field("control_command_epoch")},
                             {"expected_execution_id", field("execution_id")},
                             {"reason", Str("Program node finished with a failure")}})}};
  }

  /// The close before a retry answered (`_after_close`): accepted, the
  /// retry waits its delay; refused or not accepted, the failure returns
  /// with its operation retained.
  LeafStep AfterRetryClose(LeafContext &context, const el::Result &result) {
    step_ = Step::kSubmitted;
    bool closed = false;
    if (result.ok()) {
      const CanonicalValue *answer = Find(*ValueOf(result), "result");
      closed = answer != nullptr && answer->is_object() &&
               BoolOf(answer->find_object_member("accepted")).value_or(false);
    }
    if (!closed)
      return Outcome(context, Fail(TerminalFailure(*failed_, codes::kOperationFailed)), "failed");
    ++retries_used_;
    retry_wait_started_ = Elapsed(context, true);
    backoff_ = true;
    ForgetRequest();
    SetDeadline(context.ProgramNow() + RetryDelay());
    return Waiting();
  }

  /// The automatic retry's attention check answered: the fresh submit, or
  /// the Kernel's refusal as the node's failure (`motion_attention_blocked`
  /// when it names no code).
  LeafStep AfterAttention(LeafContext &context, const el::Result &result) {
    step_ = Step::kSubmitted;
    if (!result.ok()) {
      NodeFailure failure = RefusalOf(std::get<el::LinkError>(result.outcome));
      if (failure.code.empty())
        failure.code = "motion_attention_blocked";
      return Outcome(context, Fail(std::move(failure)), "failed");
    }
    ForgetRequest();
    // v2_owner.py:2623-2624 (`_begin_attempt(restart_series=False)` -> `super()._update()`):
    // re-resolve blackboard value_sources (e.g. `trial.goal` updated by a sibling)
    // and rebuild the motion payload before submitting the fresh retry.
    auto resolved = ResolveAttemptInputs(store(), *services().rules, capture_.inputs);
    if (auto *failure = std::get_if<NodeFailure>(&resolved))
      return Outcome(context, Fail(std::move(*failure)), "failed");
    inputs_ = std::move(std::get<AttemptInputs>(resolved));
    auto built = Payload();
    if (auto *failure = std::get_if<NodeFailure>(&built))
      return Outcome(context, Fail(std::move(*failure)), "failed");
    payload_ = std::move(std::get<CanonicalValue>(built));
    return Submit(context);
  }

  [[nodiscard]] Nanoseconds RetryDelay() const {
    return Seconds(NumberOf(Param("automatic_retry_delay_s")).value_or(1.0));
  }

  [[nodiscard]] bool AssessmentSettled() const {
    const Object *fact = RequestFact(el::kFactOperationAssessment);
    if (fact == nullptr)
      return false;
    // EngineFactPublisher pushes an initial F4 while the operation is still
    // active (`planning` / `executing`, `recovery_assessment: null`). That
    // pre-terminal F4 must not be mistaken for a settled terminal assessment.
    if (const CanonicalValue *op = Find(*fact, "operation"); op != nullptr && op->is_object()) {
      const std::string state = TextOf(Find(op->as_object(), "state"));
      if (state == "queued" || state == "resolving" || state == "planning" || state == "validating" ||
          state == "prepared" || state == "dispatching" || state == "executing" || state == "stopping")
        return false;
    }
    const Object *assessment = Assessment();
    return assessment == nullptr || !AssessmentPending(assessment);
  }

  /// v2_owner.py `_current_assessment` for a failed execution: the F4
  /// assessment only when it describes this failed attempt (never an
  /// in-flight one or a predecessor still cached while the failure refreshes).
  [[nodiscard]] const Object *CurrentFailureAssessment() const {
    const Object *assessment = Assessment();
    if (assessment == nullptr)
      return nullptr;
    if (const CanonicalValue *eligibility = Find(*assessment, "retry_eligibility");
        eligibility != nullptr && eligibility->is_object() &&
        TextOf(eligibility->find_object_member("reason")) == "operation_in_flight")
      return nullptr;
    const std::string state = TextOf(Find(*assessment, "execution_state"));
    return state == "Failed" || state == "InterventionRequired" ? assessment : nullptr;
  }

  /// v2_owner.py `_current_assessment` for an interrupted execution: only an
  /// assessment of this stopped execution (`Stopped` / `Interrupted`), never
  /// one still describing it in flight.
  [[nodiscard]] const Object *CurrentInterruptedAssessment() const {
    const Object *assessment = Assessment();
    if (assessment == nullptr)
      return nullptr;
    if (const CanonicalValue *eligibility = Find(*assessment, "retry_eligibility");
        eligibility != nullptr && eligibility->is_object() &&
        TextOf(eligibility->find_object_member("reason")) == "operation_in_flight")
      return nullptr;
    const std::string state = TextOf(Find(*assessment, "execution_state"));
    return state == "Stopped" || state == "Interrupted" ? assessment : nullptr;
  }

  /// v2_owner.py `_needs_intervention`: the operation or its assessment
  /// shows an unresolved intervention; it is retained, never waited on.
  [[nodiscard]] bool InterventionEvidence(const Object *fact) const {
    if (fact == nullptr)
      return false;
    const CanonicalValue *operation = Find(*fact, "operation");
    if (operation != nullptr && operation->is_object() &&
        TextOf(Find(operation->as_object(), "state")) == "intervention_required")
      return true;
    const Object *any = Assessment();
    return any != nullptr && TextOf(Find(*any, "execution_state")) == "InterventionRequired";
  }

  /// v2_owner.py `_close_decidable` (560-640) for a failed execution: close
  /// permission, positive retirement (`resident: false`), a settled status,
  /// or intervention evidence. A null or predecessor assessment is not yet
  /// decidable: the node waits for the Kernel's republication (OD-214).
  [[nodiscard]] bool FailureDecidable() const {
    const Object *fact = RequestFact(el::kFactOperationAssessment);
    if (fact == nullptr)
      return false;
    if (BoolOf(Find(*fact, "resident")) == std::optional<bool>(false))
      return true;
    if (InterventionEvidence(fact))
      return true;
    const Object *current = CurrentFailureAssessment();
    if (current == nullptr)
      return false;
    const std::string status = TextOf(Find(*current, "status"));
    return BoolOf(Find(*current, "eligible_close")).value_or(false) || status == "retry_ready" ||
           status == "action_required" || status == "reset_required";
  }

  [[nodiscard]] bool HasRetryBudget() const {
    if (IsInterruptMotion(node_id()))
      return false;
    const std::string mode = Param("target_mode") != nullptr ? TextOf(Param("target_mode")) : "absolute";
    const CanonicalValue *reference = Param("target_reference");
    if (mode == "relative" && (node_id() == "motion.move_to_joint_target" || reference == nullptr ||
                               reference->is_null()))
      return false;
    const CanonicalValue *budget_value = Param("automatic_retries");
    const double budget = budget_value != nullptr ? NumberOf(budget_value).value_or(-1.0) : 3.0;
    if (!(budget > 0.0 && budget <= 10.0) || std::floor(budget) != budget ||
        retries_used_ >= static_cast<std::uint64_t>(budget))
      return false;
    const double delay = NumberOf(Param("automatic_retry_delay_s")).value_or(1.0);
    return delay >= 0.0 && delay <= 60.0;
  }

  LeafStep DecideFailure(LeafContext &context, const Object &value) {
    if (RetryEligible()) {
      failed_ = value;
      step_ = Step::kClosingForRetry;
      Object close = CloseMembers(value);
      ForgetRequest();
      return SendAndWait(context, LinkId::kExecutionHost, TargetElement("robot", *target_),
                         "apply_operation_recovery", std::move(close));
    }
    if (const Object *current = CurrentFailureAssessment();
        current != nullptr && BoolOf(Find(*current, "eligible_close")).value_or(false))
      AfterResult(context, LinkId::kExecutionHost, TargetElement("robot", *target_), "apply_operation_recovery",
                  CloseMembers(value));
    return Outcome(context, Fail(TerminalFailure(value, codes::kOperationFailed)), "failed");
  }

  /// v2_owner.py `_retry_limit` and `_retry_for`.
  [[nodiscard]] bool RetryEligible() const {
    if (!HasRetryBudget())
      return false;
    // v2_owner.py `_retry_for`: the Kernel's close permission first; a
    // failure it does not let close is retained, never retried.
    // `_close_eligible` reads the current assessment of this failed attempt.
    const Object *assessment = CurrentFailureAssessment();
    if (assessment == nullptr || !BoolOf(Find(*assessment, "eligible_close")).value_or(false))
      return false;
    const CanonicalValue *eligibility = Find(*assessment, "retry_eligibility");
    if (eligibility == nullptr || !eligibility->is_object() ||
        !BoolOf(eligibility->find_object_member("eligible")).value_or(false))
      return false;
    const std::string cause = TextOf(eligibility->find_object_member("cause"));
    return std::find(kRetryCauses.begin(), kRetryCauses.end(), cause) != kRetryCauses.end();
  }

  // --- Interrupt stage-containment judgment (interrupt_outcome.py:257-381, 428-575) ---

  using ParticipantKey = std::pair<std::int64_t, std::int64_t>;
  struct ParticipantStopEntry {
    const Object *participant{nullptr};
    const Object *stop{nullptr};
  };
  struct InterruptJudgment {
    enum class Kind : std::uint8_t { kNone, kMapped, kFailed };
    Kind kind{Kind::kNone};
    bool trip{false};
    std::string code;
    std::string message;
  };

  /// The operation read carrying per-participant `stop` and `io_rule_outcomes`:
  /// prefers a terminal/stopping F4 `operation` (updated as participants finish
  /// stopping), else the Result's `operation`.
  [[nodiscard]] const Object *InterruptOperation(const Object &result_value) const {
    if (const Object *fact = RequestFact(el::kFactOperationAssessment)) {
      if (const CanonicalValue *op = Find(*fact, "operation"); op != nullptr && op->is_object()) {
        const std::string state = TextOf(Find(op->as_object(), "state"));
        if (state != "queued" && state != "resolving" && state != "planning" && state != "validating" &&
            state != "prepared" && state != "dispatching" && state != "executing")
          return &op->as_object();
      }
    }
    if (const CanonicalValue *op = Find(result_value, "operation"); op != nullptr && op->is_object())
      return &op->as_object();
    return nullptr;
  }

  /// True when `operation` carries per-participant `io_rule_outcomes` or `stop`
  /// facts (real Host wire shape, execution_host_surface_engine.cpp:352-422).
  [[nodiscard]] static bool HasInterruptRuleData(const Object *operation) {
    if (operation == nullptr)
      return false;
    const CanonicalValue *participants = Find(*operation, "participants");
    if (participants == nullptr || !participants->is_array() || participants->as_array().empty())
      return false;
    for (const auto &item : participants->as_array()) {
      if (!item.is_object())
        continue;
      const Object &p = item.as_object();
      if (const CanonicalValue *rows = Find(p, "io_rule_outcomes"); rows != nullptr && rows->is_array())
        return true;
      if (const CanonicalValue *stop = Find(p, "stop"); stop != nullptr && stop->is_object())
        return true;
    }
    return false;
  }

  /// interrupt_outcome.py `participant_key` (257-268).
  [[nodiscard]] static std::optional<ParticipantKey> ParticipantKeyOf(const CanonicalValue *value) {
    if (value == nullptr || !value->is_object() || value->as_object().size() != 2U)
      return std::nullopt;
    const auto op_id = NumberOf(Find(value->as_object(), "operation_id"));
    const auto ordinal = NumberOf(Find(value->as_object(), "ordinal"));
    if (!op_id.has_value() || !ordinal.has_value() || std::floor(*op_id) != *op_id ||
        std::floor(*ordinal) != *ordinal || *op_id < 1.0 || *ordinal < 1.0)
      return std::nullopt;
    return ParticipantKey{static_cast<std::int64_t>(*op_id), static_cast<std::int64_t>(*ordinal)};
  }

  /// interrupt_outcome.py `participant_stops` (271-299): per covered
  /// participant, its validated `stop` object; nullopt when malformed.
  [[nodiscard]] static std::optional<std::map<ParticipantKey, ParticipantStopEntry>> ParticipantStopsOf(
      const Object &operation) {
    static constexpr std::array<std::string_view, 9> kStopFields{
        "phase",       "attempt",             "stop_event_id",          "mode",     "attribution_class",
        "plan_digest", "containing_stage_id", "containing_stage_index", "escalated"};
    static constexpr std::array<std::string_view, 4> kStopPhases{"running", "stopping", "stopped", "failed"};
    static constexpr std::array<std::string_view, 3> kAttributionClasses{"program_own", "rule", "operator"};
    std::map<ParticipantKey, ParticipantStopEntry> stops;
    const CanonicalValue *participants = Find(operation, "participants");
    if (participants == nullptr || !participants->is_array())
      return stops;
    for (const auto &item : participants->as_array()) {
      if (!item.is_object())
        continue;
      const Object &p = item.as_object();
      const CanonicalValue *stop_val = Find(p, "stop");
      if (stop_val == nullptr || stop_val->is_null())
        continue;
      const auto key = ParticipantKeyOf(Find(p, "participant_id"));
      if (!key.has_value() || !stop_val->is_object())
        return std::nullopt;
      const Object &stop = stop_val->as_object();
      if (stop.size() != kStopFields.size())
        return std::nullopt;
      for (const std::string_view field : kStopFields)
        if (Find(stop, field) == nullptr)
          return std::nullopt;
      const std::string phase = TextOf(Find(stop, "phase"));
      const std::string attr = TextOf(Find(stop, "attribution_class"));
      const CanonicalValue *escalated = Find(stop, "escalated");
      const CanonicalValue *plan_digest = Find(stop, "plan_digest");
      const CanonicalValue *stage = Find(stop, "containing_stage_id");
      if (std::find(kStopPhases.begin(), kStopPhases.end(), phase) == kStopPhases.end() ||
          std::find(kAttributionClasses.begin(), kAttributionClasses.end(), attr) == kAttributionClasses.end() ||
          escalated == nullptr || !escalated->is_bool() ||
          (plan_digest != nullptr && !plan_digest->is_null() && !plan_digest->is_string()) ||
          (stage != nullptr && !stage->is_null() && !stage->is_string()))
        return std::nullopt;
      stops.insert_or_assign(*key, ParticipantStopEntry{&p, &stop});
    }
    return stops;
  }

  /// interrupt_outcome.py `interrupt_stop_pending` (302-310).
  [[nodiscard]] static bool InterruptStopPending(const Object *operation) {
    if (operation == nullptr)
      return false;
    const auto stops = ParticipantStopsOf(*operation);
    if (!stops.has_value())
      return false;
    return std::any_of(stops->begin(), stops->end(), [](const auto &entry) {
      return TextOf(Find(*entry.second.stop, "phase")) == "stopping";
    });
  }

  /// interrupt_outcome.py `_within_one` (334-343).
  [[nodiscard]] static std::optional<bool> WithinOneStage(const std::string &entry_param,
                                                          const std::string &threshold,
                                                          const std::vector<std::string> &chain,
                                                          const std::string &contained) {
    if (chain.empty())
      return std::nullopt;
    const std::string &entry = entry_param.empty() ? chain.front() : entry_param;
    const auto index_of = [&](const std::string &id) -> std::optional<std::size_t> {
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

  /// interrupt_outcome.py `map_interrupt_result` (428-575).
  [[nodiscard]] InterruptJudgment JudgeInterruptOperation(const Object &operation) const {
    const auto fail = [](const std::string_view code, std::string message) {
      return InterruptJudgment{InterruptJudgment::Kind::kFailed, false, std::string(code), std::move(message)};
    };
    // _rule_rows (386-405) + _ended_before_completion (417-425).
    static constexpr std::array<std::string_view, 5> kNotCompleted{
        "stopped", "failed", "intervention_required", "interrupted", "cancelled_pre_dispatch"};
    const CanonicalValue *op_id = Find(operation, "operation_id");
    std::vector<const Object *> rows;
    bool ended_before_completion = false;
    if (const CanonicalValue *participants = Find(operation, "participants");
        participants != nullptr && participants->is_array()) {
      for (const auto &item : participants->as_array()) {
        if (!item.is_object())
          continue;
        const Object &p = item.as_object();
        const std::string pstate = TextOf(Find(p, "state"));
        if (std::find(kNotCompleted.begin(), kNotCompleted.end(), pstate) != kNotCompleted.end())
          ended_before_completion = true;
        const CanonicalValue *outcomes = Find(p, "io_rule_outcomes");
        if (outcomes == nullptr || !outcomes->is_array())
          continue;
        for (const auto &row_val : outcomes->as_array()) {
          if (!row_val.is_object())
            continue;
          const Object &row = row_val.as_object();
          const CanonicalValue *reg = Find(row, "registration");
          if (reg == nullptr || !reg->is_object())
            continue;
          const CanonicalValue *scope = Find(reg->as_object(), "scope");
          if (scope == nullptr || !scope->is_object() || TextOf(Find(scope->as_object(), "kind")) != "operation")
            continue;
          const CanonicalValue *scope_op = Find(scope->as_object(), "operation_id");
          if (op_id == nullptr || scope_op == nullptr || *scope_op != *op_id)
            continue;
          rows.push_back(&row);
        }
      }
    }
    if (ended_before_completion &&
        (rows.empty() ||
         (rows.size() == 1U &&
          (Find(*rows[0], "terminal_cause") == nullptr || Find(*rows[0], "terminal_cause")->is_null()) &&
          (Find(*rows[0], "stop_result") == nullptr || Find(*rows[0], "stop_result")->is_null()))))
      return InterruptJudgment{InterruptJudgment::Kind::kNone, false, {}, {}};
    if (rows.size() != 1U)
      return fail(codes::kMotionInterruptResultMissing,
                  "the operation reports no single result for the node's interrupt rule");

    const Object &row = *rows[0];
    const CanonicalValue *evidence_val = Find(row, "evidence");
    const CanonicalValue *cause_val = Find(row, "terminal_cause");
    const CanonicalValue *stop_result_val = Find(row, "stop_result");
    static constexpr std::array<std::string_view, 5> kTerminalCauses{
        "signal_trip", "no_signal_trip", "stopped", "failed", "interrupted_fault"};
    static constexpr std::array<std::string_view, 3> kStopResults{"stopped", "stopped_escalated", "some_failed"};
    const std::string cause = TextOf(cause_val);
    const std::string stop_result = TextOf(stop_result_val);
    if (evidence_val == nullptr || !evidence_val->is_object() ||
        (cause_val != nullptr && !cause_val->is_null() &&
         std::find(kTerminalCauses.begin(), kTerminalCauses.end(), cause) == kTerminalCauses.end()) ||
        (stop_result_val != nullptr && !stop_result_val->is_null() &&
         std::find(kStopResults.begin(), kStopResults.end(), stop_result) == kStopResults.end()))
      return fail(codes::kMotionInterruptResultInvalid, "the interrupt result is malformed");

    const auto stops = ParticipantStopsOf(operation);
    if (!stops.has_value())
      return fail(codes::kMotionInterruptResultInvalid, "the participant Stop state is malformed");
    if (cause == "stopped" ||
        std::any_of(stops->begin(), stops->end(), [](const auto &entry) {
          return TextOf(Find(*entry.second.stop, "attribution_class")) == "operator";
        }))
      return InterruptJudgment{InterruptJudgment::Kind::kNone, false, {}, {}};

    const Object &evidence = evidence_val->as_object();
    const CanonicalValue *trip_val = Find(evidence, "trip");
    const bool has_trip = trip_val != nullptr && !trip_val->is_null();
    const CanonicalValue *losses_val = Find(evidence, "source_losses");
    const bool has_losses = losses_val != nullptr && losses_val->is_array() && !losses_val->as_array().empty();
    const CanonicalValue *eval_error = Find(evidence, "evaluation_error");
    const bool has_eval_error = eval_error != nullptr && !eval_error->is_null();

    // _interrupt_stages (313-331): every covered participant stopped under an
    // interrupt plan with program_own or rule attribution.
    const auto interrupt_stages = [&]() -> bool {
      if (stops->empty())
        return false;
      for (const auto &[key, entry] : *stops) {
        static_cast<void>(key);
        const std::string phase = TextOf(Find(*entry.stop, "phase"));
        const std::string attr = TextOf(Find(*entry.stop, "attribution_class"));
        const std::string mode = TextOf(Find(*entry.stop, "mode"));
        if (phase != "stopped" || (attr != "program_own" && attr != "rule") || mode != "interrupt")
          return false;
      }
      return true;
    };

    // Nominal entry-stage containment (interrupt_outcome.py:511-514).
    if (cause == "signal_trip" && has_trip && stop_result == "stopped") {
      if (!interrupt_stages())
        return fail(codes::kInterruptFault, "the Stop that contained the trip was not an interrupt Stop");
      return InterruptJudgment{InterruptJudgment::Kind::kMapped, true, {}, {}};
    }
    // Source loss (interrupt_outcome.py:515-523).
    if (has_losses)
      return fail(codes::kInterruptSourceUnavailable, "interrupt guard source was lost");
    // signal_trip without trip evidence or without stopped_escalated (524-529).
    if (cause == "signal_trip" && (!has_trip || stop_result != "stopped_escalated"))
      return fail(codes::kMotionInterruptResultInvalid, "a signal trip needs its trip evidence and a contained Stop");
    // Natural completion without trip (530-531).
    if (cause == "no_signal_trip")
      return InterruptJudgment{InterruptJudgment::Kind::kMapped, false, {}, {}};
    // Escalated trip containment judgment against success_through_stage_id (532-562).
    if ((cause == "signal_trip" || cause == "failed") && has_trip && stop_result == "stopped_escalated" &&
        !has_eval_error) {
      if (!interrupt_stages())
        return fail(codes::kInterruptFault, "the Stop that contained the trip was not an interrupt Stop");
      const CanonicalValue *threshold_val = Param("success_through_stage_id");
      if (threshold_val == nullptr || threshold_val->is_null() || !threshold_val->is_string() ||
          threshold_val->as_string().empty())
        return fail(codes::kMotionInterruptStopFailed,
                    "contained only by a stage after the rule's success threshold");
      const std::string threshold = threshold_val->as_string();
      const std::string entry_param = TextOf(Param("stop_entry_stage_id"));
      bool all_within = true;
      for (const auto &[key, entry] : *stops) {
        static_cast<void>(key);
        const CanonicalValue *stage_val = Find(*entry.stop, "containing_stage_id");
        const auto chain = binding().StopChain(*entry.participant);
        if (!chain.has_value() || stage_val == nullptr || !stage_val->is_string())
          return fail(codes::kMotionInterruptContainingStageUnproven,
                      "the stage that contained the Stop is not proven within success_through_stage_id");
        const auto within = WithinOneStage(entry_param, threshold, *chain, stage_val->as_string());
        if (!within.has_value())
          return fail(codes::kMotionInterruptContainingStageUnproven,
                      "the stage that contained the Stop is not proven within success_through_stage_id");
        all_within = all_within && *within;
      }
      if (all_within)
        return InterruptJudgment{InterruptJudgment::Kind::kMapped, true, {}, {}};
      return fail(codes::kMotionInterruptStopFailed,
                  "contained only by a stage after the rule's success threshold");
    }
    // Remaining failure / missing terminal cause (563-575).
    if (cause_val == nullptr || cause_val->is_null())
      return fail(codes::kMotionInterruptResultMissing, "the interrupt result has no terminal cause");
    std::string code;
    if (const CanonicalValue *err = Find(row, "error"); err != nullptr && err->is_object())
      code = TextOf(Find(err->as_object(), "code"));
    return fail(code.empty() ? std::string(codes::kMotionInterruptStopFailed) : code,
                "the interrupt did not end in an allowed contained trip");
  }

  /// interrupt_outcome.py: per-participant stage-containment judgment when the
  /// operation carries `io_rule_outcomes` / `stop` facts (real Host wire), else
  /// `ended_by` condition/end_reached mapped by `on_signal` / `on_no_signal`;
  /// the stop pose written to `stop_pose_key` (D27).
  LeafStep InterruptResult(LeafContext &context, const Object &value, const std::string &outcome) {
    // v2_owner.py:2923-2958 (`_await_participant_stops`, interrupt_outcome.py:302-310):
    // while any covered participant is still `stopping`, stay RUNNING and wait
    // for the next pushed F4 operation update.
    const Object *interrupt_op = InterruptOperation(value);
    if (InterruptStopPending(interrupt_op) && request().has_value()) {
      pending_interrupt_ = value;
      pending_interrupt_outcome_ = outcome;
      step_ = Step::kWaitingParticipantStops;
      return LeafStep::Running(Wait::ForRequest(*request()));
    }
    // v2_owner.py:2988-2993 & 3015-3018: a stopped interrupt motion mapped to
    // success must wait for a settled assessment and for `close_operation` to
    // complete before returning Succeeded(), so the next motion on the same
    // robot never hits `participant_engine_busy`.
    if (outcome != "succeeded" && !AssessmentSettled() && request().has_value() &&
        Find(value, "operation") != nullptr) {
      pending_interrupt_ = value;
      pending_interrupt_outcome_ = outcome;
      step_ = Step::kWaitingAssessment;
      return LeafStep::Running(Wait::ForRequest(*request()));
    }
    if (const Object *assessment = Assessment();
        assessment != nullptr && !CloseEligible() &&
        (TextOf(Find(*assessment, "status")) == "intervention_required" ||
         TextOf(Find(*assessment, "status")) == "reset_required")) {
      return Outcome(context,
                     Fail(Failure(codes::kMotionInterruptOperationRetained,
                                  "the interrupt motion's operation is retained for intervention")),
                     "failed");
    }
    if (HasInterruptRuleData(interrupt_op)) {
      const InterruptJudgment judgment = JudgeInterruptOperation(*interrupt_op);
      if (judgment.kind == InterruptJudgment::Kind::kNone) {
        return LeafStep::Interrupted(
            InterruptedReason(&value, "the motion was stopped", RequestFact(el::kFactOperationAssessment)));
      }
      if (judgment.kind == InterruptJudgment::Kind::kFailed) {
        if (outcome == "succeeded")
          Acknowledge(context, value);
        else if (CloseEligible())
          AfterResult(context, LinkId::kExecutionHost, TargetElement("robot", *target_),
                      "apply_operation_recovery", CloseMembers(value));
        return Outcome(context, Fail(Failure(judgment.code, judgment.message)), "failed");
      }
      // Mapped signal_trip or no_signal_trip.
      std::string mapped = TextOf(Param(judgment.trip ? "on_signal" : "on_no_signal"));
      if (mapped.empty())
        mapped = judgment.trip || node_id() == "motion.move_until_signal" ? "success" : "failure";
      if (outcome != "succeeded" && mapped == "success" && CloseEligible()) {
        pending_interrupt_ = value;
        pending_interrupt_outcome_ = outcome;
        pending_interrupt_trip_ = judgment.trip;
        step_ = Step::kClosingForInterrupt;
        Object close = CloseMembers(value);
        ForgetRequest();
        return SendAndWait(context, LinkId::kExecutionHost, TargetElement("robot", *target_),
                           "apply_operation_recovery", std::move(close));
      }
      if (outcome == "succeeded")
        Acknowledge(context, value);
      else if (CloseEligible())
        AfterResult(context, LinkId::kExecutionHost, TargetElement("robot", *target_),
                    "apply_operation_recovery", CloseMembers(value));
      return FinishInterruptMapped(context, value, judgment.trip, true);
    }
    const std::string ended_by = TextOf(Find(value, "ended_by"));
    const bool known_end = ended_by == "condition" || ended_by == "end_reached";
    if (known_end) {
      const bool trip = ended_by == "condition";
      std::string mapped = TextOf(Param(trip ? "on_signal" : "on_no_signal"));
      if (mapped.empty())
        mapped = trip || node_id() == "motion.move_until_signal" ? "success" : "failure";
      if (outcome != "succeeded" && mapped == "success" && CloseEligible()) {
        pending_interrupt_ = value;
        pending_interrupt_outcome_ = outcome;
        pending_interrupt_trip_ = trip;
        step_ = Step::kClosingForInterrupt;
        Object close = CloseMembers(value);
        ForgetRequest();
        return SendAndWait(context, LinkId::kExecutionHost, TargetElement("robot", *target_),
                           "apply_operation_recovery", std::move(close));
      }
    }
    if (outcome == "succeeded")
      Acknowledge(context, value);
    else if (CloseEligible())
      AfterResult(context, LinkId::kExecutionHost, TargetElement("robot", *target_), "apply_operation_recovery",
                  CloseMembers(value));
    return FinishInterruptResult(context, value, outcome, true);
  }

  LeafStep AfterInterruptClose(LeafContext &context, const el::Result &result) {
    step_ = Step::kSubmitted;
    bool closed = false;
    if (result.ok()) {
      const CanonicalValue *answer = Find(*ValueOf(result), "result");
      closed = answer != nullptr && answer->is_object() &&
               BoolOf(answer->find_object_member("accepted")).value_or(false);
    }
    Object value = std::move(*pending_interrupt_);
    std::string outcome = std::move(pending_interrupt_outcome_);
    const std::optional<bool> trip = pending_interrupt_trip_;
    pending_interrupt_.reset();
    pending_interrupt_outcome_.clear();
    pending_interrupt_trip_.reset();
    if (trip.has_value())
      return FinishInterruptMapped(context, value, *trip, closed);
    return FinishInterruptResult(context, value, outcome, closed);
  }

  LeafStep FinishInterruptResult(LeafContext &context, const Object &value, const std::string &outcome,
                                 const bool closed) {
    const std::string ended_by = TextOf(Find(value, "ended_by"));
    if (ended_by == "rule_failed") {
      // interrupt_outcome.py: a trip not contained as authored is the
      // interrupt Stop's failure; the Kernel's code is its cause.
      NodeFailure cause = TerminalFailure(value, codes::kMotionInterruptStopFailed);
      Object details{{"cause_code", Str(cause.code)}};
      for (auto &member : cause.details)
        details.push_back(std::move(member));
      return Outcome(context,
                     Fail(Failure(codes::kMotionInterruptStopFailed, cause.message, std::move(details))),
                     "failed");
    }
    if (outcome != "succeeded" && ended_by != "condition" && ended_by != "end_reached")
      return Outcome(context, Fail(TerminalFailure(value, codes::kOperationFailed)), "failed");
    // A completed interrupt motion names its rule's outcome; without it the
    // result is missing (interrupt_outcome.py), never a success by default.
    if (ended_by != "condition" && ended_by != "end_reached")
      return Outcome(context,
                     Fail(Failure(codes::kMotionInterruptResultMissing,
                                  "the interrupt motion completed without its rule result")),
                     "failed");
    const bool trip = ended_by == "condition";
    return FinishInterruptMapped(context, value, trip, closed);
  }

  LeafStep FinishInterruptMapped(LeafContext &context, const Object &value, const bool trip, const bool closed) {
    std::string mapped = TextOf(Param(trip ? "on_signal" : "on_no_signal"));
    if (mapped.empty())
      mapped = trip || node_id() == "motion.move_until_signal" ? "success" : "failure";
    if (mapped == "success" && !closed)
      return Outcome(context,
                     Fail(Failure(codes::kMotionInterruptOperationRetained,
                                  "the stopped operation could not be closed (Reset releases it)")),
                     "failed");
    std::vector<KeyWrite> writes;
    if (capture_.stop_pose_key.has_value()) {
      const CanonicalValue *stop_pose = Find(value, "stop_pose");
      const CanonicalValue *tcp =
          stop_pose != nullptr && stop_pose->is_object() ? stop_pose->find_object_member("tcp_pose") : nullptr;
      // The host's TCP pose is forward kinematics in the motion's base frame
      // (S1.7c); the key gets a `stored_pose`, as Get frame pose writes it
      // (OD-412 (2)), expressed in that base frame.
      const CanonicalValue *position =
          tcp != nullptr && tcp->is_object() ? tcp->find_object_member("position_m") : nullptr;
      const CanonicalValue *orientation =
          tcp != nullptr && tcp->is_object() ? tcp->find_object_member("orientation") : nullptr;
      const CanonicalValue *base = Param("base_frame");
      if (position != nullptr && orientation != nullptr && position->is_object() && orientation->is_object() &&
          base != nullptr && base->is_object()) {
        const auto member = [](const CanonicalValue *object, const std::string_view name) {
          const CanonicalValue *found = object->find_object_member(name);
          return found != nullptr ? *found : CanonicalValue();
        };
        writes.push_back(KeyWrite{
            *capture_.stop_pose_key,
            Obj({{"frame_ref", Obj({{"kind", Str("target_frame")}, {"frame", *base}})},
                 {"position_m", CanonicalValue(CanonicalValue::Array{member(position, "x_m"), member(position, "y_m"),
                                                                     member(position, "z_m")})},
                 {"orientation", Obj({{"xyzw", CanonicalValue(CanonicalValue::Array{
                                                   member(orientation, "x"), member(orientation, "y"),
                                                   member(orientation, "z"), member(orientation, "w")})}})}})});
      }
    }
    LeafStep step = mapped == "success"
                        ? LeafStep::Succeeded()
                        : Fail(Failure(trip ? codes::kMotionSignalTripMappedFailure
                                            : codes::kMotionNoSignalTripMappedFailure,
                                       trip ? "the signal tripped" : "the motion ended without the signal"));
    return Outcome(context, std::move(step), trip ? "signal_trip" : "no_signal_trip", std::move(writes));
  }

  /// The result with `node_outcome.<id>` and the other keys, in one step.
  LeafStep Outcome(LeafContext &context, LeafStep step, const std::string &outcome,
                   std::vector<KeyWrite> writes = {}) {
    if (store().program().Find(NodeOutcomeKey(attempt_.node_instance_id)) != nullptr)
      writes.push_back(KeyWrite{NodeOutcomeKey(attempt_.node_instance_id), Str(outcome)});
    return Finish(context, std::move(step), std::move(writes));
  }

  std::optional<TargetBinding> target_;
  CanonicalValue payload_;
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
  std::optional<Object> failed_;
  std::optional<Object> pending_ordinary_stop_;
  std::optional<LeafStep> drained_interruption_;
  std::optional<Object> pending_interrupt_;
  std::string pending_interrupt_outcome_;
  std::optional<bool> pending_interrupt_trip_;
};

/// `motion.set_tcp` (production_ports.py `_start` set_tcp branch): one
/// immediate step; it completes by itself (E4, C).
class SetTcpAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    const CanonicalValue *target_ref = Param("target");
    auto target = binding().Target(target_ref != nullptr ? *target_ref : CanonicalValue());
    if (auto *failure = std::get_if<NodeFailure>(&target))
      return Fail(std::move(*failure));
    auto selector = TcpSelector(Param("tcp"), Read("active_tcp"));
    if (auto *failure = std::get_if<NodeFailure>(&selector))
      return Fail(std::move(*failure));
    const auto &bound = std::get<TargetBinding>(target);
    Object intent = NodeOperation(binding(), attempt_, NodeKey(KeyPhase::kProgramNode), bound,
                                  "execution.trajectory.execute",
                                    Obj({{"kind", Str("set_tcp")}, {"tcp", std::move(std::get<CanonicalValue>(selector))}}));
    element_ = TargetElement("robot", bound);
    return SendAndWait(context, LinkId::kExecutionHost, element_, "submit",
                       {{"operation", Obj(std::move(intent))}});
  }
  LeafStep OnResult(LeafContext &context, const el::Result &result) override {
    // The active TCP afterwards reaches the store as the pushed fact F7
    // (an input, OD-406), never as this node's write.
    if (!result.ok()) {
      const auto &error = std::get<el::LinkError>(result.outcome);
      if (HeldBeforeAdmission(error.code))
        return LeafStep::NotStarted(RefusalOf(error));
      return Fail(RefusalOf(error));
    }
    const Object &value = *ValueOf(result);
    const std::string outcome = TextOf(Find(value, "outcome"));
    if (outcome.empty() || outcome == "succeeded") {
      // The completed operation is acknowledged, as every completed motion
      // operation (production_ports.py `_acknowledge_task`; bookkeeping
      // after the result, contract §3.2).
      const CanonicalValue *operation = Find(value, "operation");
      const CanonicalValue *id =
          operation != nullptr && operation->is_object() ? operation->find_object_member("operation_id") : nullptr;
      if (id == nullptr && accepted().has_value())
        id = Find(*accepted(), "operation_id");
      const CanonicalValue *revision =
          operation != nullptr && operation->is_object() ? operation->find_object_member("operation_revision")
                                                         : nullptr;
      const std::string key = NodeKey(KeyPhase::kProgramNode);
      AfterResult(context, LinkId::kExecutionHost, element_, "acknowledge_completed",
                  {{"request", Obj({{"request_context", Obj({{"request_key", Str(WithKeyPart(key, 9U).value_or(key))},
                                                             {"source_label", Str("manyforge_behavior")}})},
                                    {"operation_id", id != nullptr ? *id : CanonicalValue()},
                                    {"expected_operation_revision",
                                     revision != nullptr ? *revision : CanonicalValue()},
                                    {"reason", Str("Program node consumed completed evidence")}})}});
      return LeafStep::Succeeded();
    }
    return Fail(TerminalFailure(value, codes::kOperationFailed));
  }

 private:
  Object element_;
};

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
    const CanonicalValue *target_ref = Param("target");
    auto target = binding().Target(target_ref != nullptr ? *target_ref : CanonicalValue());
    if (auto *failure = std::get_if<NodeFailure>(&target))
      return Fail(std::move(*failure));
    const auto &bound = std::get<TargetBinding>(target);
    // Every Program gripper command reads the descriptor (production_ports.py
    // `_gripper_payload` with `capture_timing`), a numeric position too.
    auto descriptor = binding().Gripper(bound, true);
    if (auto *failure = std::get_if<NodeFailure>(&descriptor))
      return Fail(std::move(*failure));
    const auto &gripper = std::get<GripperBinding>(descriptor);
    if (gripper.pneumatic) {
      pneumatic_ = true;
      return Pneumatic(context, bound, gripper);
    }
    const CanonicalValue *timeout = Param("completion_timeout_s");
    const CanonicalValue *duration = Param("command_duration_s");
    auto payload = ServoPayload(gripper, Param("position"), Param("max_effort"),
                                timeout != nullptr ? *timeout : Num(5.0),
                                duration != nullptr ? *duration : Num(0.0),
                                BoolOf(Param("wait_for_duration")).value_or(false));
    if (auto *failure = std::get_if<NodeFailure>(&payload))
      return Fail(std::move(*failure));
    Object intent = NodeOperation(binding(), attempt_, NodeKey(KeyPhase::kProgramNode), bound,
                                  "tool.gripper.command", std::move(std::get<CanonicalValue>(payload)));
    element_ = TargetElement("gripper", bound);
    // The submit's pushed assessment (F4) may follow its result (a hold's
    // assessment, as a motion's).
    return SendAndWait(context, LinkId::kExecutionHost, element_, "submit",
                       {{"operation", Obj(std::move(intent))}}, true);
  }

  LeafStep OnResult(LeafContext &context, const el::Result &result) override {
    if (step_ == Step::kAcknowledging)
      return OnAcknowledged(context, result);
    if (!result.ok()) {
      const auto &error = std::get<el::LinkError>(result.outcome);
      if (HeldBeforeAdmission(error.code))
        return LeafStep::NotStarted(RefusalOf(error));
      return Fail(RefusalOf(error));
    }
    const Object &value = *ValueOf(result);
    const std::string outcome = TextOf(Find(value, "outcome"));
    if (outcome == "interrupted") {
      // O17: only a hold resumes the dwell's remainder; a command its
      // parent ended (Program Stop, a finished Parallel) owes none, and its
      // next attempt runs the full dwell
      // (`program_stop_invalidates_dwell_and_retry_has_fresh_attempt`).
      // A Stop before the first valve write prevented it (OD-434): no
      // dwell ran, so none is counted (`valves_written` 0).
      if (ending())
        carry_.dwell_elapsed.reset();
      else if (dwell_.has_value() && NumberOf(Find(value, "valves_written")).value_or(1.0) > 0.0)
        RememberDwell(context);
      return LeafStep::Interrupted(InterruptedReason(&value, "the gripper command was stopped",
                                                    RequestFact(el::kFactOperationAssessment)));
    }
    carry_.dwell_elapsed.reset();  // The command ended: no dwell is owed.
    if (outcome == "succeeded" || outcome == "completed") {
      // A pneumatic command's element acknowledged its logical operation.
      if (pneumatic_)
        return LeafStep::Succeeded();
      return Acknowledge(context, value);
    }
    return Fail(TerminalFailure(value, codes::kOperationFailed));
  }

  /// An acknowledgement sent completes by itself.
  EndResult OnEnd(LeafContext &context) override {
    if (step_ != Step::kAcknowledging)
      return ActionBase::OnEnd(context);
    return EndResult::Ending(Wait::ForRequest(*request()));
  }

  /// v2_owner.py `_settle`: a lost acknowledgement fails as a refused one.
  [[nodiscard]] std::string_view LostRequestCode() const noexcept override {
    return step_ == Step::kAcknowledging ? codes::kOwnerAcknowledgementFailed : codes::kOwnerRequestFailed;
  }

 private:
  enum class Step : std::uint8_t { kCommanding, kAcknowledging };

  /// The servo's completed operation, acknowledged before the node succeeds
  /// (v2_owner.py `_settle`, production_ports.py `_acknowledge_task`; the
  /// pneumatic element's AcknowledgeLogical): under the command's key with
  /// the acknowledgement part (request_keys.py Part 9), at the exact
  /// completed revision. Without that identity the acknowledgement is
  /// refused (`native operation revision is invalid`).
  LeafStep Acknowledge(LeafContext &context, const Object &value) {
    const CanonicalValue *operation = Find(value, "operation");
    const Object *read = operation != nullptr && operation->is_object() ? &operation->as_object() : nullptr;
    const CanonicalValue *id = read != nullptr ? Find(*read, "operation_id") : nullptr;
    if (id == nullptr && accepted().has_value())
      id = Find(*accepted(), "operation_id");
    const CanonicalValue *revision = read != nullptr ? Find(*read, "operation_revision") : nullptr;
    const auto number = NumberOf(revision);
    const std::string key = NodeKey(KeyPhase::kProgramNode);
    if (id == nullptr || !NumberOf(id).has_value() || !number.has_value() || *number < 1.0)
      return Fail(Failure(codes::kOwnerAcknowledgementFailed,
                          "the gripper operation has no exact identity to acknowledge"));
    step_ = Step::kAcknowledging;
    LeafStep sent = SendAndWait(context, LinkId::kExecutionHost, element_, "acknowledge_completed",
                                {{"request", Obj({{"request_context", Obj({{"request_key", Str(WithKeyPart(key, 9U).value_or(key))},
                                                                           {"source_label", Str("manyforge_behavior")}})},
                                                  {"operation_id", *id},
                                                  {"expected_operation_revision", *revision},
                                                  {"reason", Str("Program node consumed completed evidence")}})}});
    if (!sent.running()) {
      // The link refused the send: the acknowledgement failed (v2_owner.py
      // `_settle`), the link's code its reason.
      const NodeFailure &refused = *sent.failure();
      return Fail(Failure(codes::kOwnerAcknowledgementFailed, refused.message, {{"reason", Str(refused.code)}}));
    }
    return sent;
  }

  /// The acknowledgement's one answer (the host holds one the Kernel
  /// refuses while a subordinate effect is in flight and answers once it is
  /// final): accepted, the node succeeds; refused, it fails
  /// (`owner_acknowledgement_failed`).
  LeafStep OnAcknowledged(LeafContext &, const el::Result &result) {
    if (result.ok())
      return LeafStep::Succeeded();
    const auto &error = std::get<el::LinkError>(result.outcome);
    return Fail(Failure(codes::kOwnerAcknowledgementFailed, error.message, {{"reason", Str(error.code)}}));
  }

  /// production_ports.py `pneumatic_plan`: the logical position is the open
  /// or closed alias nearest the request, of the gripper's coordinate kind
  /// and within its limits.
  LeafStep Pneumatic(LeafContext &context, const TargetBinding &bound, const GripperBinding &gripper) {
    const auto open = gripper.named_positions.find("open");
    const auto closed = gripper.named_positions.find("closed");
    if (open == gripper.named_positions.end() || closed == gripper.named_positions.end()) {
      // `pneumatic_plan` resolves the open alias, then the closed one.
      const auto refused = gripper.named_refusals.find(open == gripper.named_positions.end() ? "open" : "closed");
      return Fail(Unbound(refused != gripper.named_refusals.end()
                              ? refused->second
                              : std::string("the pneumatic gripper has no open and closed positions")));
    }
    auto resolved = GripperPosition(gripper, Param("position"));
    if (auto *failure = std::get_if<NodeFailure>(&resolved))
      return Fail(std::move(*failure));
    const CanonicalValue &position = std::get<CanonicalValue>(resolved);
    const std::string kind = TextOf(open->second.find_object_member("kind"));
    const std::string field = kind == "angular_rad" ? "value_rad" : "value_m";
    if (TextOf(position.find_object_member("kind")) != kind ||
        TextOf(closed->second.find_object_member("kind")) != kind)
      return Fail(Unbound("pneumatic position does not match the gripper coordinate kind"));
    const auto wanted = NumberOf(position.find_object_member(field));
    const auto opened = NumberOf(open->second.find_object_member(field));
    const auto shut = NumberOf(closed->second.find_object_member(field));
    if (!wanted || !opened || !shut)
      return Fail(Unbound("gripper position has no value"));
    if (*wanted < gripper.min_position || *wanted > gripper.max_position)
      return Fail(Unbound("pneumatic position is outside the gripper limits"));
    const bool close = !(std::fabs(*wanted - *opened) < std::fabs(*wanted - *shut));
    const double authored = NumberOf(Param("command_duration_s")).value_or(gripper.default_dwell_s);
    if (authored < 0.0)
      return Fail(Unbound("pneumatic Program dwell cannot be negative"));
    dwell_ = Seconds(authored);
    dwell_count_ = TextOf(Param("dwell_while_held")) == "count";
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
    // The logical command (production_ports.py `pneumatic_plan`: the node's
    // parameters with the open or closed alias) is today's gripper `submit`,
    // built as the servo command is; the element submits it after the
    // valves and inputs to record the logical position (contract §3.1).
    // `logical = {**inputs.parameters, "position": ...}`: the node's own
    // authored duration and `wait_for_duration` (absent: 0.0 and false).
    const CanonicalValue *timeout = Param("completion_timeout_s");
    const CanonicalValue *duration = Param("command_duration_s");
    auto payload = ServoPayload(gripper, close ? &closed->second : &open->second, Param("max_effort"),
                                timeout != nullptr ? *timeout : Num(5.0),
                                duration != nullptr ? *duration : Num(0.0),
                                BoolOf(Param("wait_for_duration")).value_or(false));
    if (auto *failure = std::get_if<NodeFailure>(&payload))
      return Fail(std::move(*failure));
    Object logical = NodeOperation(binding(), attempt_, NodeKey(KeyPhase::kProgramNode), bound,
                                   "tool.gripper.command", std::move(std::get<CanonicalValue>(payload)));
    const CanonicalValue *required = Param("required_inputs");
    return SendAndWait(
        context, LinkId::kExecutionHost, TargetElement("gripper", bound), "gripper_command",
        {{"target", bound.reference},
         {"position", Str(close ? "close" : "open")},
         {"remaining_dwell_s", Num(static_cast<double>(remaining) / 1e9)},
         {"required_inputs", required != nullptr ? *required : CanonicalValue(CanonicalValue::Array{})},
         {"logical_operation",
          Obj({{"attribution", Obj({{"assurance", Str("unverified")},
                                    {"principal_id", CanonicalValue()},
                                    {"transport", Str("internal")}})},
               {"operation", Obj(std::move(logical))}})}});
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
  bool pneumatic_{false};
  Object element_;
  Step step_{Step::kCommanding};
};

// ---------------------------------------------------------------------------
// Stop, reset, recovery, groups (contract §3.1).
// ---------------------------------------------------------------------------

/// `kernel.stop_operation`, `kernel.cell_stop`, `kernel.reset_operation`,
/// `recovery.apply_offered_action` and `motion.stop_groups`: one request
/// that completes by itself; a Stop is never withdrawn (E4, C).
class ControlAction final : public ActionBase {
 public:
  using ActionBase::ActionBase;

 protected:
  LeafStep Begin(LeafContext &context) override {
    const Object request_context{{"request_key", Str(NodeKey(KeyPhase::kProgramControl))},
                                 {"source_label", Str("manyforge_behavior")}};
    if (node_id() == "kernel.cell_stop")
      return SendAndWait(context, LinkId::kExecutionHost, Element("cell"), "cell_stop",
                         {{"request", Obj({{"request_context", Obj(request_context)}})}});
    if (node_id() == "motion.stop_groups")
      return SendAndWait(context, LinkId::kExecutionHost, Element("run"), "stop_program_selection",
                         SelectionStop(Param("groups"), attempt_, minter().Next()));
    const CanonicalValue *target_ref = Param("target");
    auto target = binding().Target(target_ref != nullptr ? *target_ref : CanonicalValue());
    if (auto *failure = std::get_if<NodeFailure>(&target))
      return Fail(std::move(*failure));
    const Object element = TargetElement("robot", std::get<TargetBinding>(target));
    // The element is the target: "the target's current" operation is the
    // host's to name (contract §3.1; no pre-read, D17). `query` is the
    // runner's operation query (production_ports.py 4328-4333): the element
    // resolves it to the operation and its revision and sends today's
    // command (execution_host_engine_elements.cpp `TargetControl`).
    const Object query{{"schema_version", Str("manyforge.program_operation_query.v3")},
                       {"program_binding_id", Str(binding().program_binding_id())},
                       {"program_run_id", Count(attempt_.program_run_id)},
                       {"target", std::get<TargetBinding>(target).reference}};
    if (node_id() == "kernel.stop_operation")
      return SendAndWait(context, LinkId::kExecutionHost, element, "stop",
                         {{"query", Obj(query)},
                          {"request_context", Obj(request_context)},
                          {"reason", Str("Program Stop node")}});
    if (node_id() == "kernel.reset_operation")
      return SendAndWait(context, LinkId::kExecutionHost, element, "reset",
                         {{"query", Obj(query)},
                          {"request_context", Obj(request_context)},
                          {"reason", Str("kernel.reset_operation")},
                          {"execution_scope", Obj({{"node_instance_id", Str(attempt_.node_instance_id)},
                                                   {"node_attempt_id", Count(attempt_.node_attempt_id)}})}});
    // recovery.apply_offered_action: the offer's freshness is checked at the
    // element at the press (R11): it reads the current assessment and
    // refuses an action it does not offer (production_ports.py 4436-4446).
    const CanonicalValue *action = Param("recovery_action");
    return SendAndWait(context, LinkId::kExecutionHost, element, "apply_operation_recovery",
                       {{"query", Obj(query)},
                        {"request_key", Str(NodeKey(KeyPhase::kProgramControl))},
                        {"action", action != nullptr ? *action : CanonicalValue()},
                        {"principal_id", Str("program_runner")},
                        {"reason", Str("Program recovery node")}});
  }

  void OnAccepted(LeafContext &) override {
    if (node_id() == "motion.stop_groups" && accepted().has_value())
      CaptureSelectionAccepted(*accepted());
  }

  LeafStep OnResult(LeafContext &context, const el::Result &result) override {
    if (!result.ok())
      return Fail(RefusalOf(std::get<el::LinkError>(result.outcome)));
    const Object &value = *ValueOf(result);
    if (node_id() == "kernel.stop_operation" || node_id() == "kernel.cell_stop") {
      const std::string contained = TextOf(Find(value, "result"));
      if (contained == "stopped" || contained == "stopped_escalated" || contained == "no_effect" ||
          BoolOf(Find(value, "contained")).value_or(false))
        return LeafStep::Succeeded();
      return Fail(Failure(codes::kStopNotContained, "the Stop was not contained"));
    }
    if (node_id() == "kernel.reset_operation") {
      // The host answers at the control's end (production_ports.py
      // 4446-4473): `succeeded` once retired, else its typed failure
      // (`operation_reset_failed`, `operation_control_superseded`) or an
      // unknown outcome.
      if (TextOf(Find(value, "outcome")) == "succeeded")
        return LeafStep::Succeeded();
      return Fail(TerminalFailure(value, codes::kOperationResetFailed));
    }
    if (node_id() == "recovery.apply_offered_action") {
      // Today's reply carries {result: {accepted, resulting_assessment}}
      // (kernel_client.py `recover`).
      // The shape is checked as kernel_client.py `recover` did: a `result`
      // object with a boolean `accepted` and an object
      // `resulting_assessment`, else the owner gave no exact result.
      const CanonicalValue *outcome = Find(value, "result");
      const CanonicalValue *accepted =
          outcome != nullptr && outcome->is_object() ? outcome->find_object_member("accepted") : nullptr;
      const CanonicalValue *assessment =
          outcome != nullptr && outcome->is_object() ? outcome->find_object_member("resulting_assessment") : nullptr;
      if (accepted == nullptr || !accepted->is_bool() || assessment == nullptr || !assessment->is_object())
        return Fail(Unbound("headless recovery action has no exact owner result"));
      if (accepted->as_bool())
        return LeafStep::Succeeded();
      return Fail(Failure(codes::kRecoveryRejected, "the recovery action was not accepted", value));
    }
    // motion.stop_groups (nodes/operator.py:240-258): decide from the run's
    // F3 Stop scope (`run_scope`) once `hold_revision` reaches the accepted
    // revision: any selected node in `faulted_node_indices` fails
    // `motion_group_stop_failed`; any selected node still in
    // `stopping_node_indices` keeps waiting for the next F3.
    if (!accepted_hold_revision_.has_value())
      CaptureSelectionAccepted(value);
    ForgetRequest();
    return JudgeStopGroupsScope(context.LatestFact(RunScopeKey()));
  }

  LeafStep OnOther(LeafContext &, const RunEvent &event) override {
    if (node_id() != "motion.stop_groups" || !waiting_scope_)
      return Waiting();
    if (const auto *frame = std::get_if<LinkFrame>(&event))
      if (const auto *fact = std::get_if<el::Fact>(&frame->frame);
          fact != nullptr && MakeFactKey(fact->fact, fact->subject) == RunScopeKey())
        return JudgeStopGroupsScope(&fact->value);
    return LeafStep::Running(Wait::ForFact(RunScopeKey()));
  }

 private:
  [[nodiscard]] FactKey RunScopeKey() const {
    return MakeFactKey(std::string(el::kFactRunScope),
                       {{"program_run_id", Count(attempt_.program_run_id)}});
  }

  static std::optional<std::uint64_t> NonNegativeIndex(const CanonicalValue *value) {
    const auto number = NumberOf(value);
    if (!number.has_value() || !std::isfinite(*number) || *number < 0.0)
      return std::nullopt;
    const auto integer = static_cast<std::uint64_t>(*number);
    if (static_cast<double>(integer) != *number)
      return std::nullopt;
    return integer;
  }

  void CaptureSelectionAccepted(const Object &envelope) {
    // execution_host_surface.cpp:2786-2792 & execution_host_responses.cpp:946-967:
    // `{"accepted": {"state": {"hold_revision": ...}, "selected_node_indices": [...], ...}}`.
    const CanonicalValue *accepted_val = Find(envelope, "accepted");
    if (accepted_val == nullptr || !accepted_val->is_object())
      return;
    const CanonicalValue *state = accepted_val->find_object_member("state");
    if (state != nullptr && state->is_object()) {
      if (const auto rev = NonNegativeIndex(state->find_object_member("hold_revision")))
        accepted_hold_revision_ = *rev;
    }
    selected_indices_.clear();
    if (const CanonicalValue *indices = accepted_val->find_object_member("selected_node_indices");
        indices != nullptr && indices->is_array()) {
      for (const auto &item : indices->as_array())
        if (const auto idx = NonNegativeIndex(&item))
          selected_indices_.insert(*idx);
    }
  }

  [[nodiscard]] bool AnySelectedIn(const Object &scope, const std::string_view field) const {
    const CanonicalValue *array = Find(scope, field);
    if (array == nullptr || !array->is_array())
      return false;
    for (const auto &item : array->as_array())
      if (const auto idx = NonNegativeIndex(&item); idx.has_value() && selected_indices_.contains(*idx))
        return true;
    return false;
  }

  [[nodiscard]] LeafStep JudgeStopGroupsScope(const Object *fact) {
    if (!accepted_hold_revision_.has_value())
      return Fail(Failure(codes::kOwnerRequestFailed,
                          "stop_program_selection acceptance omitted its hold_revision"));
    const CanonicalValue *scope = fact != nullptr ? Find(*fact, "scope") : nullptr;
    if (scope == nullptr || !scope->is_object()) {
      waiting_scope_ = true;
      return LeafStep::Running(Wait::ForFact(RunScopeKey()));
    }
    const auto revision = NonNegativeIndex(Find(scope->as_object(), "hold_revision"));
    if (!revision.has_value() || *revision < *accepted_hold_revision_) {
      waiting_scope_ = true;
      return LeafStep::Running(Wait::ForFact(RunScopeKey()));
    }
    if (AnySelectedIn(scope->as_object(), "faulted_node_indices"))
      return Fail(Failure(codes::kMotionGroupStopFailed, "a stopped node's Stop ended uncontained"));
    if (AnySelectedIn(scope->as_object(), "stopping_node_indices")) {
      waiting_scope_ = true;
      return LeafStep::Running(Wait::ForFact(RunScopeKey()));
    }
    waiting_scope_ = false;
    return LeafStep::Succeeded();
  }

  std::optional<std::uint64_t> accepted_hold_revision_;
  std::set<std::uint64_t> selected_indices_;
  bool waiting_scope_{false};

 public:
  /// The selection Stop (program_runtime.py:1584-1621).
  static Object SelectionStop(const CanonicalValue *groups, const NodeAttempt &attempt, const std::string &key) {
    // Today's members (kernel_client.py `stop_program_selection`): the
    // selection is the command's `request`.
    return {{"request",
             Obj({{"schema_version", Str("manyforge.program_execution_selection.v3")},
                  {"program_run_id", Count(attempt.program_run_id)},
                  {"group_ids", groups != nullptr ? *groups : CanonicalValue(CanonicalValue::Array{})},
                  {"request_context",
                   Obj({{"request_key", Str(key)}, {"source_label", Str("program_selection_control")}})},
                  {"stopped_by_node_instance_id", Str(attempt.node_instance_id)}})}};
  }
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
    const CanonicalValue *groups = Param("hold_motion");
    if (groups != nullptr && groups->is_array() && !groups->as_array().empty()) {
      LeafStep sent = SendAndWait(context, LinkId::kExecutionHost, Element("run"), "stop_program_selection",
                                  ControlAction::SelectionStop(groups, attempt_, minter().Next()));
      if (!sent.running())
        return sent;
      stop_pending_ = true;
    }
    if (services().questions != nullptr) {
      const auto get = [&](const std::string_view name) {
        const CanonicalValue *value = Param(name);
        return value != nullptr ? *value : CanonicalValue();
      };
      // The groups the question holds (operator.py `hold_motion_group_ids`).
      const bool holds = groups != nullptr && groups->is_array();
      services().questions->Open(attempt_, {{"message", get("message")},
                                            {"severity", get("severity")},
                                            {"options", get("options")},
                                            {"hold_motion_group_ids",
                                             holds ? *groups : CanonicalValue(CanonicalValue::Array{})}});
      open_ = true;
    }
    return Pending();
  }

  LeafStep OnResult(LeafContext &context, const el::Result &result) override {
    stop_pending_ = false;
    if (!result.ok())
      return Fail(RefusalOf(std::get<el::LinkError>(result.outcome)));
    if (ending())
      return LeafStep::Interrupted(InterruptedReason(nullptr, "the question was withdrawn"));
    return Decide(context);
  }

  LeafStep OnOther(LeafContext &context, const RunEvent &event) override {
    const auto *command = std::get_if<Command>(&event);
    if (command == nullptr || command->name != "answer_operator_question" || answer_.has_value())
      return Pending();
    const CanonicalValue *chosen = Find(command->members, "option_id");
    const CanonicalValue *options = Param("options");
    if (chosen == nullptr || options == nullptr || !options->is_array())
      return Pending();
    for (const auto &option : options->as_array())
      if (option.is_object() && option.find_object_member("option_id") != nullptr &&
          *option.find_object_member("option_id") == *chosen)
        answer_ = option;
    if (!answer_.has_value())
      return Pending();  // S2.4 refuses an unknown option before it gets here.
    if (open_ && services().questions != nullptr)
      services().questions->Close(attempt_);
    open_ = false;
    return Decide(context);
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

 private:
  [[nodiscard]] LeafStep Pending() const {
    Wait wait = Wait::ForCommand();
    if (stop_pending_ && request().has_value())
      wait = wait.Or(Wait::ForRequest(*request()));
    return LeafStep::Running(wait);
  }

  LeafStep Decide(LeafContext &context) {
    if (!answer_.has_value() || stop_pending_)
      return Pending();
    const CanonicalValue *option_id = answer_->find_object_member("option_id");
    const std::string label = TextOf(answer_->find_object_member("label"));
    LeafStep step = TextOf(answer_->find_object_member("result")) == "success"
                        ? LeafStep::Succeeded()
                        : Fail(Failure(codes::kOperatorChoiceFailed, "The operator chose " + label));
    const CanonicalValue *output = Param("output_key");
    if (output == nullptr || !output->is_string() || output->as_string().empty())
      return step;
    return Finish(context, std::move(step), {KeyWrite{output->as_string(), *option_id}});
  }

  std::optional<CanonicalValue> answer_;
  bool open_{false};
  bool stop_pending_{false};
};

// ---------------------------------------------------------------------------
// Planner, simulator, model (O).
// ---------------------------------------------------------------------------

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
    auto intent = Intent();
    if (auto *failure = std::get_if<NodeFailure>(&intent))
      return Fail(std::move(*failure));
    intent_ = std::move(std::get<Object>(intent));
    return Plan(context);
  }

  LeafStep OnResult(LeafContext &context, const el::Result &result) override {
    if (!result.ok()) {
      const auto &error = std::get<el::LinkError>(result.outcome);
      if (HeldBeforeAdmission(error.code))
        return LeafStep::NotStarted(RefusalOf(error));
      return Fail(RefusalOf(error));
    }
    const CanonicalValue *job = Find(*ValueOf(result), "planning_job");
    if (job == nullptr || !job->is_object() || TextOf(job->find_object_member("job_id")) != sequence_id_ ||
        TextOf(job->find_object_member("kind")) != kind_)
      return Fail(Unbound("pick/place planning job changed its public identity"));
    AfterResult(context, LinkId::kExecutionHost, Element("planner"), "release_planning_job",
                {{"job_id", Str(sequence_id_)}});
    const std::string state = TextOf(job->find_object_member("state"));
    if (state == "cancelled") {
      if (ending())
        return LeafStep::Interrupted(InterruptedReason(nullptr, "the planning job was cancelled"));
      // Cancelled by another hand: the node plans again (v2_owner.py:2255-2259).
      ForgetRequest();
      return Plan(context);
    }
    if (state == "failed") {
      const CanonicalValue *error = job->find_object_member("error");
      const std::string code = error != nullptr && error->is_object() ? TextOf(error->find_object_member("code")) : "";
      if (code.empty())
        return Fail(Unbound("pick/place planning failure has no typed code"));
      const std::string message = TextOf(error->find_object_member("message"));
      return Fail(Failure(code, message.empty() ? code : message));
    }
    if (state != "done")
      return Fail(Unbound("pick/place planning job changed its public identity"));
    return Done(context, job->as_object());
  }

 private:
  LeafStep Plan(LeafContext &context) {
    return SendAndWait(context, LinkId::kExecutionHost, Element("planner"), kind_ == "pick" ? "plan_pick" : "plan_place",
                       {{"intent", Obj(intent_)}});
  }

  [[nodiscard]] CanonicalValue Get(const std::string_view name, CanonicalValue otherwise = CanonicalValue()) const {
    const CanonicalValue *value = Param(name);
    return value != nullptr ? *value : std::move(otherwise);
  }

  /// `_pick_synthesis`.
  [[nodiscard]] std::variant<CanonicalValue, NodeFailure> Synthesis(const CanonicalValue &base_frame,
                                                                    std::optional<std::string> &runtime_object) const {
    const CanonicalValue *synthesis = Param("synthesis");
    if (synthesis == nullptr || !synthesis->is_object())
      return Unbound("synthesis must be an object");
    const auto member = [&](const std::string_view name) {
      const CanonicalValue *value = synthesis->find_object_member(name);
      return value != nullptr ? *value : CanonicalValue();
    };
    Object out;
    for (const std::string_view name : {"pick_offset_envelope", "approach_offset_envelope"}) {
      const CanonicalValue envelope = member(name);
      if (!envelope.is_object())
        return Unbound("synthesis." + std::string(name) + " must be an object");
      Object rows;
      for (const std::string_view key : {"position_min_m", "position_max_m", "orientation_rpy_min_deg",
                                         "orientation_rpy_max_deg"}) {
        auto values = FiniteVector<3>(envelope.find_object_member(key),
                                      "synthesis." + std::string(name) + "." + std::string(key));
        if (auto *problem = std::get_if<std::string>(&values))
          return Unbound(*problem);
        const auto &v = std::get<Vector3>(values);
        rows.emplace_back(std::string(key), CanonicalValue(CanonicalValue::Array{Num(v[0]), Num(v[1]), Num(v[2])}));
      }
      out.emplace_back(std::string(name), Obj(std::move(rows)));
    }
    std::set<std::string> objects;
    for (const std::string_view name : {"pick_offset_reference", "approach_offset_reference"}) {
      auto reference = binding().MotionReference(member(name), base_frame, "synthesis." + std::string(name));
      if (auto *failure = std::get_if<NodeFailure>(&reference))
        return std::move(*failure);
      const CanonicalValue &resolved = std::get<CanonicalValue>(reference);
      if (resolved.is_object() && TextOf(resolved.find_object_member("type")) == "runtime_object")
        objects.insert(TextOf(resolved.find_object_member("runtime_object_id")));
      out.emplace_back(std::string(name), resolved);
    }
    if (objects.size() > 1U)
      return Unbound("pick offset references name more than one runtime object");
    if (!objects.empty())
      runtime_object = *objects.begin();
    const CanonicalValue orientation = member("base_tool_orientation_rpy_deg");
    auto base = FiniteVector<3>(orientation.is_null() ? nullptr : &orientation, "base_tool_orientation_rpy_deg");
    Vector3 rpy{180.0, 0.0, 0.0};
    if (!orientation.is_null()) {
      if (auto *problem = std::get_if<std::string>(&base))
        return Unbound(*problem);
      rpy = std::get<Vector3>(base);
    }
    out.emplace_back("base_tool_orientation_rpy_deg",
                     CanonicalValue(CanonicalValue::Array{Num(rpy[0]), Num(rpy[1]), Num(rpy[2])}));
    const auto number_or = [&](const std::string_view name, const double otherwise) -> std::variant<CanonicalValue, NodeFailure> {
      const CanonicalValue value = member(name);
      if (value.is_null())
        return Num(otherwise);
      if (!value.is_number())
        return Unbound(std::string(name) + " must be a number");
      return value;
    };
    for (const auto &[name, otherwise] : {std::pair<std::string_view, double>{"translation_step_m", 0.01},
                                          std::pair<std::string_view, double>{"rotation_step_deg", 15.0}}) {
      auto value = number_or(name, otherwise);
      if (auto *failure = std::get_if<NodeFailure>(&value))
        return std::move(*failure);
      out.emplace_back(std::string(name), std::move(std::get<CanonicalValue>(value)));
    }
    const CanonicalValue vertical = member("force_vertical_pick");
    out.emplace_back("force_vertical_pick", vertical.is_null() ? Bool(false) : vertical);
    out.emplace_back("min_tcp_z_m", member("min_tcp_z_m"));
    const CanonicalValue count = member("maximum_candidate_count");
    out.emplace_back("maximum_candidate_count", count.is_null() ? Count(4096U) : count);
    const CanonicalValue strategy = member("search_strategy");
    out.emplace_back("search_strategy", strategy.is_null() ? Str("first_feasible") : strategy);
    return Obj(std::move(out));
  }

  /// `_cartesian_motion`.
  [[nodiscard]] static CanonicalValue CartesianMotion(const CanonicalValue &from, const CanonicalValue &to) {
    return Obj({{"kind", Str("cartesian_path")},
                {"waypoints", CanonicalValue(CanonicalValue::Array{from, to})},
                {"max_translation_step_m", Num(0.005)},
                {"max_rotation_step_rad", Num(0.05)},
                {"max_angular_speed_rad_s", Num(0.5)},
                {"max_linear_acceleration_mps2", Num(0.5)},
                {"max_angular_acceleration_rad_s2", Num(2.5)},
                {"fallback_policy", Str("fail_closed")},
                {"blend_radii_m", CanonicalValue(CanonicalValue::Array{Num(0.0), Num(0.0)})}});
  }

  /// `_phase_motion_payload`.
  [[nodiscard]] std::variant<CanonicalValue, NodeFailure> PhaseMotion(
      const std::string_view phase, const KeyPhase move_phase, CanonicalValue motion, const CanonicalValue &tcp,
      const std::optional<std::string> &runtime_object, const std::string &selected) const {
    const CanonicalValue *options_value = Param("motion_options");
    const Object empty;
    const Object &options = options_value != nullptr && options_value->is_object() ? options_value->as_object() : empty;
    const auto option = [&](const std::string_view name, CanonicalValue otherwise) {
      const CanonicalValue *value = Find(options, name);
      return value != nullptr ? *value : std::move(otherwise);
    };
    const CanonicalValue *rules_value = Param("collision_rules");
    auto rules = binding().CollisionRules(
        rules_value != nullptr ? *rules_value : CanonicalValue(CanonicalValue::Array{}), phase);
    if (auto *failure = std::get_if<NodeFailure>(&rules))
      return std::move(*failure);
    CanonicalValue::Array runtime_bindings;
    if (runtime_object.has_value())
      runtime_bindings.push_back(
          Obj({{"runtime_object_id", Str(*runtime_object)}, {"scene_resource_id", Str(selected)}}));
    Object payload{
        {"kind", Str("motion")},
        {"move_id", Str(NodeKey(move_phase))},
        {"base_frame", Get("base_frame")},
        {"tcp_endpoint", tcp},
        {"tolerances", Obj({{"joint_position_tol_rad", option("joint_position_tol_rad", Num(0.05))},
                            {"translation_tol_m", option("translation_tol_m", Num(0.005))},
                            {"rotation_tol_rad", option("rotation_tol_rad", Num(0.05))}})},
        {"speed_profile", Obj({{"velocity_scale", option(std::string(phase) + "_velocity_scale", Num(0.35))},
                               {"acceleration_scale", option("acceleration_scale", Num(1.0))},
                               {"max_tcp_linear_speed_mps", option("max_tcp_linear_speed_mps", CanonicalValue())}})},
        {"timeouts", Obj({{"planning_timeout_s", option("planning_timeout_s", Num(2.0))},
                          {"execution_timeout_s", option("execution_timeout_s", Num(10.0))}})},
        {"cache_mode", option("cache_mode", Str("disable"))},
        {"target_mode", Str("absolute")},
        {"target_reference", CanonicalValue()},
        {"offset_reference", CanonicalValue()},
        {"motion", std::move(motion)},
        {"collision_rules", std::move(std::get<CanonicalValue>(rules))},
        {"per_joint_dynamics_limits", Obj({})},
        {"motion_interrupt_scopes", CanonicalValue(CanonicalValue::Array{})},
        {"runtime_object_bindings", CanonicalValue(std::move(runtime_bindings))}};
    if (const CanonicalValue *planner = Param("planner"); planner != nullptr && planner->is_object()) {
      Object set;
      for (const auto &[name, value] : planner->as_object())
        if (!value.is_null())
          set.emplace_back(name, value);
      payload.emplace_back("planner", Obj(std::move(set)));
    }
    return Obj(std::move(payload));
  }

  /// `_phase_operation`: each leg is its own operation of a child span.
  [[nodiscard]] Object PhaseOperation(const std::string_view phase, const KeyPhase key_phase,
                                      const TargetBinding &target, const std::string_view capability,
                                      CanonicalValue payload) const {
    const std::string child = std::to_string(attempt_.node_attempt_id) + ":" + std::string(phase);
    return OperationIntent(binding(), attempt_, NodeKey(key_phase), target, capability, std::move(payload),
                           ActionSpan(attempt_, child, attempt_.node_instance_id + "/" + std::string(phase),
                                      attempt_.node_attempt_id));
  }

  /// `_pick_place_intent`.
  [[nodiscard]] std::variant<Object, NodeFailure> Intent() {
    const CanonicalValue *arm_ref = Param("target");
    auto arm = binding().Target(arm_ref != nullptr ? *arm_ref : CanonicalValue());
    if (auto *failure = std::get_if<NodeFailure>(&arm))
      return std::move(*failure);
    if (std::get<TargetBinding>(arm).capabilities.count("execution.trajectory.execute") == 0U)
      return Unbound("target lacks 'execution.trajectory.execute'");
    const CanonicalValue *tool_ref = Param("tool_target");
    auto tool = binding().Target(tool_ref != nullptr ? *tool_ref : CanonicalValue());
    if (auto *failure = std::get_if<NodeFailure>(&tool))
      return std::move(*failure);
    if (std::get<TargetBinding>(tool).capabilities.count("tool.gripper.command") == 0U)
      return Unbound("tool_target lacks 'tool.gripper.command'");
    const CanonicalValue *selected_value = Param("selected_object_id");
    if (selected_value == nullptr || !selected_value->is_string() || selected_value->as_string().empty())
      return Unbound("selected_object_id must be text");
    const std::string selected = selected_value->as_string();
    kind_ = node_id() == "planning.plan_place_sequence" ? "place" : "pick";
    sequence_id_ = NodeKey(KeyPhase::kPickPlaceSequence);
    const CanonicalValue base_frame = Get("base_frame");
    const CanonicalValue identity_pose =
        Obj({{"position_m", Obj({{"x_m", Num(0.0)}, {"y_m", Num(0.0)}, {"z_m", Num(0.0)}})},
             {"orientation", Obj({{"x", Num(0.0)}, {"y", Num(0.0)}, {"z", Num(0.0)}, {"w", Num(1.0)}})}});
    CanonicalValue approach;
    CanonicalValue descend;
    CanonicalValue retreat;
    std::optional<CanonicalValue> synthesis;
    std::optional<std::string> runtime_object;
    if (kind_ == "pick") {
      approach = Obj({{"kind", Str("pose_goal")}, {"goal", identity_pose}});
      descend = CartesianMotion(identity_pose, identity_pose);
      retreat = CartesianMotion(identity_pose, identity_pose);
      auto built = Synthesis(base_frame, runtime_object);
      if (auto *failure = std::get_if<NodeFailure>(&built))
        return std::move(*failure);
      synthesis = std::move(std::get<CanonicalValue>(built));
    } else {
      const CanonicalValue place = Get("place_pose");
      const CanonicalValue *frame = place.is_object() ? place.find_object_member("frame_ref") : nullptr;
      if (!binding().IsBaseFrame(frame != nullptr ? *frame : CanonicalValue(), base_frame))
        return Unbound("place_pose.frame_ref is not the selected target base frame");
      auto wire = WirePose(place);
      if (auto *problem = std::get_if<std::string>(&wire))
        return Unbound("place_pose: " + *problem);
      const CanonicalValue &place_pose = std::get<CanonicalValue>(wire);
      const CanonicalValue offset_value = Get("approach_offset_m", CanonicalValue(CanonicalValue::Array{
                                                                        Num(0.0), Num(0.0), Num(0.05)}));
      auto offset = FiniteVector<3>(&offset_value, "approach_offset_m");
      if (auto *problem = std::get_if<std::string>(&offset))
        return Unbound(*problem);
      const auto &o = std::get<Vector3>(offset);
      const CanonicalValue *position = place_pose.find_object_member("position_m");
      const auto axis = [&](const std::string_view name) {
        return NumberOf(position->find_object_member(name)).value_or(0.0);
      };
      const CanonicalValue approach_pose =
          Obj({{"position_m", Obj({{"x_m", Num(axis("x_m") + o[0])},
                                   {"y_m", Num(axis("y_m") + o[1])},
                                   {"z_m", Num(axis("z_m") + o[2])}})},
               {"orientation", *place_pose.find_object_member("orientation")}});
      approach = Obj({{"kind", Str("pose_goal")}, {"goal", approach_pose}});
      descend = CartesianMotion(approach_pose, place_pose);
      retreat = CartesianMotion(place_pose, approach_pose);
    }
    auto tcp = TcpSelector(Param("tcp_endpoint"), Read("active_tcp"));
    if (auto *failure = std::get_if<NodeFailure>(&tcp))
      return std::move(*failure);
    const CanonicalValue &tcp_endpoint = std::get<CanonicalValue>(tcp);
    auto approach_payload = PhaseMotion("approach", KeyPhase::kPickPlaceApproachMove, std::move(approach),
                                        tcp_endpoint, std::nullopt, selected);
    if (auto *failure = std::get_if<NodeFailure>(&approach_payload))
      return std::move(*failure);
    auto descend_payload = PhaseMotion("descend", KeyPhase::kPickPlaceDescendMove, std::move(descend),
                                       tcp_endpoint, runtime_object, selected);
    if (auto *failure = std::get_if<NodeFailure>(&descend_payload))
      return std::move(*failure);
    auto retreat_payload = PhaseMotion("retreat", KeyPhase::kPickPlaceRetreatMove, std::move(retreat),
                                       tcp_endpoint, std::nullopt, selected);
    if (auto *failure = std::get_if<NodeFailure>(&retreat_payload))
      return std::move(*failure);
    // The planning preflight reads the descriptor only for a named preset
    // (production_ports.py `_gripper_payload`, its existing read scope).
    const CanonicalValue *tool_position = Param("tool_position");
    const bool named = tool_position != nullptr && tool_position->is_object() &&
                       TextOf(tool_position->find_object_member("kind")) == "named_preset";
    auto gripper = binding().Gripper(std::get<TargetBinding>(tool), named);
    if (auto *failure = std::get_if<NodeFailure>(&gripper))
      return std::move(*failure);
    auto tool_payload = ServoPayload(std::get<GripperBinding>(gripper), tool_position,
                                     Param("tool_max_effort"), Get("tool_completion_timeout_s", Num(5.0)),
                                     Get("tool_command_duration_s", Num(0.0)), false);
    if (auto *failure = std::get_if<NodeFailure>(&tool_payload))
      return std::move(*failure);
    tool_position_ = *std::get<CanonicalValue>(tool_payload)
                          .find_object_member("command_value")
                          ->find_object_member("position");
    const auto &arm_target = std::get<TargetBinding>(arm);
    Object intent{
        {"sequence_id", Str(sequence_id_)},
        {"selected_object_id", Str(selected)},
        {"carrier_frame", Get("carrier_frame_ref")},
        {"approach_operation",
         Obj(PhaseOperation("approach", KeyPhase::kPickPlaceApproach, arm_target, "execution.trajectory.execute",
                            std::move(std::get<CanonicalValue>(approach_payload))))},
        {"descend_operation",
         Obj(PhaseOperation("descend", KeyPhase::kPickPlaceDescend, arm_target, "execution.trajectory.execute",
                            std::move(std::get<CanonicalValue>(descend_payload))))},
        {"tool_operation",
         Obj(PhaseOperation("tool", KeyPhase::kPickPlaceTool, std::get<TargetBinding>(tool), "tool.gripper.command",
                            std::move(std::get<CanonicalValue>(tool_payload))))},
        {"retreat_operation",
         Obj(PhaseOperation("retreat", KeyPhase::kPickPlaceRetreat, arm_target, "execution.trajectory.execute",
                            std::move(std::get<CanonicalValue>(retreat_payload))))}};
    if (kind_ == "pick") {
      if (runtime_object.has_value())
        intent.emplace_back("selected_runtime_object_id", Str(*runtime_object));
      intent.emplace_back("synthesis", std::move(*synthesis));
    }
    selected_ = selected;
    return intent;
  }

  /// `_validated_planning_result`, then the result: planned →
  /// `_portable_pick_place_planning_output` at `output_key`;
  /// `no_feasible_candidate` → that failure (a pick carries its authored
  /// `no_feasible_plan_policy` for the failure pause, OD-411 R4).
  LeafStep Done(LeafContext &context, const Object &job) {
    const CanonicalValue *planning = Find(job, "planning_result");
    if (planning == nullptr || !planning->is_object())
      return Fail(Unbound("pick/place planning response changed its public identity"));
    const auto member = [&](const std::string_view name) { return planning->find_object_member(name); };
    const std::string status = TextOf(member("status"));
    const CanonicalValue *count = member("attempted_candidate_count");
    const CanonicalValue *reports = member("reports");
    const CanonicalValue *plan = member("plan");
    if (TextOf(member("schema_version")) != "manyforge.pick_place_planning_result.v1" ||
        TextOf(member("sequence_id")) != sequence_id_ || TextOf(member("kind")) != kind_ ||
        TextOf(member("selected_object_id")) != selected_ ||
        (status != "planned" && status != "no_feasible_candidate") || count == nullptr ||
        !IsExactInteger(*count) || count->as_number() < 0.0 || reports == nullptr || !reports->is_array() ||
        (status == "planned") != (plan != nullptr && plan->is_object()))
      return Fail(Unbound("pick/place planning response changed its public identity"));
    if (status == "no_feasible_candidate") {
      Object details{{"sequence_id", Str(sequence_id_)}};
      if (kind_ == "pick") {
        details.emplace_back("authored_failure_policy", Get("no_feasible_plan_policy", Str("pause_for_operator")));
        details.emplace_back("authored_failure_policy_parameter", Str("no_feasible_plan_policy"));
      }
      return Fail(Failure(codes::kNoFeasibleCandidate, NoFeasibleMessage(reports->as_array()), std::move(details)));
    }
    auto output = PortableOutput(plan->as_object());
    if (auto *failure = std::get_if<NodeFailure>(&output))
      return Fail(std::move(*failure));
    return Finish(context, LeafStep::Succeeded(),
                  {KeyWrite{TextOf(Param("output_key")), std::move(std::get<CanonicalValue>(output))}});
  }

  /// `_no_feasible_candidate_message`.
  [[nodiscard]] static std::string NoFeasibleMessage(const CanonicalValue::Array &reports) {
    const std::string prefix = "No feasible pick/place candidate was found";
    for (auto report = reports.rbegin(); report != reports.rend(); ++report) {
      const CanonicalValue *stages = report->is_object() ? report->find_object_member("stages") : nullptr;
      if (stages == nullptr || !stages->is_array())
        continue;
      for (auto stage = stages->as_array().rbegin(); stage != stages->as_array().rend(); ++stage) {
        if (!stage->is_object() || BoolOf(stage->find_object_member("succeeded")) != std::optional<bool>(false))
          continue;
        const CanonicalValue *error = stage->find_object_member("error");
        if (error == nullptr || !error->is_object())
          continue;
        const CanonicalValue *details = error->find_object_member("details");
        std::string diagnostic;
        for (const CanonicalValue *candidate :
             {error->find_object_member("message"),
              details != nullptr && details->is_object() ? details->find_object_member("reason") : nullptr,
              error->find_object_member("code")})
          if (diagnostic.empty())
            diagnostic = TextOf(candidate);
        if (diagnostic.empty())
          continue;
        const std::string name = TextOf(stage->find_object_member("stage"));
        std::string message = prefix + "; last rejection" + (name.empty() ? std::string() : " at " + name) + ": " + diagnostic;
        if (message.size() > 4096U)
          message.resize(4096U);
        return message;
      }
    }
    return prefix;
  }

  /// `_portable_pick_place_planning_output`.
  [[nodiscard]] std::variant<CanonicalValue, NodeFailure> PortableOutput(const Object &plan) const {
    const CanonicalValue base_frame = Get("base_frame");
    const auto stored_pose = [&](const CanonicalValue *pose) -> std::optional<CanonicalValue> {
      if (pose == nullptr || !pose->is_object())
        return std::nullopt;
      const CanonicalValue *position = pose->find_object_member("position_m");
      const CanonicalValue *orientation = pose->find_object_member("orientation");
      if (position == nullptr || orientation == nullptr || !position->is_object() || !orientation->is_object())
        return std::nullopt;
      CanonicalValue::Array xyz;
      for (const std::string_view axis : {"x_m", "y_m", "z_m"}) {
        const CanonicalValue *value = position->find_object_member(axis);
        if (value == nullptr || !value->is_number())
          return std::nullopt;
        xyz.push_back(*value);
      }
      CanonicalValue::Array xyzw;
      for (const std::string_view axis : {"x", "y", "z", "w"}) {
        const CanonicalValue *value = orientation->find_object_member(axis);
        if (value == nullptr || !value->is_number())
          return std::nullopt;
        xyzw.push_back(*value);
      }
      return Obj({{"frame_ref", Obj({{"kind", Str("target_frame")}, {"frame", base_frame}})},
                  {"position_m", CanonicalValue(std::move(xyz))},
                  {"orientation", Obj({{"xyzw", CanonicalValue(std::move(xyzw))}})}});
    };
    const auto leg = [&](const std::string_view name) {
      const CanonicalValue *value = Find(plan, name);
      return value != nullptr && value->is_object() ? value : nullptr;
    };
    const CanonicalValue *approach = leg("approach_motion");
    const CanonicalValue *descend = leg("descend_motion");
    const CanonicalValue *retreat = leg("retreat_motion");
    if (approach == nullptr || TextOf(approach->find_object_member("kind")) != "pose_goal")
      return Unbound("pick/place approach is not a pose goal");
    if (descend == nullptr || retreat == nullptr || TextOf(descend->find_object_member("kind")) != "cartesian_path" ||
        TextOf(retreat->find_object_member("kind")) != "cartesian_path")
      return Unbound("pick/place descend and retreat are not Cartesian paths");
    const auto path = [&](const CanonicalValue &motion) -> std::optional<CanonicalValue::Array> {
      const CanonicalValue *waypoints = motion.find_object_member("waypoints");
      if (waypoints == nullptr || !waypoints->is_array() || waypoints->as_array().size() < 2U)
        return std::nullopt;
      CanonicalValue::Array poses;
      for (const auto &waypoint : waypoints->as_array()) {
        auto pose = stored_pose(&waypoint);
        if (!pose.has_value())
          return std::nullopt;
        poses.push_back(std::move(*pose));
      }
      return poses;
    };
    auto descend_path = path(*descend);
    auto retreat_path = path(*retreat);
    auto approach_pose = stored_pose(approach->find_object_member("goal"));
    if (!descend_path.has_value() || !retreat_path.has_value() || !approach_pose.has_value())
      return Unbound("pick/place plan poses are malformed");
    const CanonicalValue pick = descend_path->back();
    const CanonicalValue retreat_pose = retreat_path->back();
    return Obj({{"approach_pose", std::move(*approach_pose)},
                {"descend_path", CanonicalValue(std::move(*descend_path))},
                {"pick_pose", pick},
                {"retreat_path", CanonicalValue(std::move(*retreat_path))},
                {"retreat_pose", retreat_pose},
                {"selected_object_id", Str(selected_)},
                {"tool_position", tool_position_}});
  }

  Object intent_;
  std::string kind_;
  std::string sequence_id_;
  std::string selected_;
  CanonicalValue tool_position_;
};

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
    auto members = Members();
    if (auto *failure = std::get_if<NodeFailure>(&members))
      return Fail(std::move(*failure));
    const std::string command = "simulation_" + node_id().substr(std::string_view("simulation.").size());
    return SendAndWait(context, LinkId::kExecutionHost, Element("simulator"), command,
                       std::get<Object>(std::move(members)));
  }
  LeafStep OnResult(LeafContext &context, const el::Result &result) override {
    switch (phase_) {
      case Phase::kRequest:
        break;
      case Phase::kActiveTcp:
        if (!result.ok()) {
          const auto &error = std::get<el::LinkError>(result.outcome);
          return Fail(Failure(codes::kActiveTcpResetFailed, error.message, error.details));
        }
        return Latch(context);
      case Phase::kOwnerRead:
        return OnOwnerRead(context, result);
      case Phase::kLatch:
        return OnLatch(result);
    }
    if (!result.ok()) {
      // A Start the element held before admission (a Stop's fence) is not
      // started, as every other Start (E4 row 1).
      const auto &error = std::get<el::LinkError>(result.outcome);
      if (HeldBeforeAdmission(error.code))
        return LeafStep::NotStarted(RefusalOf(error));
      return Fail(RefusalOf(error));
    }
    const Object &value = *ValueOf(result);
    const std::string outcome = TextOf(Find(value, "outcome"));
    if (outcome == "interrupted")
      return LeafStep::Interrupted(InterruptedReason(&value, "the simulator request was cancelled"));
    if (!outcome.empty() && outcome != "succeeded")
      return Fail(TerminalFailure(value, codes::kSimulationControlFailed));
    if (node_id() != "simulation.reset")
      return LeafStep::Succeeded();
    // The known reset's follow-ups, once (`_finish_reset`).
    phase_ = Phase::kActiveTcp;
    return SendAndWait(context, LinkId::kExecutionHost, Element("run"), "reset_active_tcp", {});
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

  /// The port's `_prepare`: the client's members, or the node's failure.
  [[nodiscard]] std::variant<Object, NodeFailure> Members() const {
    const Object &parameters = inputs_.parameters;
    const auto only = [&](std::initializer_list<std::string_view> names) {
      if (parameters.size() != names.size())
        return false;
      for (const auto name : names)
        if (Find(parameters, name) == nullptr)
          return false;
      return true;
    };
    if (node_id() == "simulation.reset") {
      if (!parameters.empty())
        return Unbound("simulation.reset has unexpected parameters");
      return Object{};
    }
    if (node_id() == "simulation.set_state") {
      const std::string state = TextOf(Find(parameters, "state"));
      if (!only({"state"}) || !Find(parameters, "state")->is_string() || (state != "play" && state != "pause"))
        return Unbound("simulation.set_state requires play or pause");
      return Object{{"state", Str(state)}};
    }
    if (node_id() == "simulation.step") {
      const CanonicalValue *steps = Find(parameters, "steps");
      if (!only({"steps"}) || !IsExactInteger(*steps))
        return Unbound("simulation.step requires one exact integer");
      return Object{{"steps", *steps}};
    }
    if (node_id() == "simulation.set_entity_pose")
      return EntityPoseMembers();
    return Unbound("unsupported simulator Program node: " + node_id());
  }

  /// The port's `_prepare` and `_pose_for_simulator` for the entity pose.
  [[nodiscard]] std::variant<Object, NodeFailure> EntityPoseMembers() const {
    const Object &parameters = inputs_.parameters;
    if (parameters.size() != 2U || Find(parameters, "pose") == nullptr ||
        Find(parameters, "scene_resource_id") == nullptr)
      return Unbound("simulation.set_entity_pose has an invalid parameter set");
    const SimulationRunContext *bound = services().simulation;
    if (bound == nullptr)
      return Unbound("Program-run simulation context is not bound");
    const CanonicalValue *resource_value = Find(parameters, "scene_resource_id");
    if (!SimulationIdentifierText(resource_value))
      return Unbound("scene_resource_id must be bounded non-empty identifier text");
    const std::string &resource = resource_value->as_string();
    if (!bound->declared_scene_resources.contains(resource))
      return Unbound("scene_resource_id is not declared by the Program");
    const CanonicalValue *pose = Find(parameters, "pose");
    if (!pose->is_object())
      return Unbound("simulation.set_entity_pose pose is invalid");
    const CanonicalValue *frame = pose->find_object_member("frame_ref");
    if (frame == nullptr || !frame->is_object())
      return Unbound("simulation.set_entity_pose pose.frame_ref is invalid");
    const std::string kind = TextOf(frame->find_object_member("kind"));
    std::string frame_id;
    if (kind == "cell_frame") {
      if (!bound->cell_frame_id.has_value())
        return Failure(codes::kSimulationCellFrameUnavailable,
                       "the active Deployment links no simulation entity, so the simulator cell frame is unknown");
      frame_id = *bound->cell_frame_id;
    } else if (kind == "target_frame") {
      const CanonicalValue *reference = frame->find_object_member("frame");
      if (reference == nullptr || !reference->is_object())
        return Unbound("simulation.set_entity_pose pose frame_ref.frame is invalid");
      const CanonicalValue *component = reference->find_object_member("component_id");
      const CanonicalValue *frame_name = reference->find_object_member("frame_id");
      if (!SimulationIdentifierText(component))
        return Unbound("frame component_id must be bounded non-empty identifier text");
      if (!SimulationIdentifierText(frame_name))
        return Unbound("frame frame_id must be bounded non-empty identifier text");
      const auto found = bound->target_frames.find({component->as_string(), frame_name->as_string()});
      if (found == bound->target_frames.end())
        return Unbound("Program Binding has no exact frame " + component->as_string() + "/" +
                       frame_name->as_string());
      frame_id = found->second;
    } else if (kind == "scene_resource") {
      const CanonicalValue *id = frame->find_object_member("scene_resource_id");
      if (!SimulationIdentifierText(id))
        return Unbound("pose frame scene_resource_id must be bounded non-empty identifier text");
      if (!bound->declared_scene_resources.contains(id->as_string()))
        return Unbound("pose frame does not name a declared scene resource");
      const auto found = bound->scene_entities.find(id->as_string());
      if (found == bound->scene_entities.end())
        return Unbound("scene resource '" + id->as_string() + "' has no simulator entity mapping");
      frame_id = found->second;
    } else {
      return Unbound("pose frame kind is unsupported");
    }
    const CanonicalValue *orientation = pose->find_object_member("orientation");
    if (orientation == nullptr || !orientation->is_object())
      return Unbound("simulation.set_entity_pose pose.orientation is invalid");
    const CanonicalValue *position = pose->find_object_member("position_m");
    Object simulator_pose{{"frame_id", Str(frame_id)},
                          {"position_m", position != nullptr ? *position : CanonicalValue()}};
    if (const CanonicalValue *xyzw = orientation->find_object_member("xyzw"))
      simulator_pose.emplace_back("orientation_xyzw", *xyzw);
    else if (const CanonicalValue *rpy = orientation->find_object_member("rpy_deg"))
      simulator_pose.emplace_back("orientation_rpy_deg", *rpy);
    else
      return Unbound("simulation.set_entity_pose pose orientation is absent");
    const auto entity = bound->scene_entities.find(resource);
    if (entity == bound->scene_entities.end())
      return Unbound("scene resource '" + resource + "' has no simulator entity mapping");
    return Object{{"entity", Str(entity->second)}, {"pose", Obj(std::move(simulator_pose))}};
  }

  /// After the Active TCP reset: the scene latch, or the reset's success.
  [[nodiscard]] LeafStep Latch(LeafContext &context) {
    if (services().simulation == nullptr || !services().simulation->scene_latch)
      return LeafStep::Succeeded();
    phase_ = Phase::kOwnerRead;
    return SendAndWait(context, LinkId::kManager, Element("scene"), "scene_runtime_owner_read", {});
  }

  /// production_ports.py `latch_between_nodes`'s failure.
  [[nodiscard]] static LeafStep LatchFailed(const std::string &message, const std::string &reason) {
    // describe_owner_failure: the reason once in the message.
    std::string described = message;
    if (!reason.empty() && message.find(reason) == std::string::npos)
      described += " (" + reason.substr(0U, 256U) + ")";
    return Fail(Failure(codes::kPoseSourceApplyFailed, std::move(described), {{"reason", Str(reason)}}));
  }
  [[nodiscard]] static LeafStep LatchFailed(const std::string &message) {
    return LatchFailed("between-nodes pose-source apply failed: " + message, "scene_runtime_latch_failed");
  }
  [[nodiscard]] static LeafStep LatchRefused(const std::string_view phase, const el::LinkError &error) {
    return LatchFailed(std::string(phase) + " was refused (" + error.code + "): " + error.message, error.code);
  }

  [[nodiscard]] LeafStep OnOwnerRead(LeafContext &context, const el::Result &result) {
    if (!result.ok())
      return LatchRefused("Manager identity read", std::get<el::LinkError>(result.outcome));
    const CanonicalValue *identity = Find(*ValueOf(result), "runtime_identity");
    const auto &run = binding().IntentIdentity();
    if (identity == nullptr || !identity->is_object())
      return LatchFailed("'runtime_identity'");
    if (TextOf(identity->find_object_member("retained_bundle_id")) !=
            TextOf(Find(run, "expected_retained_bundle_id")) ||
        TextOf(identity->find_object_member("graph_revision")) != TextOf(Find(run, "expected_graph_revision")))
      return LatchFailed("scene-runtime owner and captured Program deployment disagree");
    runtime_identity_ = *identity;
    phase_ = Phase::kLatch;
    return SendAndWait(context, LinkId::kManager, Element("scene"), "scene_runtime_latch_between_nodes",
                       {{"expected_runtime_identity", runtime_identity_}});
  }

  [[nodiscard]] LeafStep OnLatch(const el::Result &result) const {
    if (!result.ok())
      return LatchRefused("between-nodes latch", std::get<el::LinkError>(result.outcome));
    const Object &value = *ValueOf(result);
    const auto &run = binding().IntentIdentity();
    const CanonicalValue *identity = Find(value, "runtime_identity");
    if (identity == nullptr || content_identity::canonical_json(*identity) !=
                                   content_identity::canonical_json(runtime_identity_))
      return LatchFailed("between-nodes latch response selected another runtime");
    const CanonicalValue *initial = Find(value, "initial_projection_revision");
    const CanonicalValue *projection = Find(value, "projection_revision");
    if (initial == nullptr || !initial->is_object() || projection == nullptr || !projection->is_object())
      return LatchFailed("between-nodes latch response is incomplete");
    const auto text = [](const CanonicalValue &object, const char *name) {
      return TextOf(object.find_object_member(name));
    };
    if (text(*initial, "retained_bundle_id") != TextOf(Find(run, "expected_retained_bundle_id")) ||
        text(*initial, "graph_revision") != TextOf(Find(run, "expected_graph_revision")))
      return LatchFailed("between-nodes latch started from another captured deployment");
    const CanonicalValue *initial_scene = initial->find_object_member("scene_revision");
    const CanonicalValue *scene = projection->find_object_member("scene_revision");
    const auto revision = [](const CanonicalValue *row) {
      return row != nullptr && row->is_object() ? NumberOf(row->find_object_member("revision_id")) : std::nullopt;
    };
    if (text(*projection, "retained_bundle_id") != text(*initial, "retained_bundle_id") ||
        text(*projection, "graph_revision") != text(*initial, "graph_revision") || initial_scene == nullptr ||
        scene == nullptr || !initial_scene->is_object() || !scene->is_object() ||
        text(*scene, "scene_id") != text(*initial_scene, "scene_id") || !revision(scene).has_value() ||
        !revision(initial_scene).has_value() || *revision(scene) < *revision(initial_scene))
      return LatchFailed("between-nodes latch response changed Scene lineage");
    return LeafStep::Succeeded();
  }

  Phase phase_{Phase::kRequest};
  CanonicalValue runtime_identity_;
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
    return SendAndWait(context, LinkId::kModelReceiver, Element("model"), node_id(),
                       run.RequestMembers(node_id(), inputs_.parameters, inputs_.blackboard));
  }
  LeafStep OnResult(LeafContext &context, const el::Result &result) override {
    if (!result.ok())
      return Fail(RefusalOf(std::get<el::LinkError>(result.outcome)));
    const Object &value = *ValueOf(result);
    if (TextOf(Find(value, "outcome")) == "interrupted") {
      const std::string code = TextOf(Find(value, "reason_code"));
      return LeafStep::Interrupted(Failure(code.empty() ? codes::kModelRequestCancelled : std::string_view(code),
                                           TextOf(Find(value, "message"))));
    }
    const CanonicalValue *output = Find(value, "output");
    const CanonicalValue *key = Param("output_key");
    if (output == nullptr || key == nullptr || !key->is_string())
      return LeafStep::Succeeded();
    // The answer's `metadata` (digests, confidence, latency, snapshot
    // source): the runner kept it only in the in-memory value record's
    // `meta` (v2_owner.py `_write_output`, orchestration_values.py
    // `read_bundle`, read by tests only) and, for a persistent output key,
    // passed it to the register edit, which keeps none of these fields. Its
    // durable facts are in the audit record already committed on M5.
    // TODO(S2.2, S2.5): KeyWrite and the attempt record (batch v3) have no
    // member for it; see S2.6-REPORT §6.
    return Finish(context, LeafStep::Succeeded(), {KeyWrite{key->as_string(), *output}});
  }
};

// ---------------------------------------------------------------------------
// The kind table.
// ---------------------------------------------------------------------------

struct KindRow {
  std::string_view node_id;
  E4Class e4;
  std::unique_ptr<LeafAction> (*make)(NodeActionFactory::Shared &, const LeafCapture &, NodeCarry &, E4Class);
};

template <typename Action>
std::unique_ptr<LeafAction> Make(NodeActionFactory::Shared &shared, const LeafCapture &capture, NodeCarry &carry,
                                 const E4Class e4) {
  return std::make_unique<Action>(shared, capture, carry, e4);
}

constexpr E4Class C = E4Class::kCompletesByItself;
constexpr E4Class O = E4Class::kOpensSomething;
constexpr E4Class L = E4Class::kEngineLocal;

// Contract §3.1, in the catalog's order (content 4.0.0, 46 leaf kinds).
const std::array<KindRow, 47> kKinds{{
    {"timer", L, &Make<TimerAction>},
    {"motion.move_to_joint_target", O, &Make<MotionAction>},
    {"motion.move_to_pose", O, &Make<MotionAction>},
    {"motion.follow_cartesian_path", O, &Make<MotionAction>},
    {"motion.move_until_signal", O, &Make<MotionAction>},
    {"motion.probe_search", O, &Make<MotionAction>},
    {"motion.set_tcp", C, &Make<SetTcpAction>},
    {"scene.add_object", C, &Make<SceneAction>},
    {"scene.upsert_object", C, &Make<SceneAction>},
    {"scene.remove_object", C, &Make<SceneAction>},
    {"scene.update_object_pose", C, &Make<SceneAction>},
    {"scene.attach_carried_object", C, &Make<SceneAction>},
    {"scene.detach_carried_object", C, &Make<SceneAction>},
    {"scene.get_object_pose", C, &Make<SceneAction>},
    {"logic.check_condition", L, &Make<CheckConditionAction>},
    {"logic.set_value", C, &Make<SetValueAction>},
    {"logic.check_value", L, &Make<CheckValueAction>},
    {"logic.wait_for_value", O, &Make<WaitForValueAction>},
    {"io.set_output", C, &Make<SetOutputAction>},
    {"io.set_outputs", C, &Make<SetOutputsAction>},
    {"io.get_input", C, &Make<ReadInputAction>},
    {"io.check_input", C, &Make<ReadInputAction>},
    {"io.wait_for_input", O, &Make<WaitForInputAction>},
    {"io.clear_outside_change", C, &Make<KernelCallAction>},
    {"rules.set_active", C, &Make<KernelCallAction>},
    {"gripper.command_position", O, &Make<GripperCommandAction>},
    {"gripper.check_status", C, &Make<GripperStatusAction>},
    {"gripper.wait_for_status", L, &Make<GripperWaitAction>},
    {"model.get_frame_pose", C, &Make<FramePoseAction>},
    {"geometry.check_pose_distance", C, &Make<GeometryAction>},
    {"geometry.offset_pose", C, &Make<GeometryAction>},
    {"geometry.check_pose_bounds", C, &Make<GeometryAction>},
    {"kernel.stop_operation", C, &Make<ControlAction>},
    {"kernel.cell_stop", C, &Make<ControlAction>},
    {"kernel.reset_operation", C, &Make<ControlAction>},
    {"simulation.reset", O, &Make<SimulationAction>},
    {"simulation.set_state", O, &Make<SimulationAction>},
    {"simulation.step", O, &Make<SimulationAction>},
    {"simulation.set_entity_pose", O, &Make<SimulationAction>},
    {"assistant.query_model", O, &Make<ModelAction>},
    {"assistant.build_scene_selection", O, &Make<ModelAction>},
    {"assistant.validate_scene_selection", O, &Make<ModelAction>},
    {"planning.plan_pick_sequence", O, &Make<PlanningAction>},
    {"planning.plan_place_sequence", O, &Make<PlanningAction>},
    {"operator.request_choice", O, &Make<OperatorChoiceAction>},
    {"motion.stop_groups", C, &Make<ControlAction>},
    {"recovery.apply_offered_action", C, &Make<ControlAction>},
}};

[[nodiscard]] const KindRow *RowOf(const std::string_view node_id) {
  for (const auto &row : kKinds)
    if (row.node_id == node_id)
      return &row;
  return nullptr;
}

}  // namespace

bool SimulationIdentifierText(const CanonicalValue *value) noexcept {
  if (value == nullptr || !value->is_string())
    return false;
  const std::string &text = value->as_string();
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


// The motion operation's target and payload (production_ports.py
// `program_motion_participant`), shared by MotionAction and the correction
// preview (node_preview.cpp, RP-11).
std::variant<MotionPayloadParts, NodeFailure> MotionPayload(const CapturedBinding &binding, const std::string &node_id,
                                                            const AttemptInputs &inputs, const std::string &move_id) {
  const auto param = [&inputs](const std::string_view name) { return Find(inputs.parameters, name); };
  const auto found_tcp = inputs.blackboard.find("active_tcp");
  const CanonicalValue *active_tcp = found_tcp == inputs.blackboard.end() ? nullptr : &found_tcp->second;
  const CanonicalValue *target_ref = param("target");
  auto target_found = binding.Target(target_ref != nullptr ? *target_ref : CanonicalValue());
  if (auto *failure = std::get_if<NodeFailure>(&target_found))
    return std::move(*failure);
  const TargetBinding target = std::get<TargetBinding>(target_found);
  if (target.capabilities.count("execution.trajectory.execute") == 0U)
    return Unbound("target lacks 'execution.trajectory.execute'");
  const CanonicalValue base_frame = param("base_frame") != nullptr ? *param("base_frame") : CanonicalValue();
  if (auto refused = binding.RequireCapturedFrame(base_frame, "base_frame"))
    return std::move(*refused);
  auto tcp = TcpSelector(param("tcp_endpoint"), active_tcp);
  if (auto *failure = std::get_if<NodeFailure>(&tcp))
    return std::move(*failure);
  const std::string mode = param("target_mode") != nullptr ? TextOf(param("target_mode")) : "absolute";
  if (mode != "absolute" && mode != "relative")
    return Unbound("motion target_mode is unsupported");
  const auto reference = [&](const std::string_view name) -> std::variant<CanonicalValue, NodeFailure> {
    const CanonicalValue *value = param(name);
    return binding.MotionReference(value != nullptr ? *value : CanonicalValue(), base_frame, name);
  };
  auto target_reference = reference("target_reference");
  if (auto *failure = std::get_if<NodeFailure>(&target_reference))
    return std::move(*failure);
  auto offset_reference = reference("offset_reference");
  if (auto *failure = std::get_if<NodeFailure>(&offset_reference))
    return std::move(*failure);
  auto motion = MotionSpec(node_id, inputs.parameters);
  if (auto *failure = std::get_if<NodeFailure>(&motion))
    return std::move(*failure);
  const CanonicalValue *rules_value = param("collision_rules");
  auto rules = binding.CollisionRules(
      rules_value != nullptr ? *rules_value : CanonicalValue(CanonicalValue::Array{}), std::nullopt);
  if (auto *failure = std::get_if<NodeFailure>(&rules))
    return std::move(*failure);
  const auto get = [&](const std::string_view name) {
    const CanonicalValue *value = param(name);
    return value != nullptr ? *value : CanonicalValue();
  };
  Object payload{
      {"kind", Str("motion")},
      {"move_id", Str(move_id)},
      {"base_frame", base_frame},
      {"tcp_endpoint", std::move(std::get<CanonicalValue>(tcp))},
      {"tolerances", Obj({{"joint_position_tol_rad", get("joint_position_tol_rad")},
                          {"translation_tol_m", get("translation_tol_m")},
                          {"rotation_tol_rad", get("rotation_tol_rad")}})},
      {"speed_profile", Obj({{"velocity_scale", get("velocity_scale")},
                             {"acceleration_scale", get("acceleration_scale")},
                             {"max_tcp_linear_speed_mps", get("max_tcp_linear_speed_mps")}})},
      // R7: counted by the element from this Start, never from a prepare.
      {"timeouts", Obj({{"planning_timeout_s", get("planning_timeout_s")},
                        {"execution_timeout_s", get("execution_timeout_s")}})},
      {"cache_mode", get("cache_mode")},
      {"target_mode", Str(mode)},
      {"target_reference", std::move(std::get<CanonicalValue>(target_reference))},
      {"offset_reference", std::move(std::get<CanonicalValue>(offset_reference))},
      {"motion", std::move(std::get<CanonicalValue>(motion))},
      {"collision_rules", std::move(std::get<CanonicalValue>(rules))},
      {"per_joint_dynamics_limits",
       param("per_joint_dynamics_limits") != nullptr ? *param("per_joint_dynamics_limits") : Obj({})},
      {"motion_interrupt_scopes", CanonicalValue(CanonicalValue::Array{})},
      {"runtime_object_bindings", CanonicalValue(CanonicalValue::Array{})}};
  // The goal frame: only when the goal is not stated in the base frame.
  const CanonicalValue *goal = param(node_id == "motion.follow_cartesian_path" ? "path" : "goal");
  if (node_id != "motion.move_to_joint_target" && goal != nullptr) {
    CanonicalValue::Array poses = goal->is_array() ? goal->as_array() : CanonicalValue::Array{*goal};
    std::optional<CanonicalValue> first;
    for (const auto &pose : poses) {
      const CanonicalValue *frame = pose.is_object() ? pose.find_object_member("frame_ref") : nullptr;
      const CanonicalValue here = frame != nullptr ? *frame : CanonicalValue();
      const CanonicalValue normalized = binding.IsBaseFrame(here, base_frame) ? CanonicalValue() : here;
      if (first.has_value() && !(*first == normalized))
        return Unbound("waypoints must all use one frame");
      first = normalized;
    }
    if (first.has_value() && !first->is_null()) {
      if (mode != "absolute")
        return Unbound("the goal frame must be the base frame for a relative goal");
      auto resolved = binding.Frame(*first, "goal.frame_ref");
      if (auto *failure = std::get_if<NodeFailure>(&resolved))
        return std::move(*failure);
      payload.emplace_back("goal_frame_reference", std::move(std::get<CanonicalValue>(resolved)));
    }
  }
  if (const CanonicalValue *planner = param("planner"); planner != nullptr && planner->is_object()) {
    Object set;
    for (const auto &[name, value] : planner->as_object())
      if (!value.is_null())
        set.emplace_back(name, value);
    payload.emplace_back("planner", Obj(std::move(set)));
  }
  return MotionPayloadParts{target, Obj(std::move(payload))};
}

FactKey CellFactKey() { return MakeFactKey(std::string(el::kFactCell), {}); }

FactKey SceneRevisionFactKey() { return MakeFactKey(std::string(el::kFactSceneRevision), {}); }

FactKey ActiveTcpFactKey(const std::string_view component_id) {
  return MakeFactKey(std::string(el::kFactSystemValue),
                     {{"kind", Str("active_tcp")},
                      {"target", Obj({{"component_id", Str(component_id)}})}});
}

NodeActionFactory::NodeActionFactory(NodeActionServices services, RunnerKeyMinter &keys,
                                     std::map<std::string, LeafCapture, std::less<>> leaves)
    : shared_(std::make_unique<Shared>(keys)) {
  shared_->services = services;
  shared_->leaves = std::move(leaves);
}

NodeActionFactory::~NodeActionFactory() = default;

std::variant<std::unique_ptr<LeafAction>, NodeFailure> NodeActionFactory::NewAttempt(const NodeSpec &leaf,
                                                                                     const NodeAttempt &) {
  const KindRow *row = RowOf(leaf.node_id);
  const auto capture = shared_->leaves.find(leaf.node_instance_id);
  if (row == nullptr || capture == shared_->leaves.end() || capture->second.inputs.node_id != leaf.node_id)
    return Failure(codes::kProgramCaptureResolutionFailed, "the engine has no action for this captured node",
                   {{"node_instance_id", Str(leaf.node_instance_id)}, {"problem", Str("node_kind_unsupported")}});
  NodeCarry &carry = shared_->carry[leaf.node_instance_id];
  return row->make(*shared_, capture->second, carry, row->e4);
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
      ids.push_back(row.node_id);
    return ids;
  }();
  return kinds;
}

}  // namespace manyforge::program_engine
