// The gateway core's command tables and its one client (Gateway): wire
// envelopes, attribution and the scene commit's cross-field rules, as the
// Python clients sent them (`manyforge_headless_api/execution.py`,
// `cell_admission.py`, `manager.py`, `service.py` scene_commit,
// `manyforge_program_runner/execution_transport.py`,
// `manyforge_ros/manager_scene_runtime.py`).

#include <array>
#include <string>
#include <utility>

#include "manyforge_headless/gateway_core.hpp"
#include "manyforge_headless/gateway_urgent_link.hpp"

#include <manyforge_core/types/client_address.hpp>
#include <manyforge_core/types/typed_error.hpp>

namespace manyforge::headless::gateway {

namespace ci = manyforge::content_identity;

namespace {

constexpr std::size_t kMaximumPrincipalBytes = 256U;

using L = HostLane;
using A = Attribution;

constexpr std::string_view kCellAdmission = kCellAdmissionResponseApiVersion;

// One row per wire command; `reply_names_command` where a Python client
// checked that a successful reply names its command; the reply version where
// the host answers with another than v6 (its cell-admission codec,
// manyforge_roboplan/src/cell_admission_command_codec.hpp).
const std::vector<HostCommandSpec> kHostCommands{
    // execution-command.sock: projections and reads.
    {"status", L::kCommand, A::kNone, true},
    {"identity", L::kCommand, A::kNone, true},
    {"targets", L::kCommand, A::kNone, true},
    {"control_state", L::kCommand, A::kNone, true},
    {"observation", L::kCommand, A::kNone, true},
    {"query_operation", L::kCommand, A::kNone, true},
    {"query_target", L::kCommand, A::kNone, true},
    {"events", L::kCommand, A::kNone, true},
    {"read", L::kCommand, A::kNone, true},
    {"read_volatile_motion_trace", L::kCommand, A::kCaller, true},
    {"mark_signal_recording", L::kCommand, A::kCaller, true},
    {"get_operation_recovery", L::kCommand, A::kNone, true},
    {"get_runtime_scale_control", L::kCommand, A::kNone, true},
    {"read_program_execution_scope", L::kCommand, A::kNone, false},
    {"resolve_attach_active_tcp", L::kCommand, A::kNone, true},
    {"read_active_tcp", L::kCommand, A::kNone, true},
    {"reset_robot_position_capability", L::kCommand, A::kNone, true},
    // execution-command.sock: effects.
    {"submit", L::kCommand, A::kCaller, true},
    {"read_manual_handover", L::kCommand, A::kCaller, true},
    {"preview_motion", L::kCommand, A::kCaller, true},
    {"preview_capability_command", L::kCommand, A::kCaller, true},
    {"apply_operation_recovery", L::kCommand, A::kNone, true},
    {"close_operation", L::kCommand, A::kNone, true},
    {"plan_pick", L::kCommand, A::kCaller, true},
    {"plan_place", L::kCommand, A::kCaller, true},
    {"reset", L::kCommand, A::kCaller, true},
    {"set_io_output", L::kCommand, A::kNone, true},
    {"set_mock_io_input", L::kCommand, A::kFixedInternal, true},
    {"release_halt", L::kCommand, A::kInternalOnly, true},
    {"reset_robot_position", L::kCommand, A::kNone, true},
    {"reset_active_tcp", L::kCommand, A::kCaller, true},
    {"register_program_run_capture", L::kCommand, A::kNone, true},
    {"register_io_watch", L::kCommand, A::kCaller, true},
    {"read_io_watch", L::kCommand, A::kCaller, true},
    {"release_io_watch", L::kCommand, A::kCaller, true},
    {"start_mock_io_node_simulation", L::kCommand, A::kCaller, true},
    {"end_mock_io_node_simulation", L::kCommand, A::kCaller, true},
    {"set_mock_io_run_paused", L::kCommand, A::kCaller, true},
    {"publish_program_bbkeys", L::kCommand, A::kCaller, true},
    {"release_program_selection", L::kCommand, A::kCaller, false},
    {"start_program_selection", L::kCommand, A::kCaller, false},
    {"check_program_node_motion_attention", L::kCommand, A::kCaller, false},
    {"set_rule_active", L::kCommand, A::kNone, false},
    {"reset_rule_activation", L::kCommand, A::kNone, false},
    {"clear_outside_change", L::kCommand, A::kNone, false},
    {"cell_admission_get", L::kCommand, A::kNone, true, kCellAdmission},
    {"cell_admission_acquire", L::kCommand, A::kNone, true, kCellAdmission},
    {"cell_admission_release", L::kCommand, A::kNone, true, kCellAdmission},
    {"cell_admission_recovery_receipt", L::kCommand, A::kNone, true,
     kCellAdmission},
    // The urgent-control link (OD-541): every Stop and the speed override.
    {"stop", L::kUrgent, A::kCaller, true},
    {"stop_all", L::kUrgent, A::kCaller, true},
    {"halt", L::kUrgent, A::kCaller, true},
    {"cell_stop", L::kUrgent, A::kInternalOnly, true},
    {"recognized_stop", L::kUrgent, A::kCaller, true},
    {"stop_program_run", L::kUrgent, A::kInternalOnly, true},
    // Its urgent reply carries the StopAccepted only (OD-541 amendment (a)),
    // in the host's `stop` arm; `Gateway::Host` then reads the full
    // ProgramSelectionAccepted from the ordinary lane (reply names the
    // command: that result is the one checked).
    {"stop_program_selection", L::kUrgent, A::kCaller, true},
    {"set_runtime_scale_control", L::kUrgent, A::kCaller, true},
    // execution-observation.sock: the memory-only reads that were beside
    // Stop (OD-538 (4), OD-541).
    {"read_stop", L::kObservation, A::kInternalOnly, true},
    {"read_planning_job", L::kObservation, A::kNone, true},
    {"cancel_planning_job", L::kObservation, A::kNone, true},
    {"release_planning_job", L::kObservation, A::kNone, true},
    // execution-component.sock.
    {"read_component_model", L::kComponent, A::kNone, true},
    {"component_action", L::kComponent, A::kNone, true},
    {"component_recovery_preflight", L::kComponent, A::kNone, true},
    {"cell_admission_publish_operator_alarm_attention", L::kComponent,
     A::kNone, true, kCellAdmission},
};

const std::vector<ManagerCommandSpec> kManagerCommands{
    // The runner's narrow scene read at the owner (D1).
    {"scene_owner_read"},
    {"scene_runtime_owner_read"},
    {"scene_runtime_latch_between_nodes"},
    {"scene_runtime_observer_open"},
    {"scene_runtime_observe"},
    {"scene_pose_query"},
    {"deployment_candidate_preview"},
    {"apply"},
    {"apply_status"},
    {"apply_acknowledge"},
    {"apply_release_for_new"},
    // The run-start reads (S1.10, O21): the Manager's own state, also read
    // by the engine on L2.
    {"applied_binding"},
    {"applied_program"},
    {"applied_selection"},
    {"applied_status"},
    {"cell_latch"},
    {"committed_activation"},
    // S2.6: the model receiver's check of a pose output's frame.
    {"component_frame_lookup"},
    {"manager_graph"},
    {"manager_status"},
    {"node_environment"},
    // OD-470 (x): the frame facts of the selection's identities, from the
    // Manager's current publication (the applied read's expansion).
    {"program_frame_facts"},
    {"run_readiness"},
    {"site_settings"},
};

CanonicalValue Text(std::string_view text) {
  return CanonicalValue(std::string(text));
}

/// The caller's principal: bounded non-empty NFC text (`_request_attribution`,
/// `commit_scene_transaction`).
bool ValidPrincipal(const std::string &principal) {
  return !principal.empty() && principal.size() <= kMaximumPrincipalBytes &&
         ci::is_utf8_nfc(principal);
}

CanonicalValue AttributionValue(std::string_view transport,
                                const std::optional<std::string> &principal,
                                const std::optional<std::string> &client_address = {}) {
  CanonicalValue::Object value{
      {"assurance", Text(principal.has_value() ? "externally_authenticated"
                                               : "unverified")},
      {"principal_id",
       principal.has_value() ? CanonicalValue(*principal) : CanonicalValue()},
      {"transport", Text(transport)},
  };
  if (client_address.has_value())
    value.emplace_back("client_address", CanonicalValue(*client_address));
  return CanonicalValue(std::move(value));
}

/// The urgent lane carries every Stop and the speed override; only the Stops
/// are never refused for their provenance.
bool IsStop(const HostCommandSpec &spec) {
  return spec.lane == L::kUrgent && spec.name != "set_runtime_scale_control";
}

/// The canonical text of a caller's client address (parsed and reformatted, so
/// the host only ever sees a form it accepts). False when the text names no
/// address.
bool CanonicalClientAddress(const std::string &text, std::string &canonical) {
  const auto parsed = core::ParseClientAddress(text);
  if (!parsed.has_value()) return false;
  canonical = core::FormatClientAddress(*parsed);
  return true;
}

/// A request-form refusal of `code`: the code's typed problem names the
/// member, the reason the rule that refused it.
[[nodiscard]] GatewayError CommandInvalid(const std::string_view code,
                                          const std::string_view path,
                                          const core::ProblemKind kind,
                                          const link::ErrorReason reason,
                                          const std::string_view actual = {}) {
  auto problem = core::ProblemError(std::string(path), kind);
  if (!actual.empty()) problem = problem.WithActual(actual);
  if (code == "execution_command_invalid")
    return GatewayError(
        problem.AsError<link::ErrorDetailsProgramRunT>(code, reason));
  return GatewayError(problem.AsError(code, reason));
}

/// A refused request attribution (the caller's principal or its transport).
[[noreturn]] void AttributionInvalid(const std::string_view path,
                                     const core::ProblemKind kind,
                                     const link::ErrorReason reason) {
  throw GatewayError(core::ProblemError(std::string(path), kind)
                         .AsError("execution_request_attribution_invalid",
                                  reason));
}

/// The `attribution` member of one host command, or nullopt when the
/// command carries none.
std::optional<CanonicalValue> HostAttribution(
    const HostCommandSpec &spec, AttributionTransport transport,
    const std::optional<std::string> &principal,
    const std::optional<std::string> &request_transport,
    const std::optional<std::string> &client_address) {
  if (spec.attribution == A::kInternalOnly &&
      transport != AttributionTransport::kInternal)
    AttributionInvalid("attribution", core::ProblemKind::mismatch,
                       link::ErrorReason::internal_owner_transport_only);
  if (principal.has_value() && !ValidPrincipal(*principal))
    AttributionInvalid("attribution.principal_id",
                       core::ProblemKind::invalid_identifier,
                       link::ErrorReason::principal_must_be_bounded_nfc_text);
  // The address is parsed and reformatted here. A malformed one refuses an
  // ordinary command; a Stop drops it (the Stop is never refused for its
  // provenance).
  std::optional<std::string> address;
  if (client_address.has_value() && transport != AttributionTransport::kInternal) {
    std::string canonical;
    if (CanonicalClientAddress(*client_address, canonical))
      address = std::move(canonical);
    else if (!IsStop(spec))
      throw GatewayError(core::ProblemError("attribution.client_address",
                                            core::ProblemKind::invalid_value)
                             .AsError("execution_request_attribution_invalid"));
  }
  switch (spec.attribution) {
    case A::kNone:
      if (principal.has_value())
        AttributionInvalid("attribution", core::ProblemKind::mismatch,
                           link::ErrorReason::command_carries_no_attribution);
      return std::nullopt;
    case A::kFixedInternal:
      if (principal.has_value())
        AttributionInvalid(
            "attribution", core::ProblemKind::mismatch,
            link::ErrorReason::command_carries_internal_attribution_only);
      return AttributionValue("internal", std::nullopt);
    case A::kInternalOnly:
    case A::kCaller:
      if (transport == AttributionTransport::kInternal) {
        if (principal.has_value() || request_transport.has_value() ||
            client_address.has_value())
          AttributionInvalid(
              "attribution", core::ProblemKind::mismatch,
              link::ErrorReason::internal_request_has_no_external_principal);
        return AttributionValue("internal", std::nullopt);
      }
      // The request's transport (http, ws or mcp) and client address, as its
      // edge stamped them; the host refuses a value it does not know.
      return AttributionValue(request_transport.value_or("http"), principal,
                              address);
  }
  return std::nullopt;
}

/// Builds {envelope..., ...members}; a member may not repeat an envelope
/// member.
CanonicalValue Envelope(CanonicalValue::Object envelope,
                        CanonicalValue::Object members,
                        const char *invalid_code) {
  for (auto &member : members) {
    for (const auto &[name, _] : envelope)
      if (member.first == name)
        throw CommandInvalid(invalid_code, "members." + name,
                             core::ProblemKind::duplicate,
                             link::ErrorReason::member_set_by_gateway);
    envelope.push_back(std::move(member));
  }
  try {
    return CanonicalValue(std::move(envelope));
  } catch (const ci::CanonicalValueError &error) {
    throw CommandInvalid(invalid_code, "command",
                         core::ProblemKind::mismatch,
                         link::ErrorReason::request_not_canonically_encodable);
  }
}

const CanonicalValue *Find(const CanonicalValue::Object &object,
                           std::string_view name) {
  for (const auto &[member, value] : object)
    if (member == name) return &value;
  return nullptr;
}

bool IsNullOrAbsent(const CanonicalValue *value) {
  return value == nullptr || value->is_null();
}

/// Drops `name` when it is null (`_transaction_body`).
void EraseNullMember(CanonicalValue::Object &object, std::string_view name) {
  for (auto it = object.begin(); it != object.end(); ++it)
    if (it->first == name) {
      if (it->second.is_null()) object.erase(it);
      return;
    }
}

}  // namespace

std::string_view HostLaneSocketFile(HostLane lane) noexcept {
  switch (lane) {
    case HostLane::kCommand:
      return "execution-command.sock";
    case HostLane::kObservation:
      return "execution-observation.sock";
    case HostLane::kComponent:
      return "execution-component.sock";
    case HostLane::kUrgent:
      return {};
  }
  return "execution-command.sock";
}

const std::vector<HostCommandSpec> &HostCommands() { return kHostCommands; }
const std::vector<ManagerCommandSpec> &ManagerCommands() {
  return kManagerCommands;
}

const HostCommandSpec *FindHostCommand(std::string_view name) {
  for (const auto &spec : kHostCommands)
    if (spec.name == name) return &spec;
  return nullptr;
}

const ManagerCommandSpec *FindManagerCommand(std::string_view name) {
  for (const auto &spec : kManagerCommands)
    if (spec.name == name) return &spec;
  return nullptr;
}

Gateway::Gateway(GatewayConfig config) : config_(std::move(config)) {
  if (config_.execution_run_root.has_value())
    execution_root_ = std::make_unique<PinnedRunRoot>(
        *config_.execution_run_root, "execution_owner_unavailable");
  if (config_.manager_run_root.has_value())
    manager_root_ = std::make_unique<PinnedRunRoot>(
        *config_.manager_run_root, "manager_command_unavailable");
}

Gateway::~Gateway() = default;

CanonicalValue Gateway::Host(std::string_view command,
                             CanonicalValue::Object members,
                             std::optional<std::string> principal_id,
                             std::optional<std::string> transport,
                             std::optional<std::string> client_address) const {
  const auto *spec = FindHostCommand(command);
  if (spec == nullptr)
    throw CommandInvalid("execution_command_invalid", "command",
                         core::ProblemKind::unsupported,
                         link::ErrorReason::command_unknown, command);
  CanonicalValue::Object envelope{
      {"api_version", Text(kExecutionCommandApiVersion)},
      {"command", Text(spec->name)},
  };
  if (auto attribution =
          HostAttribution(*spec, config_.attribution, principal_id, transport,
                          client_address))
    envelope.emplace_back("attribution", std::move(*attribution));
  if (spec->lane == L::kUrgent) {
    if (!config_.urgent)
      throw GatewayError("execution_owner_unavailable",
                         link::ErrorReason::urgent_link_not_configured);
  } else if (!execution_root_) {
    throw GatewayError("execution_owner_unavailable",
                       link::ErrorReason::root_not_configured);
  }
  auto request = Envelope(std::move(envelope), std::move(members),
                          "execution_command_invalid");
  auto response = spec->lane == L::kUrgent
                      ? (spec->name == "stop_program_selection"
                             ? SelectionStop(*spec, std::move(request))
                             : Urgent(*spec, std::move(request)))
                      : Exchange(*execution_root_, HostLaneSocketFile(spec->lane),
                                 OwnerProtocol::kExecutionHost, spec->response_version,
                                 std::move(request), config_.connect_limit, std::nullopt,
                                 config_.stop_fd);
  if (spec->reply_names_command &&
      response.find_object_member("ok")->as_bool()) {
    const auto *named = response.find_object_member("command");
    if (named == nullptr || !named->is_string() ||
        named->as_string() != spec->name) {
      auto problem = core::ProblemError(
          "execution_response[" + std::string(spec->name) + "].command",
          core::ProblemKind::mismatch);
      if (named != nullptr && named->is_string())
        problem = problem.WithActual(named->as_string());
      throw GatewayError(
          problem.AsError("execution_command_response_invalid",
                          link::ErrorReason::response_wrong_command));
    }
  }
  return response;
}

CanonicalValue Gateway::SelectionStop(const HostCommandSpec &spec, CanonicalValue request) const {
  // OD-541 amendment (a): the Stop takes effect on the urgent link, whose
  // reply is the small acceptance (a `stop` arm, not this command's). The
  // full ProgramSelectionAccepted (state, groups, selected indices; up to
  // 800 KB) travels on the ordinary lane, correlated by the same request: the
  // host answers an accepted request key again exactly with the scope read
  // after the Stop. The acceptance never stands for that result; a refused
  // acceptance is the answer as it is.
  auto urgent = Urgent(spec, request);
  if (!urgent.find_object_member("ok")->as_bool()) return urgent;
  // After the Stop is in effect: nothing here delays it.
  if (!execution_root_)
    throw GatewayError("execution_owner_unavailable", link::ErrorReason::root_not_configured);
  auto full = Exchange(*execution_root_, HostLaneSocketFile(L::kCommand), OwnerProtocol::kExecutionHost,
                       spec.response_version, std::move(request), config_.connect_limit, std::nullopt,
                       config_.stop_fd);
  // An owner refusal of the ordinary read is returned as the owner's reply.
  if (!full.find_object_member("ok")->as_bool()) return full;
  const auto mismatch = [](std::string_view member) {
    return GatewayError(
        core::ProblemError("execution_response.accepted.stop." + std::string(member),
                           core::ProblemKind::mismatch)
            .AsError("execution_command_response_invalid", link::ErrorReason::response_wrong_command));
  };
  const auto *urgent_stop = urgent.find_object_member("accepted");
  const auto *selection = full.find_object_member("accepted");
  const auto *full_stop =
      selection != nullptr && selection->is_object() ? selection->find_object_member("stop") : nullptr;
  if (urgent_stop == nullptr || !urgent_stop->is_object() || full_stop == nullptr || !full_stop->is_object())
    throw mismatch("event_id");
  // Both name the same Stop, or the pair is refused (never merged).
  for (const char *member : {"event_id", "request_key"}) {
    const auto *left = urgent_stop->find_object_member(member);
    const auto *right = full_stop->find_object_member(member);
    if (left == nullptr || right == nullptr || *left != *right) throw mismatch(member);
  }
  // The caller's status is the urgent acceptance's (accepted_new for a new
  // key, replayed_exact for its own retry), never the internal ordinary
  // call's.
  const auto *status = urgent_stop->find_object_member("replay_status");
  if (status == nullptr) throw mismatch("replay_status");
  auto members = std::move(full).take_object();
  for (auto &[name, value] : members) {
    if (name != "accepted") continue;
    auto selection_members = std::move(value).take_object();
    for (auto &[inner_name, inner] : selection_members) {
      if (inner_name != "stop") continue;
      auto stop_members = std::move(inner).take_object();
      for (auto &[stop_name, stop_value] : stop_members)
        if (stop_name == "replay_status") stop_value = *status;
      inner = CanonicalValue(std::move(stop_members));
    }
    value = CanonicalValue(std::move(selection_members));
  }
  return CanonicalValue(std::move(members));
}

CanonicalValue Gateway::Urgent(const HostCommandSpec &spec, CanonicalValue request) const {
  // The speed override's exact selector (OD-540 (2)): its canonical form,
  // taken before the encoder consumes the request; the encoder validates
  // the request before it is merged (OD-540 (4)).
  std::string selector;
  if (spec.name == "set_runtime_scale_control")
    if (const auto *body = request.find_object_member("request");
        body != nullptr && body->is_object())
      if (const auto *value = body->find_object_member("selector"); value != nullptr)
        selector = ci::canonical_json(*value);
  const std::string command = EncodeExecutionCommand(std::move(request));
  const std::string reply = spec.name == "set_runtime_scale_control"
                                ? config_.urgent->RequestSpeed(command, std::move(selector))
                                : config_.urgent->Request(command);
  auto response = DecodeExecutionReply(reply);
  if (response.find_object_member("api_version")->as_string() != spec.response_version)
    throw GatewayError(
        core::ProblemError("execution_response.api_version", core::ProblemKind::mismatch)
            .AsError(
                "execution_command_response_invalid",
                link::ErrorReason::response_version_unsupported));
  return response;
}

CanonicalValue Gateway::Manager(
    std::string_view command, CanonicalValue::Object members,
    const std::optional<std::chrono::milliseconds> limit) const {
  if (FindManagerCommand(command) == nullptr)
    throw CommandInvalid("manager_command_invalid", "command",
                         core::ProblemKind::unsupported,
                         link::ErrorReason::command_unknown, command);
  if (!manager_root_)
    throw GatewayError("manager_command_unavailable",
                       link::ErrorReason::root_not_configured);
  auto request = Envelope(
      CanonicalValue::Object{{"api_version", Text(kManagerCommandApiVersion)},
                             {"command", Text(command)}},
      std::move(members), "manager_command_invalid");
  return Exchange(*manager_root_, kManagerSocketFile, OwnerProtocol::kManager,
                  kManagerResponseApiVersion, std::move(request), config_.connect_limit,
                  limit);
}

CanonicalValue Gateway::SceneCommit(
    CanonicalValue::Object transaction,
    std::optional<std::string> principal_id,
    std::optional<std::string> request_id,
    std::optional<std::string> transport,
    std::optional<std::string> client_address) const {
  // Cross-field rules of HAPI service.scene_commit, before anything is sent.
  static constexpr std::array<std::string_view, 5> kAuthoredKinds{
      "add_object", "upsert_object", "remove_object", "update_object_pose",
      "set_collision_policy"};
  bool authored = false;
  if (const auto *operation = Find(transaction, "operation");
      operation != nullptr && operation->is_object())
    if (const auto *kind = operation->find_object_member("kind");
        kind != nullptr && kind->is_string())
      for (const auto candidate : kAuthoredKinds)
        authored = authored || kind->as_string() == candidate;
  const bool evidence = !IsNullOrAbsent(Find(transaction, "program_node_evidence"));
  const bool admission =
      !IsNullOrAbsent(Find(transaction, "expected_admission_generation"));
  const bool reset =
      !IsNullOrAbsent(Find(transaction, "program_reset_scene_authorization"));
  if (evidence) {
    if (!admission || reset)
      throw CommandInvalid("invalid_request", "transaction",
                           core::ProblemKind::mismatch,
                           link::ErrorReason::runtime_scene_needs_child_admission);
  } else if (authored) {
    if (admission == reset)
      throw CommandInvalid("authoring_not_ready", "transaction",
                           core::ProblemKind::mismatch,
                           link::ErrorReason::authored_scene_needs_one_authorization);
  } else if (reset) {
    throw CommandInvalid("invalid_request", "transaction.program_reset_scene_authorization",
                         core::ProblemKind::not_allowed,
                         link::ErrorReason::runtime_scene_carries_program_reset);
  }

  // The attribution (manager.commit_scene_transaction): the request's
  // transport (http, ws or mcp; http when it names none), principal and
  // client address; an internal caller (the Program runner) has no principal.
  if (principal_id.has_value() && !ValidPrincipal(*principal_id))
    throw GatewayError(
        core::ProblemError("transaction.attribution.principal_id",
                           core::ProblemKind::invalid_identifier)
            .AsError("scene_request_attribution_invalid",
                     link::ErrorReason::principal_must_be_bounded_nfc_text));
  if (config_.attribution == AttributionTransport::kInternal &&
      principal_id.has_value())
    throw GatewayError(
        core::ProblemError("transaction.attribution", core::ProblemKind::mismatch)
            .AsError("scene_request_attribution_invalid",
                     link::ErrorReason::internal_request_has_no_external_principal));

  std::optional<std::string> address;
  if (client_address.has_value()) {
    std::string canonical;
    if (!CanonicalClientAddress(*client_address, canonical))
      throw GatewayError(
          core::ProblemError("transaction.attribution.client_address",
                             core::ProblemKind::invalid_value)
              .AsError("scene_request_attribution_invalid"));
    address = std::move(canonical);
  }

  // The wire body (manager._transaction_body): absent optional members stay
  // absent, not null; the two nullable members are always present.
  EraseNullMember(transaction, "program_node_evidence");
  for (const auto name :
       {std::string_view("expected_admission_generation"),
        std::string_view("program_reset_scene_authorization")})
    if (Find(transaction, name) == nullptr)
      transaction.emplace_back(std::string(name), CanonicalValue());
  for (auto it = transaction.begin(); it != transaction.end(); ++it)
    if (it->first == "operation" && it->second.is_object()) {
      auto operation = it->second.as_object();
      for (const auto name : {"grasp_lost_bound", "on_grasp_lost", "mass_kg",
                              "carrier_component_id"})
        EraseNullMember(operation, name);
      it->second = CanonicalValue(std::move(operation));
    }
  for (auto it = transaction.begin(); it != transaction.end(); ++it)
    if (it->first == "attribution") {
      transaction.erase(it);
      break;
    }
  transaction.emplace_back(
      "attribution", AttributionValue(transport.value_or("http"), principal_id,
                                      address));
  // The HTTP caller in the request context (OD-400), outside the request
  // digest; the Manager checks its form.
  for (auto it = transaction.begin(); it != transaction.end(); ++it)
    if (it->first == "request_context" && it->second.is_object()) {
      auto context = it->second.as_object();
      std::erase_if(context, [](const auto &member) {
        return member.first == "request_id" || member.first == "transport";
      });
      if (request_id.has_value())
        context.emplace_back("request_id", CanonicalValue(*request_id));
      if (transport.has_value())
        context.emplace_back("transport", CanonicalValue(*transport));
      it->second = CanonicalValue(std::move(context));
      break;
    }

  if (!manager_root_)
    throw GatewayError("manager_command_unavailable",
                       link::ErrorReason::root_not_configured);
  CanonicalValue body;
  try {
    body = CanonicalValue(std::move(transaction));
  } catch (const ci::CanonicalValueError &) {
    throw CommandInvalid("manager_command_invalid", "transaction",
                         core::ProblemKind::mismatch,
                         link::ErrorReason::request_not_canonically_encodable);
  }
  CanonicalValue request(CanonicalValue::Object{
      {"api_version", Text(kManagerCommandApiVersion)},
      {"command", Text("scene_commit")},
      {"transaction", std::move(body)},
  });
  return Exchange(*manager_root_, kManagerSocketFile, OwnerProtocol::kManager,
                  kManagerResponseApiVersion, std::move(request), config_.connect_limit);
}

}  // namespace manyforge::headless::gateway
