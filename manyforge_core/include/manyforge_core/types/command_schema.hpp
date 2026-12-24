#pragma once

#include <cstddef>
#include <cstdint>
#include <manyforge_core/types/capability_definition.hpp>
#include <manyforge_core/types/coordinate_state.hpp>
#include <manyforge_core/types/strong_id.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace manyforge::core {

inline constexpr std::string_view kCommandSchemaApiVersion = "manyforge.command_schema.v1";
inline constexpr std::size_t kMaxCommandSchemaCompatibleCapabilities = 64U;
inline constexpr std::size_t kMaxCommandSchemaSelectors = 64U;
inline constexpr std::size_t kMaxCommandSchemaCallerOptions = 64U;
inline constexpr std::size_t kMaxCommandSchemaStopRequirements = 64U;

struct CommandSchemaCompatibleCapabilityDTO final {
  CapabilityId capability_id;
  CapabilityDefinitionRevision capability_definition_revision;

  friend bool operator==(const CommandSchemaCompatibleCapabilityDTO&,
                         const CommandSchemaCompatibleCapabilityDTO&) = default;
};

enum class CommandValueContractKind : std::uint8_t {
  kGripperPosition = 0,
};

enum class CommandEffortLimitContract : std::uint8_t {
  kOptionalNonnegativeMatchingCoordinate = 0,
};

[[nodiscard]] constexpr std::string_view to_string(CommandValueContractKind value) noexcept {
  switch (value) {
    case CommandValueContractKind::kGripperPosition:
      return "gripper_position";
  }
  return {};
}

[[nodiscard]] constexpr std::string_view to_string(CommandEffortLimitContract value) noexcept {
  switch (value) {
    case CommandEffortLimitContract::kOptionalNonnegativeMatchingCoordinate:
      return "optional_nonnegative_matching_coordinate";
  }
  return {};
}

struct GripperPositionCommandValueContractDTO final {
  std::vector<CoordinateKind> accepted_position_kinds;
  std::uint64_t minimum_resource_count{};
  std::uint64_t maximum_resource_count{};
  CommandEffortLimitContract max_effort_contract{
      CommandEffortLimitContract::kOptionalNonnegativeMatchingCoordinate};

  friend bool operator==(const GripperPositionCommandValueContractDTO&,
                         const GripperPositionCommandValueContractDTO&) = default;
};

using CommandValueContractDTO = std::variant<GripperPositionCommandValueContractDTO>;

enum class CommandCallerOptionValueKind : std::uint8_t {
  kNonnegativeDurationSeconds = 0,
  kBool = 1,
};

[[nodiscard]] constexpr std::string_view to_string(CommandCallerOptionValueKind value) noexcept {
  switch (value) {
    case CommandCallerOptionValueKind::kNonnegativeDurationSeconds:
      return "nonnegative_duration_seconds";
    case CommandCallerOptionValueKind::kBool:
      return "bool";
  }
  return {};
}

struct CommandCallerOptionDTO final {
  CommandOptionId option_id;
  CommandCallerOptionValueKind value_kind;
  bool required{};

  friend bool operator==(const CommandCallerOptionDTO&, const CommandCallerOptionDTO&) = default;
};

enum class CommandCompletionRule : std::uint8_t {
  kGoalFencedTargetReached = 0,
};

enum class CommandConfirmationRule : std::uint8_t {
  kBindingFeedbackRequired = 0,
};

enum class CommandStopEvidenceRequirement : std::uint8_t {
  kCommandTerminal = 0,
};

[[nodiscard]] constexpr std::string_view to_string(CommandCompletionRule value) noexcept {
  switch (value) {
    case CommandCompletionRule::kGoalFencedTargetReached:
      return "goal_fenced_target_reached";
  }
  return {};
}

[[nodiscard]] constexpr std::string_view to_string(CommandConfirmationRule value) noexcept {
  switch (value) {
    case CommandConfirmationRule::kBindingFeedbackRequired:
      return "binding_feedback_required";
  }
  return {};
}

[[nodiscard]] constexpr std::string_view to_string(CommandStopEvidenceRequirement value) noexcept {
  switch (value) {
    case CommandStopEvidenceRequirement::kCommandTerminal:
      return "command_terminal";
  }
  return {};
}

/// Typed payload of the closed gripper schema.
struct CommandSchemaDTO final {
  CommandSchemaId command_schema_id;
  CommandSchemaRevision command_schema_revision;
  std::vector<CommandSchemaCompatibleCapabilityDTO> compatible_capabilities;
  CommandValueContractDTO command_value;
  std::vector<ResourceRoleId> resource_role_selectors;
  std::vector<ChannelRoleId> channel_role_selectors;
  std::vector<CommandCallerOptionDTO> caller_options;
  CommandCompletionRule completion_rule{CommandCompletionRule::kGoalFencedTargetReached};
  CommandConfirmationRule confirmation_rule{CommandConfirmationRule::kBindingFeedbackRequired};
  std::vector<CommandStopEvidenceRequirement> stop_evidence_requirements;

  friend bool operator==(const CommandSchemaDTO&, const CommandSchemaDTO&) = default;
};

inline constexpr std::string_view kGripperPositionCommandSchemaId = "gripper.command_position";
inline constexpr std::string_view kGripperPositionCommandSchemaRevision =
    "sha256:b8e74c2c32f4bf438905efe148b7fbf6f452bb91c1bf83a30b0404a1c2533f08";

/// Build-owned first command family. Its semantic revision is pinned to
/// the exact normalized catalog record shipped by manyforge_deployment.
[[nodiscard]] inline CommandSchemaDTO builtin_gripper_position_command_schema() {
  const auto* capability = find_builtin_capability_definition("tool.gripper.command");
  if (capability == nullptr) {
    throw TypedError(MakeError(ErrorCode::kInternalError,
                                ErrorReason::builtin_gripper_command_capability_missing));
  }
  return CommandSchemaDTO{
      CommandSchemaId(std::string(kGripperPositionCommandSchemaId)),
      CommandSchemaRevision(std::string(kGripperPositionCommandSchemaRevision)),
      {CommandSchemaCompatibleCapabilityDTO{
          CapabilityId(std::string(capability->capability_id)),
          CapabilityDefinitionRevision(std::string(capability->capability_definition_revision))}},
      GripperPositionCommandValueContractDTO{
          {CoordinateKind::kAngular, CoordinateKind::kLinear},
          1U,
          4096U,
          CommandEffortLimitContract::kOptionalNonnegativeMatchingCoordinate},
      {},
      {},
      {CommandCallerOptionDTO{CommandOptionId("command_duration_s"),
                              CommandCallerOptionValueKind::kNonnegativeDurationSeconds, false},
       CommandCallerOptionDTO{CommandOptionId("wait_for_duration"),
                              CommandCallerOptionValueKind::kBool, false}},
      CommandCompletionRule::kGoalFencedTargetReached,
      CommandConfirmationRule::kBindingFeedbackRequired,
      {CommandStopEvidenceRequirement::kCommandTerminal},
  };
}

}  // namespace manyforge::core
