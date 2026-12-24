// The one RunReadiness computation; see run_readiness.hpp. A port of
// manyforge_headless_api/component_model.py `run_readiness` (and its
// `latch_summary`, `program_not_executable`, `rule_hold_meets_program`):
// same reasons and order. A reason is typed (l2.fbs ReadinessReason): its
// code, the ids it names and the typed cause; no text (OD-516 (3.2)), the
// presentation renders it from the catalog.

#include "manyforge_headless/run_readiness.hpp"

#include "manyforge_headless/operator_alarm_owner.hpp"

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/typed_error.hpp>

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
namespace core = manyforge::core;

constexpr std::string_view kInvalid = "execution_command_response_invalid";
constexpr std::string_view kIdleCycleState = "idle_after_reset";
constexpr std::string_view kResumeCommand = "program_resume_halt";
constexpr std::string_view kDataExchangeServerConflict = "data_exchange_server_conflict";

/// A malformed component-model answer: the answer's field path.
[[noreturn]] void Invalid(std::string path, const core::ProblemKind kind) {
  throw OperatorAlarmError(core::ProblemError(std::move(path), kind)
                               .AsError(std::string(kInvalid)));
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
    Invalid(std::string(name), core::ProblemKind::wrong_type);
  std::size_t index = 0U;
  for (const auto &row : value->as_array()) {
    if (!row.is_object())
      Invalid(std::string(name) + "[" + std::to_string(index) + "]",
              core::ProblemKind::wrong_type);
    ++index;
  }
  return value->as_array();
}

std::vector<std::string> Texts(const CanonicalValue &model,
                               const std::string_view name) {
  std::vector<std::string> result;
  const auto *value = Member(model, name);
  if (value == nullptr) return result;
  if (!value->is_array())
    Invalid(std::string(name), core::ProblemKind::wrong_type);
  std::size_t index = 0U;
  for (const auto &item : value->as_array()) {
    if (!item.is_string())
      Invalid(std::string(name) + "[" + std::to_string(index) + "]",
              core::ProblemKind::wrong_type);
    result.push_back(item.as_string());
    ++index;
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

const std::string &RequiredText(const CanonicalValue &object,
                                const std::string_view name) {
  const auto *value = Member(object, name);
  if (value == nullptr || !value->is_string())
    Invalid(std::string(name), core::ProblemKind::missing);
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

CanonicalValue Reason(std::string code, CanonicalValue::Object ids = {}) {
  ids.emplace_back("code", CanonicalValue(std::move(code)));
  return CanonicalValue(std::move(ids));
}

const std::string &ReasonCode(const CanonicalValue &reason) {
  return reason.find_object_member("code")->as_string();
}

/// A component's Fault or Stop as the typed cause of a reason (C18, l2.fbs
/// ReadinessReason.cause is an ErrorCause: code, reason, producer, external
/// text; no details). A fault is `component_fault`, a Stop `stopped_by_estop`;
/// the fault's own facts stay on the component's row, and the controller's own
/// text stays the cause's `external_text`.
CanonicalValue StateCause(bool fault, const CanonicalValue &fault_or_stop) {
  CanonicalValue::Object cause;
  if (fault) {
    cause.emplace_back("code", CanonicalValue(std::string(core::error_codes::kComponentFault)));
    cause.emplace_back("reason", CanonicalValue(std::string("component_fault")));
  } else {
    // `reason` is omittable, never null: a Stop names none.
    cause.emplace_back("code", CanonicalValue(std::string(core::error_codes::kStoppedByEstop)));
  }
  cause.emplace_back("producer", CanonicalValue(std::string("component_manager")));
  if (const auto *external = Member(fault_or_stop, "external_text"))
    cause.emplace_back("external_text", *external);
  return CanonicalValue(std::move(cause));
}

/// A blocked component's identity and cause. A Stop or fault takes precedence
/// over the offline reason.
CanonicalValue::Object ComponentIds(const std::string &component_id,
                                    const CanonicalValue &row,
                                    const CanonicalValue *offline_reason_code = nullptr) {
  CanonicalValue::Object ids{{"component_id", CanonicalValue(component_id)}};
  if (const auto *stop = Member(row, "stop"))
    ids.emplace_back("cause", StateCause(false, *stop));
  else if (const auto *fault = Member(row, "fault"))
    ids.emplace_back("cause", StateCause(true, *fault));
  else if (offline_reason_code != nullptr && offline_reason_code->is_string() &&
           offline_reason_code->as_string() == kDataExchangeServerConflict)
    ids.emplace_back("cause", CanonicalValue(CanonicalValue::Object{
        {"code", *offline_reason_code},
        {"reason", CanonicalValue("multiple_status_publishers")},
        {"producer", CanonicalValue("component_manager")}}));
  return ids;
}

/// `cell_latched`, naming the leading blocking cause (its component and its
/// Stop or fault); none for an unexplained latch.
CanonicalValue LatchReason(const std::vector<const CanonicalValue *> &causes) {
  if (causes.empty()) return Reason("cell_latched");
  const auto &first = *causes.front();
  return Reason("cell_latched",
                ComponentIds(RequiredText(first, "component_id"), first));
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
  return Reason("program_not_executable");
}

/// A rule hold's execution-group components: its typed `component_ids`
/// array (resource_addressed_kernel_global_io_rules.cpp ReadRuleHolds).
std::vector<std::string> HoldComponentIds(const CanonicalValue &details) {
  std::vector<std::string> ids;
  const auto *value = Member(details, "component_ids");
  if (value == nullptr || !value->is_array()) return ids;
  for (const auto &id : value->as_array())
    if (id.is_string()) ids.push_back(id.as_string());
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
    for (const auto &id : HoldComponentIds(details))
      if (motion.contains(id)) return true;
    return false;
  }
  return true;
}

/// A cycle-unknown reason this build knows; another is refused.
void CheckCycleUnknown(const std::string &code) {
  if (code == "program_control_state_synchronizing" ||
      code == "program_control_source_unavailable")
    return;
  // The cycle status named a reason this build does not know: the peer's code
  // is its data, so it travels as the marked outside text.
  throw OperatorAlarmError(
      core::ProblemError("program_cycle_status.reason",
                         core::ProblemKind::unsupported, code)
          .AsError("run_readiness_request_invalid"));
}

}  // namespace

RunCycleFacts RunCycleFactsOf(const CanonicalValue &program_cycle) {
  const auto *state = Member(program_cycle, "state");
  if (state == nullptr || !state->is_string())
    throw OperatorAlarmError(core::ProblemError("state", core::ProblemKind::missing)
                                 .AsError("program_runner_response_invalid"));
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

bool ComponentModelManualOperationResident(const CanonicalValue &component_model) {
  const auto *resident = Member(component_model, "manual_operation_resident");
  return resident != nullptr && resident->is_bool() && resident->as_bool();
}

bool ComponentModelAuthoringAllowed(const CanonicalValue &component_model) {
  const auto *allowed = Member(component_model, "authoring_allowed");
  return allowed != nullptr && allowed->is_bool() && allowed->as_bool();
}

CanonicalValue RunReadiness(const CanonicalValue &model,
                            const RunReadinessCycle &cycle,
                            const CanonicalValue &applied_status,
                            const bool manual_operation_in_progress,
                            const bool authoring_allowed) {
  const auto &states = Rows(model, "component_states", true);
  const auto *latch = Member(model, "cell_latch");
  const auto *latched = latch != nullptr ? Member(*latch, "latched") : nullptr;
  if (latched == nullptr || !latched->is_bool())
    Invalid("cell_latch.latched", core::ProblemKind::wrong_type);
  const auto &causes = Rows(*latch, "causes", true);
  const auto &samples = Rows(model, "signal_samples", true);
  const auto &holds = Rows(model, "rule_holds", true);
  const auto &blocks = Rows(model, "execution_blocks", false);
  const auto required_signals = Texts(model, "required_signal_ids");
  const auto motion_ids = Texts(model, "program_motion_component_ids");
  const std::set<std::string> motion(motion_ids.begin(), motion_ids.end());

  CanonicalValue::Array reasons;
  const auto *unknown = std::get_if<RunCycleUnknown>(&cycle);
  if (unknown != nullptr) {
    CheckCycleUnknown(unknown->code);
    reasons.push_back(Reason(unknown->code));
  }
  if (manual_operation_in_progress)
    reasons.push_back(Reason("manual_operation_in_progress"));

  std::set<std::string> simulator_ids;
  std::set<std::string> owners;
  for (const auto &state : states) {
    const auto &id = RequiredText(state, "component_id");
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
    reasons.push_back(LatchReason(blocking_causes));
  for (const auto &block : blocks) {
    CanonicalValue::Object ids;
    if (const auto *details = Member(block, "details"))
      if (const auto *component = Member(*details, "component_id");
          component != nullptr && component->is_string())
        ids.emplace_back("component_id", *component);
    reasons.push_back(Reason(Text(Member(block, "code"), "None"), std::move(ids)));
  }
  if (auto problem = ProgramNotExecutable(applied_status))
    reasons.push_back(std::move(*problem));
  for (const auto &state : states) {
    // `sim_reset` is the simulator discriminator. Its own offline/fault
    // state is visible but does not block Execute.
    if (HasCapability(state, "sim_reset")) continue;
    const auto &id = RequiredText(state, "component_id");
    const auto &lifecycle = RequiredText(state, "lifecycle");
    if (simulator_ids.contains(id)) continue;
    const auto *reason = Member(state, "reason");
    const auto *reason_code = reason != nullptr ? Member(*reason, "code") : nullptr;
    if (Member(state, "stop") != nullptr || lifecycle == "fault" ||
        lifecycle == "offline") {
      reasons.push_back(Reason("component_unhealthy", ComponentIds(
          id, state, lifecycle == "offline" ? reason_code : nullptr)));
      continue;
    }
    const bool not_playing =
        reason_code != nullptr && reason_code->is_string() &&
        (reason_code->as_string() == "simulation_paused" ||
         reason_code->as_string() == "simulation_stopped");
    if (lifecycle != "enabled" &&
        !(lifecycle == "prepared" && (owners.contains(id) || not_playing)))
      reasons.push_back(Reason("component_not_enabled",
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
    CanonicalValue::Object ids{
        {"rule_id", CanonicalValue(rule_id)},
        {"scope", CanonicalValue(Text(Member(details, "scope"), "everything"))}};
    const auto *scope = Member(details, "scope");
    if (scope != nullptr && scope->is_string() &&
        scope->as_string() == "execution_groups") {
      CanonicalValue::Array components;
      for (auto &id : HoldComponentIds(details))
        components.emplace_back(std::move(id));
      ids.emplace_back("component_ids", CanonicalValue(std::move(components)));
    }
    auto row = Reason("rule_holds", std::move(ids));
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
      reasons.push_back(Reason("input_not_fresh",
                               {{"signal_id", CanonicalValue(signal_id)}}));
  }

  const auto *facts = std::get_if<RunCycleFacts>(&cycle);
  const bool resume_allowed = facts != nullptr && facts->resume_halt_allowed;
  CanonicalValue::Array run_reasons = reasons;
  if (facts != nullptr && facts->state != kIdleCycleState) {
    run_reasons.push_back(Reason("run_in_progress"));
    if (facts->state == "running" && !resume_allowed)
      run_reasons.push_back(Reason("program_motion_running"));
  }
  // The Kernel has not accepted the cell's new state yet (after a Reset, an
  // Enable or an Apply). Any other reason explains itself.
  if (run_reasons.empty() && !authoring_allowed)
    run_reasons.push_back(Reason("cell_admission_pending"));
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
