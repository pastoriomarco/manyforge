#include "activation_io_provider_internal.hpp"
#include "activation_camera_internal.hpp"
#include "frame_publisher_internal.hpp"
#include <manyforge_content_identity/canonical_value.hpp>

#include <algorithm>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/capability_definition.hpp>
#include <manyforge_deployment/closed_schema.hpp>
#include <manyforge_deployment/content_identity.hpp>
#include <manyforge_deployment/perception_component.hpp>
#include <cmath>
#include <manyforge_core/types/typed_error.hpp>
#include <map>
#include <set>
#include <stdexcept>

#include "content_identity_internal.hpp"

namespace manyforge::deployment::detail {
namespace {
using Value = CanonicalValue;
using Object = Value::Object;
using Array = Value::Array;
constexpr auto kIoConfigurationSchema =
    "manyforge.value_schema.runtime.io_provider_execution.v1";

/// A build invariant of this file: the compiler's own catalog or schema.
[[noreturn]] void invariant() {
  throw core::TypedError(core::MakeError(
      "invariant_violation", core::ErrorReason::deployment_internal_invariant));
}

/// `sensor_configuration_invalid`: the component and the typed problem.
[[noreturn]] void refuse_sensor(const std::string &component_id,
                                std::string path, const core::ProblemKind kind) {
  link::ErrorDetailsComponentReferenceT details;
  details.component_id = component_id;
  core::ValidationProblem problem;
  problem.path = std::move(path);
  problem.problem = kind;
  details.problem = std::make_unique<core::ValidationProblem>(std::move(problem));
  throw core::TypedError(
      core::MakeError("sensor_configuration_invalid", std::move(details)));
}

const Value &member(const Value &value, std::string_view name) {
  const auto *result = value.find_object_member(name);
  if (!result)
    throw core::ProblemError(std::string(name), core::ProblemKind::missing);
  return *result;
}

Value with(Value value, std::string_view field, Value selected) {
  auto object = value.as_object();
  const auto found =
      std::find_if(object.begin(), object.end(),
                   [&](const auto &row) { return row.first == field; });
  if (found == object.end())
    object.emplace_back(field, std::move(selected));
  else
    found->second = std::move(selected);
  return Value(std::move(object));
}

Value normalize_configuration(const Value &value) {
  const auto &registry = build_qualified_closed_schema_registry();
  const BuildQualifiedValueSchemaEntry *selected = nullptr;
  for (const auto &entry : registry.value_schemas()) {
    if (entry.schema_id().value() != kIoConfigurationSchema)
      continue;
    if (selected) invariant();
    selected = &entry;
  }
  if (!selected) invariant();
  return validate_and_normalize_build_qualified_value(*selected, value)
      .normalized_value();
}

const QualifiedCapabilityDefinition &
capability(std::string_view name,
           std::span<const QualifiedCapabilityDefinition> capabilities) {
  const auto *builtin = core::find_builtin_capability_definition(name);
  if (!builtin) invariant();
  const QualifiedCapabilityDefinition *selected = nullptr;
  for (const auto &candidate : capabilities) {
    if (candidate.value().capability_id.value() != name ||
        candidate.value().capability_definition_revision.value() !=
            builtin->capability_definition_revision)
      continue;
    if (selected) invariant();
    selected = &candidate;
  }
  if (!selected) invariant();
  return *selected;
}

// One closed-schema-qualified component type derived from its shape (a
// component type without its identity fields).
ActivationPreparedIoType
derived_type_of_shape(const std::string &component_id, std::string_view tag,
                      const Value &shape,
                      const std::vector<QualifiedCapabilityDefinition> &selected_capabilities,
                      Value config) {
  const core::ComponentTypeId id(derived_component_type_id(tag, shape));
  auto document = with(
      with(with(shape, "api_version",
                Value(std::string(core::kComponentTypeApiVersion))),
           "component_type_id", Value(id.value())),
      "component_type_revision", Value("sha256:" + std::string(64, '0')));
  const auto *schema =
      build_qualified_closed_schema_registry().find_catalog_schema_family(
          core::CatalogRecordKind::kComponentType);
  if (!schema || !schema->compiled_schema()) invariant();
  const auto normalized =
      validate_and_normalize_unqualified_artifact_candidate(
          *schema->compiled_schema(),
          parse_strict_json_model_yaml(canonical_json(document)))
          .normalized_root();
  const auto revision = compute_content_identity(
      normalized, {catalog_record_identity_domain("component_type"),
                   std::string(core::kComponentTypeApiVersion),
                   "component_type_revision"});
  document = with(normalized, "component_type_revision", Value(revision));
  const auto bytes = canonical_json(document);
  const core::ContentDigest digest(sha256_digest(bytes));
  const core::ContentAddressedStoreKey key("sha256/" +
                                           digest.value().substr(7U));
  const core::ComponentTypeCatalogRecordRefDTO reference{
      id,
      core::ComponentTypeRevision(revision),
      schema->schema_id(),
      schema->compiled_schema()->schema_revision(),
      digest,
      key};
  auto type = resolve_and_qualify_component_type(reference, key, bytes,
                                                 selected_capabilities);
  return {component_id, std::move(type), bytes, std::move(config)};
}

// One component type derived from its targets (an I/O device's `io`
// targets; none for a robot controller owner): model-free, never mounted.
ActivationPreparedIoType
derived_type(const std::string &component_id, std::string_view tag,
             Array target_rows,
             const std::vector<QualifiedCapabilityDefinition> &selected_capabilities,
             Value config) {
  return derived_type_of_shape(
      component_id, tag,
      Value(Object{{"tags", Value(Array{Value(std::string(tag))})},
                   {"model_roles", Value(Array{})},
                   {"model_mounts", Value(Array{})},
                   {"attachment_interfaces", Value(Array{})},
                   {"command_targets", Value(std::move(target_rows))}}),
      selected_capabilities, std::move(config));
}
} // namespace

std::string derived_component_type_id(std::string_view tag,
                                      const CanonicalValue &shape) {
  return "manyforge." + std::string(tag) + "." +
         content_identity::framed_sha256("io-provider-component-shape",
                                         core::kComponentTypeApiVersion, shape)
             .substr(7U);
}

std::vector<ActivationPreparedIoType> prepare_activation_tool_types(
    std::span<const ActivationComponentProfile> profiles,
    std::span<const QualifiedCapabilityDefinition> capabilities) {
  std::vector<ActivationPreparedIoType> result;
  for (const auto &profile : profiles) {
    if (!profile.generated_tool.has_value()) continue;
    std::vector<QualifiedCapabilityDefinition> selected;
    if (!profile.generated_tool->gripper_targets.empty())
      for (const std::string_view name :
           {"model.kinematics.fk", "model.limits.joint", "tool.gripper.command",
            "tool.gripper.feedback"})
        selected.push_back(capability(name, capabilities));
    result.push_back(derived_type_of_shape(
        profile.component_id, "tool",
        generated_tool_type_shape(*profile.generated_tool), selected, Value()));
  }
  return result;
}

std::vector<ActivationPreparedIoType> prepare_activation_io_types(
    const ActivationDeploymentIntent &intent,
    std::span<const ActivationComponentProfile> profiles,
    std::span<const QualifiedCapabilityDefinition> capabilities) {
  if (intent.components.size() != profiles.size()) invariant();
  std::vector<ActivationPreparedIoType> result;
  for (std::size_t index = 0; index != profiles.size(); ++index) {
    const auto &profile = profiles[index];
    const auto &component = intent.components[index];
    if (component.component_id != profile.component_id) invariant();
    if (profile.runtime_kind != ActivationRuntimeKind::kIoProvider)
      continue;
    const auto config = normalize_configuration(
        member(component.configuration, "runtime_configuration"));
    const auto &devices = member(config, "io_provider_devices").as_array();
    const auto &signals = member(config, "io_signals").as_array();
    const auto at = "components[" + component.component_id +
                    "].configuration.runtime_configuration";
    if (devices.size() != 1U)
      throw core::ProblemError(at + ".io_provider_devices",
                               core::ProblemKind::cardinality);
    if (signals.empty())
      throw core::ProblemError(at + ".io_signals", core::ProblemKind::empty);
    if (member(devices.front(), "controllable_component_id").as_string() !=
        component.component_id)
      throw core::ProblemError(
          at + ".io_provider_devices[0].controllable_component_id",
          core::ProblemKind::mismatch);
    struct Target {
      std::set<std::string> roles, capabilities;
    };
    std::map<std::string, Target> targets;
    std::set<std::string> names;
    std::set<std::string> required;
    for (const auto &signal : signals) {
      const auto signal_at =
          at + ".io_signals[" + member(signal, "signal_name").as_string() + "]";
      if (member(signal, "controllable_component_id").as_string() !=
          component.component_id)
        throw core::ProblemError(signal_at + ".controllable_component_id",
                                 core::ProblemKind::mismatch);
      if (!names.insert(member(signal, "signal_name").as_string()).second)
        throw core::ProblemError(signal_at + ".signal_name",
                                 core::ProblemKind::duplicate);
      auto &target = targets[member(signal, "command_target_id").as_string()];
      if (!target.roles.insert(member(signal, "resource_role_id").as_string())
               .second)
        throw core::ProblemError(signal_at + ".resource_role_id",
                                 core::ProblemKind::duplicate);
      if (member(signal, "direction").as_string() == "input") {
        target.capabilities.insert("io.gpio.get_input");
        target.capabilities.insert("io.gpio.wait_for_input");
      } else {
        target.capabilities.insert("io.gpio.set_output");
      }
      required.insert(target.capabilities.begin(), target.capabilities.end());
    }
    std::vector<QualifiedCapabilityDefinition> selected_capabilities;
    for (const auto &name : required)
      selected_capabilities.push_back(capability(name, capabilities));
    Array target_rows;
    for (const auto &[id, target] : targets) {
      Array roles, offers;
      for (const auto &role : target.roles)
        roles.emplace_back(Object{{"resource_role_id", Value(role)},
                                  {"source_kind", Value("component_local")}});
      for (const auto &name : target.capabilities) {
        const auto &definition =
            capability(name, selected_capabilities).value();
        offers.emplace_back(
            Object{{"capability_id", Value(definition.capability_id.value())},
                   {"capability_definition_revision",
                    Value(definition.capability_definition_revision.value())}});
      }
      target_rows.emplace_back(
          Object{{"command_target_id", Value(id)},
                 {"model_group_roles", Value(Array{})},
                 {"frame_roles", Value(Array{})},
                 {"collision_body_roles", Value(Array{})},
                 {"resource_roles", Value(std::move(roles))},
                 {"capabilities", Value(std::move(offers))}});
    }
    result.push_back(derived_type(component.component_id, "io",
                                  std::move(target_rows),
                                  selected_capabilities, config));
  }
  return result;
}
} // namespace manyforge::deployment::detail

namespace manyforge::deployment::detail {
std::vector<ActivationPreparedIoType> prepare_activation_robot_controller_types(
    const ActivationDeploymentIntent &intent,
    std::span<const ActivationComponentProfile> profiles) {
  if (intent.components.size() != profiles.size()) invariant();
  std::vector<ActivationPreparedIoType> result;
  for (std::size_t index = 0; index != profiles.size(); ++index) {
    const auto &profile = profiles[index];
    if (profile.runtime_kind != ActivationRuntimeKind::kRobotController)
      continue;
    const auto &component = intent.components[index];
    // The owner's compiled row.
    Object row{{"controllable_component_id", Value(component.component_id)},
               {"lane", Value(*profile.lane)}};
    if (profile.lane_row)
      row.emplace_back("robot_controller_lane_row", Value(canonical_json(*profile.lane_row)));
    if (profile.owner_device_address_ref)
      row.emplace_back("device_address_ref", *profile.owner_device_address_ref);
    if (const auto &arm = profile.deactivated_arm) {
      Array joints;
      for (const auto &joint : arm->joint_names) joints.emplace_back(joint);
      row.emplace_back("arm_lane_row", Value(canonical_json(arm->lane_row)));
      row.emplace_back("arm_model_family_id", Value(arm->model_family_id));
      row.emplace_back("arm_description", Value(arm->description));
      row.emplace_back("arm_joint_names", Value(std::move(joints)));
    }
    result.push_back(derived_type(
        component.component_id, "robot_controller", Array{}, {},
        Value(Object{{"robot_controllers", Value(Array{Value(std::move(row))})}})));
  }
  return result;
}
} // namespace manyforge::deployment::detail

namespace manyforge::deployment::detail {

/// An absolute ROS name: `/`-separated tokens of `[A-Za-z_][A-Za-z0-9_]*`.
bool absolute_ros_name(std::string_view name) {
  if (name.size() < 2U || name.size() > 1024U || name.front() != '/' ||
      name.back() == '/')
    return false;
  bool token_start = true;
  for (const char c : name.substr(1U)) {
    if (c == '/') {
      if (token_start) return false;
      token_start = true;
    } else if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' ||
               (!token_start && c >= '0' && c <= '9')) {
      token_start = false;
    } else {
      return false;
    }
  }
  return true;
}

namespace {

/// The effective settings of one point-cloud source.
Value pointcloud_settings(const std::string &component_id, const Value &authored) {
  if (!authored.is_object())
    refuse_sensor(component_id, "runtime_configuration", core::ProblemKind::wrong_type);
  for (const auto &[name, unused] : authored.as_object()) {
    static_cast<void>(unused);
    if (name != "topic" && name != "source_frame_id" && name != "max_points" &&
        name != "minimum_period_s")
      refuse_sensor(component_id, "runtime_configuration." + name,
                    core::ProblemKind::unknown_member);
  }
  const auto *topic = authored.find_object_member("topic");
  if (topic == nullptr || !topic->is_string() ||
      !absolute_ros_name(topic->as_string()))
    refuse_sensor(component_id, "runtime_configuration.topic",
                  core::ProblemKind::invalid_identifier);
  const auto *frame = authored.find_object_member("source_frame_id");
  if (frame == nullptr || !frame->is_string() || frame->as_string().empty() ||
      frame->as_string().size() > 256U)
    refuse_sensor(component_id, "runtime_configuration.source_frame_id",
                  core::ProblemKind::invalid_identifier);
  const auto *points = authored.find_object_member("max_points");
  const auto *point_count =
      points == nullptr ? nullptr : std::get_if<double>(&points->storage());
  if (point_count == nullptr || !(*point_count >= 1.0) ||
      *point_count > 200000.0 || std::floor(*point_count) != *point_count)
    refuse_sensor(component_id, "runtime_configuration.max_points",
                  core::ProblemKind::out_of_range);
  const auto *period = authored.find_object_member("minimum_period_s");
  const auto *seconds =
      period == nullptr ? nullptr : std::get_if<double>(&period->storage());
  if (seconds == nullptr || !std::isfinite(*seconds) || *seconds < 0.0 ||
      *seconds > 10.0)
    refuse_sensor(component_id, "runtime_configuration.minimum_period_s",
                  core::ProblemKind::out_of_range);
  return Value(Object{{"max_points", *points},
                      {"minimum_period_s", *period},
                      {"source_frame_id", *frame},
                      {"topic", *topic}});
}

} // namespace

std::vector<ActivationPreparedIoType> prepare_activation_sensor_types(
    const ActivationDeploymentIntent &intent,
    std::span<const ActivationComponentProfile> profiles) {
  if (intent.components.size() != profiles.size()) invariant();
  std::vector<ActivationPreparedIoType> result;
  for (std::size_t index = 0; index != profiles.size(); ++index) {
    const auto &profile = profiles[index];
    const auto &component = intent.components[index];
    if (profile.runtime_kind == ActivationRuntimeKind::kDataExchange) {
      const auto &settings = member(component.configuration, "runtime_configuration");
      Object row{{"adapter_row", Value(std::string(R"({"adapter":"data_exchange"})"))},
                 {"controllable_component_id", Value(component.component_id)},
                 {"settings", Value(canonical_json(settings))}};
      result.push_back(derived_type(
          component.component_id, "data_exchange", Array{}, {},
          Value(Object{{"sensors", Value(Array{Value(std::move(row))})}})));
      continue;
    }
    if (profile.runtime_kind != ActivationRuntimeKind::kSensor)
      continue;
    const auto *sensor = profile.model_descriptor.find_object_member("sensor");
    if (sensor == nullptr || !sensor->is_string() ||
        sensor->as_string() != "pointcloud")
      refuse_sensor(component.component_id, "model.sensor",
                    core::ProblemKind::unsupported);
    const auto settings = pointcloud_settings(
        component.component_id,
        member(component.configuration, "runtime_configuration"));
    // The model's one adapter row (a sensor has no lane).
    Object row{{"adapter_row", Value(canonical_json(member(
                                   profile.model_descriptor, "adapter_row")))},
               {"controllable_component_id", Value(component.component_id)},
               {"settings", Value(canonical_json(settings))}};
    result.push_back(derived_type(
        component.component_id, "sensor", Array{}, {},
        Value(Object{{"sensors", Value(Array{Value(std::move(row))})}})));
  }
  return result;
}

std::vector<ActivationPreparedIoType> prepare_activation_assistant_types(
    const ActivationDeploymentIntent &intent,
    std::span<const ActivationComponentProfile> profiles) {
  if (intent.components.size() != profiles.size()) invariant();
  std::vector<ActivationPreparedIoType> result;
  for (std::size_t index = 0; index != profiles.size(); ++index) {
    const auto &profile = profiles[index];
    if (profile.runtime_kind != ActivationRuntimeKind::kAssistant)
      continue;
    const auto &component = intent.components[index];
    const auto &authored = member(component.configuration, "runtime_configuration");
    const auto *model_id = authored.find_object_member("model_component_id");
    const auto *profile_id = authored.find_object_member("assistant_profile_id");
    if (model_id == nullptr || !model_id->is_string() || profile_id == nullptr ||
        !profile_id->is_string() || authored.as_object().size() != 2U)
      throw core::ProblemError("components[" + component.component_id +
                                   "].configuration.runtime_configuration",
                               core::ProblemKind::cardinality);
    // The AI model component it names; its endpoint is part of the
    // assistant's spec, so a changed URL or token name replaces it.
    const auto model = std::find_if(
        intent.components.begin(), intent.components.end(), [&](const auto &row) {
          return row.component_id == model_id->as_string();
        });
    const auto *model_kind =
        model == intent.components.end()
            ? nullptr
            : model->configuration.find_object_member("runtime_kind");
    if (model_kind == nullptr || !model_kind->is_string() ||
        model_kind->as_string() != "ai_model")
      throw core::TypedError(
          core::MakeError("assistant_model_component_unresolved"));
    const auto &model_settings = member(model->configuration, "runtime_configuration");
    const auto *api_key_env = model_settings.find_object_member("api_key_env");
    const Value settings(Object{
        {"assistant_profile_id", *profile_id},
        {"model_api_key_env", api_key_env == nullptr ? Value(nullptr) : *api_key_env},
        {"model_base_url", member(model_settings, "base_url")},
        {"model_component_id", *model_id}});
    // The model's one adapter row (the assistant has no lane).
    Object row{{"adapter_row", Value(canonical_json(member(
                                   profile.model_descriptor, "adapter_row")))},
               {"controllable_component_id", Value(component.component_id)},
               {"settings", Value(canonical_json(settings))}};
    result.push_back(derived_type(
        component.component_id, "assistant", Array{}, {},
        Value(Object{{"sensors", Value(Array{Value(std::move(row))})}})));
  }
  return result;
}

std::vector<ActivationPreparedIoType> prepare_activation_simulator_types(
    const ActivationDeploymentIntent &intent,
    std::span<const ActivationComponentProfile> profiles) {
  if (intent.components.size() != profiles.size()) invariant();
  std::vector<ActivationPreparedIoType> result;
  for (std::size_t index = 0; index != profiles.size(); ++index) {
    const auto &profile = profiles[index];
    if (profile.runtime_kind != ActivationRuntimeKind::kSimulator)
      continue;
    const auto &component = intent.components[index];
    if (!profile.lane_row) invariant();
    // Its adapter row is its model's lane row (services and timing); it has
    // no settings of its own.
    Object row{{"adapter_row", Value(canonical_json(*profile.lane_row))},
               {"controllable_component_id", Value(component.component_id)},
               {"settings", Value(std::string("{}"))}};
    result.push_back(derived_type(
        component.component_id, "simulator", Array{}, {},
        Value(Object{{"sensors", Value(Array{Value(std::move(row))})}})));
  }
  return result;
}

namespace {

constexpr std::string_view kPerceptionConfigurationSchemaId =
    "manyforge.value_schema.runtime.perception.v1";
constexpr std::string_view kPerceptionConfigurationSchemaRevision =
    "sha256:d5a6055cc8712a28ed4107d62417ab89a233c9979658e49c1643f89c837cb2bc";

core::TypedError perception_invalid(const std::string &component_id,
                                    const core::ProblemError &error) {
  link::ErrorDetailsComponentReferenceT details;
  details.component_id = component_id;
  details.problem = std::make_unique<core::ValidationProblem>(
      error.Within("runtime_configuration").problem());
  auto result = core::MakeError("perception_configuration_invalid", std::move(details));
  if (!error.external_text().empty())
    core::SetExternalText(result, error.external_text());
  return core::TypedError(std::move(result));
}

core::TypedError perception_invalid(const std::string &component_id,
                                    std::string field, core::ProblemKind problem) {
  return perception_invalid(component_id, core::ProblemError(std::move(field), problem));
}

bool zero_quaternion(const Value &quaternion) {
  return std::all_of(quaternion.as_array().begin(), quaternion.as_array().end(),
                     [](const Value &part) { return part.as_number() == 0.0; });
}

/// The normalized configuration of one perception component: its closed
/// schema (shapes, bounds, the `observe_time_limit_s` default), then the
/// cross-field rules the schema cannot state (spec 430 §3.2).
Value perception_settings(const std::string &component_id, std::string_view lane,
                          const Value &authored) {
  const auto *schema =
      build_qualified_closed_schema_registry().find_qualified_value_schema(
          core::SchemaId(std::string(kPerceptionConfigurationSchemaId)),
          core::SchemaRevision(std::string(kPerceptionConfigurationSchemaRevision)));
  if (schema == nullptr)
    invariant();
  Value settings;
  try {
    settings = validate_and_normalize_build_qualified_value(*schema, authored)
                   .normalized_value();
  } catch (const core::ProblemError &error) {
    throw perception_invalid(component_id, error);
  }
  const auto *mock = settings.find_object_member("mock");
  if ((lane == "mock") != (mock != nullptr))
    throw perception_invalid(component_id, "mock",
                             lane == "mock" ? core::ProblemKind::missing
                                            : core::ProblemKind::not_allowed);
  // The Isaac ROS graph's settings (the isaac and real lanes run it,
  // BIN_PICKING_PHASE2_PLAN §4.3); the network input is a multiple of the
  // RF-DETR-Seg mask stride (4).
  const bool graph_lane = lane == "isaac" || lane == "real";
  const auto *graph = settings.find_object_member("isaac_ros");
  if (graph_lane != (graph != nullptr))
    throw perception_invalid(component_id, "isaac_ros",
                             graph_lane ? core::ProblemKind::missing
                                        : core::ProblemKind::not_allowed);
  if (graph != nullptr) {
    const auto &detector = member(*graph, "detector");
    for (const char *side : {"input_width", "input_height"})
      if (std::fmod(member(detector, side).as_number(), 4.0) != 0.0)
        throw perception_invalid(component_id, std::string("isaac_ros.detector.") + side,
                                 core::ProblemKind::invalid_value);
    // OD-472 X2: a box detector (YOLOv8) sees the image letterboxed into a
    // square input (its boxes are mapped back by SourceBox); the instance
    // mask decoder (RF-DETR-Seg) takes the image stretched, centre-cropped
    // or tiled.
    const bool boxes = member(detector, "kind").as_string() == "boxes";
    const bool letterbox = member(detector, "fit").as_string() == "letterbox";
    if (boxes != letterbox)
      throw perception_invalid(component_id, "isaac_ros.detector.fit",
                               core::ProblemKind::mismatch);
    if (boxes && member(detector, "input_width").as_number() !=
                     member(detector, "input_height").as_number())
      throw perception_invalid(component_id, "isaac_ros.detector.input_width",
                               core::ProblemKind::mismatch);
  }
  const auto &workpiece = member(settings, "workpiece_model");
  std::set<std::string, std::less<>> classes;
  for (const auto &name : member(workpiece, "class_names").as_array())
    if (!classes.insert(name.as_string()).second)
      throw perception_invalid(component_id, "workpiece_model.class_names",
                               core::ProblemKind::duplicate);
  // OD-469 P2-5: one row per mesh; every class maps to exactly one mesh.
  // Per mesh (P2-6, P2-3): the symmetry rotations, each grasp's orientation
  // and approach direction and the flip check's ambiguity axis are non-zero;
  // a finger width only on a fingers grasp.
  std::set<std::string, std::less<>> mesh_ids;
  std::set<std::string, std::less<>> claimed;
  const auto &meshes = member(workpiece, "meshes").as_array();
  for (std::size_t mesh_index = 0; mesh_index != meshes.size(); ++mesh_index) {
    const auto &mesh = meshes[mesh_index];
    const std::string at = "workpiece_model.meshes[" + std::to_string(mesh_index) + "]";
    const auto &mesh_id = member(mesh, "mesh_id").as_string();
    if (!mesh_ids.insert(mesh_id).second)
      throw perception_invalid(component_id, at + ".mesh_id", core::ProblemKind::duplicate);
    for (const auto &name : member(mesh, "class_names").as_array()) {
      if (!classes.contains(name.as_string()))
        throw perception_invalid(component_id, at + ".class_names",
                                 core::ProblemKind::unknown_reference);
      if (!claimed.insert(name.as_string()).second)
        throw perception_invalid(component_id, at + ".class_names",
                                 core::ProblemKind::duplicate);
    }
    const auto &rotations =
        member(member(mesh, "symmetry"), "discrete_rotations_xyzw").as_array();
    for (std::size_t index = 0; index != rotations.size(); ++index)
      if (zero_quaternion(rotations[index]))
        throw perception_invalid(component_id,
                                 at + ".symmetry.discrete_rotations_xyzw[" +
                                     std::to_string(index) + "]",
                                 core::ProblemKind::invalid_value);
    if (const auto *grasps = mesh.find_object_member("grasp_set"); grasps != nullptr) {
      for (std::size_t index = 0; index != grasps->as_array().size(); ++index) {
        const auto &grasp = grasps->as_array()[index];
        const std::string row = at + ".grasp_set[" + std::to_string(index) + "]";
        if (zero_quaternion(member(member(grasp, "tcp_pose_in_part"), "orientation_xyzw")))
          throw perception_invalid(component_id, row + ".tcp_pose_in_part.orientation_xyzw",
                                   core::ProblemKind::invalid_value);
        if (zero_quaternion(member(grasp, "approach_direction")))
          throw perception_invalid(component_id, row + ".approach_direction",
                                   core::ProblemKind::invalid_value);
        if (grasp.find_object_member("width_m") != nullptr &&
            member(grasp, "tool_kind").as_string() != "fingers")
          throw perception_invalid(component_id, row + ".width_m",
                                   core::ProblemKind::not_allowed);
      }
    }
    if (const auto *flip = mesh.find_object_member("flip_check"); flip != nullptr)
      if (const auto *ambiguity = flip->find_object_member("ambiguity");
          ambiguity != nullptr && zero_quaternion(member(*ambiguity, "axis")))
        throw perception_invalid(component_id, at + ".flip_check.ambiguity.axis",
                                 core::ProblemKind::invalid_value);
  }
  for (const auto &name : classes)
    if (!claimed.contains(name))
      throw perception_invalid(component_id, "workpiece_model.class_names",
                               core::ProblemKind::missing);
  if (mock != nullptr) {
    const auto &bin = member(*mock, "bin_contents").as_array();
    for (std::size_t index = 0; index != bin.size(); ++index) {
      const std::string row = "mock.bin_contents[" + std::to_string(index) + "]";
      const auto &name = member(bin[index], "class_name").as_string();
      if (!classes.contains(name))
        throw perception_invalid(component_id, row + ".class_name",
                                 core::ProblemKind::unknown_reference);
      if (zero_quaternion(member(member(bin[index], "pose_in_cell"), "orientation_xyzw")))
        throw perception_invalid(component_id, row + ".pose_in_cell.orientation_xyzw",
                                 core::ProblemKind::invalid_value);
    }
  }
  if (const auto *posed = settings.find_object_member("max_posed_per_observation");
      posed != nullptr &&
      posed->as_number() > member(settings, "max_instances").as_number())
    throw perception_invalid(component_id, "max_posed_per_observation",
                             core::ProblemKind::out_of_range);
  // OD-472 X1, OD-477 (N1): the provider's warm start runs only on its
  // thresholds; a reuse policy other than none needs them.
  if (member(settings, "reuse_policy").as_string() != "none" &&
      settings.find_object_member("warm_start") == nullptr)
    throw perception_invalid(component_id, "warm_start",
                             core::ProblemKind::missing);
  if (const auto *warm = settings.find_object_member("warm_start"); warm != nullptr) {
    if (member(*warm, "unchanged_max_fraction").as_number() >
        member(*warm, "small_change_max_fraction").as_number())
      throw perception_invalid(component_id, "warm_start.unchanged_max_fraction",
                               core::ProblemKind::out_of_range);
    if (member(*warm, "colour_unchanged_max_fraction").as_number() >
        member(*warm, "colour_small_change_max_fraction").as_number())
      throw perception_invalid(component_id, "warm_start.colour_unchanged_max_fraction",
                               core::ProblemKind::out_of_range);
  }
  return settings;
}

/// OD-477 (N2): every workpiece mesh row gains the content digest of the
/// bytes the activation captured for its `mesh_resource_uri`; the provider
/// reads the mesh by that digest from the activation's store.
Value with_mesh_digests(const std::string &component_id, Value settings,
                        const SceneMeshDigests &digests) {
  const auto &workpiece = member(settings, "workpiece_model");
  Array meshes;
  for (const auto &mesh : member(workpiece, "meshes").as_array()) {
    const auto &uri = member(mesh, "mesh_resource_uri").as_string();
    const auto found = digests.find(uri);
    if (found == digests.end())
      throw perception_invalid(component_id,
          core::ProblemError("workpiece_model.meshes[" + std::to_string(meshes.size()) +
                                 "].mesh_resource_uri", core::ProblemKind::unknown_reference)
              .WithActual(uri));
    meshes.push_back(with(mesh, "content_digest", Value(found->second)));
  }
  auto model = with(workpiece, "meshes", Value(std::move(meshes)));
  return with(std::move(settings), "workpiece_model", std::move(model));
}

} // namespace

std::vector<ActivationPreparedIoType> prepare_activation_perception_types(
    const ActivationDeploymentIntent &intent,
    std::span<const ActivationComponentProfile> profiles,
    std::span<const QualifiedCapabilityDefinition> capabilities,
    const std::optional<SceneMeshDigests> &mesh_digests) {
  if (intent.components.size() != profiles.size())
    invariant();
  std::vector<ActivationPreparedIoType> result;
  for (std::size_t index = 0; index != profiles.size(); ++index) {
    const auto &profile = profiles[index];
    if (profile.runtime_kind != ActivationRuntimeKind::kPerception)
      continue;
    const auto &component = intent.components[index];
    if (!profile.lane || !profile.lane_row)
      invariant();
    auto settings = perception_settings(
        component.component_id, *profile.lane,
        member(component.configuration, "runtime_configuration"));
    if (mesh_digests)
      settings = with_mesh_digests(component.component_id, std::move(settings), *mesh_digests);
    // The camera it reads (OD-471 F5; required on every lane, OD-477 N3): a
    // camera component of this Deployment on the same lane; its topics and
    // optical frame are copied in (a relative topic is in the camera
    // component's namespace).
    {
      const auto &camera_id = member(member(settings, "camera"), "component_id").as_string();
      std::size_t camera = 0U;
      while (camera != profiles.size() && intent.components[camera].component_id != camera_id)
        ++camera;
      if (camera == profiles.size() || !profiles[camera].camera_lane)
        throw perception_invalid(component.component_id, "camera.component_id",
                                 core::ProblemKind::unknown_reference);
      const auto &lane = *profiles[camera].camera_lane;
      if (lane.lane != *profile.lane)
        throw perception_invalid(component.component_id, "camera.component_id",
                                 core::ProblemKind::mismatch);
      const auto &camera_component = intent.components[camera];
      const auto row = camera_sensor_row(
          camera_id, lane.lane, lane.lane_row, published_frame_prefix(intent, profiles, camera_id),
          member(member(profiles[camera].model_descriptor, "camera"), "optical_frame").as_string(),
          member(camera_component.configuration, "runtime_configuration")
              .find_object_member("camera"));
      const auto camera_settings =
          content_identity::parse_canonical_json(member(row, "settings").as_string());
      Object bound{{"component_id", Value(camera_id)},
                   {"optical_frame", member(camera_settings, "optical_frame")}};
      // The provider uses the same freshness bound as the camera. A missing
      // capture is an Observe outcome, not a lost provider (plan §4.5).
      if (lane.lane != "mock")
        bound.emplace_back("stream_budget_s", member(lane.lane_row, "stream_budget_s"));
      // The simulator's topics (isaac), else the driver's (real); none on Mock.
      if (const auto *topics = camera_settings.find_object_member("topics"))
        bound.emplace_back("topics", *topics);
      else if (const auto *topics = lane.lane_row.find_object_member("topics"))
        bound.emplace_back("topics", *topics);
      settings = with(std::move(settings), "camera", Value(std::move(bound)));
    }
    // Its adapter row is its model's lane row (the adapter family and the
    // provider process); its settings are its normalized configuration.
    Object row{{"adapter_row", Value(canonical_json(*profile.lane_row))},
               {"controllable_component_id", Value(component.component_id)},
               {"settings", Value(canonical_json(settings))}};
    // Its one command target, given by the kind, offers its part list: the
    // perception nodes require it, so the capability join refuses a node
    // whose target is not a perception component's.
    std::vector<QualifiedCapabilityDefinition> selected{
        capability(kPerceptionCapabilityId, capabilities)};
    const auto &definition = selected.front().value();
    Array targets{Value(Object{
        {"command_target_id", Value(std::string(kPerceptionCommandTargetId))},
        {"model_group_roles", Value(Array{})},
        {"frame_roles", Value(Array{})},
        {"collision_body_roles", Value(Array{})},
        {"resource_roles", Value(Array{})},
        {"capabilities",
         Value(Array{Value(Object{
             {"capability_id", Value(definition.capability_id.value())},
             {"capability_definition_revision",
              Value(definition.capability_definition_revision.value())}})})}})};
    result.push_back(derived_type(
        component.component_id, "perception", std::move(targets), selected,
        Value(Object{{"sensors", Value(Array{Value(std::move(row))})}})));
  }
  return result;
}

} // namespace manyforge::deployment::detail
