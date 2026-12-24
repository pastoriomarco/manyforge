#include "activation_component_profile_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/artifact_codec.hpp>

#include "activation_io_provider_internal.hpp"

namespace manyforge::deployment::detail {
namespace {

using Array = CanonicalValue::Array;
using Object = CanonicalValue::Object;

constexpr std::string_view kDescriptionApiVersion =
    "manyforge.maintained_deployment_sources.v1";
constexpr std::string_view kDescriptionRelativePath =
    "manyforge_deployment/resources/maintained/"
    "maintained_deployment_sources.v1.json";
constexpr std::string_view kAssistantProfilesApiVersion =
    "manyforge.maintained_assistant_profiles.v2";
constexpr std::string_view kAssistantProfilesRelativePath =
    "manyforge_deployment/resources/maintained/"
    "maintained_assistant_profiles.v2.json";
constexpr std::size_t kMaximumModelFamilies = 128U;

[[noreturn]] void fail(std::string path, const core::ProblemKind kind) {
  throw core::ProblemError(std::move(path), kind);
}

/// The same refusal with the offending value (OD-549 (2)).
[[noreturn]] void fail(std::string path, const core::ProblemKind kind,
                       std::string actual) {
  throw core::ProblemError(std::move(path), kind).WithActual(std::move(actual));
}

[[nodiscard]] const Object &object(const CanonicalValue &value,
                                   std::string_view label) {
  const auto *result = std::get_if<Object>(&value.storage());
  if (result == nullptr)
    fail(std::string(label), core::ProblemKind::wrong_type);
  return *result;
}

[[nodiscard]] const Array &array(const CanonicalValue &value,
                                 std::string_view label) {
  const auto *result = std::get_if<Array>(&value.storage());
  if (result == nullptr)
    fail(std::string(label), core::ProblemKind::wrong_type);
  return *result;
}

[[nodiscard]] const CanonicalValue &member(const CanonicalValue &value,
                                           std::string_view name,
                                           std::string_view label) {
  static_cast<void>(object(value, label));
  const auto *result = value.find_object_member(name);
  if (result == nullptr) {
    fail(std::string(label) + "." + std::string(name), core::ProblemKind::missing);
  }
  return *result;
}

[[nodiscard]] const std::string &text(const CanonicalValue &value,
                                      std::string_view label) {
  const auto *result = std::get_if<std::string>(&value.storage());
  if (result == nullptr)
    fail(std::string(label), core::ProblemKind::wrong_type);
  if (result->empty())
    fail(std::string(label), core::ProblemKind::empty);
  return *result;
}

void require_fields(const CanonicalValue &value,
                    std::initializer_list<std::string_view> expected,
                    std::string_view label) {
  std::set<std::string, std::less<>> remaining(expected.begin(),
                                               expected.end());
  for (const auto &[name, unused] : object(value, label)) {
    static_cast<void>(unused);
    if (remaining.erase(name) == 0U) {
      fail(std::string(label) + "." + name, core::ProblemKind::unknown_member);
    }
  }
  if (!remaining.empty()) {
    fail(std::string(label) + "." + *remaining.begin(), core::ProblemKind::missing);
  }
}

[[nodiscard]] std::string
read_description(const std::filesystem::path &capability_root,
                 std::string_view relative_path = kDescriptionRelativePath) {
  const auto path = capability_root / relative_path;
  if (std::filesystem::is_symlink(path) ||
      !std::filesystem::is_regular_file(path)) {
    fail(path.string(), core::ProblemKind::unavailable);
  }
  const auto size = std::filesystem::file_size(path);
  if (size == 0U) fail(path.string(), core::ProblemKind::empty);
  if (size > kMaxArtifactEncodedBytes)
    fail(path.string(), core::ProblemKind::too_large);
  std::ifstream input(path, std::ios::binary);
  if (!input) fail(path.string(), core::ProblemKind::unavailable);
  std::string bytes(static_cast<std::size_t>(size), '\0');
  input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  if (!input || input.peek() != std::char_traits<char>::eof()) {
    fail(path.string(), core::ProblemKind::stale);
  }
  return bytes;
}

struct Family final {
  std::string model_asset_id;
  std::string accepted_package_uri_prefix;
  CanonicalValue value;
};

/// One component model: its descriptor (`component.yaml`) and the family its
/// maintained row names.
struct Model final {
  std::string model_family_id;
  CanonicalValue descriptor;
};

[[nodiscard]] ActivationRuntimeKind
parse_runtime_kind(const CanonicalValue &configuration,
                   std::string_view label) {
  const auto &value = text(member(configuration, "runtime_kind", label),
                           std::string(label) + ".runtime_kind");
  if (value == "ros2_control")
    return ActivationRuntimeKind::kRos2Control;
  if (value == "io_provider")
    return ActivationRuntimeKind::kIoProvider;
  if (value == "pose_source")
    return ActivationRuntimeKind::kPoseSource;
  if (value == "ai_model")
    return ActivationRuntimeKind::kAiModel;
  if (value == "sensor")
    return ActivationRuntimeKind::kSensor;
  if (value == "assistant")
    return ActivationRuntimeKind::kAssistant;
  if (value == "simulator")
    return ActivationRuntimeKind::kSimulator;
  if (value == "data_exchange")
    return ActivationRuntimeKind::kDataExchange;
  if (value == "perception")
    return ActivationRuntimeKind::kPerception;
  fail(std::string(label) + ".runtime_kind", core::ProblemKind::unsupported);
}

/// The authored `runtime_kind` text of a component's configuration (the value
/// a mismatch refusal reports).
[[nodiscard]] std::string authored_runtime_kind_text(const CanonicalValue &configuration) {
  return text(member(configuration, "runtime_kind", "configuration"),
              "configuration.runtime_kind");
}

/// The model-free component profiles: no model, no physical type.
struct ModelFreeProfile final {
  std::string_view profile_id;
  ActivationRuntimeKind kind;
};
constexpr ModelFreeProfile kModelFreeProfiles[] = {
    {"io_device_v0", ActivationRuntimeKind::kIoProvider},
    {"pose_source_v0", ActivationRuntimeKind::kPoseSource},
    {"ai_model_v0", ActivationRuntimeKind::kAiModel},
    {"data_exchange_v0", ActivationRuntimeKind::kDataExchange},
};

[[nodiscard]] const ModelFreeProfile *
model_free_profile(std::string_view profile_id) {
  for (const auto &candidate : kModelFreeProfiles)
    if (candidate.profile_id == profile_id) return &candidate;
  return nullptr;
}

/// A lane-free tool: a pneumatic gripper whose lane lives in the I/O
/// components its `pneumatic_io` references, or a passive tool (no
/// `gripper` section, OD-336) with nothing to drive, so it names no lane.
[[nodiscard]] bool may_be_lane_free(const CanonicalValue &descriptor) {
  const auto *kind = descriptor.find_object_member("kind");
  const auto *gripper = descriptor.find_object_member("gripper");
  const auto *actuation =
      gripper != nullptr ? gripper->find_object_member("actuation") : nullptr;
  return kind != nullptr && kind->is_string() && kind->as_string() == "tool" &&
         (gripper == nullptr ||
          (actuation != nullptr && actuation->is_string() &&
           actuation->as_string() == "pneumatic"));
}

} // namespace

std::vector<ActivationComponentProfile> resolve_activation_component_profiles(
    const std::filesystem::path &capability_root,
    const ActivationDeploymentIntent &intent) {
  const auto parsed =
      parse_strict_json_model_yaml(read_description(capability_root));
  const auto &root = parsed.root();
  // `component_models`: the descriptors of models without a model family
  // (robot controllers and model-form I/O devices; sensors).
  if (root.find_object_member("component_models") != nullptr)
    require_fields(root, {"api_version", "component_models", "model_families"},
                   "description");
  else
    require_fields(root, {"api_version", "model_families"}, "description");
  if (text(member(root, "api_version", "description"),
           "description.api_version") != kDescriptionApiVersion) {
    fail("description.api_version", core::ProblemKind::version_unsupported);
  }

  const auto &family_rows = array(member(root, "model_families", "description"),
                                  "description.model_families");
  if (family_rows.empty())
    fail("description.model_families", core::ProblemKind::empty);
  if (family_rows.size() > kMaximumModelFamilies)
    fail("description.model_families", core::ProblemKind::too_large);
  std::map<std::string, Family, std::less<>> families;
  std::map<std::string, Model, std::less<>> models;
  std::set<std::string, std::less<>> model_asset_ids;
  for (std::size_t index = 0U; index < family_rows.size(); ++index) {
    const auto &row = family_rows[index];
    const std::string label =
        "description.model_families[" + std::to_string(index) + "]";
    // A family selectable by a component names its model descriptor
    // (`component_descriptor`); a descriptor-registered family may also
    // record its TCPs. Families without a descriptor are test fixtures.
    std::set<std::string_view> fields{"catalog_source", "model_asset_id",
                                      "model_family_id", "semantics", "source"};
    for (const std::string_view optional :
         {"component_descriptor", "tcp_frame_role_ids"})
      if (row.find_object_member(optional) != nullptr) fields.insert(optional);
    for (const auto &[name, unused] : object(row, label)) {
      static_cast<void>(unused);
      if (!fields.contains(name))
        fail(label + "." + name, core::ProblemKind::unknown_member);
    }
    for (const auto name : fields)
      static_cast<void>(member(row, name, label));
    const auto &source = member(row, "source", label);
    require_fields(source,
                   {"accepted_package_uri_prefix", "historical_srdf_path",
                    "historical_urdf_path", "resource_root", "srdf_path",
                    "srdf_projection_kind", "urdf_path",
                    "urdf_projection_kind"},
                   label + ".source");
    static_cast<void>(
        object(member(row, "semantics", label), label + ".semantics"));
    const auto &family_id =
        text(member(row, "model_family_id", label), label + ".model_family_id");
    const auto &model_asset_id =
        text(member(row, "model_asset_id", label), label + ".model_asset_id");
    if (!model_asset_ids.insert(model_asset_id).second ||
        !families
             .emplace(
                 family_id,
                 Family{model_asset_id,
                        text(member(source, "accepted_package_uri_prefix",
                                    label + ".source"),
                             label + ".source.accepted_package_uri_prefix"),
                        row})
             .second) {
      fail("description.model_families[" + family_id + "]",
           core::ProblemKind::duplicate);
    }
    if (const auto *path = row.find_object_member("component_descriptor")) {
      const auto descriptor = parse_strict_json_model_yaml(read_description(
          capability_root, text(*path, label + ".component_descriptor")));
      const auto &model_id =
          text(member(descriptor.root(), "id", label + ".component_descriptor"),
               label + ".component_descriptor.id");
      static_cast<void>(object(member(descriptor.root(), "lanes",
                                      label + ".component_descriptor"),
                               label + ".component_descriptor.lanes"));
      if (!models.emplace(model_id, Model{family_id, descriptor.root()}).second)
        fail("description.component_models[" + model_id + "]",
             core::ProblemKind::duplicate);
    }
  }

  if (const auto *paths = root.find_object_member("component_models")) {
    for (const auto &path : array(*paths, "description.component_models")) {
      const auto descriptor = parse_strict_json_model_yaml(read_description(
          capability_root, text(path, "description.component_models[]")));
      const auto &model_id = text(member(descriptor.root(), "id", "component model"),
                                  "component model id");
      const auto &kind = text(member(descriptor.root(), "kind", "component model"),
                              "component model kind");
      if (kind != "robot_controller" && kind != "io_device" && kind != "sensor" &&
          kind != "assistant" && kind != "simulator" && kind != "perception")
        fail("description.component_models[" + model_id + "].kind",
             core::ProblemKind::unsupported);
      // A sensor or an assistant has no lanes: one adapter row on every lane;
      // simulator and perception components have lane rows.
      if (kind != "sensor" && kind != "assistant")
        static_cast<void>(object(member(descriptor.root(), "lanes", "component model"),
                                 "component model lanes"));
      if (!models.emplace(model_id, Model{std::string{}, descriptor.root()}).second)
        fail("description.component_models[" + model_id + "]",
             core::ProblemKind::duplicate);
    }
  }
  const auto model_kind = [](const CanonicalValue &descriptor) {
    const auto *kind = descriptor.find_object_member("kind");
    return kind != nullptr && kind->is_string() ? kind->as_string() : std::string{};
  };
  const auto component_of = [&](std::string_view id) {
    const auto found = std::find_if(
        intent.components.begin(), intent.components.end(),
        [&](const auto &row) { return row.component_id == id; });
    if (found == intent.components.end())
      throw core::TypedError(core::MakeError(
          "invariant_violation", core::ErrorReason::deployment_internal_invariant));
    return &*found;
  };
  // The robot controller's member slot of `role`, or null.
  const auto slot = [&](const CanonicalValue &robot_controller,
                        std::string_view role) -> const CanonicalValue * {
    for (const auto &row : array(member(robot_controller, "members", "component_descriptor"),
                                 "component_descriptor.members"))
      if (text(member(row, "role", "component_descriptor.members"), "component_descriptor.members.role") == role)
        return &row;
    return nullptr;
  };
  // Slot checks per owner, over its active and inactive members.
  {
    std::map<std::string, std::set<std::string, std::less<>>, std::less<>> roles;
    const auto check_member = [&](std::string_view component_id,
                                  std::string_view profile_id,
                                  const std::string &owner,
                                  const std::string &role) {
      const auto *owner_row = component_of(owner);
      const auto robot_controller = models.find(owner_row->component_profile_id);
      if (robot_controller == models.end() || model_kind(robot_controller->second.descriptor) != "robot_controller")
        fail("components[" + owner + "].component_profile_id",
             core::ProblemKind::unknown_reference);
      const auto *selected = slot(robot_controller->second.descriptor, role);
      if (selected == nullptr ||
          text(member(*selected, "model", "component_descriptor.members"), "component_descriptor.members.model") !=
              profile_id)
        throw core::TypedError(
            core::ProblemError("components[" + std::string(component_id) + "].role",
                               core::ProblemKind::unknown_reference)
                .WithActual(role)
                .AsError("deployment_member_role_unknown"));
      if (!roles[owner].insert(role).second)
        throw core::TypedError(
            core::ProblemError("components[" + owner + "].role",
                               core::ProblemKind::duplicate)
                .WithActual(role)
                .AsError("deployment_member_role_repeated"));
    };
    for (const auto &component : intent.components)
      if (component.owner)
        check_member(component.component_id, component.component_profile_id,
                     *component.owner, *component.role);
    for (const auto &inactive : intent.inactive_members)
      check_member(inactive.component_id, inactive.component_profile_id,
                   inactive.owner, inactive.role);
    // A robot controller's members come from its model and are
    // always all present; a member is only deactivated, never removed.
    for (const auto &component : intent.components) {
      const auto robot_controller = models.find(component.component_profile_id);
      if (component.owner || robot_controller == models.end() ||
          model_kind(robot_controller->second.descriptor) != "robot_controller")
        continue;
      for (const auto &slot_row : array(member(robot_controller->second.descriptor, "members",
                                               "component_descriptor"),
                                        "component_descriptor.members")) {
        const auto &role = text(member(slot_row, "role", "component_descriptor.members"),
                                "component_descriptor.members.role");
        if (!roles[component.component_id].contains(role))
          throw core::TypedError(
              core::ProblemError("components[" + component.component_id + "].role",
                                 core::ProblemKind::missing)
                  .WithActual(role)
                  .AsError("deployment_member_missing"));
      }
    }
  }
  // A robot controller's member model (its arm, an I/O bank) is placed only as
  // a member of that robot controller, on every lane.
  for (const auto &[robot_controller_id, robot_controller] : models) {
    if (model_kind(robot_controller.descriptor) != "robot_controller") continue;
    for (const auto &slot_row : array(member(robot_controller.descriptor, "members", "component_descriptor"),
                                      "component_descriptor.members")) {
      const auto &slot_model = text(member(slot_row, "model", "component_descriptor.members"),
                                    "component_descriptor.members.model");
      for (const auto &component : intent.components)
        if (!component.owner && component.component_profile_id == slot_model)
          throw core::TypedError(
              core::ProblemError("components[" + component.component_id + "].owner",
                                 core::ProblemKind::missing)
                  .WithActual(slot_model)
                  .AsError("deployment_robot_controller_part_without_robot_controller"));
    }
  }

  std::vector<ActivationComponentProfile> result;
  result.reserve(intent.components.size());
  std::optional<std::string> simulator;
  for (const auto &component : intent.components) {
    const auto found_model = models.find(component.component_profile_id);
    const auto kind = found_model == models.end()
                          ? std::string{}
                          : model_kind(found_model->second.descriptor);
    if (kind == "simulator" || kind == "perception") {
      // Simulator (OD-427) and perception (OD-460) use the adapter from
      // their selected model lane.
      const auto lane_kind = kind == "simulator" ? ActivationRuntimeKind::kSimulator
                                                  : ActivationRuntimeKind::kPerception;
      if (component.owner)
        fail("components[" + component.component_id + "].owner",
             core::ProblemKind::not_allowed, component.component_profile_id);
      const auto authored_kind = parse_runtime_kind(
          component.configuration,
          "components[" + component.component_id + "].configuration");
      if (authored_kind != lane_kind)
        fail("components[" + component.component_id + "].configuration.runtime_kind",
             core::ProblemKind::mismatch,
             authored_runtime_kind_text(component.configuration));
      if (lane_kind == ActivationRuntimeKind::kSimulator) {
        if (simulator)
          fail("components[" + component.component_id + "]",
               core::ProblemKind::cardinality, *simulator);
        simulator = component.component_id;
      }
      if (!component.lane)
        throw core::TypedError(core::MakeError(
            "invariant_violation", core::ErrorReason::deployment_internal_invariant));
      const auto &descriptor = found_model->second.descriptor;
      const auto *row = member(descriptor, "lanes", "component model")
                            .find_object_member(*component.lane);
      if (row == nullptr)
        throw core::TypedError(
            core::ProblemError("components[" + component.component_id + "].lane",
                               core::ProblemKind::unknown_reference)
                .WithActual(*component.lane)
                .AsError("component_lane_unknown"));
      static_cast<void>(object(*row, "component model lane row"));
      result.push_back(ActivationComponentProfile{
          component.component_id, component.component_profile_id, {}, {}, {},
          lane_kind, CanonicalValue(nullptr), descriptor, component.lane, *row});
      continue;
    }
    if (kind == "sensor" || kind == "assistant") {
      // A sensor or the assistant: no owner, no model asset, no lane; one
      // adapter row (the model's `adapter_row`).
      const auto lane_free = kind == "sensor" ? ActivationRuntimeKind::kSensor
                                              : ActivationRuntimeKind::kAssistant;
      if (component.owner)
        fail("components[" + component.component_id + "].owner",
             core::ProblemKind::not_allowed, component.component_profile_id);
      const auto authored_kind = parse_runtime_kind(
          component.configuration,
          "components[" + component.component_id + "].configuration");
      if (authored_kind != lane_free)
        fail("components[" + component.component_id + "].configuration.runtime_kind",
             core::ProblemKind::mismatch,
             authored_runtime_kind_text(component.configuration));
      result.push_back(ActivationComponentProfile{
          component.component_id, component.component_profile_id, {}, {}, {},
          lane_free, CanonicalValue(nullptr),
          found_model->second.descriptor, std::nullopt, std::nullopt});
      continue;
    }
    if (kind == "robot_controller" || kind == "io_device") {
      const auto &descriptor = found_model->second.descriptor;
      const auto *owner_row =
          component.owner ? component_of(*component.owner) : &component;
      // A robot controller is never a member. A model-form I/O device is a robot controller's
      // member or an owner-less device of its own (a PLC's bank, OD-327);
      // a robot controller's own member model is placed only in its robot controller (above).
      if (kind == "robot_controller" && component.owner.has_value())
        fail("components[" + component.component_id + "].owner",
             core::ProblemKind::not_allowed, component.component_profile_id);
      // The device settings (OD-494 (9)) belong to an I/O device's row.
      if (kind == "robot_controller")
        for (const std::string_view key : {"anomaly_reactions", "send_period_factor"})
          if (component.configuration.find_object_member(key) != nullptr)
            fail("components[" + component.component_id + "].configuration." + std::string(key),
                 core::ProblemKind::not_allowed);
      // One robot controller, one lane: the owner's (an owner-less device's own).
      const auto &lane = *owner_row->lane;
      std::optional<CanonicalValue> lane_row;
      if (const auto *row =
              member(descriptor, "lanes", "component model").find_object_member(lane))
        lane_row = *row;
      else if (kind == "io_device" && lane == "real")
        throw core::TypedError(
            core::ProblemError("components[" + component.component_id + "].lane",
                               core::ProblemKind::unknown_reference)
                .WithActual(component.component_profile_id)
                .AsError("component_lane_unknown"));
      ActivationComponentProfile profile{
          component.component_id, component.component_profile_id, {}, {}, {},
          kind == "robot_controller" ? ActivationRuntimeKind::kRobotController
                            : ActivationRuntimeKind::kIoProvider,
          CanonicalValue(nullptr), descriptor, lane, std::move(lane_row)};
      profile.owner_component_id = component.owner;
      profile.member_role = component.role;
      if (const auto *ref = owner_row->configuration.find_object_member(
              "device_address_ref"))
        profile.owner_device_address_ref = *ref;
      // On a lane where the robot controller has a process, a
      // deactivated arm (the member with a description) still gives it its
      // lane row, description and joints.
      for (const auto &inactive : intent.inactive_members) {
        if (kind != "robot_controller" || !profile.lane_row ||
            inactive.owner != component.component_id || !inactive.description)
          continue;
        const auto arm = models.find(inactive.component_profile_id);
        if (arm == models.end())
          fail("components[" + inactive.component_id + "].component_profile_id",
               core::ProblemKind::unknown_reference, inactive.component_profile_id);
        const auto *arm_row = member(arm->second.descriptor, "lanes", "component model")
                                  .find_object_member(lane);
        if (arm_row == nullptr)
          throw core::TypedError(
              core::ProblemError("components[" + inactive.component_id + "].lane",
                                 core::ProblemKind::unknown_reference)
                  .WithActual(lane)
                  .AsError("component_lane_unknown"));
        const auto family = families.find(arm->second.model_family_id);
        if (family == families.end())
          throw core::TypedError(core::MakeError(
              "invariant_violation", core::ErrorReason::deployment_internal_invariant));
        std::vector<std::string> joints;
        for (const auto &binding :
             array(member(member(family->second.value, "semantics", "model family"),
                          "resource_role_bindings", "model semantics"),
                   "resource_role_bindings"))
          if (text(member(binding, "resource_role_id", "resource binding"),
                   "resource_role_id") == "arm_joints")
            for (const auto &joint : array(member(binding, "source_joint_names",
                                                  "resource binding"),
                                           "source_joint_names"))
              joints.push_back(text(joint, "source joint"));
        if (joints.empty())
          fail("components[" + inactive.component_id + "].model_family",
               core::ProblemKind::missing, inactive.component_profile_id);
        profile.deactivated_arm = ActivationComponentProfile::DeactivatedArm{
            *arm_row, arm->second.model_family_id, *inactive.description, std::move(joints)};
      }
      result.push_back(std::move(profile));
      continue;
    }
    const auto authored_kind = parse_runtime_kind(
        component.configuration,
        "components[" + component.component_id + "].configuration");
    const auto *model_free = model_free_profile(component.component_profile_id);
    const auto model = models.find(component.component_profile_id);
    if (model_free == nullptr && model == models.end()) {
      fail("components[" + component.component_id + "].component_profile_id",
           core::ProblemKind::unknown_reference, component.component_profile_id);
    }
    const auto selected_kind = model_free != nullptr
                                   ? model_free->kind
                                   : ActivationRuntimeKind::kRos2Control;
    if (authored_kind != selected_kind) {
      fail("components[" + component.component_id + "].configuration.runtime_kind",
           core::ProblemKind::mismatch,
           authored_runtime_kind_text(component.configuration));
    }
    if (model_free != nullptr) {
      if (component.lane.has_value() && selected_kind != ActivationRuntimeKind::kDataExchange)
        throw core::TypedError(
            core::ProblemError("components[" + component.component_id + "].lane",
                               core::ProblemKind::not_allowed)
                .WithActual(*component.lane)
                .AsError("component_lane_unexpected"));
      if (component.model_source || component.root_pose_in_cell ||
          !component.frame_prefix.empty())
        fail("components[" + component.component_id + "]", core::ProblemKind::not_allowed);
      result.push_back(ActivationComponentProfile{
          component.component_id, component.component_profile_id, {}, {}, {},
          selected_kind, CanonicalValue(nullptr), CanonicalValue(nullptr),
          component.lane, std::nullopt});
      continue;
    }
    // The authored lane picks one of the model's `lanes` rows; only a
    // pneumatic or a passive tool may name none (lane-free). A member runs
    // on its owner's lane.
    const auto &descriptor = model->second.descriptor;
    const auto &lanes = member(descriptor, "lanes", "component model");
    const auto *owner_row =
        component.owner ? component_of(*component.owner) : nullptr;
    const auto lane = owner_row != nullptr ? owner_row->lane : component.lane;
    std::optional<CanonicalValue> lane_row;
    if (lane.has_value()) {
      const auto *row = lanes.find_object_member(*lane);
      if (row == nullptr)
        throw core::TypedError(
            core::ProblemError("components[" + component.component_id + "].lane",
                               core::ProblemKind::unknown_reference)
                .WithActual(*lane)
                .AsError("component_lane_unknown"));
      static_cast<void>(object(*row, "component model lane row"));
      lane_row = *row;
    } else if (!may_be_lane_free(descriptor)) {
      throw core::TypedError(
          core::ProblemError("components[" + component.component_id + "].lane",
                             core::ProblemKind::missing)
              .WithActual(component.component_profile_id)
              .AsError("component_lane_required"));
    }
    const auto family = families.find(model->second.model_family_id);
    if (family == families.end()) {
      throw core::TypedError(core::MakeError(
          "invariant_violation", core::ErrorReason::deployment_internal_invariant));
    }
    // A camera (spec 100 §6.9) is a model on the ROS host that runs no
    // ros2_control lane: it compiles as a lane-free tool (its frames published
    // by its parent, no controller, no targets) and its authored lane selects
    // only its adapter row (`camera_lane`).
    const bool camera = model_kind(descriptor) == "camera";
    if (camera && component.owner)
      fail("components[" + component.component_id + "].owner", core::ProblemKind::not_allowed);
    ActivationComponentProfile profile{
        component.component_id,
        component.component_profile_id,
        model->second.model_family_id,
        family->second.model_asset_id,
        family->second.accepted_package_uri_prefix,
        authored_kind,
        family->second.value,
        descriptor,
        camera ? std::nullopt : lane,
        camera ? std::nullopt : std::move(lane_row),
    };
    if (camera)
      profile.camera_lane =
          ActivationComponentProfile::CameraLane{*lane, std::move(*lane_row)};
    // The generated tool family (`manyforge.tool`) is made from parameters
    // only, and only it takes them (OD-357): its targets, bodies, frames,
    // groups and joints are its parameters', not the family's.
    const bool generated =
        component.model_source.has_value() &&
        component.model_source->generated_component.has_value();
    if (generated != (profile.model_family_id == kGeneratedToolFamily))
      throw core::TypedError(core::MakeError(
          generated ? "parametric_tool_kind_unsupported"
                    : "generated_tool_parameters_required"));
    if (generated) {
      auto tool = parse_generated_tool_component(
          *component.model_source->generated_component);
      auto family_row = profile.model_family.as_object();
      for (auto &[name, value] : family_row)
        if (name == "semantics") value = generated_tool_semantics(tool);
      profile.model_family = CanonicalValue(std::move(family_row));
      profile.generated_tool = std::move(tool);
      profile.derived_component_type_id = derived_component_type_id(
          "tool", generated_tool_type_shape(*profile.generated_tool));
    }
    if (owner_row != nullptr) {
      profile.owner_component_id = component.owner;
      profile.member_role = component.role;
      if (const auto *ref =
              owner_row->configuration.find_object_member("device_address_ref"))
        profile.owner_device_address_ref = *ref;
    }
    result.push_back(std::move(profile));
  }
  return result;
}

namespace {

/// One `io_mock_input_invalid` refusal: the component, the signal path, the
/// generated tool and slider it names (OD-356, OD-371), and its reason.
[[noreturn]] void refuse_mock_input(
    const std::string &component_id, const std::string &signal_path,
    std::string_view tool_component_id = {}, std::string_view element_id = {},
    const std::optional<core::ErrorReason> reason = {}) {
  link::ErrorDetailsIoSignalT details;
  details.component_id = component_id;
  details.signal_name = signal_path;
  if (!tool_component_id.empty())
    details.tool_component_id = std::string(tool_component_id);
  if (!element_id.empty()) details.element_id = std::string(element_id);
  auto error = core::MakeError("io_mock_input_invalid", std::move(details));
  error.reason = reason;
  throw core::TypedError(std::move(error));
}

// The geometric Mock behaviour of an I/O member's inputs (OD-356), by signal
// name: the provider of the `geometric_contact` profile it becomes on a lane
// without the physical device, and the inputs' sample age.
struct MockInputBehaviour final {
  Object provider;
  double maximum_sample_age_ms = 1000.0;
};

double sample_age_ms(const std::string &component_id, const std::string &where,
                     const CanonicalValue &value) {
  const auto *age = std::get_if<double>(&value.storage());
  if (age == nullptr || !(*age > 0.0) || *age > 3'600'000.0)
    refuse_mock_input(component_id, where + ".maximum_sample_age_ms");
  return *age;
}

// The robot a tool is mounted on: the base of its attachment chain (through
// a tool changer, the arm). Nullopt when the tool is not mounted.
std::optional<std::string> mounting_robot(const CanonicalValue &attachments,
                                          std::string component_id) {
  const auto &rows = array(attachments, "attachments");
  const auto end_of = [](const CanonicalValue &row, std::string_view end) -> const std::string & {
    return text(member(member(row, end, "attachment"), "component_id", "attachment end"),
                "attachment component_id");
  };
  bool mounted = false;
  // One attachment up per step; no chain is longer than the rows.
  for (std::size_t step = 0U; step != rows.size(); ++step) {
    const auto row = std::find_if(rows.begin(), rows.end(), [&](const CanonicalValue &candidate) {
      return end_of(candidate, "child") == component_id;
    });
    if (row == rows.end()) break;
    component_id = end_of(*row, "parent");
    mounted = true;
  }
  return mounted ? std::optional<std::string>(std::move(component_id)) : std::nullopt;
}

// A `spring_slider` input (OD-371): contact between the slider with the
// objects it carries and `b`, observed on the robot the tool is mounted on,
// true from the slider's trip depth until its release depth.
Object spring_slider_provider(const ActivationDeploymentIntent &intent,
                              const std::vector<ActivationComponentProfile> &profiles,
                              const std::string &component_id, const std::string &signal_name,
                              const CanonicalValue &reference, const CanonicalValue &b) {
  const auto *fields = std::get_if<Object>(&reference.storage());
  const auto *tool_value = reference.find_object_member("component_id");
  const auto *element_value = reference.find_object_member("element_id");
  if (fields == nullptr || fields->size() != 2U || tool_value == nullptr ||
      element_value == nullptr || !std::holds_alternative<std::string>(tool_value->storage()) ||
      !std::holds_alternative<std::string>(element_value->storage()))
    refuse_mock_input(component_id, signal_name + ".spring_slider");
  const auto &tool_id = std::get<std::string>(tool_value->storage());
  const auto &element_id = std::get<std::string>(element_value->storage());
  const auto profile = std::find_if(profiles.begin(), profiles.end(), [&](const auto &candidate) {
    return candidate.component_id == tool_id;
  });
  if (profile == profiles.end())
    refuse_mock_input(component_id, signal_name + ".spring_slider", tool_id,
                      element_id, core::ErrorReason::tool_unknown);
  if (!profile->generated_tool)
    refuse_mock_input(component_id, signal_name + ".spring_slider", tool_id,
                      element_id, core::ErrorReason::tool_not_generated);
  const auto slider = generated_spring_slider(*profile->generated_tool, element_id);
  if (!slider)
    refuse_mock_input(component_id, signal_name + ".spring_slider", tool_id,
                      element_id, core::ErrorReason::element_not_spring_slider);
  const auto robot = mounting_robot(intent.attachments, tool_id);
  if (!robot)
    refuse_mock_input(component_id, signal_name + ".spring_slider", tool_id,
                      element_id, core::ErrorReason::tool_not_mounted);
  Object provider{
      {"profile", CanonicalValue("geometric_contact")},
      {"ingress_depth", CanonicalValue(16.0)},
      {"robot_component_id", CanonicalValue(*robot)},
      {"a", CanonicalValue(Array{
                CanonicalValue(Object{{"kind", CanonicalValue("collision_body")},
                                      {"component_id", CanonicalValue(tool_id)},
                                      {"collision_body_id", CanonicalValue(element_id)}}),
                CanonicalValue(Object{{"kind", CanonicalValue("attached_object")},
                                      {"component_id", CanonicalValue(tool_id)},
                                      {"collision_body_role_id", CanonicalValue(element_id)}}),
            })},
      {"b", b},
      {"trip_depth_m", CanonicalValue(slider->trip_depth_m)},
  };
  if (slider->release_depth_m)
    provider.emplace_back("release_depth_m", CanonicalValue(*slider->release_depth_m));
  return provider;
}

// Each row gives exactly one of `geometric_contact` (its provider fields as
// authored) and `spring_slider` (with `b`), and optionally the sample age.
std::map<std::string, MockInputBehaviour, std::less<>> mock_input_behaviours(
    const ActivationDeploymentIntent &intent,
    const std::vector<ActivationComponentProfile> &profiles,
    const ActivationDeploymentComponent &component, const CanonicalValue &model_descriptor) {
  std::map<std::string, MockInputBehaviour, std::less<>> result;
  const auto *rows = component.configuration.find_object_member("mock_inputs");
  if (rows == nullptr)
    return result;
  const auto *list = std::get_if<Array>(&rows->storage());
  if (list == nullptr) refuse_mock_input(component.component_id, "mock_inputs");
  std::set<std::string, std::less<>> inputs;
  for (const auto &signal : array(member(model_descriptor, "signals", "I/O model"),
                                  "I/O model signals"))
    if (text(member(signal, "direction", "I/O signal"), "direction") == "input")
      inputs.insert(text(member(signal, "signal_name", "I/O signal"), "I/O signal name"));
  for (const auto &row : *list) {
    const auto *fields = std::get_if<Object>(&row.storage());
    const auto *name = row.find_object_member("signal_name");
    const auto *geometry = row.find_object_member("geometric_contact");
    const auto *slider = row.find_object_member("spring_slider");
    const auto *b = row.find_object_member("b");
    const auto *age = row.find_object_member("maximum_sample_age_ms");
    const auto slider_fields = 3U + (age != nullptr ? 1U : 0U);
    if (fields == nullptr || name == nullptr ||
        !std::holds_alternative<std::string>(name->storage()) ||
        (geometry != nullptr
             ? fields->size() != 2U
             : slider == nullptr || b == nullptr || fields->size() != slider_fields))
      refuse_mock_input(component.component_id, "mock_inputs");
    const auto &signal_name = std::get<std::string>(name->storage());
    if (!inputs.contains(signal_name))
      refuse_mock_input(component.component_id, signal_name);
    MockInputBehaviour behaviour;
    if (slider != nullptr) {
      behaviour.provider = spring_slider_provider(intent, profiles, component.component_id,
                                                  signal_name, *slider, *b);
      if (age != nullptr)
        behaviour.maximum_sample_age_ms =
            sample_age_ms(component.component_id, signal_name, *age);
    } else {
      const auto *contact = std::get_if<Object>(&geometry->storage());
      if (contact == nullptr)
        refuse_mock_input(component.component_id, signal_name + ".geometric_contact");
      behaviour.provider = {{"profile", CanonicalValue("geometric_contact")},
                            {"ingress_depth", CanonicalValue(16.0)}};
      for (const auto &[key, value] : *contact) {
        if (key == "maximum_sample_age_ms") {
          behaviour.maximum_sample_age_ms = sample_age_ms(
              component.component_id, signal_name + ".geometric_contact", value);
        } else if (key == "robot_component_id" || key == "a" || key == "b" ||
                   key == "trip_depth_m" || key == "release_depth_m") {
          // Checked with the signal's provider row (the I/O catalog).
          behaviour.provider.emplace_back(key, value);
        } else {
          refuse_mock_input(component.component_id,
                            signal_name + ".geometric_contact." + key);
        }
      }
      for (const auto *required : {"robot_component_id", "a", "b"})
        if (geometry->find_object_member(required) == nullptr)
          refuse_mock_input(component.component_id,
                            signal_name + ".geometric_contact." + required);
    }
    if (!result.emplace(signal_name, std::move(behaviour)).second)
      refuse_mock_input(component.component_id, signal_name);
  }
  return result;
}

}  // namespace

void expand_generated_tool_wiring(
    ActivationDeploymentIntent &intent,
    const std::vector<ActivationComponentProfile> &profiles) {
  if (intent.components.size() != profiles.size())
    throw core::TypedError(core::MakeError(
        "invariant_violation", core::ErrorReason::deployment_internal_invariant));
  for (std::size_t index = 0U; index != profiles.size(); ++index) {
    const auto &profile = profiles[index];
    if (!profile.generated_tool.has_value()) continue;
    auto &component = intent.components[index];
    const auto *runtime_configuration =
        component.configuration.find_object_member("runtime_configuration");
    const auto rows = generated_tool_gripper_rows(
        *profile.generated_tool, component.component_id,
        runtime_configuration == nullptr
            ? nullptr
            : runtime_configuration->find_object_member("gripper_target_configurations"));
    auto runtime = runtime_configuration == nullptr || !runtime_configuration->is_object()
                       ? CanonicalValue::Object{}
                       : runtime_configuration->as_object();
    std::erase_if(runtime, [](const auto &field) {
      return field.first == "gripper_target_configurations";
    });
    if (!rows.as_array().empty()) runtime.emplace_back("gripper_target_configurations", rows);
    std::sort(runtime.begin(), runtime.end(),
              [](const auto &left, const auto &right) { return left.first < right.first; });
    auto configuration = component.configuration.as_object();
    for (auto &[name, value] : configuration)
      if (name == "runtime_configuration") value = CanonicalValue(std::move(runtime));
    component.configuration = CanonicalValue(std::move(configuration));
  }
}

void expand_activation_robot_controller_members(
    ActivationDeploymentIntent &intent,
    const std::vector<ActivationComponentProfile> &profiles) {
  if (intent.components.size() != profiles.size())
    throw core::TypedError(core::MakeError(
        "invariant_violation", core::ErrorReason::deployment_internal_invariant));
  for (std::size_t index = 0U; index != profiles.size(); ++index) {
    const auto &profile = profiles[index];
    // A model-form I/O device: a robot controller's member or an owner-less device.
    if (profile.runtime_kind != ActivationRuntimeKind::kIoProvider ||
        !profile.lane.has_value())
      continue;
    auto &component = intent.components[index];
    const auto &id = component.component_id;
    const bool member_device = profile.member_role.has_value();
    // Real: the adapter family serves the bank (a member's through its
    // owner's connection, an owner-less device's by its own `adapter`);
    // Mock and Isaac: the host's Mock I/O.
    const bool adapter = *profile.lane == "real";
    // On Mock and Isaac an input may follow geometry (OD-356); on Real the
    // physical input is read.
    const auto behaviours = mock_input_behaviours(intent, profiles, intent.components[index],
                                                  profile.model_descriptor);
    // The lane row's keys belong to its adapter family, which checks them
    // (OD-327 D20): every one but the inputs' freshness budget travels on
    // each signal's provider row; a member's family is its owner's.
    Object lane_keys;
    if (adapter)
      for (const auto &[key, value] : object(*profile.lane_row, "I/O lane row"))
        if (key != "input_maximum_age_ms" && (key != "adapter" || !member_device))
          lane_keys.emplace_back(key, value);
    Array signals;
    for (const auto &signal :
         array(member(profile.model_descriptor, "signals", "I/O model"),
               "I/O model signals")) {
      const auto &name = text(member(signal, "signal_name", "I/O signal"),
                              "I/O signal name");
      const bool output =
          text(member(signal, "direction", "I/O signal"), "direction") == "output";
      Object row{
          {"controllable_component_id", CanonicalValue(id)},
          {"command_target_id", CanonicalValue("io")},
          {"resource_role_id", CanonicalValue(name)},
          {"signal_name", CanonicalValue(name)},
          {"source_id", CanonicalValue(id + "." + name)},
          {"value_type", CanonicalValue("bool")},
          {"direction", CanonicalValue(output ? "output" : "input")},
      };
      Object provider;
      if (adapter) {
        provider = lane_keys;
        provider.emplace_back("profile", CanonicalValue("component_adapter"));
        // The signal's own key for its family: its bit in the bank.
        if (const auto *bit = signal.find_object_member("index"))
          provider.emplace_back("index", *bit);
        if (!output) provider.emplace_back("ingress_depth", CanonicalValue(16.0));
      } else if (output) {
        provider = {{"profile", CanonicalValue("mock_output")},
                    {"channel", CanonicalValue(id + "." + name)}};
      } else if (const auto behaviour = behaviours.find(name); behaviour != behaviours.end()) {
        provider = behaviour->second.provider;
      } else {
        provider = {{"profile", CanonicalValue("mock")},
                    {"initial_value", CanonicalValue(false)},
                    {"ingress_depth", CanonicalValue(64.0)}};
      }
      row.emplace_back("provider", CanonicalValue(std::move(provider)));
      const auto geometric = !adapter && !output && behaviours.contains(name);
      if (!output) {
        row.emplace_back("update_mode",
                         CanonicalValue(adapter || geometric ? "sampled" : "change_only"));
        row.emplace_back("transition_capability", CanonicalValue("sampled_only"));
        // Real: the bank reports its inputs once per stream period, so they
        // carry the model's sample-age budget; a stale input leaves a rule
        // unable to watch it.
        Object freshness{{"mode", CanonicalValue("provider_validity")}};
        if (geometric)
          freshness = {
              {"maximum_age_ns",
               CanonicalValue(std::ceil(behaviours.find(name)->second.maximum_sample_age_ms * 1e6))},
              {"mode", CanonicalValue("sample_age")}};
        else if (adapter)
          freshness = {
              {"maximum_age_ns",
               CanonicalValue(std::ceil(
                   member(*profile.lane_row, "input_maximum_age_ms", "I/O lane row")
                       .as_number() *
                   1e6))},
              {"mode", CanonicalValue("sample_age")}};
        row.emplace_back("freshness", CanonicalValue(std::move(freshness)));
      }
      signals.emplace_back(std::move(row));
    }
    Object device{{"controllable_component_id", CanonicalValue(id)}};
    if (member_device) {
      device.emplace_back("member_role", CanonicalValue(*profile.member_role));
      device.emplace_back("owner_component_id", CanonicalValue(*profile.owner_component_id));
    }
    // The device settings of its Deployment row (OD-494 (9)), for its
    // adapter family on every lane.
    Object settings;
    for (const std::string_view key : {"anomaly_reactions", "send_period_factor"})
      if (const auto *field = component.configuration.find_object_member(key))
        settings.emplace_back(std::string(key), *field);
    if (!settings.empty())
      device.emplace_back("device_settings", CanonicalValue(std::move(settings)));
    // Mock and Isaac: the host's Mock I/O stands in for the real device and
    // sends at its period (OD-494 (9)), which the real device's adapter
    // family declares from its real lane row. A model without a real lane
    // has no real device to stand in for: its Mock outputs stay direct.
    const auto *lanes = profile.model_descriptor.find_object_member("lanes");
    const auto *real = lanes == nullptr ? nullptr : lanes->find_object_member("real");
    if (!adapter && real != nullptr) {
      Object real_row;
      for (const auto &[key, value] : object(*real, "I/O lane row"))
        if (key != "input_maximum_age_ms") real_row.emplace_back(key, value);
      device.emplace_back("real_lane_row", CanonicalValue(std::move(real_row)));
    }
    component.configuration = CanonicalValue(Object{
        {"runtime_kind", CanonicalValue("io_provider")},
        {"runtime_configuration",
         CanonicalValue(Object{
             {"io_provider_devices",
              CanonicalValue(Array{CanonicalValue(device)})},
             {"io_signals", CanonicalValue(std::move(signals))},
         })},
    });
  }
}

ActivationAssistantProfiles resolve_activation_assistant_profiles(
    const std::filesystem::path &capability_root,
    const ActivationDeploymentIntent &intent,
    const std::vector<ActivationComponentProfile> &profiles) {
  if (intent.components.size() != profiles.size())
    throw core::TypedError(core::MakeError(
        "invariant_violation", core::ErrorReason::deployment_internal_invariant));
  std::optional<std::size_t> assistant;
  for (std::size_t index = 0; index != profiles.size(); ++index) {
    if (profiles[index].runtime_kind != ActivationRuntimeKind::kAssistant)
      continue;
    // One chat per cell (the AI tab has one): the first one is the arm's
    // `component_id`.
    if (assistant) {
      auto error = core::ProblemError(
                       "components[" + intent.components[index].component_id + "]",
                       core::ProblemKind::cardinality)
                       .AsError<link::ErrorDetailsAssistantT>(
                           "assistant_component_duplicate");
      core::DetailsOf<link::ErrorDetailsAssistantT>(error)->component_id =
          intent.components[*assistant].component_id;
      throw core::TypedError(std::move(error));
    }
    assistant = index;
  }
  if (!intent.assistant_profile_id && !assistant) return {};
  const auto parsed = parse_strict_json_model_yaml(
      read_description(capability_root, kAssistantProfilesRelativePath));
  const auto &root = parsed.root();
  require_fields(root, {"api_version", "mode_profiles", "profiles"},
                 "assistant_profiles");
  if (text(member(root, "api_version", "assistant_profiles"),
           "assistant_profiles.api_version") != kAssistantProfilesApiVersion)
    fail("assistant_profiles.api_version", core::ProblemKind::version_unsupported);
  const auto find = [&](const std::string &profile_id) {
    for (const auto &row : array(member(root, "profiles", "assistant_profiles"),
                                 "assistant_profiles.profiles")) {
      if (text(member(row, "profile_id", "assistant profile"),
               "assistant profile.profile_id") != profile_id)
        continue;
      const auto &mode_profile_id =
          member(row, "mode_profile_id", "assistant profile");
      if (mode_profile_id.is_null())
        return ActivationAssistantProfile{row, CanonicalValue(Object{})};
      return ActivationAssistantProfile{
          row, member(member(root, "mode_profiles", "assistant_profiles"),
                      text(mode_profile_id, "assistant profile.mode_profile_id"),
                      "assistant_profiles.mode_profiles")};
    }
    fail("assistant_profiles[" + profile_id + "]",
         core::ProblemKind::unknown_reference);
  };
  ActivationAssistantProfiles result;
  if (intent.assistant_profile_id)
    result.runtime = find(*intent.assistant_profile_id);
  if (assistant) {
    const auto &component = intent.components[*assistant];
    const auto label = "components[" + component.component_id + "]";
    const auto &settings = member(component.configuration, "runtime_configuration",
                                  label + ".configuration");
    require_fields(settings, {"assistant_profile_id", "model_component_id"},
                   label + ".runtime_configuration");
    const auto &chat_profile_id = text(member(settings, "assistant_profile_id", label),
                                       label + ".assistant_profile_id");
    auto chat = find(chat_profile_id);
    if (object(chat.modes, "assistant modes").empty()) {
      auto error = core::ProblemError(
                       "components[" + component.component_id + "].assistant_mode",
                       core::ProblemKind::missing)
                       .AsError<link::ErrorDetailsAssistantT>(
                           "assistant_profile_has_no_chat_mode");
      core::DetailsOf<link::ErrorDetailsAssistantT>(error)->assistant_id = chat_profile_id;
      throw core::TypedError(std::move(error));
    }
    result.chat = ActivationAssistantChat{
        component.component_id,
        text(member(settings, "model_component_id", label), label + ".model_component_id"),
        std::move(chat)};
  }
  return result;
}

} // namespace manyforge::deployment::detail
