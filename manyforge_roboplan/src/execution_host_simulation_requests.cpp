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

namespace manyforge::roboplan_backend::host_detail::engine_elements {
namespace {

using Object = CanonicalValue::Object;

/// The port's message bound (program_simulation_port.py `_MAX_MESSAGE_BYTES`),
/// cut on a UTF-8 character boundary.
constexpr std::size_t kMaximumMessageBytes = 4096U;
/// simulation_control.py `_MAX_IDENTIFIER_CHARS` and `_MAX_STEPS`.
constexpr std::size_t kMaximumIdentifierCharacters = 1024U;
constexpr double kMaximumSteps = 1'000'000.0;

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

[[nodiscard]] const CanonicalValue *Member(const Object &object, const std::string_view name) {
  for (const auto &[key, value] : object)
    if (key == name) return &value;
  return nullptr;
}

/// UTF-8 code points (Python's `len` of a str).
[[nodiscard]] std::size_t CodePoints(const std::string &text) {
  std::size_t count = 0U;
  for (const char byte : text)
    if ((static_cast<unsigned char>(byte) & 0xC0U) != 0x80U) ++count;
  return count;
}

/// `_bounded_text`: a string of at most 1024 characters, non-empty once
/// stripped of surrounding whitespace; the stripped text.
[[nodiscard]] std::variant<std::string, InputRefused> BoundedText(const CanonicalValue *value,
                                                                  const std::string &label) {
  if (value == nullptr || !value->is_string()) return InputRefused{label + " must be a string"};
  const auto &text = value->as_string();
  if (CodePoints(text) > kMaximumIdentifierCharacters)
    return InputRefused{label + " exceeds the adapter bound"};
  const auto first = text.find_first_not_of(" \t\n\r\f\v");
  if (first == std::string::npos) return InputRefused{label + " must be non-empty"};
  const auto last = text.find_last_not_of(" \t\n\r\f\v");
  return text.substr(first, last - first + 1U);
}

/// `_finite_float`.
[[nodiscard]] std::variant<double, InputRefused> FiniteFloat(const CanonicalValue &value,
                                                             const std::string &label) {
  if (!value.is_number())
    return InputRefused{label + " must be a numeric value, not text or boolean"};
  const double number = value.as_number();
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
    const CanonicalValue &rpy) {
  if (!rpy.is_array() || rpy.as_array().size() != 3U)
    return InputRefused{"orientation_rpy_deg must have length 3"};
  std::array<double, 3> radians{};
  for (std::size_t index = 0U; index < 3U; ++index) {
    auto value =
        FiniteFloat(rpy.as_array()[index], "orientation_rpy_deg[" + std::to_string(index) + "]");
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
    const Object &members) {
  SimulationEntityState state;
  auto entity = BoundedText(Member(members, "entity"), "SetEntityState entity");
  if (auto *refused = std::get_if<InputRefused>(&entity)) return std::move(*refused);
  state.entity = std::get<std::string>(std::move(entity));
  const CanonicalValue *pose = Member(members, "pose");
  if (pose == nullptr || !pose->is_object())
    return InputRefused{"SetEntityState pose must be a mapping"};
  const auto &fields = pose->as_object();
  const CanonicalValue *frame = Member(fields, "frame_id");
  if (frame == nullptr || frame->is_null() || (frame->is_string() && frame->as_string().empty()))
    return InputRefused{"SetEntityState pose.frame_id is required"};
  auto frame_id = BoundedText(frame, "SetEntityState pose.frame_id");
  if (auto *refused = std::get_if<InputRefused>(&frame_id)) return std::move(*refused);
  state.frame_id = std::get<std::string>(std::move(frame_id));
  const CanonicalValue *position = Member(fields, "position_m");
  if (position == nullptr || !position->is_array() || position->as_array().size() != 3U)
    return InputRefused{"SetEntityState pose.position_m must have length 3"};
  const CanonicalValue *orientation = Member(fields, "orientation_xyzw");
  // From roll, pitch and yaw when no quaternion is given (already finite).
  std::optional<std::array<double, 4>> converted;
  if ((orientation == nullptr || orientation->is_null()) &&
      Member(fields, "orientation_rpy_deg") != nullptr) {
    auto quaternion = RpyDegreesToXyzw(*Member(fields, "orientation_rpy_deg"));
    if (auto *refused = std::get_if<InputRefused>(&quaternion)) return std::move(*refused);
    converted = std::get<std::array<double, 4>>(quaternion);
  } else if (orientation == nullptr || !orientation->is_array() ||
             orientation->as_array().size() != 4U) {
    return InputRefused{
        "SetEntityState pose must include orientation_xyzw or orientation_rpy_deg"};
  }
  for (std::size_t index = 0U; index < 3U; ++index) {
    auto value = FiniteFloat(position->as_array()[index],
                             "SetEntityState pose.position_m[" + std::to_string(index) + "]");
    if (auto *refused = std::get_if<InputRefused>(&value)) return std::move(*refused);
    state.position[index] = std::get<double>(value);
  }
  std::array<double, 4> quaternion{};
  if (converted.has_value()) {
    quaternion = *converted;
  } else {
    for (std::size_t index = 0U; index < 4U; ++index) {
      auto value = FiniteFloat(orientation->as_array()[index],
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

/// `normalize_simulation_state`.
[[nodiscard]] std::variant<SimulationState, InputRefused> TargetState(const Object &members) {
  const CanonicalValue *state = Member(members, "state");
  if (state == nullptr || !state->is_string())
    return InputRefused{"SetSimulationState state must be a string"};
  if (CodePoints(state->as_string()) > kMaximumIdentifierCharacters)
    return InputRefused{"SetSimulationState state exceeds the adapter bound"};
  std::string key = state->as_string();
  const auto first = key.find_first_not_of(" \t\n\r\f\v");
  key = first == std::string::npos ? std::string()
                                   : key.substr(first, key.find_last_not_of(" \t\n\r\f\v") - first + 1U);
  for (auto &character : key)
    if (character >= 'A' && character <= 'Z') character = static_cast<char>(character - 'A' + 'a');
  if (key == "play" || key == "playing") return SimulationState::kPlaying;
  if (key == "pause" || key == "paused") return SimulationState::kPaused;
  if (key == "stop" || key == "stopped") return SimulationState::kStopped;
  return InputRefused{"SetSimulationState state must be one of: paused, playing, stopped"};
}

/// `step`'s count check.
[[nodiscard]] std::variant<std::uint64_t, InputRefused> Steps(const Object &members) {
  const CanonicalValue *steps = Member(members, "steps");
  if (steps == nullptr || !steps->is_number() || std::floor(steps->as_number()) != steps->as_number() ||
      steps->as_number() < 1.0 || steps->as_number() > kMaximumSteps)
    return InputRefused{"StepSimulation steps must be in [1, 1000000]"};
  return static_cast<std::uint64_t>(steps->as_number());
}

[[nodiscard]] Object Failed(const std::string_view code, std::string message) {
  return {{"outcome", CanonicalValue("failed")},
          {"terminal_error",
           CanonicalValue(Object{{"code", CanonicalValue(std::string(code))},
                                 {"message", CanonicalValue(Bounded(std::move(message)))}})}};
}

}  // namespace

Answer ServeSimulationRequest(ISimulationRequests *requests, const std::string_view command,
                              const Object &members, const std::stop_token &cancel) noexcept {
  try {
    if (requests == nullptr)
      return HostRefusal(std::string(core::error_codes::kProgramRuntimeOwnerUnavailable),
                         "the Scenario has no simulator component",
                         {{"element", CanonicalValue("simulator")}});
    // The call, or the client's refusal of its input; nothing reads
    // `cancel` while it runs (the port's cancel never withdrew a call).
    std::variant<SimulationRequestResult, InputRefused> settled;
    if (command == "simulation_reset") {
      settled = requests->RequestReset();
    } else if (command == "simulation_set_state") {
      auto state = TargetState(members);
      if (auto *refused = std::get_if<InputRefused>(&state))
        settled = std::move(*refused);
      else
        settled = requests->RequestState(std::get<SimulationState>(state));
    } else if (command == "simulation_step") {
      auto steps = Steps(members);
      if (auto *refused = std::get_if<InputRefused>(&steps))
        settled = std::move(*refused);
      else
        settled = requests->RequestStep(std::get<std::uint64_t>(steps));
    } else if (command == "simulation_set_entity_pose") {
      auto state = EntityState(members);
      if (auto *refused = std::get_if<InputRefused>(&state))
        settled = std::move(*refused);
      else
        settled = requests->RequestEntityState(std::get<SimulationEntityState>(state));
    } else {
      return HostRefusal(std::string(core::kErrorRequestInvalidCode),
                         "the simulator element does not serve this command",
                         {{"command", CanonicalValue(std::string(command))}});
    }
    // A cancelled request's result is fenced once it settled.
    if (cancel.stop_requested())
      return Object{
          {"outcome", CanonicalValue("interrupted")},
          {"terminal_error",
           CanonicalValue(Object{
               {"code", CanonicalValue(std::string(core::error_codes::kSimulationRequestCancelled))},
               {"message", CanonicalValue("request result was fenced after Program cancellation")}})}};
    if (auto *refused = std::get_if<InputRefused>(&settled))
      return Failed(core::error_codes::kSimulationControlException, std::move(refused->message));
    auto &result = std::get<SimulationRequestResult>(settled);
    if (result.success) return Object{{"outcome", CanonicalValue("succeeded")}};
    return Failed(core::error_codes::kSimulationControlFailed,
                  result.error.empty() ? "simulator owner rejected the request" : result.error);
  } catch (const std::exception &error) {
    return HostRefusal(std::string(core::error_codes::kInternalError), error.what(),
                       {{"element", CanonicalValue("simulator")}});
  } catch (...) {
    return HostRefusal(std::string(core::error_codes::kInternalError),
                       "the simulator request failed",
                       {{"element", CanonicalValue("simulator")}});
  }
}

}  // namespace manyforge::roboplan_backend::host_detail::engine_elements
