// The one RunReadiness computation; see run_readiness.hpp. A port of
// manyforge_headless_api/component_model.py `run_readiness` (and its
// `latch_summary`, `program_not_executable`, `rule_hold_meets_program`):
// same reasons, messages and order.

#include "manyforge_headless/run_readiness.hpp"

#include "manyforge_headless/operator_alarm_owner.hpp"

#include <manyforge_content_identity/canonical_value.hpp>

#include <algorithm>
#include <cstddef>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::headless {
namespace {

using content_identity::CanonicalValue;

constexpr std::string_view kInvalid = "execution_command_response_invalid";
constexpr std::string_view kIdleCycleState = "idle_after_reset";
constexpr std::string_view kResumeCommand = "program_resume_halt";

[[noreturn]] void Invalid(const std::string &message) {
  throw OperatorAlarmError(std::string(kInvalid),
                           "component model " + message);
}

const CanonicalValue *Member(const CanonicalValue &object,
                             const std::string_view name) {
  return object.is_object() ? object.find_object_member(name) : nullptr;
}

/// A list of objects, or [] when absent (`default`); anything else refused.
const CanonicalValue::Array &Rows(const CanonicalValue &model,
                                  const std::string_view name,
                                  const bool required) {
  static const CanonicalValue::Array kEmpty;
  const auto *value = Member(model, name);
  if (value == nullptr && !required) return kEmpty;
  if (value == nullptr || !value->is_array())
    Invalid(std::string(name) + " must be a list of objects");
  for (const auto &row : value->as_array())
    if (!row.is_object()) Invalid(std::string(name) + " must be a list of objects");
  return value->as_array();
}

std::vector<std::string> Texts(const CanonicalValue &model,
                               const std::string_view name) {
  std::vector<std::string> result;
  const auto *value = Member(model, name);
  if (value == nullptr) return result;
  if (!value->is_array()) Invalid(std::string(name) + " is invalid");
  for (const auto &item : value->as_array()) {
    if (!item.is_string()) Invalid(std::string(name) + " is invalid");
    result.push_back(item.as_string());
  }
  return result;
}

/// Python's `str(value)` for the texts the rule shows: a string as it is,
/// a missing or null value as `fallback`, anything else as its JSON.
std::string Text(const CanonicalValue *value, const std::string_view fallback) {
  if (value == nullptr || value->is_null()) return std::string(fallback);
  if (value->is_string()) return value->as_string();
  return content_identity::canonical_json(*value);
}

/// A truthy text (Python `x or default`): a non-empty string.
const std::string *NonEmptyText(const CanonicalValue *value) {
  return value != nullptr && value->is_string() && !value->as_string().empty()
             ? &value->as_string()
             : nullptr;
}

const std::string &RequiredText(const CanonicalValue &object,
                                const std::string_view name,
                                const std::string_view label) {
  const auto *value = Member(object, name);
  if (value == nullptr || !value->is_string())
    Invalid(std::string(label) + " has no " + std::string(name));
  return value->as_string();
}

bool HasCapability(const CanonicalValue &state, const std::string_view name) {
  const auto *capabilities = Member(state, "capabilities");
  if (capabilities == nullptr || !capabilities->is_array()) return false;
  return std::any_of(capabilities->as_array().begin(),
                     capabilities->as_array().end(), [&](const auto &item) {
                       return item.is_string() && item.as_string() == name;
                     });
}

CanonicalValue Reason(std::string code, std::string message,
                      CanonicalValue::Object ids = {}) {
  ids.emplace_back("code", CanonicalValue(std::move(code)));
  ids.emplace_back("message", CanonicalValue(std::move(message)));
  return CanonicalValue(std::move(ids));
}

const std::string &ReasonCode(const CanonicalValue &reason) {
  return reason.find_object_member("code")->as_string();
}

/// "N errors require attention · <leading cause>" (or the single cause).
std::string LatchSummary(const std::vector<const CanonicalValue *> &causes) {
  if (causes.empty()) return "Cell latched";
  const auto &first = *causes.front();
  std::string lead = RequiredText(first, "component_id", "cell latch cause") + ": ";
  if (const auto *fault = Member(first, "fault"))
    lead += RequiredText(*fault, "message", "cell latch fault");
  else if (const auto *stop = Member(first, "stop"))
    lead += RequiredText(*stop, "message", "cell latch stop");
  else {
    const auto &kind = RequiredText(first, "kind", "cell latch cause");
    lead += kind == "offline"            ? std::string("offline")
            : kind == "activity_unknown" ? std::string("activity unknown")
                                         : kind;
  }
  if (causes.size() == 1U) return lead;
  return std::to_string(causes.size()) +
         " errors require attention \xC2\xB7 " + lead;
}

/// The applied Program's binding problem, from its status (null: unknown).
std::optional<CanonicalValue> ProgramNotExecutable(const CanonicalValue &status) {
  if (!status.is_object() || status.as_object().empty()) return std::nullopt;
  const auto *revision = Member(status, "program_revision");
  if (revision == nullptr || revision->is_null()) return std::nullopt;
  const auto *executable = Member(status, "executable");
  // Python truthiness of `status.get("executable")`.
  if (executable != nullptr &&
      ((executable->is_bool() && executable->as_bool()) ||
       (executable->is_string() && !executable->as_string().empty()) ||
       (executable->is_number() && executable->as_number() != 0.0)))
    return std::nullopt;
  std::string targets;
  const auto *outcome = Member(status, "non_executable");
  const auto *rows = outcome != nullptr ? Member(*outcome, "unresolved_targets")
                                        : nullptr;
  if (rows != nullptr && rows->is_array()) {
    for (const auto &row : rows->as_array()) {
      const auto *target = Member(row, "target");
      if (target == nullptr || !target->is_object()) continue;
      if (!targets.empty()) targets += ", ";
      targets += Text(Member(*target, "component_id"), "None") + " / " +
                 Text(Member(*target, "command_target_id"), "None");
    }
  }
  const auto *message_value = NonEmptyText(Member(status, "message"));
  std::string message = message_value != nullptr
                            ? *message_value
                            : "The applied Program can't run in this Deployment";
  return Reason("program_not_executable",
                targets.empty() ? message : message + " (" + targets + ")");
}

std::vector<std::string> SplitIds(const std::string &text) {
  std::vector<std::string> ids;
  std::size_t start = 0U;
  for (;;) {
    const auto end = text.find(',', start);
    auto part = text.substr(start, end == std::string::npos ? std::string::npos
                                                            : end - start);
    if (!part.empty()) ids.push_back(std::move(part));
    if (end == std::string::npos) break;
    start = end + 1U;
  }
  return ids;
}

/// A hold's scope meets the Program: `everything` (and any other scope)
/// always; `all_motion` when the Program moves anything; execution groups
/// when one of their components is a Program motion component.
bool RuleHoldMeetsProgram(const CanonicalValue &details,
                          const std::set<std::string> &motion) {
  const auto *scope = Member(details, "scope");
  const std::string scope_text =
      scope != nullptr && scope->is_string() ? scope->as_string() : "";
  if (scope_text == "all_motion") return !motion.empty();
  if (scope_text == "execution_groups") {
    for (const auto &id : SplitIds(Text(Member(details, "component_ids"), "")))
      if (motion.contains(id)) return true;
    return false;
  }
  return true;
}

std::string CycleUnknownMessage(const std::string &code) {
  if (code == "program_control_state_synchronizing")
    return "The Program state is still synchronizing";
  if (code == "program_control_source_unavailable")
    return "The Program state is unavailable";
  throw OperatorAlarmError("run_readiness_request_invalid",
                           "unknown Program cycle reason " + code);
}

}  // namespace

RunCycleFacts RunCycleFactsOf(const CanonicalValue &program_cycle) {
  const auto *state = Member(program_cycle, "state");
  if (state == nullptr || !state->is_string())
    throw OperatorAlarmError("program_runner_response_invalid",
                             "Program cycle status has no state");
  RunCycleFacts facts{state->as_string(), false};
  const auto *commands = Member(program_cycle, "allowed_commands");
  if (commands != nullptr && commands->is_array())
    for (const auto &command : commands->as_array()) {
      const auto *kind = Member(command, "command_kind");
      const auto *allowed = Member(command, "allowed");
      if (kind != nullptr && kind->is_string() &&
          kind->as_string() == kResumeCommand && allowed != nullptr &&
          allowed->is_bool() && allowed->as_bool())
        facts.resume_halt_allowed = true;
    }
  return facts;
}

bool ManualOperationResident(const CanonicalValue &control_state) {
  const auto *control = Member(control_state, "control_state");
  const auto *operations =
      control != nullptr ? Member(*control, "manual_operations") : nullptr;
  if (operations == nullptr || !operations->is_array()) return false;
  return std::any_of(operations->as_array().begin(),
                     operations->as_array().end(), [](const auto &row) {
                       const auto *resident = Member(row, "resident");
                       return resident != nullptr && resident->is_bool() &&
                              resident->as_bool();
                     });
}

CanonicalValue RunReadiness(const CanonicalValue &model,
                            const RunReadinessCycle &cycle,
                            const CanonicalValue &applied_status,
                            const bool manual_operation_in_progress) {
  const auto &states = Rows(model, "component_states", true);
  const auto *latch = Member(model, "cell_latch");
  const auto *latched = latch != nullptr ? Member(*latch, "latched") : nullptr;
  if (latched == nullptr || !latched->is_bool()) Invalid("cell_latch is invalid");
  const auto &causes = Rows(*latch, "causes", true);
  const auto &samples = Rows(model, "signal_samples", true);
  const auto &holds = Rows(model, "rule_holds", true);
  const auto &blocks = Rows(model, "execution_blocks", false);
  const auto required_signals = Texts(model, "required_signal_ids");
  const auto motion_ids = Texts(model, "program_motion_component_ids");
  const std::set<std::string> motion(motion_ids.begin(), motion_ids.end());

  CanonicalValue::Array reasons;
  const auto *unknown = std::get_if<RunCycleUnknown>(&cycle);
  if (unknown != nullptr)
    reasons.push_back(Reason(unknown->code, CycleUnknownMessage(unknown->code)));
  if (manual_operation_in_progress)
    reasons.push_back(Reason("manual_operation_in_progress",
                             "A manual operation is in progress; wait for it or Stop it"));

  std::set<std::string> simulator_ids;
  std::set<std::string> owners;
  for (const auto &state : states) {
    const auto &id = RequiredText(state, "component_id", "component state");
    if (HasCapability(state, "sim_reset")) simulator_ids.insert(id);
    if (const auto *owner = Member(state, "owner_id"); owner != nullptr)
      owners.insert(Text(owner, "None"));
  }
  std::vector<const CanonicalValue *> blocking_causes;
  for (const auto &cause : causes)
    if (!simulator_ids.contains(Text(Member(cause, "component_id"), "None")))
      blocking_causes.push_back(&cause);
  // Core excludes a simulator's own state from the canonical cell latch.
  // Ignore a simulator-only cause from a mixed-version runtime too, while
  // keeping every ordinary component cause (and an unexplained latch).
  if (latched->as_bool() && (!blocking_causes.empty() || causes.empty()))
    reasons.push_back(Reason("cell_latched", LatchSummary(blocking_causes)));
  for (const auto &block : blocks) {
    CanonicalValue::Object ids;
    if (const auto *details = Member(block, "details"))
      if (const auto *component = Member(*details, "component_id");
          component != nullptr && component->is_string())
        ids.emplace_back("component_id", *component);
    reasons.push_back(Reason(Text(Member(block, "code"), "None"),
                             Text(Member(block, "message"), ""), std::move(ids)));
  }
  if (auto problem = ProgramNotExecutable(applied_status))
    reasons.push_back(std::move(*problem));
  for (const auto &state : states) {
    // `sim_reset` is the simulator discriminator. Its own offline/fault
    // state is visible but does not block Execute.
    if (HasCapability(state, "sim_reset")) continue;
    const auto &id = RequiredText(state, "component_id", "component state");
    const auto &lifecycle = RequiredText(state, "lifecycle", "component state");
    if (simulator_ids.contains(id)) continue;
    const auto *stop = Member(state, "stop");
    const auto *fault = Member(state, "fault");
    const auto *reason = Member(state, "reason");
    if (stop != nullptr || lifecycle == "fault" || lifecycle == "offline") {
      std::string detail;
      if (stop != nullptr)
        detail = RequiredText(*stop, "message", "component stop");
      else if (fault != nullptr)
        detail = RequiredText(*fault, "message", "component fault");
      else
        detail = Text(reason != nullptr ? Member(*reason, "message") : nullptr,
                      lifecycle);
      reasons.push_back(Reason("component_unhealthy",
                               id + " is " + lifecycle + ": " + detail,
                               {{"component_id", CanonicalValue(id)}}));
      continue;
    }
    const auto *reason_code = reason != nullptr ? Member(*reason, "code") : nullptr;
    const bool not_playing =
        reason_code != nullptr && reason_code->is_string() &&
        (reason_code->as_string() == "simulation_paused" ||
         reason_code->as_string() == "simulation_stopped");
    if (lifecycle != "enabled" &&
        !(lifecycle == "prepared" && (owners.contains(id) || not_playing)))
      reasons.push_back(Reason("component_not_enabled", id + " is not enabled",
                               {{"component_id", CanonicalValue(id)}}));
  }
  // Every hold is shown with its scope; only one meeting the Program's
  // motion blocks Execute/Resume.
  CanonicalValue::Array other_holds;
  static const CanonicalValue kNoDetails{CanonicalValue::Object{}};
  for (const auto &hold : holds) {
    const auto *details_value = Member(hold, "details");
    const auto &details = details_value != nullptr ? *details_value : kNoDetails;
    const auto rule_id = Text(Member(details, "rule_id"), "");
    const auto *message = NonEmptyText(Member(hold, "message"));
    CanonicalValue::Object ids{
        {"rule_id", CanonicalValue(rule_id)},
        {"scope", CanonicalValue(Text(Member(details, "scope"), "everything"))}};
    const auto *scope = Member(details, "scope");
    if (scope != nullptr && scope->is_string() &&
        scope->as_string() == "execution_groups") {
      CanonicalValue::Array components;
      for (auto &id : SplitIds(Text(Member(details, "component_ids"), "")))
        components.emplace_back(std::move(id));
      ids.emplace_back("component_ids", CanonicalValue(std::move(components)));
    }
    auto row = Reason("rule_holds",
                      message != nullptr ? *message
                                         : "Rule " + rule_id + " holds its scope",
                      std::move(ids));
    (RuleHoldMeetsProgram(details, motion) ? reasons : other_holds)
        .push_back(std::move(row));
  }
  for (const auto &signal_id : required_signals) {
    const CanonicalValue *sample = nullptr;
    // The last sample of an id wins, as the Python dict did.
    for (const auto &row : samples) {
      const auto *id = Member(row, "signal_id");
      if (id != nullptr && id->is_string() && id->as_string() == signal_id)
        sample = &row;
    }
    const auto *fresh = sample != nullptr ? Member(*sample, "fresh") : nullptr;
    if (fresh == nullptr || !fresh->is_bool() || !fresh->as_bool())
      reasons.push_back(Reason("input_not_fresh", signal_id + " has no fresh value",
                               {{"signal_id", CanonicalValue(signal_id)}}));
  }

  const auto *facts = std::get_if<RunCycleFacts>(&cycle);
  const bool resume_allowed = facts != nullptr && facts->resume_halt_allowed;
  CanonicalValue::Array run_reasons = reasons;
  if (facts != nullptr && facts->state != kIdleCycleState) {
    run_reasons.push_back(Reason("run_in_progress",
                                 "A Program run is in progress; Reset it first"));
    if (facts->state == "running" && !resume_allowed)
      run_reasons.push_back(Reason(
          "program_motion_running",
          "The Program run isn't stopped; Resume needs a stopped run"));
  }
  const bool can_execute = run_reasons.empty();
  // A rule hold gates only its own scope; the kernel refuses motion in that
  // scope (`rule_holds`), so it doesn't hold every group here.
  const bool motion_clear =
      std::all_of(reasons.begin(), reasons.end(), [](const auto &reason) {
        return ReasonCode(reason) == "rule_holds";
      });
  const bool can_resume = resume_allowed && reasons.empty();
  for (auto &hold : other_holds) run_reasons.push_back(std::move(hold));
  return CanonicalValue(CanonicalValue::Object{
      {"blocked_reasons", CanonicalValue(std::move(run_reasons))},
      {"can_execute", CanonicalValue(can_execute)},
      {"can_resume", CanonicalValue(can_resume)},
      {"motion_clear", CanonicalValue(motion_clear)},
  });
}

}  // namespace manyforge::headless
