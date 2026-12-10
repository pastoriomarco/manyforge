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
#include <map>
#include <variant>

#include <manyforge_link_schema/link_catalog.generated.hpp>

namespace manyforge::roboplan_backend::host_detail::engine_elements {
namespace {

/// The port's message bound (program_simulation_port.py `_MAX_MESSAGE_BYTES`),
/// cut on a UTF-8 character boundary.
constexpr std::size_t kMaximumMessageBytes = 4096U;
/// simulation_control.py `_MAX_IDENTIFIER_CHARS` and `_MAX_STEPS`.
constexpr std::size_t kMaximumIdentifierCharacters = 1024U;
constexpr std::uint64_t kMaximumSteps = 1'000'000U;

[[nodiscard]] std::string Bounded(std::string text) {
  if (text.size() <= kMaximumMessageBytes) return text;
  auto end = kMaximumMessageBytes;
  while (end > 0U && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U) --end;
  text.resize(end);
  return text;
}

/// The client refused its input (simulation_control.py raised ValueError,
/// which the port reports as `simulation_control_exception`).
struct InputRefused {
  std::string message;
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
[[nodiscard]] std::variant<std::string, InputRefused> BoundedText(const std::string_view text,
                                                                  const std::string &label) {
  if (CodePoints(text) > kMaximumIdentifierCharacters) return InputRefused{label + " exceeds the adapter bound"};
  const auto first = text.find_first_not_of(" \t\n\r\f\v");
  if (first == std::string_view::npos) return InputRefused{label + " must be non-empty"};
  const auto last = text.find_last_not_of(" \t\n\r\f\v");
  return std::string(text.substr(first, last - first + 1U));
}

/// `_finite_float`.
[[nodiscard]] std::variant<double, InputRefused> FiniteFloat(const double number, const std::string &label) {
  if (!std::isfinite(number)) return InputRefused{label + " must be finite"};
  return number;
}

/// `_normalized_quaternion`.
[[nodiscard]] std::variant<std::array<double, 4>, InputRefused> Normalized(
    const std::array<double, 4> &quaternion) {
  const double norm = std::sqrt(quaternion[0] * quaternion[0] + quaternion[1] * quaternion[1] +
                                quaternion[2] * quaternion[2] + quaternion[3] * quaternion[3]);
  if (!std::isfinite(norm) || norm <= 1e-12)
    return InputRefused{"orientation quaternion must have finite nonzero norm"};
  return std::array<double, 4>{quaternion[0] / norm, quaternion[1] / norm,
                               quaternion[2] / norm, quaternion[3] / norm};
}

/// `rpy_deg_to_xyzw`.
[[nodiscard]] std::variant<std::array<double, 4>, InputRefused> RpyDegreesToXyzw(
    const flatbuffers::Vector<double> &rpy) {
  if (rpy.size() != 3U) return InputRefused{"orientation_rpy_deg must have length 3"};
  std::array<double, 3> radians{};
  for (std::size_t index = 0U; index < 3U; ++index) {
    auto value = FiniteFloat(rpy.Get(static_cast<flatbuffers::uoffset_t>(index)),
                             "orientation_rpy_deg[" + std::to_string(index) + "]");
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
  auto entity = BoundedText(members.entity()->string_view(), "SetEntityState entity");
  if (auto *refused = std::get_if<InputRefused>(&entity)) return std::move(*refused);
  state.entity = std::get<std::string>(std::move(entity));
  const auto &pose = *members.pose();
  if (pose.frame_id()->size() == 0U) return InputRefused{"SetEntityState pose.frame_id is required"};
  auto frame_id = BoundedText(pose.frame_id()->string_view(), "SetEntityState pose.frame_id");
  if (auto *refused = std::get_if<InputRefused>(&frame_id)) return std::move(*refused);
  state.frame_id = std::get<std::string>(std::move(frame_id));
  const auto &position = *pose.position_m();
  if (position.size() != 3U) return InputRefused{"SetEntityState pose.position_m must have length 3"};
  const auto *orientation = pose.orientation_xyzw();
  // From roll, pitch and yaw when no quaternion is given (already finite).
  std::optional<std::array<double, 4>> converted;
  if (orientation == nullptr && pose.orientation_rpy_deg() != nullptr) {
    auto quaternion = RpyDegreesToXyzw(*pose.orientation_rpy_deg());
    if (auto *refused = std::get_if<InputRefused>(&quaternion)) return std::move(*refused);
    converted = std::get<std::array<double, 4>>(quaternion);
  } else if (orientation == nullptr || orientation->size() != 4U) {
    return InputRefused{"SetEntityState pose must include orientation_xyzw or orientation_rpy_deg"};
  }
  for (flatbuffers::uoffset_t index = 0U; index < 3U; ++index) {
    auto value =
        FiniteFloat(position.Get(index), "SetEntityState pose.position_m[" + std::to_string(index) + "]");
    if (auto *refused = std::get_if<InputRefused>(&value)) return std::move(*refused);
    state.position[index] = std::get<double>(value);
  }
  std::array<double, 4> quaternion{};
  if (converted.has_value()) {
    quaternion = *converted;
  } else {
    for (flatbuffers::uoffset_t index = 0U; index < 4U; ++index) {
      auto value = FiniteFloat(orientation->Get(index),
                               "SetEntityState pose.orientation_xyzw[" + std::to_string(index) + "]");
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
  if (steps < 1U || steps > kMaximumSteps) return InputRefused{"StepSimulation steps must be in [1, 1000000]"};
  return steps;
}

[[nodiscard]] SimulationEnd Failed(const std::string_view code, std::string message) {
  return SimulationEnd{link::SimulationOutcome::failed,
                       core::ErrorDTO{std::string(code), Bounded(std::move(message)), {}}};
}

}  // namespace

std::variant<SimulationEnd, core::ErrorDTO> ServeSimulationRequest(ISimulationRequests *requests,
                                                                   const link::L1Request row, const void *body,
                                                                   const std::stop_token &cancel) noexcept {
  const std::map<std::string, std::string> element{{"element", "simulator"}};
  try {
    if (requests == nullptr)
      return core::ErrorDTO{std::string(core::error_codes::kProgramRuntimeOwnerUnavailable),
                            "the Scenario has no simulator component", element};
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
        return core::ErrorDTO{std::string(core::kErrorRequestInvalidCode),
                              "the simulator element does not serve this command",
                              {{"command", catalog_row != nullptr ? std::string(catalog_row->command) : std::string()}}};
      }
    }
    // A cancelled request's result is fenced once it settled.
    if (cancel.stop_requested())
      return SimulationEnd{link::SimulationOutcome::interrupted,
                           core::ErrorDTO{std::string(core::error_codes::kSimulationRequestCancelled),
                                          "request result was fenced after Program cancellation",
                                          {}}};
    if (auto *refused = std::get_if<InputRefused>(&settled))
      return Failed(core::error_codes::kSimulationControlException, std::move(refused->message));
    auto &result = std::get<SimulationRequestResult>(settled);
    if (result.success) return SimulationEnd{link::SimulationOutcome::succeeded, std::nullopt};
    return Failed(core::error_codes::kSimulationControlFailed,
                  result.error.empty() ? "simulator owner rejected the request" : result.error);
  } catch (const std::exception &error) {
    return core::ErrorDTO{std::string(core::error_codes::kInternalError), error.what(), element};
  } catch (...) {
    return core::ErrorDTO{std::string(core::error_codes::kInternalError), "the simulator request failed", element};
  }
}

}  // namespace manyforge::roboplan_backend::host_detail::engine_elements
