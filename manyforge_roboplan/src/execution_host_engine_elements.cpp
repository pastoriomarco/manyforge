#include "execution_host_engine_elements.hpp"

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/request_key.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <condition_variable>
#include <stop_token>
#include <thread>
#include <exception>
#include <pthread.h>

namespace manyforge::roboplan_backend::host_detail::engine_elements {
namespace {

constexpr std::string_view kCommandVersion = "manyforge.execution_command.v5";
constexpr std::string_view kInvalidCode = "execution_command_invalid";
constexpr std::string_view kNotAvailableCode = "engine_request_not_available";
constexpr std::string_view kConditionUnsupportedCode = "watch_value_condition_unsupported";

using K = ElementKind;
constexpr auto kOpens = E4::kOpens;
constexpr auto kCompletes = E4::kCompletes;
constexpr auto kToday = Serving::kToday;
constexpr auto kElement = Serving::kElement;
constexpr auto kNotYet = Serving::kNotYet;
constexpr auto kStable = Lane::kStableKernel;
constexpr auto kComposition = Lane::kComposition;
constexpr auto kPlanning = Lane::kPlanning;

// Contract §3.1 and §3.2, the host's rows. Every (element, command) the
// router serves (`engine_routing::RouteOf`) has exactly one row here.
constexpr std::array kCatalog{
    // Robot (§5.1).
    CatalogRow{K::kRobot, "submit", kOpens, kToday, "submit", kPlanning},
    CatalogRow{K::kRobot, "prepare", kCompletes, kNotYet, "S4.1", kPlanning},
    CatalogRow{K::kRobot, "discard_preparation", kCompletes, kNotYet, "S4.1", kStable},
    CatalogRow{K::kRobot, "arm", kOpens, kNotYet, "S4.3", kStable},
    CatalogRow{K::kRobot, "disarm", kCompletes, kNotYet, "S4.3", kStable},
    CatalogRow{K::kRobot, "cancel", kCompletes, kElement, "", kStable},
    CatalogRow{K::kRobot, "stop", kCompletes, kToday, "stop", kStable},
    CatalogRow{K::kRobot, "reset", kCompletes, kToday, "reset", kPlanning},
    CatalogRow{K::kRobot, "apply_operation_recovery", kCompletes, kToday,
               "apply_operation_recovery", kPlanning},
    CatalogRow{K::kRobot, "acknowledge_completed", kCompletes, kToday, "acknowledge_completed",
               kComposition},
    // OD-422 (2): the engine evaluates these waits on the pushed F7 facts.
    CatalogRow{K::kRobot, "watch_value", kOpens, kNotYet,
               "evaluated by the engine on the active TCP and grasp-lost facts (OD-422)", kStable},
    // Gripper (§5.2).
    CatalogRow{K::kGripper, "submit", kOpens, kToday, "submit", kPlanning},
    CatalogRow{K::kGripper, "gripper_command", kOpens, kElement, "", kStable},
    CatalogRow{K::kGripper, "stop", kCompletes, kToday, "stop", kStable},
    CatalogRow{K::kGripper, "cancel", kCompletes, kElement, "", kStable},
    CatalogRow{K::kGripper, "query_target", kCompletes, kToday, "query_target", kComposition},
    // OD-422 (1): the engine evaluates this wait on the gripper status fact.
    CatalogRow{K::kGripper, "watch_gripper_status", kOpens, kNotYet,
               "evaluated by the engine on the gripper status fact (OD-422)", kStable},
    CatalogRow{K::kGripper, "follow", kOpens, kNotYet, "S5.2", kStable},
    CatalogRow{K::kGripper, "unfollow", kCompletes, kNotYet, "S5.2", kStable},
    CatalogRow{K::kGripper, "acknowledge_completed", kCompletes, kToday, "acknowledge_completed",
               kComposition},
    // I/O device (§5.3).
    CatalogRow{K::kIo, "set_io_output", kCompletes, kToday, "set_io_output", kStable},
    CatalogRow{K::kIo, "set_io_outputs", kCompletes, kToday, "set_io_outputs", kStable},
    CatalogRow{K::kIo, "query_target", kCompletes, kToday, "query_target", kComposition},
    CatalogRow{K::kIo, "register_io_watch", kOpens, kElement, "register_io_watch", kStable},
    CatalogRow{K::kIo, "release_io_watch", kCompletes, kElement, "release_io_watch", kStable},
    CatalogRow{K::kIo, "follow", kOpens, kNotYet, "S5.2", kStable},
    CatalogRow{K::kIo, "unfollow", kCompletes, kNotYet, "S5.2", kStable},
    CatalogRow{K::kIo, "clear_outside_change", kCompletes, kToday, "clear_outside_change",
               kStable},
    CatalogRow{K::kIo, "cancel", kCompletes, kElement, "", kStable},
    // Rules (§5.4).
    CatalogRow{K::kRules, "set_rule_active", kCompletes, kToday, "set_rule_active", kStable},
    CatalogRow{K::kRules, "reset_rule_activation", kCompletes, kToday, "reset_rule_activation",
               kStable},
    CatalogRow{K::kRules, "watch_value", kOpens, kElement, "", kStable},
    CatalogRow{K::kRules, "follow", kOpens, kNotYet, "S5.2", kStable},
    CatalogRow{K::kRules, "unfollow", kCompletes, kNotYet, "S5.2", kStable},
    CatalogRow{K::kRules, "cancel", kCompletes, kElement, "", kStable},
    // Program values (§5.5).
    CatalogRow{K::kValues, "publish_program_bbkeys", kCompletes, kToday, "publish_program_bbkeys",
               kStable},
    // Program keys are engine-local (contract §2): the engine evaluates them.
    CatalogRow{K::kValues, "watch_value", kOpens, kNotYet, "engine-local (contract §2)", kStable},
    CatalogRow{K::kValues, "follow", kOpens, kNotYet, "S5.2", kStable},
    CatalogRow{K::kValues, "unfollow", kCompletes, kNotYet, "S5.2", kStable},
    CatalogRow{K::kValues, "cancel", kCompletes, kElement, "", kStable},
    // Frames.
    CatalogRow{K::kFrames, "query_target", kCompletes, kToday, "query_target", kComposition},
    // Planner (§5.7).
    CatalogRow{K::kPlanner, "plan_pick", kOpens, kElement, "plan_pick", kPlanning},
    CatalogRow{K::kPlanner, "plan_place", kOpens, kElement, "plan_place", kPlanning},
    CatalogRow{K::kPlanner, "release_planning_job", kCompletes, kToday, "release_planning_job",
               kStable},
    CatalogRow{K::kPlanner, "cancel", kCompletes, kElement, "", kStable},
    // Simulator (§5.9, O13, OD-416).
    CatalogRow{K::kSimulator, "simulation_reset", kOpens, kElement, "", kStable},
    CatalogRow{K::kSimulator, "simulation_set_state", kOpens, kElement, "", kStable},
    CatalogRow{K::kSimulator, "simulation_step", kOpens, kElement, "", kStable},
    CatalogRow{K::kSimulator, "simulation_set_entity_pose", kOpens, kElement, "", kStable},
    CatalogRow{K::kSimulator, "cancel", kCompletes, kElement, "", kStable},
    // Run scope (§5.8).
    CatalogRow{K::kRun, "open_run", kCompletes, kElement, "register_program_run_capture",
               kComposition},
    CatalogRow{K::kRun, "close_run", kCompletes, kElement, "", kComposition},
    CatalogRow{K::kRun, "start_program_selection", kCompletes, kToday, "start_program_selection",
               kComposition},
    CatalogRow{K::kRun, "release_program_selection", kCompletes, kToday,
               "release_program_selection", kComposition},
    // BC-4: the Kernel's manual handover proof (runtime.py 6511-6568).
    CatalogRow{K::kRun, "read_manual_handover", kCompletes, kToday, "read_manual_handover", kComposition},
    CatalogRow{K::kRun, "release_halt", kCompletes, kToday, "release_halt", kComposition},
    CatalogRow{K::kRun, "stop_program_run", kCompletes, kToday, "stop_program_run", kStable},
    CatalogRow{K::kRun, "stop_program_selection", kCompletes, kToday, "stop_program_selection",
               kStable},
    CatalogRow{K::kRun, "set_mock_io_run_paused", kCompletes, kToday, "set_mock_io_run_paused",
               kComposition},
    CatalogRow{K::kRun, "check_program_node_motion_attention", kCompletes, kToday,
               "check_program_node_motion_attention", kComposition},
    CatalogRow{K::kRun, "reset", kCompletes, kToday, "reset", kComposition},
    CatalogRow{K::kRun, "cell_admission_acquire", kCompletes, kToday, "cell_admission_acquire",
               kStable},
    CatalogRow{K::kRun, "cell_admission_release", kCompletes, kToday, "cell_admission_release",
               kStable},
    // A Reset's scene reload ends with the Active TCP reset (runtime.py
    // `_reset_active_tcp`): today's command, internal attribution.
    CatalogRow{K::kRun, "reset_active_tcp", kCompletes, kToday, "reset_active_tcp", kComposition},
    // Run start's end-effector TCP check (runtime.py `_require_end_effector_
    // tcps`): today's target inventory.
    CatalogRow{K::kRun, "targets", kCompletes, kToday, "targets", kComposition},
    // The Reset's position step (runtime.py 6786-6806): today's command moves
    // every robot of the cell back, so it is the run scope's, on the pool.
    CatalogRow{K::kRun, "reset_robot_position", kCompletes, kToday, "reset_robot_position", kPlanning},
    // Cell.
    CatalogRow{K::kCell, "cell_stop", kCompletes, kToday, "cell_stop", kStable},
};

bool IsStop(std::string_view command) noexcept {
  return command == "stop" || command == "cell_stop" || command == "stop_program_run" ||
         command == "stop_program_selection";
}

const CanonicalValue *Member(const CanonicalValue::Object &object, std::string_view name) noexcept {
  for (const auto &[key, value] : object)
    if (key == name) return &value;
  return nullptr;
}

std::optional<std::string> TextMember(const CanonicalValue::Object &object,
                                      std::string_view name) {
  const auto *value = Member(object, name);
  if (value == nullptr || !value->is_string()) return std::nullopt;
  return value->as_string();
}

std::optional<std::uint64_t> CounterMember(const CanonicalValue &value, std::string_view name) {
  if (!value.is_object()) return std::nullopt;
  const auto *member = value.find_object_member(name);
  if (member == nullptr || !member->is_number()) return std::nullopt;
  const double number = member->as_number();
  if (number < 0.0 || std::floor(number) != number) return std::nullopt;
  return static_cast<std::uint64_t>(number);
}

LinkError Invalid(std::string message, CanonicalValue::Object details = {}) {
  return HostRefusal(std::string(kInvalidCode), std::move(message), std::move(details));
}

LinkError NotAvailable(const CatalogRow &row) {
  return HostRefusal(std::string(kNotAvailableCode),
                     "the execution host does not serve this engine request yet",
                     {{"command", CanonicalValue(std::string(row.command))},
                      {"element", CanonicalValue(std::string(ElementKindName(row.kind)))},
                      {"built_by", CanonicalValue(std::string(row.host_command))}});
}

CanonicalValue::Object Outcome(std::string_view outcome, CanonicalValue::Object rest = {}) {
  rest.emplace_back("outcome", CanonicalValue(std::string(outcome)));
  return rest;
}

/// Answers `reply` with `answer` (its one end).
void Finish(Reply &reply, Answer answer) {
  if (auto *value = std::get_if<CanonicalValue::Object>(&answer)) {
    static_cast<void>(reply.Result(std::move(*value)));
  } else {
    static_cast<void>(reply.Refuse(std::move(std::get<LinkError>(answer))));
  }
}

/// The internal attribution of the engine's requests (contract §1; the
/// core gateway's for the runner).
CanonicalValue InternalAttribution() {
  return CanonicalValue(CanonicalValue::Object{{"assurance", CanonicalValue("unverified")},
                                               {"principal_id", CanonicalValue(nullptr)},
                                               {"transport", CanonicalValue("internal")}});
}

/// contract §3.1 `kernel.stop_operation`, `kernel.reset_operation`,
/// `recovery.apply_offered_action`: the engine names its target and the
/// runner's operation query (no pre-read, D17); the element resolves "the
/// target's current" operation and builds today's command as the runner's
/// control port did (production_ports.py 4326-4426, 3273-3331).
std::variant<CanonicalValue::Object, LinkError> TodayTargetControl(EngineHost &host,
                                                                   const std::string_view command,
                                                                   const CanonicalValue::Object &members) {
  const auto *query = Member(members, "query");
  if (query == nullptr || !query->is_object())
    return Invalid("the control names no operation query", {{"member", CanonicalValue("query")}});
  auto selected = host.Run("query_operation", {{"query", *query}}, Lane::kComposition, {});
  if (auto *error = std::get_if<LinkError>(&selected)) return std::move(*error);
  const auto &found = std::get<CanonicalValue::Object>(selected);
  const auto *operation = Member(found, "operation");
  const auto operation_id = operation ? CounterMember(*operation, "operation_id") : std::nullopt;
  const auto revision = operation ? CounterMember(*operation, "operation_revision") : std::nullopt;
  if (!operation_id || !revision || *revision < 1U)
    return Invalid("the target has no current operation of this run");
  const auto number = [](const std::uint64_t value) { return CanonicalValue(static_cast<double>(value)); };
  const auto copy = [&](CanonicalValue::Object &into, const std::string_view name) {
    if (const auto *value = Member(members, name)) into.emplace_back(std::string(name), *value);
  };
  if (command == "stop") {
    CanonicalValue::Object request;
    copy(request, "request_context");
    request.emplace_back(
        "operations",
        CanonicalValue(CanonicalValue::Array{CanonicalValue(CanonicalValue::Object{
            {"expected_operation_revision", number(*revision)}, {"operation_id", number(*operation_id)}})}));
    copy(request, "reason");
    return CanonicalValue::Object{{"attribution", InternalAttribution()},
                                  {"request", CanonicalValue(std::move(request))}};
  }
  if (command == "reset") {
    CanonicalValue::Object request;
    copy(request, "request_context");
    request.emplace_back("operation_id", number(*operation_id));
    request.emplace_back("expected_operation_revision", number(*revision));
    copy(request, "reason");
    copy(request, "execution_scope");
    return CanonicalValue::Object{{"attribution", InternalAttribution()},
                                  {"request", CanonicalValue(std::move(request))}};
  }
  // apply_operation_recovery: the exact current offer (`_recover`): the
  // action must be one the current assessment allows.
  auto read = host.Run("get_operation_recovery", {{"operation_id", number(*operation_id)}},
                       Lane::kStableKernel, {});
  if (auto *error = std::get_if<LinkError>(&read)) return std::move(*error);
  const auto &recovery = std::get<CanonicalValue::Object>(read);
  const auto *assessment = Member(recovery, "recovery_assessment");
  if (assessment == nullptr || !assessment->is_object())
    return HostRefusal("recovery_rejected", "the exact current recovery offer is unavailable");
  const auto action = TextMember(members, "action");
  const auto *allowed = assessment->find_object_member("allowed_actions");
  bool offered = false;
  if (action && allowed != nullptr && allowed->is_array())
    for (const auto &item : allowed->as_array())
      offered = offered || (item.is_string() && item.as_string() == *action);
  if (!offered)
    return HostRefusal("recovery_rejected", "the authored recovery action is not currently offered");
  const auto field = [&](const std::string_view name) {
    const auto *value = assessment->find_object_member(name);
    return value != nullptr ? *value : CanonicalValue(nullptr);
  };
  CanonicalValue::Object request;
  copy(request, "request_key");
  request.emplace_back("action", CanonicalValue(*action));
  copy(request, "principal_id");
  request.emplace_back("expected_assessment_revision", field("assessment_revision"));
  request.emplace_back("expected_control_command_epoch", field("control_command_epoch"));
  request.emplace_back("expected_execution_id", field("execution_id"));
  copy(request, "reason");
  return CanonicalValue::Object{{"operation_id", number(*operation_id)},
                                {"expected_operation_revision", number(*revision)},
                                {"request", CanonicalValue(std::move(request))}};
}

/// production_ports.py `_settled_pneumatic_failure`: the Kernel marks the
/// final failure of a pneumatic transaction from its captured typed
/// actuation (`pneumatic_transaction_final` "true" on each failed
/// participant); a node name, the transport or an unmarked error cannot
/// establish it. Only such a failure is acknowledged like a completion.
bool SettledPneumaticFailure(const CanonicalValue *operation) {
  if (operation == nullptr || !operation->is_object() ||
      TextMember(operation->as_object(), "state") != "failed")
    return false;
  const auto *participants = Member(operation->as_object(), "participants");
  if (participants == nullptr || !participants->is_array() || participants->as_array().empty())
    return false;
  bool failed = false;
  for (const auto &participant : participants->as_array()) {
    if (!participant.is_object()) return false;
    const auto state = TextMember(participant.as_object(), "state");
    if (state == "completed") continue;
    if (state != "failed") return false;
    const auto *error = Member(participant.as_object(), "terminal_error");
    const auto *details =
        error != nullptr && error->is_object() ? error->find_object_member("details") : nullptr;
    const auto *marker = details != nullptr && details->is_object()
                             ? details->find_object_member("pneumatic_transaction_final")
                             : nullptr;
    if (marker == nullptr || !marker->is_string() || marker->as_string() != "true") return false;
    failed = true;
  }
  return failed;
}

/// The Kernel's answer that a settlement must wait for an in-flight
/// subordinate effect (kernel_client.py `acknowledge_completed`).
bool EffectInFlight(const LinkError &error) {
  if (error.code == core::error_codes::kOperationEffectInFlight) return true;
  const auto reason = TextMember(error.details, "reason");
  return reason.has_value() && *reason == core::error_codes::kOperationEffectInFlight;
}

/// A submit's acceptance (contract §3.1): today's `accepted` members and
/// `active_tcp`, without `operations_change`.
CanonicalValue::Object SubmitAccepted(const CanonicalValue::Object &value) {
  CanonicalValue::Object accepted;
  if (const auto *receipt = Member(value, "accepted"); receipt && receipt->is_object())
    accepted = receipt->as_object();
  if (const auto *tcp = Member(value, "active_tcp")) accepted.emplace_back("active_tcp", *tcp);
  return accepted;
}

}  // namespace

std::span<const CatalogRow> HostRequestCatalog() noexcept { return kCatalog; }

CanonicalValue::Object MotionCancelStopMembers(const core::RequestKey &submit_key) {
  constexpr std::uint8_t kOperationStopPart = 8U;
  return {{"request_context", CanonicalValue(CanonicalValue::Object{
                                  {"request_key", CanonicalValue(core::RequestKeyText(
                                                      submit_key.WithPart(kOperationStopPart)))},
                                  {"source_label", CanonicalValue("manyforge_behavior")}})},
          {"reason", CanonicalValue("Program node was invalidated")}};
}

Answer ReadPneumaticInput(EngineHost &host, const std::string &program_binding_id,
                          const CanonicalValue &signal) {
  auto answer = host.Run(
      "query_target",
      {{"query", CanonicalValue(CanonicalValue::Object{
                     {"schema_version", CanonicalValue("manyforge.target_observation_query.v3")},
                     {"program_binding_id", CanonicalValue(program_binding_id)},
                     {"kind", CanonicalValue("io_signal")},
                     {"signal", signal}})}},
      Lane::kPlanning, {});
  if (auto *error = std::get_if<LinkError>(&answer)) return std::move(*error);
  const auto *observation = Member(std::get<CanonicalValue::Object>(answer), "target_observation");
  const auto *value = observation != nullptr && observation->is_object()
                          ? observation->find_object_member("value")
                          : nullptr;
  if (value != nullptr && value->is_object() && TextMember(value->as_object(), "quality") == "fresh")
    if (const auto *level = value->find_object_member("value"); level != nullptr && level->is_bool())
      return CanonicalValue::Object{{"value", *level}};
  return HostRefusal(std::string(core::error_codes::kIoInputUnavailable),
                    "only a fresh boolean input can confirm the pneumatic command");
}

const CatalogRow *FindCatalogRow(const ElementKind kind, const std::string_view command) noexcept {
  for (const auto &row : kCatalog)
    if (row.kind == kind && row.command == command) return &row;
  return nullptr;
}

LinkError HostRefusal(std::string code, std::string message, CanonicalValue::Object details) {
  return LinkError{std::move(code), std::move(message), std::move(details),
                   std::string(engine_link::kExecutionHostReceiver.producer)};
}

Answer AnswerOf(const CanonicalValue &response) {
  if (!response.is_object()) return Invalid("the execution host's reply is not an object");
  const auto *ok = response.find_object_member("ok");
  if (ok == nullptr || !ok->is_bool()) return Invalid("the execution host's reply has no ok");
  if (!ok->as_bool()) {
    const auto *error = response.find_object_member("error");
    if (error == nullptr || !error->is_object())
      return Invalid("the execution host's refusal has no error");
    LinkError refusal{std::string(kInvalidCode), {}, {},
                      std::string(engine_link::kExecutionHostReceiver.producer)};
    if (const auto *code = error->find_object_member("code"); code && code->is_string())
      refusal.code = code->as_string();
    if (const auto *message = error->find_object_member("message"); message && message->is_string())
      refusal.message = message->as_string();
    if (const auto *details = error->find_object_member("details"); details && details->is_object())
      refusal.details = details->as_object();
    if (const auto *producer = error->find_object_member("producer");
        producer && producer->is_string())
      refusal.producer = producer->as_string();
    return refusal;
  }
  CanonicalValue::Object value;
  for (const auto &[name, member] : response.as_object())
    if (name != "api_version" && name != "command" && name != "ok") value.emplace_back(name, member);
  return value;
}

std::optional<std::string> TodayCommandText(const std::string_view command,
                                            const CanonicalValue::Object &members) {
  CanonicalValue::Object root;
  root.reserve(members.size() + 2U);
  for (const auto &[name, value] : members) {
    if (name == "api_version" || name == "command") return std::nullopt;
    root.emplace_back(name, value);
  }
  root.emplace_back("api_version", CanonicalValue(std::string(kCommandVersion)));
  root.emplace_back("command", CanonicalValue(std::string(command)));
  try {
    return content_identity::canonical_json(CanonicalValue(std::move(root)));
  } catch (...) {
    return std::nullopt;
  }
}

std::string_view MotionOutcome(const std::string_view state,
                               const std::string_view preemption_kind) noexcept {
  if (preemption_kind == "preempted") return "preempted";
  if (preemption_kind == "superseded_unsent") return "superseded";
  if (state == "completed") return "succeeded";
  if (state == "stopped" || state == "interrupted" || state == "cancelled_pre_dispatch")
    return "interrupted";
  return "failed";
}

// ---------------------------------------------------------------------------

EngineElements::EngineElements(EngineHost &host, FactHooks facts,
                               core::ExecutionEventChangeSignal &signal)
    : host_(host), facts_(std::move(facts)), signal_(signal) {}

EngineElements::~EngineElements() { Stop(); }

void EngineElements::Attach(engine_routing::EngineRequestRouter &router) noexcept {
  router_ = &router;
}

engine_routing::EngineRequestRouter::Handlers EngineElements::Handlers() {
  return engine_routing::EngineRequestRouter::Handlers{
      [this](RoutedRequest request, Reply reply) { AtOnce(std::move(request), std::move(reply)); },
      [this](RoutedRequest request, Reply reply, std::stop_token stop) {
        OnLine(std::move(request), std::move(reply), stop);
      },
      [this](RoutedRequest request, Reply reply, std::stop_token stop) {
        OnPool(std::move(request), std::move(reply), stop);
      }};
}

void EngineElements::Start() {
  thread_ = std::jthread([this](const std::stop_token stop) {
    ::pthread_setname_np(::pthread_self(), "mf_engine_ends");
    Run(stop);
  });
}

void EngineElements::Stop() noexcept {
  if (!thread_.joinable()) return;
  thread_.request_stop();
  signal_.Notify();  // ends WaitAfter
  thread_.join();
  // Held acknowledgements end with the ends thread, unanswered (the host
  // and its link end; a pneumatic line's wait ends on its line's stop).
  decltype(held_) dropped;
  {
    std::lock_guard lock(mutex_);
    dropped.swap(held_);
  }
}

void EngineElements::Run(const std::stop_token stop) {
  std::uint64_t seen = signal_.Generation();
  while (!stop.stop_requested()) {
    // Read the generation before the pass: a change during it wakes the
    // next wait at once.
    seen = signal_.Generation();
    static_cast<void>(Pump());
    ResendHeld();
    seen = signal_.WaitAfter(seen, stop);
  }
}

bool EngineElements::Pump() {
  struct Probe {
    std::uint64_t request_id;
    OpenedKind kind;
    std::uint64_t id;
    std::optional<core::RequestKey> key;
    std::uint64_t revision;
  };
  struct Pneumatic {
    std::uint64_t program_run_id;
    engine_link::NodeAddress node;
    std::stop_source cancel;
  };
  std::vector<Probe> probes;
  std::vector<Pneumatic> pneumatics;
  {
    std::lock_guard lock(mutex_);
    probes.reserve(opened_.size());
    for (const auto &[request_id, opened] : opened_) {
      if (opened.kind == OpenedKind::kOperation || opened.kind == OpenedKind::kStop ||
          opened.kind == OpenedKind::kControl)
        probes.push_back(Probe{request_id, opened.kind, opened.id, opened.submit_key, opened.control_revision});
      else if (opened.kind == OpenedKind::kLine && opened.node && opened.program_run_id &&
               !opened.cancel.stop_requested())
        pneumatics.push_back(Pneumatic{*opened.program_run_id, *opened.node, opened.cancel});
    }
  }
  // Contract §5.2 row 3: a Stop, Stop all or Halt that holds a pneumatic
  // command's node cancels it as the engine's `cancel` does (its line
  // answers `interrupted`; valves being written complete). No lock held.
  for (auto &pneumatic : pneumatics)
    if (host_.NodeHeld(pneumatic.program_run_id, pneumatic.node)) pneumatic.cancel.request_stop();
  bool ended = false;
  for (const auto &probe : probes) {
    // Memory reads through the port, no lock held.
    auto end = probe.kind == OpenedKind::kOperation ? host_.MotionEnd(probe.id)
               : probe.kind == OpenedKind::kStop    ? host_.StopEnd(probe.id)
                                                    : host_.ControlEnd(probe.id, *probe.key, probe.revision);
    if (!end) continue;
    auto opened = Take(probe.request_id);
    EndMock(probe.request_id);
    if (!opened || !opened->reply) continue;  // cancelled or closed meanwhile
    ended = true;
    if ((opened->grasp_check && TextMember(*end, "outcome") == "succeeded") ||
        Member(*end, "stop_state") != nullptr) {
      FinishOnPool(std::move(*opened), std::move(*end));
      continue;
    }
    static_cast<void>(opened->reply->Result(std::move(*end)));
  }
  return ended;
}

void EngineElements::Acknowledge(const std::uint64_t key,
                                 const std::optional<std::uint64_t> program_run_id,
                                 CanonicalValue::Object members, const Lane lane,
                                 const std::stop_token stop, std::function<void(Answer)> done) {
  SendHeld(key, HeldAcknowledgement{program_run_id, std::move(members), std::move(done), {}}, lane,
           stop);
}

void EngineElements::SendHeld(const std::uint64_t key, HeldAcknowledgement held, Lane lane,
                              std::stop_token stop) {
  while (true) {
    // Read before the send: a dispatch that returns from here on raises a
    // newer generation, so a refusal it overtook is sent again.
    const auto seen = signal_.Generation();
    auto answer = host_.Run("acknowledge_completed", held.members, lane, stop);
    auto *error = std::get_if<LinkError>(&answer);
    if (error == nullptr || !EffectInFlight(*error)) {
      held.done(std::move(answer));
      return;
    }
    held.refusal = std::move(*error);
    {
      std::lock_guard lock(mutex_);
      held_.insert_or_assign(key, std::move(held));
    }
    // No change since the send: the next one wakes the ends thread, which
    // sends it again. A change meanwhile may have been passed already: sent
    // again here, unless the ends thread or `close_run` took it.
    if (signal_.Generation() == seen) return;
    auto again = TakeHeld(key);
    if (!again) return;
    held = std::move(*again);
    lane = Lane::kComposition;
    stop = {};
  }
}

std::optional<EngineElements::HeldAcknowledgement> EngineElements::TakeHeld(const std::uint64_t key) {
  std::lock_guard lock(mutex_);
  auto node = held_.extract(key);
  if (node.empty()) return std::nullopt;
  return std::move(node.mapped());
}

void EngineElements::ResendHeld() {
  std::vector<std::uint64_t> keys;
  {
    std::lock_guard lock(mutex_);
    keys.reserve(held_.size());
    for (const auto &[key, held] : held_) keys.push_back(key);
  }
  for (const auto key : keys)
    if (auto held = TakeHeld(key)) SendHeld(key, std::move(*held), Lane::kComposition, {});
}

void EngineElements::FinishOnPool(Opened opened, CanonicalValue::Object end) {
  auto reply = std::make_shared<Reply>(std::move(*opened.reply));
  auto check = opened.grasp_check ? std::make_shared<CanonicalValue::Object>(*opened.grasp_check)
                                   : nullptr;
  auto result = std::make_shared<CanonicalValue::Object>(std::move(end));
  const std::string component = opened.component_id;
  const auto pool = router_ != nullptr ? router_->PlanningPool() : nullptr;
  const bool posted =
      pool != nullptr &&
      pool->Post(core::PlanningPoolElement{core::ControllableComponentId(opened.component_id),
                                           core::CommandTargetId(opened.command_target_id)},
                 [this, reply, check, result, component]() {
                   // D27: the stop pose replaces the stop state.
                   if (const auto *state = Member(*result, "stop_state")) {
                     auto pose = host_.StopPose(*state, component);
                     std::erase_if(*result, [](const auto &member) {
                       return member.first == "stop_state";
                     });
                     if (auto *value = std::get_if<CanonicalValue::Object>(&pose))
                       result->emplace_back("stop_pose", CanonicalValue(std::move(*value)));
                     else
                       result->emplace_back("stop_pose", CanonicalValue(nullptr));
                   }
                   if (check == nullptr || TextMember(*result, "outcome") != "succeeded") {
                     static_cast<void>(reply->Result(std::move(*result)));
                     return;
                   }
                   // O16: the grasp evidence of the succeeded Close.
                   auto evidence = host_.ReadServoGrasp(*check);
                   const auto *value = std::get_if<CanonicalValue::Object>(&evidence);
                   const auto *confirmed = value ? Member(*value, "confirmed") : nullptr;
                   const bool ok = confirmed != nullptr && confirmed->is_bool() &&
                                   confirmed->as_bool();
                   std::erase_if(*result, [](const auto &member) {
                     return member.first == "outcome";
                   });
                   result->emplace_back("grasp_confirmed", CanonicalValue(ok));
                   if (ok) {
                     static_cast<void>(reply->Result(Outcome("succeeded", std::move(*result))));
                     return;
                   }
                   // Today's runner: a Close without evidence fails the node
                   // with `grasp_not_confirmed`.
                   result->emplace_back(
                       "error", CanonicalValue(CanonicalValue::Object{
                                    {"code", CanonicalValue("grasp_not_confirmed")},
                                    {"message", CanonicalValue("Close completed without grasp "
                                                               "evidence from the stall position "
                                                               "window")}}));
                   static_cast<void>(reply->Result(Outcome("failed", std::move(*result))));
                 });
  if (!posted) {
    std::erase_if(*result, [](const auto &member) {
      return member.first == "outcome" || member.first == "stop_state";
    });
    static_cast<void>(reply->Result(Outcome("unknown", std::move(*result))));
  }
}

void EngineElements::Keep(const std::uint64_t request_id, Opened opened) {
  std::lock_guard lock(mutex_);
  opened_.insert_or_assign(request_id, std::move(opened));
}

bool EngineElements::CancelAdmitted(const std::uint64_t request_id, const CanonicalValue *attribution) {
  std::uint64_t operation_id{};
  core::RequestKey submit_key;
  {
    std::lock_guard lock(mutex_);
    const auto found = opened_.find(request_id);
    if (found == opened_.end() || found->second.kind != OpenedKind::kOperation || !found->second.submit_key)
      return false;  // not admitted yet: its Submit sends the Stop
    if (found->second.admission_cancelled)
      return true;  // already sent
    found->second.admission_cancelled = true;
    operation_id = found->second.id;
    submit_key = *found->second.submit_key;
  }
  auto members = MotionCancelStopMembers(submit_key);
  members.emplace_back("attribution",
                       attribution != nullptr
                           ? *attribution
                           : CanonicalValue(CanonicalValue::Object{
                                 {"assurance", CanonicalValue("unverified")},
                                 {"principal_id", CanonicalValue()},
                                 {"transport", CanonicalValue("internal")}}));
  // The cancel was answered `cancelling`; the operation's end is the motion's result.
  static_cast<void>(host_.CancelMotion(operation_id, members));
  signal_.Notify();
  return true;
}

std::optional<EngineElements::Opened> EngineElements::Take(const std::uint64_t request_id) {
  std::lock_guard lock(mutex_);
  auto node = opened_.extract(request_id);
  if (node.empty()) return std::nullopt;
  return std::move(node.mapped());
}

std::optional<std::uint64_t> EngineElements::FindIoWatch(const CanonicalValue &registration) {
  std::lock_guard lock(mutex_);
  for (const auto &[request_id, opened] : opened_)
    if (opened.kind == OpenedKind::kIoWatch && opened.registration == registration)
      return request_id;
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// Dispatch

void EngineElements::AtOnce(RoutedRequest request, Reply reply) {
  const auto *row = FindCatalogRow(request.element.kind, request.request.command);
  if (row == nullptr) {
    static_cast<void>(reply.Refuse(Invalid("the element serves no such engine-link command")));
    return;
  }
  Serve(*row, std::move(request), std::move(reply), {});
}

void EngineElements::OnLine(RoutedRequest request, Reply reply, const std::stop_token stop) {
  const auto *row = FindCatalogRow(request.element.kind, request.request.command);
  if (row == nullptr) {
    static_cast<void>(reply.Refuse(Invalid("the element serves no such engine-link command")));
    return;
  }
  Serve(*row, std::move(request), std::move(reply), stop);
}

void EngineElements::OnPool(RoutedRequest request, Reply reply, const std::stop_token stop) {
  const auto *row = FindCatalogRow(request.element.kind, request.request.command);
  if (row == nullptr) {
    static_cast<void>(reply.Refuse(Invalid("the element serves no such engine-link command")));
    return;
  }
  Serve(*row, std::move(request), std::move(reply), stop);
}

void EngineElements::Serve(const CatalogRow &row, RoutedRequest request, Reply reply,
                           const std::stop_token stop) {
  try {
    const auto &command = request.request.command;
    if ((request.element.kind == ElementKind::kRobot || request.element.kind == ElementKind::kGripper) &&
        (command == "stop" || command == "reset" || command == "apply_operation_recovery") &&
        Member(request.request.members, "query") != nullptr) {
      auto today = TodayTargetControl(host_, command, request.request.members);
      if (auto *error = std::get_if<LinkError>(&today)) {
        static_cast<void>(reply.Refuse(std::move(*error)));
        return;
      }
      request.request.members = std::move(std::get<CanonicalValue::Object>(today));
    }
    const auto request_id = request.request.request_id;
    bool mock = false;
    if (const auto *script = Member(request.request.members, "mock_simulation")) {
      if (auto refused = StartMock(request_id, request.request.program_run_id, *script)) {
        static_cast<void>(reply.Refuse(std::move(*refused)));
        return;
      }
      std::erase_if(request.request.members,
                    [](const auto &member) { return member.first == "mock_simulation"; });
      mock = true;
    } else if (command == "register_io_watch" && request.request.program_run_id && request.request.node) {
      // The same attempt's watch again after a Halt: its kept script.
      std::lock_guard lock(mutex_);
      auto kept = mock_kept_.extract({*request.request.program_run_id, request.request.node->node_instance_id,
                                      request.request.node->node_attempt_id});
      if (!kept.empty()) {
        mock_ends_[request_id] = std::move(kept.mapped());
        mock = true;
      }
    }
    // A request answered at once (a read, a refusal) ends its script now; a
    // kept one (a watch, a motion) at its own end.
    const auto end_mock_unless_kept = [this, request_id, mock] {
      if (!mock) return;
      bool kept = false;
      {
        std::lock_guard lock(mutex_);
        kept = opened_.contains(request_id);
      }
      if (!kept) EndMock(request_id);
    };
    const struct MockEnd {
      const decltype(end_mock_unless_kept) &end;
      ~MockEnd() { end(); }
    } mock_end{end_mock_unless_kept};
    if (row.serving == Serving::kNotYet) {
      static_cast<void>(reply.Refuse(NotAvailable(row)));
    } else if (command == "cancel") {
      Cancel(std::move(request), std::move(reply));
    } else if (command == "open_run") {
      OpenRun(std::move(request), std::move(reply));
    } else if (command == "close_run") {
      CloseRun(std::move(request), std::move(reply), stop);
    } else if (command == "register_io_watch") {
      RegisterIoWatch(std::move(request), std::move(reply));
    } else if (command == "release_io_watch") {
      ReleaseIoWatch(std::move(request), std::move(reply));
    } else if (command == "watch_value") {
      WatchValue(std::move(request), std::move(reply));
    } else if (command == "plan_pick" || command == "plan_place") {
      PlanJob(std::move(request), std::move(reply), stop);
    } else if (command == "gripper_command") {
      GripperCommand(std::move(request), std::move(reply), stop);
    } else if (command.starts_with("simulation_")) {
      Simulate(std::move(request), std::move(reply), stop);
    } else if (command == "submit") {
      Submit(row, std::move(request), std::move(reply), stop);
    } else if (IsStop(command)) {
      StopRequest(row, std::move(request), std::move(reply));
    } else if (command == "reset") {
      ControlRequest(row, std::move(request), std::move(reply));
    } else if (command == "publish_program_bbkeys") {
      PublishValues(row, std::move(request), std::move(reply));
    } else if (command == "acknowledge_completed") {
      // Robot and gripper (§3.2): one answer, the final one.
      auto kept = std::make_shared<Reply>(std::move(reply));
      Acknowledge(request.request.request_id, request.request.program_run_id,
                  std::move(request.request.members), row.lane, stop,
                  [kept](Answer answer) { Finish(*kept, std::move(answer)); });
    } else {
      ServeToday(row, std::move(request), std::move(reply), stop);
    }
  } catch (const std::exception &error) {
    // Never thrown on purpose (the port never throws; members are type
    // checked): a defect becomes the request's typed result where the reply
    // was not handed on yet.
    if (reply.answerable())
      static_cast<void>(reply.Refuse(HostRefusal("internal_error", error.what())));
  } catch (...) {
    if (reply.answerable())
      static_cast<void>(reply.Refuse(HostRefusal("internal_error", "engine request failed")));
  }
}

void EngineElements::ServeToday(const CatalogRow &row, RoutedRequest request, Reply reply,
                                const std::stop_token stop) {
  Finish(reply, host_.Run(row.host_command, request.request.members, row.lane, stop));
}

// Robot and servo gripper: admitted at once on the pool, planned after
// `accepted` (OD-418 (1)); one `result` when the operation is terminal.
void EngineElements::Submit(const CatalogRow &row, RoutedRequest request, Reply reply,
                            const std::stop_token stop) {
  auto answer = host_.Run(row.host_command, request.request.members, row.lane, stop);
  auto *value = std::get_if<CanonicalValue::Object>(&answer);
  if (value == nullptr) {
    static_cast<void>(reply.Refuse(std::move(std::get<LinkError>(answer))));
    return;
  }
  auto accepted = SubmitAccepted(*value);
  const auto operation_id = CounterMember(CanonicalValue(accepted), "operation_id");
  if (!operation_id) {
    static_cast<void>(reply.Refuse(Invalid("the submit acceptance names no operation")));
    return;
  }
  const auto request_id = request.request.request_id;
  Opened opened;
  opened.kind = OpenedKind::kOperation;
  opened.program_run_id = request.request.program_run_id;
  opened.id = *operation_id;
  const auto *operation = Member(request.request.members, "operation");
  const auto *context = operation != nullptr && operation->is_object()
                            ? operation->find_object_member("request_context")
                            : nullptr;
  if (context != nullptr && context->is_object())
    if (const auto key = TextMember(context->as_object(), "request_key"))
      opened.submit_key = core::ParseRequestKey(*key);
  static_cast<void>(reply.Accepted(std::move(accepted)));
  facts_.bind_operation(request_id, *operation_id);
  // The element, for the steps after the end (D27, O16).
  opened.component_id = request.element.component_id;
  opened.command_target_id = request.element.command_target_id;
  // O16: a servo gripper's grasp confirmation is part of its one request.
  if (request.element.kind == ElementKind::kGripper)
    opened.grasp_check = host_.ServoGraspCheck(request.request.members);
  opened.reply.emplace(std::move(reply));
  Keep(request_id, std::move(opened));
  // A cancel that met the admission (router `StopInFlight`) stops it now.
  if (stop.stop_requested())
    static_cast<void>(CancelAdmitted(request_id, nullptr));
  signal_.Notify();  // an operation that already ended is answered at once
}

// Stop rows: applied on arrival (never refused, never queued); the result
// when the Stop is complete (contract §3.1 `kernel.stop_operation`,
// `kernel.cell_stop`, `motion.stop_groups`).
void EngineElements::StopRequest(const CatalogRow &row, RoutedRequest request, Reply reply) {
  auto answer = host_.Run(row.host_command, request.request.members, row.lane, {});
  auto *value = std::get_if<CanonicalValue::Object>(&answer);
  if (value == nullptr) {
    static_cast<void>(reply.Refuse(std::move(std::get<LinkError>(answer))));
    return;
  }
  const auto *accepted = Member(*value, "accepted");
  std::optional<std::uint64_t> event_id;
  if (accepted != nullptr) {
    event_id = CounterMember(*accepted, "event_id");
    if (!event_id) {
      if (const auto *stop = accepted->is_object() ? accepted->find_object_member("stop") : nullptr)
        event_id = CounterMember(*stop, "event_id");
    }
  }
  if (!event_id) {
    static_cast<void>(reply.Result(std::move(*value)));
    return;
  }
  static_cast<void>(reply.Accepted(std::move(*value)));
  Opened opened;
  opened.kind = OpenedKind::kStop;
  opened.program_run_id = request.request.program_run_id;
  opened.id = *event_id;
  opened.reply.emplace(std::move(reply));
  Keep(request.request.request_id, std::move(opened));
  signal_.Notify();
}

// Targeted robot Reset: `accepted` at the Kernel's acceptance, the result
// when the control has ended (production_ports.py 4446-4473): the end is
// decided here, where the operation's state is, never inferred by the engine.
void EngineElements::ControlRequest(const CatalogRow &row, RoutedRequest request, Reply reply) {
  auto answer = host_.Run(row.host_command, request.request.members, row.lane, {});
  auto *value = std::get_if<CanonicalValue::Object>(&answer);
  if (value == nullptr) {
    static_cast<void>(reply.Refuse(std::move(std::get<LinkError>(answer))));
    return;
  }
  const auto *accepted = Member(*value, "accepted");
  const auto operation_id = accepted != nullptr ? CounterMember(*accepted, "operation_id") : std::nullopt;
  const auto revision =
      accepted != nullptr ? CounterMember(*accepted, "operation_revision_after_acceptance") : std::nullopt;
  const auto key = accepted != nullptr && accepted->is_object()
                       ? TextMember(accepted->as_object(), "request_key")
                       : std::nullopt;
  const auto control_key = key ? core::ParseRequestKey(*key) : std::nullopt;
  if (!operation_id || !revision || !control_key) {
    static_cast<void>(reply.Refuse(Invalid("the Reset acceptance names no exact control")));
    return;
  }
  static_cast<void>(reply.Accepted(std::move(*value)));
  Opened opened;
  opened.kind = OpenedKind::kControl;
  opened.program_run_id = request.request.program_run_id;
  opened.id = *operation_id;
  opened.submit_key = control_key;
  opened.control_revision = *revision;
  opened.reply.emplace(std::move(reply));
  Keep(request.request.request_id, std::move(opened));
  signal_.Notify();  // a control that already ended is answered at once
}

// Planner (§5.7): `accepted` {job}, F9, the result pushed (no read).
void EngineElements::PlanJob(RoutedRequest request, Reply reply, const std::stop_token stop) {
  const auto request_id = request.request.request_id;
  const auto program_run_id = request.request.program_run_id;
  bool accepted = false;
  auto answer = host_.PlanJob(
      request.request.command, request.request.members,
      [&](CanonicalValue::Object job) {
        accepted = true;
        std::string job_id;
        if (const auto *planning = Member(job, "planning_job"); planning && planning->is_object())
          if (const auto *id = planning->find_object_member("job_id"); id && id->is_string())
            job_id = id->as_string();
        static_cast<void>(reply.Accepted(std::move(job)));
        if (!job_id.empty()) facts_.bind_planning_job(request_id, job_id);
        Opened opened;
        opened.kind = OpenedKind::kJob;
        opened.program_run_id = program_run_id;
        opened.job_id = std::move(job_id);
        Keep(request_id, std::move(opened));  // for cancel and close_run
      },
      stop);
  if (accepted) static_cast<void>(Take(request_id));
  Finish(reply, std::move(answer));
}

// cancel {target_request_id} (contract §3.2, E4): the target's own result
// is `not_started` if it was never sent, `interrupted` once its cancel is
// confirmed, or its real result if it completed first.
void EngineElements::Cancel(RoutedRequest request, Reply reply) {
  const auto *target_value = Member(request.request.members, "target_request_id");
  const auto target = target_value ? CounterMember(CanonicalValue(request.request.members),
                                                   "target_request_id")
                                   : std::nullopt;
  if (!target) {
    static_cast<void>(reply.Refuse(Invalid("cancel names no target_request_id",
                                           {{"member", CanonicalValue("target_request_id")}})));
    return;
  }
  // Not yet sent: withdrawn from its line or the pool, as if it never ran.
  if (router_ != nullptr) {
    if (auto withdrawn = router_->Withdraw(*target)) {
      static_cast<void>(withdrawn->second.Result(Outcome("not_started")));
      static_cast<void>(reply.Result(Outcome("cancelling")));
      return;
    }
  }
  std::optional<Opened> kept;
  {
    std::lock_guard lock(mutex_);
    const auto found = opened_.find(*target);
    if (found != opened_.end()) {
      if (found->second.kind == OpenedKind::kLine) {
        // Its worker ends it on the confirmed cancel.
        found->second.cancel.request_stop();
        kept.emplace();
        kept->kind = OpenedKind::kLine;
      } else if (found->second.kind == OpenedKind::kIoWatch ||
                 found->second.kind == OpenedKind::kRuleWatch) {
        kept = std::move(found->second);
        opened_.erase(found);
      } else {
        // A motion, a Stop or a planning job: it stays kept; its result
        // comes from its own end.
        Opened copy;
        copy.kind = found->second.kind;
        copy.id = found->second.id;
        copy.submit_key = found->second.submit_key;
        copy.job_id = found->second.job_id;
        kept = std::move(copy);
      }
    }
  }
  if (!kept) {
    // A running pool request (a reset-position move) is asked to stop.
    if (router_ != nullptr && router_->StopInFlight(*target)) {
      // A Start admitted meanwhile is stopped here, else by its Submit.
      static_cast<void>(CancelAdmitted(*target, Member(request.request.members, "attribution")));
      static_cast<void>(reply.Result(Outcome("cancelling")));
      return;
    }
    // Its Submit kept it between the lookup above and here.
    if (CancelAdmitted(*target, Member(request.request.members, "attribution"))) {
      static_cast<void>(reply.Result(Outcome("cancelling")));
      return;
    }
    static_cast<void>(reply.Result(Outcome("already_ended")));
    return;
  }
  switch (kept->kind) {
    case OpenedKind::kLine:
      static_cast<void>(reply.Result(Outcome("cancelling")));
      return;
    case OpenedKind::kIoWatch:
    case OpenedKind::kRuleWatch:
      EndWatch(std::move(*kept), "cancel");
      static_cast<void>(reply.Result(Outcome("cancelling")));
      return;
    case OpenedKind::kStop:
    case OpenedKind::kControl:
      // A Stop or an accepted control is never withdrawn (E4: it completes
      // by itself).
      static_cast<void>(reply.Result(Outcome("cancelling")));
      return;
    case OpenedKind::kJob: {
      auto answer = host_.Run("cancel_planning_job",
                              {{"job_id", CanonicalValue(kept->job_id)}},
                              Lane::kStableKernel, {});
      if (auto *error = std::get_if<LinkError>(&answer)) {
        static_cast<void>(reply.Refuse(std::move(*error)));
        return;
      }
      static_cast<void>(reply.Result(Outcome("cancelling")));
      return;
    }
    case OpenedKind::kOperation: {
      // Cancel of a motion is the Stop of its operation (production_ports.py
      // 3538-3555); the operation's end is the motion's result.
      if (!kept->submit_key) {
        static_cast<void>(reply.Refuse(Invalid("the accepted motion has no submit request key")));
        return;
      }
      auto members = MotionCancelStopMembers(*kept->submit_key);
      if (const auto *attribution = Member(request.request.members, "attribution"))
        members.emplace_back("attribution", *attribution);
      auto answer = host_.CancelMotion(kept->id, members);
      if (auto *error = std::get_if<LinkError>(&answer)) {
        static_cast<void>(reply.Refuse(std::move(*error)));
        return;
      }
      signal_.Notify();
      static_cast<void>(reply.Result(Outcome("cancelling")));
      return;
    }
  }
}

// ---------------------------------------------------------------------------
// Run scope (§5.8)

void EngineElements::OpenRun(RoutedRequest request, Reply reply) {
  if (!request.request.program_run_id) {
    static_cast<void>(reply.Refuse(Invalid("open_run names no program_run_id")));
    return;
  }
  const auto run = *request.request.program_run_id;
  engine_routing::RunCapacities capacities;
  auto answer = host_.OpenRun(run, request.request.members, capacities);
  const bool opened = std::holds_alternative<CanonicalValue::Object>(answer);
  if (opened && router_ != nullptr)
    router_->OpenRun(run, std::move(capacities));
  Finish(reply, std::move(answer));
  // OD-429: F3 for the run only after its answer (which carries its scope).
  if (opened)
    host_.RunAnswered(run);
}

void EngineElements::CloseRun(RoutedRequest request, Reply reply, const std::stop_token stop) {
  if (!request.request.program_run_id) {
    static_cast<void>(reply.Refuse(Invalid("close_run names no program_run_id")));
    return;
  }
  if (auto busy = host_.CloseRunGate()) {
    static_cast<void>(reply.Refuse(std::move(*busy)));
    return;
  }
  const auto run = *request.request.program_run_id;
  if (auto refused = host_.RetireRunOperations(run, stop)) {
    static_cast<void>(reply.Refuse(std::move(*refused)));
    return;
  }
  std::vector<Opened> scoped;
  std::vector<HeldAcknowledgement> held;
  {
    std::lock_guard lock(mutex_);
    for (auto it = held_.begin(); it != held_.end();) {
      if (it->second.program_run_id == run) {
        held.push_back(std::move(it->second));
        it = held_.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = opened_.begin(); it != opened_.end();) {
      const bool watch = it->second.kind == OpenedKind::kIoWatch ||
                         it->second.kind == OpenedKind::kRuleWatch;
      if (watch && it->second.program_run_id == run) {
        scoped.push_back(std::move(it->second));
        it = opened_.erase(it);
      } else {
        ++it;
      }
    }
  }
  // Its Kernel operations have retired. Release its watches (their results
  // first, R7), rule watches and facts before sending the close result.
  for (auto &opened : scoped) EndWatch(std::move(opened), "close_run");
  // Its held acknowledgements end with the Kernel's last refusal.
  for (auto &acknowledgement : held) acknowledgement.done(std::move(acknowledgement.refusal));
  host_.ReleaseRunRuleWatches(run);
  EndRunMocks(run);
  facts_.close_run(run);
  if (router_ != nullptr) router_->CloseRun(run);
  static_cast<void>(reply.Result({}));
}

// ---------------------------------------------------------------------------
// Watches (D8): level or edge, kept at the source until released.

void EngineElements::RegisterIoWatch(RoutedRequest request, Reply reply) {
  auto answer =
      host_.Run("register_io_watch", request.request.members, Lane::kStableKernel, {});
  auto *value = std::get_if<CanonicalValue::Object>(&answer);
  if (value == nullptr) {
    static_cast<void>(reply.Refuse(std::move(std::get<LinkError>(answer))));
    return;
  }
  const auto *registration = Member(*value, "registration");
  if (registration == nullptr) {
    static_cast<void>(reply.Refuse(Invalid("the watch registration is missing")));
    return;
  }
  const auto request_id = request.request.request_id;
  Opened opened;
  opened.kind = OpenedKind::kIoWatch;
  opened.program_run_id = request.request.program_run_id;
  opened.registration = *registration;
  auto reader = host_.IoWatchReader(*registration);
  static_cast<void>(reply.Accepted({{"registration", *registration}}));
  facts_.bind_watch(request_id, std::move(reader));
  opened.reply.emplace(std::move(reply));
  Keep(request_id, std::move(opened));
}

void EngineElements::ReleaseIoWatch(RoutedRequest request, Reply reply) {
  // A release before the same attempt registers its watch again (a Halt's
  // resume) keeps the attempt's running input script.
  const auto *keep_value = Member(request.request.members, "keep_mock_simulation");
  const bool keep = keep_value != nullptr && keep_value->is_bool() && keep_value->as_bool();
  std::erase_if(request.request.members,
                [](const auto &member) { return member.first == "keep_mock_simulation"; });
  const auto *registration = Member(request.request.members, "registration");
  std::optional<Opened> watch;
  if (registration != nullptr) {
    if (const auto id = FindIoWatch(*registration)) watch = Take(*id);
  } else if (const auto target = CounterMember(CanonicalValue(request.request.members), "target_request_id")) {
    // Released before its acceptance was seen (the engine names the
    // registration's request): the same watch.
    std::lock_guard lock(mutex_);
    const auto found = opened_.find(*target);
    if (found != opened_.end() && found->second.kind == OpenedKind::kIoWatch) {
      watch = std::move(found->second);
      opened_.erase(found);
    }
  }
  if (watch && keep && watch->reply && request.request.program_run_id && request.request.node) {
    std::lock_guard lock(mutex_);
    auto node = mock_ends_.extract(watch->reply->request_id());
    if (!node.empty())
      mock_kept_[{*request.request.program_run_id, request.request.node->node_instance_id,
                  request.request.node->node_attempt_id}] = std::move(node.mapped());
  }
  // The watch's own result first (a met watch's match), then the release's.
  if (watch) EndWatch(std::move(*watch), "release_io_watch");
  else if (registration == nullptr) {
    // Nothing is kept for that request any more: nothing to release.
    static_cast<void>(reply.Result({}));
    return;
  } else {
    auto answer = host_.Run("release_io_watch", request.request.members, Lane::kStableKernel, {});
    Finish(reply, std::move(answer));
    return;
  }
  static_cast<void>(reply.Result({}));
}

std::optional<LinkError> EngineElements::StartMock(const std::uint64_t request_id,
                                                   const std::optional<std::uint64_t> program_run_id,
                                                   const CanonicalValue &script) {
  const auto refused = [](LinkError error) {
    // production_ports.py `MockSimulationRefusedError`: the node fails
    // `mock_simulation_refused`, its details the start's, the start's code
    // named in the message.
    LinkError mapped = HostRefusal("mock_simulation_refused", error.code + ": " + error.message,
                                   std::move(error.details));
    mapped.producer = std::move(error.producer);
    return mapped;
  };
  if (!script.is_object())
    return refused(Invalid("the Mock simulation script is not an object"));
  auto answer = host_.Run("start_mock_io_node_simulation",
                          {{"attribution", InternalAttribution()}, {"request", script}},
                          Lane::kStableKernel, {});
  if (auto *error = std::get_if<LinkError>(&answer)) return refused(std::move(*error));
  if (TextMember(std::get<CanonicalValue::Object>(answer), "status") != "accepted")
    return refused(HostRefusal("mock_simulation_invalid", "the Mock simulation start accepted nothing"));
  // The END is the START's occurrence with its own schema.
  CanonicalValue::Object end{{"schema_version", CanonicalValue("manyforge.mock_io_node_end.v2")}};
  for (const auto &[name, value] : script.as_object())
    if (name != "schema_version" && name != "signals") end.emplace_back(name, value);
  std::lock_guard lock(mutex_);
  mock_ends_[request_id] = {program_run_id, std::move(end)};
  return std::nullopt;
}

void EngineElements::EndMock(const std::uint64_t request_id) {
  std::optional<CanonicalValue::Object> end;
  {
    std::lock_guard lock(mutex_);
    auto node = mock_ends_.extract(request_id);
    if (!node.empty()) end = std::move(node.mapped().second);
  }
  if (!end) return;
  // Once per attempt; its typed refusal changes nothing of the node's
  // result (the Kernel ends the script with the run).
  static_cast<void>(host_.Run("end_mock_io_node_simulation",
                              {{"attribution", InternalAttribution()},
                               {"request", CanonicalValue(std::move(*end))}},
                              Lane::kStableKernel, {}));
}

void EngineElements::EndRunMocks(const std::uint64_t program_run_id) {
  std::vector<std::uint64_t> ids;
  std::vector<CanonicalValue::Object> kept;
  {
    std::lock_guard lock(mutex_);
    for (const auto &[id, entry] : mock_ends_)
      if (entry.first == program_run_id) ids.push_back(id);
    for (auto it = mock_kept_.begin(); it != mock_kept_.end();) {
      if (std::get<0>(it->first) == program_run_id) {
        kept.push_back(std::move(it->second.second));
        it = mock_kept_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (const auto id : ids) EndMock(id);
  for (auto &end : kept)
    static_cast<void>(host_.Run("end_mock_io_node_simulation",
                                {{"attribution", InternalAttribution()}, {"request", CanonicalValue(std::move(end))}},
                                Lane::kStableKernel, {}));
}

void EngineElements::EndWatch(Opened opened, const std::string_view released_by) {
  if (opened.reply) EndMock(opened.reply->request_id());
  std::optional<CanonicalValue::Object> met;
  if (opened.kind == OpenedKind::kIoWatch) {
    if (auto reader = host_.IoWatchReader(opened.registration)) met = reader();
    // Released at the source (today's `release_io_watch`).
    CanonicalValue::Object members{
        {"attribution", CanonicalValue(CanonicalValue::Object{
                            {"assurance", CanonicalValue("unverified")},
                            {"principal_id", CanonicalValue(nullptr)},
                            {"transport", CanonicalValue("internal")}})},
        {"registration", opened.registration}};
    static_cast<void>(host_.Run("release_io_watch", members, Lane::kStableKernel, {}));
  } else {
    if (auto reader = host_.RuleWatchReader(opened.id)) met = reader();
    host_.ReleaseRuleWatch(opened.id);
  }
  if (!opened.reply) return;
  CanonicalValue::Object result{{"released_by", CanonicalValue(std::string(released_by))}};
  if (met) {
    for (auto &member : *met) result.push_back(std::move(member));
    static_cast<void>(opened.reply->Result(Outcome("matched", std::move(result))));
  } else {
    static_cast<void>(opened.reply->Result(Outcome("interrupted", std::move(result))));
  }
}

// `watch_value` {key, operator, value, tolerance, trigger} on
// `interrupt_state.<rule>` (contract §5.4). The key is a string, so Wait for
// value accepts `==` and `!=` only and no tolerance (`compare_values` in
// manyforge_behavior/nodes/logic.py); anything else fails there too.
void EngineElements::WatchValue(RoutedRequest request, Reply reply) {
  const auto &members = request.request.members;
  const auto key = TextMember(members, "key");
  constexpr std::string_view prefix = "interrupt_state.";
  if (!key || !key->starts_with(prefix) || key->size() == prefix.size()) {
    static_cast<void>(reply.Refuse(Invalid("the rules element watches interrupt_state.<rule> only",
                                           {{"member", CanonicalValue("key")}})));
    return;
  }
  const auto op = TextMember(members, "operator").value_or("==");
  const auto expected = TextMember(members, "value");
  const auto trigger = TextMember(members, "trigger").value_or("level");
  // A value that is no rule state is today's comparison all the same: `==`
  // never matches and `!=` matches every known state (the user owns the
  // Program's logic; validation may warn, the run does not refuse).
  const bool known_state =
      expected && (*expected == "inactive" || *expected == "clear" || *expected == "tripped");
  if ((op != "==" && op != "!=") || !expected || Member(members, "tolerance") != nullptr ||
      (trigger != "level" && trigger != "edge")) {
    static_cast<void>(reply.Refuse(HostRefusal(
        std::string(kConditionUnsupportedCode),
        "a rule-state key is a string: it compares with == or != to a string value",
        {{"key", CanonicalValue(*key)}, {"operator", CanonicalValue(op)}})));
    return;
  }
  if (!request.request.program_run_id) {
    static_cast<void>(reply.Refuse(Invalid("watch_value names no program_run_id")));
    return;
  }
  const auto run = *request.request.program_run_id;
  auto answer = host_.RegisterRuleWatch(run, std::string_view(*key).substr(prefix.size()),
                                        known_state ? std::string_view(*expected) : "unknown",
                                        op == "!=", trigger == "edge");
  auto *value = std::get_if<CanonicalValue::Object>(&answer);
  if (value == nullptr) {
    static_cast<void>(reply.Refuse(std::move(std::get<LinkError>(answer))));
    return;
  }
  const auto watch_id = CounterMember(CanonicalValue(*value), "watch_id");
  if (!watch_id) {
    static_cast<void>(reply.Refuse(Invalid("the rule-state watch has no id")));
    return;
  }
  const auto request_id = request.request.request_id;
  auto reader = host_.RuleWatchReader(*watch_id);
  static_cast<void>(reply.Accepted(std::move(*value)));
  facts_.bind_watch(request_id, std::move(reader));
  Opened opened;
  opened.kind = OpenedKind::kRuleWatch;
  opened.program_run_id = run;
  opened.id = *watch_id;
  opened.reply.emplace(std::move(reply));
  Keep(request_id, std::move(opened));
}

// Program values (§5.5): sequence order per run on the values line; a
// baseline refused `bb_source_not_ready` waits visibly for the source's
// ready fact (OD-411 R15, O20).
void EngineElements::PublishValues(const CatalogRow &row, RoutedRequest request, Reply reply) {
  auto answer = host_.Run(row.host_command, request.request.members, row.lane, {});
  if (const auto *error = std::get_if<LinkError>(&answer);
      error != nullptr && error->code == "bb_source_not_ready") {
    // A run's source, or the run-less one between runs (0): the runner's
    // pending sources of both kinds were retried at each liveness
    // observation (manyforge_program_runner/runtime.py
    // `_retry_pending_bbkey_sources`, liveness.py `publication_check`).
    const auto run = request.request.program_run_id.value_or(0U);
    facts_.note_value_source_pending(run, host_.ValueSourceProbe(run, request.request.members));
  }
  Finish(reply, std::move(answer));
}

// ---------------------------------------------------------------------------
// The pneumatic gripper (D22, O3, O17): one request on the gripper's line.

void EngineElements::GripperCommand(RoutedRequest request, Reply reply,
                                    const std::stop_token line_stop) {
  const auto &members = request.request.members;
  const auto request_id = request.request.request_id;
  const auto position = TextMember(members, "position");
  const auto *dwell_value = Member(members, "remaining_dwell_s");
  const auto *logical = Member(members, "logical_operation");
  if (!request.request.program_run_id || !request.request.node || !position ||
      (*position != "open" && *position != "close") || dwell_value == nullptr ||
      !dwell_value->is_number() || dwell_value->as_number() < 0.0 || logical == nullptr ||
      !logical->is_object()) {
    static_cast<void>(reply.Refuse(Invalid(
        "gripper_command needs its run, node, position open|close, remaining_dwell_s >= 0 and "
        "logical_operation")));
    return;
  }
  const auto run = *request.request.program_run_id;
  const auto node = *request.request.node;
  auto resolved = host_.ResolvePneumatic(run, members);
  if (auto *error = std::get_if<LinkError>(&resolved)) {
    static_cast<void>(reply.Refuse(std::move(*error)));
    return;
  }
  const auto plan = std::move(std::get<PneumaticPlan>(resolved));
  // Admitted as io.set_output is (contract §5.2 row 6): a latched cell or a
  // rule hold refuses the command typed before it is accepted. A latch that
  // arrives later fails it at its next valve write (its result's error).
  if (auto refused = host_.AdmitValves(plan)) {
    static_cast<void>(reply.Refuse(std::move(*refused)));
    return;
  }
  static_cast<void>(reply.Accepted({{"valves", CanonicalValue(static_cast<double>(plan.valves.size()))}}));
  // Kept for cancel, by the engine or by a Stop holding its node (`Pump`):
  // its worker (this line) answers.
  std::stop_source cancel_source;
  {
    Opened opened;
    opened.kind = OpenedKind::kLine;
    opened.program_run_id = run;
    opened.cancel = cancel_source;
    opened.node = node;
    Keep(request_id, std::move(opened));
  }
  // A Stop that held the node before it was kept (`Pump` saw no command).
  if (host_.NodeHeld(run, node)) cancel_source.request_stop();
  // The router's teardown ends the request's waits too.
  const std::stop_callback on_teardown(line_stop, [cancel_source]() mutable {
    cancel_source.request_stop();
  });
  const auto cancel = cancel_source.get_token();
  CanonicalValue::Object record{{"position", CanonicalValue(*position)}};
  const auto end = [&](std::string_view outcome, std::optional<LinkError> error = std::nullopt) {
    static_cast<void>(Take(request_id));
    if (error) {
      CanonicalValue::Object fields{{"code", CanonicalValue(error->code)},
                                    {"message", CanonicalValue(error->message)}};
      if (!error->details.empty()) fields.emplace_back("details", CanonicalValue(error->details));
      record.emplace_back("error", CanonicalValue(std::move(fields)));
    }
    static_cast<void>(reply.Result(Outcome(outcome, std::move(record))));
  };

  // 1. Valves in order, each on its device line (O10 counts this node as its
  //    writer). No Stop between two valves: once the first is written the
  //    rest are, and the cancel is honoured after the last. A cancel before
  //    the first write prevents it (OD-434): nothing is written, and
  //    `valves_written` 0 tells the engine no dwell ran.
  std::size_t written = 0U;
  if (cancel.stop_requested()) {
    record.emplace_back("valves_written", CanonicalValue(0.0));
    end("interrupted");
    return;
  }
  for (const auto &valve : plan.valves) {
    struct Done {
      std::mutex mutex;
      std::condition_variable_any ready;
      std::optional<Answer> answer;
    };
    auto done = std::make_shared<Done>();
    std::optional<LinkError> refused;
    if (router_ == nullptr) {
      refused = HostRefusal("execution_owner_not_ready", "no device line for the valve");
    } else {
      refused = router_->EnqueueDeviceWrite(
          valve.device, run, node.node_instance_id, [this, done, run, node, valve] {
            auto answer = host_.WriteValve(run, node, valve);
            std::lock_guard lock(done->mutex);
            done->answer = std::move(answer);
            done->ready.notify_all();
          });
    }
    if (refused) {
      record.emplace_back("valves_written", CanonicalValue(static_cast<double>(written)));
      end("failed", std::move(refused));
      return;
    }
    Answer answer;
    {
      // The device's worker answers; no lock of ours is held here. Only the
      // router's teardown ends the wait early (an engine cancel never comes
      // between two valves).
      std::unique_lock lock(done->mutex);
      if (!done->ready.wait(lock, line_stop, [&] { return done->answer.has_value(); })) {
        record.emplace_back("valves_written", CanonicalValue(static_cast<double>(written)));
        end("unknown");
        return;
      }
      answer = std::move(*done->answer);
    }
    const auto *value = std::get_if<CanonicalValue::Object>(&answer);
    const auto outcome = value ? TextMember(*value, "outcome") : std::nullopt;
    if (value == nullptr || outcome != "succeeded") {
      record.emplace_back("valves_written", CanonicalValue(static_cast<double>(written)));
      end(value == nullptr ? "failed" : (outcome == "unknown" ? "unknown" : "failed"),
          value == nullptr ? std::optional(std::get<LinkError>(answer)) : std::nullopt);
      return;
    }
    ++written;
  }
  record.emplace_back("valves_written", CanonicalValue(static_cast<double>(written)));

  // 2. The dwell and the required inputs (v2_owner.py
  //    `_update_pneumatic_inputs`): without inputs the dwell runs, then the
  //    logical position; with inputs each is watched in order, then all are
  //    checked again in order (an input that changed meanwhile is watched
  //    again, no valve is written again), and a positive dwell bounds that
  //    confirmation (`io_wait_timeout`); a zero dwell sets no deadline. The
  //    remaining dwell comes from the engine (O17: held time never counts).
  const auto dwell = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::duration<double>(dwell_value->as_number()));
  if (plan.inputs.empty()) {
    if (dwell.count() > 0 && !host_.Dwell(dwell, cancel)) {
      end("interrupted");
      return;
    }
  } else {
    // The input wait ends on the cancel or at the dwell's deadline.
    std::stop_source wait_source;
    const std::stop_callback on_cancel(cancel, [&wait_source] { wait_source.request_stop(); });
    std::stop_source timer_stop;
    bool expired = false;
    std::jthread deadline;
    if (dwell.count() > 0) {
      deadline = std::jthread([this, dwell, &expired, &wait_source, stop = timer_stop.get_token()] {
        if (host_.Dwell(dwell, stop)) {
          expired = true;
          wait_source.request_stop();
        }
      });
    }
    const auto wait = wait_source.get_token();
    const auto finish_timer = [&] {
      timer_stop.request_stop();
      if (deadline.joinable()) deadline.join();
    };
    bool confirming = false;
    std::size_t index = 0U;
    while (index < plan.inputs.size()) {
      const auto &input = plan.inputs[index];
      bool met = false;
      if (confirming) {
        auto read = host_.ReadInput(run, node, input);
        const auto *value = std::get_if<CanonicalValue::Object>(&read);
        const auto *level = value ? Member(*value, "value") : nullptr;
        met = level != nullptr && level->is_bool() && level->as_bool() == input.expected;
        if (!met) {
          confirming = false;  // watched again from this input
          continue;
        }
      } else {
        auto answer = host_.AwaitInput(run, node, input, wait);
        if (auto *error = std::get_if<LinkError>(&answer)) {
          finish_timer();
          record.emplace_back("inputs_confirmed", CanonicalValue(false));
          end("failed", std::move(*error));
          return;
        }
        const auto *value = Member(std::get<CanonicalValue::Object>(answer), "met");
        met = value != nullptr && value->is_bool() && value->as_bool();
      }
      if (!met) {
        finish_timer();
        record.emplace_back("inputs_confirmed", CanonicalValue(false));
        if (expired && !cancel.stop_requested()) {
          end("failed", HostRefusal("io_wait_timeout",
                                    "Pneumatic input confirmation exceeded command_duration_s."));
        } else {
          end("interrupted");
        }
        return;
      }
      if (++index == plan.inputs.size() && !confirming) {
        confirming = true;
        index = 0U;
      }
    }
    finish_timer();
    record.emplace_back("inputs_confirmed", CanonicalValue(true));
  }
  if (cancel.stop_requested()) {
    end("interrupted");
    return;
  }

  // 3. The logical position (the gripper participant's record), last.
  // It completes by itself (E4): only the router's teardown ends its wait.
  auto recorded = host_.RecordLogicalPosition(logical->as_object(), line_stop);
  if (auto *error = std::get_if<LinkError>(&recorded)) {
    end("failed", std::move(*error));
    return;
  }
  {
    const auto &value = std::get<CanonicalValue::Object>(recorded);
    const auto outcome = TextMember(value, "outcome");
    // 4. Its settlement (production_ports.py `_acknowledge_task`): only a
    //    completed operation, or a failure the Kernel marked final for its
    //    pneumatic transaction, is acknowledged, at its exact revision; any
    //    other failure is left retained for Reset, with nothing sent.
    const bool settled = outcome == "failed" && SettledPneumaticFailure(Member(value, "operation"));
    if (outcome == "succeeded" || settled) {
      auto refused = AcknowledgeLogical(request_id, run, logical->as_object(), value, line_stop);
      if (refused && outcome == "succeeded") {
        // v2_owner.py: a completed task whose acknowledgement is refused
        // fails the node (`owner_acknowledgement_failed`).
        CanonicalValue::Object details{{"reason", CanonicalValue(refused->code)}};
        end("failed", HostRefusal(std::string(core::error_codes::kOwnerAcknowledgementFailed),
                                  refused->message, std::move(details)));
        return;
      }
      // A refused acknowledgement of a final failure stays with the Kernel
      // for Reset, as any refused acknowledgement (v2_owner.py `_settle`).
    }
    if (outcome != "succeeded") {
      // The logical operation's own typed cause (production_ports.py
      // `_terminal_error`), when it names one.
      std::optional<LinkError> cause;
      if (const auto *error = Member(value, "terminal_error"); error != nullptr && error->is_object()) {
        const auto code = TextMember(error->as_object(), "code");
        if (code && !code->empty()) {
          const auto *details = error->find_object_member("details");
          cause = HostRefusal(*code, TextMember(error->as_object(), "message").value_or(""),
                              details != nullptr && details->is_object() ? details->as_object()
                                                                         : CanonicalValue::Object{});
        }
      }
      end(outcome == "interrupted" ? "interrupted" : "failed", std::move(cause));
      return;
    }
  }

  // 5. A Close's grasp evidence (a `required` policy).
  if (plan.grasp_evidence) {
    auto evidence = host_.ReadInput(run, node, *plan.grasp_evidence);
    const auto *value = std::get_if<CanonicalValue::Object>(&evidence);
    const auto *read = value ? Member(*value, "value") : nullptr;
    const bool confirmed = read != nullptr && read->is_bool() &&
                           read->as_bool() == plan.grasp_evidence->expected;
    record.emplace_back("grasp_confirmed", CanonicalValue(confirmed));
    if (!confirmed) {
      end("failed", HostRefusal("grasp_not_confirmed",
                                "Close completed without grasp evidence from the "
                                "workpiece_grasped input"));
      return;
    }
  } else {
    record.emplace_back("grasp_confirmed", CanonicalValue(nullptr));
  }
  end("succeeded");
}

std::optional<LinkError> EngineElements::AcknowledgeLogical(const std::uint64_t request_id,
                                                            const std::uint64_t program_run_id,
                                                            const CanonicalValue::Object &logical,
                                                            const CanonicalValue::Object &recorded,
                                                            const std::stop_token line_stop) {
  // The logical command's request key with part 9 (request_keys.py
  // OPERATION_ACKNOWLEDGE_COMPLETED), its operation and exact revision.
  const auto *operation = Member(logical, "operation");
  const auto *context = operation != nullptr && operation->is_object()
                            ? operation->find_object_member("request_context")
                            : nullptr;
  const auto *key = context != nullptr && context->is_object() ? context->find_object_member("request_key")
                                                               : nullptr;
  const auto parsed = key != nullptr && key->is_string() ? core::ParseRequestKey(key->as_string())
                                                         : std::nullopt;
  const auto *ended = Member(recorded, "operation");
  const auto operation_id = ended != nullptr ? CounterMember(*ended, "operation_id") : std::nullopt;
  const auto revision = ended != nullptr ? CounterMember(*ended, "operation_revision") : std::nullopt;
  if (!parsed || !operation_id || !revision || *revision < 1U)
    return Invalid("the logical operation has no exact identity to acknowledge");
  constexpr std::uint8_t kAcknowledgeCompletedPart = 9U;
  const auto number = [](const std::uint64_t value) { return CanonicalValue(static_cast<double>(value)); };
  const CanonicalValue::Object members{
      {"attribution", InternalAttribution()},
      {"request",
       CanonicalValue(CanonicalValue::Object{
           {"request_context",
            CanonicalValue(CanonicalValue::Object{
                {"request_key", CanonicalValue(core::RequestKeyText(parsed->WithPart(kAcknowledgeCompletedPart)))},
                {"source_label", CanonicalValue("manyforge_behavior")}})},
           {"operation_id", number(*operation_id)},
           {"expected_operation_revision", number(*revision)},
           {"reason", CanonicalValue("Program node consumed completed evidence")}})}};
  // Held while the Kernel waits for an in-flight subordinate effect
  // (production_ports.py OwnerTaskSettlementPendingError: the command itself
  // is never sent again); the line waits for its final answer. Only the
  // router's teardown ends the wait.
  struct Settled {
    std::mutex mutex;
    std::condition_variable_any ready;
    std::optional<Answer> answer;
  };
  auto settled = std::make_shared<Settled>();
  Acknowledge(request_id, program_run_id, members, Lane::kPlanning, line_stop,
              [settled](Answer answer) {
                {
                  std::lock_guard lock(settled->mutex);
                  settled->answer = std::move(answer);
                }
                settled->ready.notify_all();
              });
  Answer answer;
  {
    std::unique_lock lock(settled->mutex);
    if (!settled->ready.wait(lock, line_stop, [&] { return settled->answer.has_value(); })) {
      lock.unlock();
      static_cast<void>(TakeHeld(request_id));
      return HostRefusal(std::string(core::error_codes::kOperationEffectInFlight),
                         "the host ended while the acknowledgement waited for an in-flight effect");
    }
    answer = std::move(*settled->answer);
  }
  if (auto *error = std::get_if<LinkError>(&answer)) return std::move(*error);
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// The simulator (§5.9, O13): one line, send order; a request the interface
// cannot withdraw completes and its real result is recorded (E4).

void EngineElements::Simulate(RoutedRequest request, Reply reply,
                              const std::stop_token line_stop) {
  const auto request_id = request.request.request_id;
  std::stop_source cancel_source;
  const std::stop_callback on_teardown(line_stop, [cancel_source]() mutable {
    cancel_source.request_stop();
  });
  {
    Opened opened;
    opened.kind = OpenedKind::kLine;
    opened.program_run_id = request.request.program_run_id;
    opened.cancel = cancel_source;
    Keep(request_id, std::move(opened));
  }
  auto answer =
      host_.Simulate(request.request.command, request.request.members, cancel_source.get_token());
  static_cast<void>(Take(request_id));
  Finish(reply, std::move(answer));
}

}  // namespace manyforge::roboplan_backend::host_detail::engine_elements
