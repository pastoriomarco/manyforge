#include "execution_host_simulation_requests.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <numbers>
#include <optional>
#include <string>
#include <utility>
#include <variant>

#include <manyforge_link_schema/link_catalog.generated.hpp>

namespace manyforge::roboplan_backend::host_detail::engine_elements {
namespace {

/// simulation_control.py `_MAX_IDENTIFIER_CHARS` and `_MAX_STEPS`.
constexpr std::size_t kMaximumIdentifierCharacters = 1024U;
constexpr std::uint64_t kMaximumSteps = 1'000'000U;

/// The client refused its input (simulation_control.py raised ValueError,
/// which the port reports as `simulation_control_exception`): why, as a
/// reason token of that code.
struct InputRefused {
  core::ErrorReason reason;
};

/// UTF-8 code points (Python's `len` of a str).
[[nodiscard]] std::size_t CodePoints(const std::string_view text) {
  std::size_t count = 0U;
  for (const char byte : text)
    if ((static_cast<unsigned char>(byte) & 0xC0U) != 0x80U) ++count;
  return count;
}

/// `_bounded_text`: a string of at most 1024 characters, non-empty once
/// stripped of surrounding whitespace; the stripped text.
[[nodiscard]] std::variant<std::string, InputRefused> BoundedText(const std::string_view text) {
  if (CodePoints(text) > kMaximumIdentifierCharacters)
    return InputRefused{core::ErrorReason::simulation_input_too_long};
  const auto first = text.find_first_not_of(" \t\n\r\f\v");
  if (first == std::string_view::npos)
    return InputRefused{core::ErrorReason::simulation_input_empty};
  const auto last = text.find_last_not_of(" \t\n\r\f\v");
  return std::string(text.substr(first, last - first + 1U));
}

/// `_finite_float`.
[[nodiscard]] std::variant<double, InputRefused> FiniteFloat(const double number) {
  if (!std::isfinite(number)) return InputRefused{core::ErrorReason::simulation_input_not_finite};
  return number;
}

/// `_normalized_quaternion`.
[[nodiscard]] std::variant<std::array<double, 4>, InputRefused> Normalized(
    const std::array<double, 4> &quaternion) {
  const double norm = std::sqrt(quaternion[0] * quaternion[0] + quaternion[1] * quaternion[1] +
                                quaternion[2] * quaternion[2] + quaternion[3] * quaternion[3]);
  if (!std::isfinite(norm) || norm <= 1e-12)
    return InputRefused{core::ErrorReason::simulation_quaternion_invalid};
  return std::array<double, 4>{quaternion[0] / norm, quaternion[1] / norm,
                               quaternion[2] / norm, quaternion[3] / norm};
}

/// `rpy_deg_to_xyzw`.
[[nodiscard]] std::variant<std::array<double, 4>, InputRefused> RpyDegreesToXyzw(
    const flatbuffers::Vector<double> &rpy) {
  if (rpy.size() != 3U) return InputRefused{core::ErrorReason::simulation_rpy_length_invalid};
  std::array<double, 3> radians{};
  for (std::size_t index = 0U; index < 3U; ++index) {
    auto value = FiniteFloat(rpy.Get(static_cast<flatbuffers::uoffset_t>(index)));
    if (auto *refused = std::get_if<InputRefused>(&value)) return std::move(*refused);
    radians[index] = std::get<double>(value) * std::numbers::pi / 180.0;
  }
  const double cr = std::cos(radians[0] * 0.5), sr = std::sin(radians[0] * 0.5);
  const double cp = std::cos(radians[1] * 0.5), sp = std::sin(radians[1] * 0.5);
  const double cy = std::cos(radians[2] * 0.5), sy = std::sin(radians[2] * 0.5);
  return Normalized({sr * cp * cy - cr * sp * sy, cr * sp * cy + sr * cp * sy,
                     cr * cp * sy - sr * sp * cy, cr * cp * cy + sr * sp * sy});
}

/// `set_entity_state`'s `_bounded_text(entity)` and `normalize_entity_pose`,
/// in their order.
[[nodiscard]] std::variant<SimulationEntityState, InputRefused> EntityState(
    const link::SimulationSetEntityPoseMembers &members) {
  SimulationEntityState state;
  auto entity = BoundedText(members.entity()->string_view());
  if (auto *refused = std::get_if<InputRefused>(&entity)) return std::move(*refused);
  state.entity = std::get<std::string>(std::move(entity));
  const auto &pose = *members.pose();
  if (pose.frame_id()->size() == 0U)
    return InputRefused{core::ErrorReason::simulation_frame_id_missing};
  auto frame_id = BoundedText(pose.frame_id()->string_view());
  if (auto *refused = std::get_if<InputRefused>(&frame_id)) return std::move(*refused);
  state.frame_id = std::get<std::string>(std::move(frame_id));
  const auto &position = *pose.position_m();
  if (position.size() != 3U) return InputRefused{core::ErrorReason::simulation_position_length_invalid};
  const auto *orientation = pose.orientation_xyzw();
  // From roll, pitch and yaw when no quaternion is given (already finite).
  std::optional<std::array<double, 4>> converted;
  if (orientation == nullptr && pose.orientation_rpy_deg() != nullptr) {
    auto quaternion = RpyDegreesToXyzw(*pose.orientation_rpy_deg());
    if (auto *refused = std::get_if<InputRefused>(&quaternion)) return std::move(*refused);
    converted = std::get<std::array<double, 4>>(quaternion);
  } else if (orientation == nullptr || orientation->size() != 4U) {
    return InputRefused{core::ErrorReason::simulation_orientation_missing};
  }
  for (flatbuffers::uoffset_t index = 0U; index < 3U; ++index) {
    auto value = FiniteFloat(position.Get(index));
    if (auto *refused = std::get_if<InputRefused>(&value)) return std::move(*refused);
    state.position[index] = std::get<double>(value);
  }
  std::array<double, 4> quaternion{};
  if (converted.has_value()) {
    quaternion = *converted;
  } else {
    for (flatbuffers::uoffset_t index = 0U; index < 4U; ++index) {
      auto value = FiniteFloat(orientation->Get(index));
      if (auto *refused = std::get_if<InputRefused>(&value)) return std::move(*refused);
      quaternion[index] = std::get<double>(value);
    }
  }
  auto normalized = Normalized(quaternion);
  if (auto *refused = std::get_if<InputRefused>(&normalized)) return std::move(*refused);
  state.orientation_xyzw = std::get<std::array<double, 4>>(normalized);
  return state;
}

/// `normalize_simulation_state`: the typed request names play or pause.
[[nodiscard]] SimulationState TargetState(const link::SimulationSetStateMembers &members) noexcept {
  return members.state() == link::SimulationStateRequest::play ? SimulationState::kPlaying : SimulationState::kPaused;
}

/// `step`'s count check.
[[nodiscard]] std::variant<std::uint64_t, InputRefused> Steps(const link::SimulationStepMembers &members) {
  const auto steps = members.steps();
  if (steps < 1U || steps > kMaximumSteps)
    return InputRefused{core::ErrorReason::simulation_steps_out_of_range};
  return steps;
}

/// The simulator's refusal of the request: its code and reason.
[[nodiscard]] SimulationEnd Failed(const std::string_view code, const core::ErrorReason reason) {
  return SimulationEnd{link::SimulationOutcome::failed, core::MakeError(code, reason)};
}

/// The simulator owner's own failure text (a service not available, a
/// response timeout, a refused result): outside text on its error.
[[nodiscard]] SimulationEnd FailedWithText(const std::string_view code, const std::string_view text) {
  auto error = core::MakeError(code);
  core::SetExternalText(error, text);
  return SimulationEnd{link::SimulationOutcome::failed, std::move(error)};
}

/// `internal_error` of the simulator element: a validator's problem becomes
/// this code's `problem` member, a ManyForge typed error is kept whole as the
/// cause, and any other exception's what() (the port's) is outside text.
[[nodiscard]] core::ErrorDTO InternalFailure(const std::exception *exception,
                                             const core::ErrorReason reason) {
  link::ErrorDetailsExecutionTimingT details;
  details.element = "simulator";
  if (const auto *problem =
          exception != nullptr ? dynamic_cast<const core::ProblemError *>(exception) : nullptr;
      problem != nullptr)
    details.problem = std::make_unique<link::ValidationProblemT>(problem->problem());
  auto error = core::MakeError(core::error_codes::kInternalError, reason, std::move(details));
  if (exception != nullptr && dynamic_cast<const core::TypedError *>(exception) != nullptr)
    core::SetCause(error, core::CauseOf(*exception, error.code, {}));
  else if (exception != nullptr && dynamic_cast<const core::ProblemError *>(exception) == nullptr)
    core::SetExternalText(error, exception->what());
  return error;
}

}  // namespace

std::variant<SimulationEnd, core::ErrorDTO> ServeSimulationRequest(ISimulationRequests *requests,
                                                                   const link::L1Request row, const void *body,
                                                                   const std::stop_token &cancel) noexcept {
  try {
    if (requests == nullptr)
      return core::MakeError(core::error_codes::kProgramRuntimeOwnerUnavailable);
    // The call, or the client's refusal of its input; nothing reads
    // `cancel` while it runs (the port's cancel never withdrew a call).
    std::variant<SimulationRequestResult, InputRefused> settled;
    switch (row) {
      case link::L1Request::simulator_simulation_reset: settled = requests->RequestReset(); break;
      case link::L1Request::simulator_simulation_set_state:
        settled = requests->RequestState(TargetState(*static_cast<const link::SimulationSetStateMembers *>(body)));
        break;
      case link::L1Request::simulator_simulation_step: {
        auto steps = Steps(*static_cast<const link::SimulationStepMembers *>(body));
        if (auto *refused = std::get_if<InputRefused>(&steps))
          settled = std::move(*refused);
        else
          settled = requests->RequestStep(std::get<std::uint64_t>(steps));
        break;
      }
      case link::L1Request::simulator_simulation_set_entity_pose: {
        auto state = EntityState(*static_cast<const link::SimulationSetEntityPoseMembers *>(body));
        if (auto *refused = std::get_if<InputRefused>(&state))
          settled = std::move(*refused);
        else
          settled = requests->RequestEntityState(std::get<SimulationEntityState>(state));
        break;
      }
      default: {
        const auto *catalog_row = link::catalog::L1RowOf(row);
        link::ErrorDetailsInvalidRequestT details;
        details.command = catalog_row != nullptr ? std::string(catalog_row->command) : std::string();
        return core::MakeError(core::kErrorRequestInvalidCode, std::move(details));
      }
    }
    // A cancelled request's result is fenced once it settled.
    if (cancel.stop_requested())
      return SimulationEnd{link::SimulationOutcome::interrupted,
                           core::MakeError(core::error_codes::kSimulationRequestCancelled)};
    if (auto *refused = std::get_if<InputRefused>(&settled))
      return Failed(core::error_codes::kSimulationControlException, refused->reason);
    auto &result = std::get<SimulationRequestResult>(settled);
    if (result.success) return SimulationEnd{link::SimulationOutcome::succeeded, std::nullopt};
    if (result.cause) {
      auto error = core::MakeError(core::error_codes::kSimulationControlFailed);
      core::SetCause(error, std::move(*result.cause));
      return SimulationEnd{link::SimulationOutcome::failed, std::move(error)};
    }
    if (result.error.empty())
      return Failed(core::error_codes::kSimulationControlFailed,
                    core::ErrorReason::simulator_owner_rejected_without_text);
    return FailedWithText(core::error_codes::kSimulationControlFailed, result.error);
  } catch (const std::exception &error) {
    return InternalFailure(&error, core::ErrorReason::simulation_request_failed);
  } catch (...) {
    return InternalFailure(nullptr, core::ErrorReason::unknown_non_std_exception);
  }
}

}  // namespace manyforge::roboplan_backend::host_detail::engine_elements
