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
#include <initializer_list>
#include <map>
#include <optional>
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

/// The host's namespace of a component's processes (/manyforge/<component_id>).
std::string component_namespace(const std::string &component_id) {
  return "/manyforge/" + component_id;
}

/// The effective settings of one point-cloud source. When its topic is under
/// the driver node of a camera component in the Deployment whose lane row
/// names a `point_cloud_switch` (a driver that computes its cloud only when
/// told to), they also carry that node and parameter (`switch_node`,
/// `switch_parameter`): the bridge turns it on only while a viewer shows the
/// cloud. A foreign topic, or a camera lane without a switch, has none.
Value pointcloud_settings(const ActivationDeploymentIntent &intent,
                          std::span<const ActivationComponentProfile> profiles,
                          const std::string &component_id, const Value &authored) {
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
  Object settings{{"max_points", *points},
                  {"minimum_period_s", *period},
                  {"source_frame_id", *frame}};
  for (std::size_t camera = 0; camera != profiles.size(); ++camera) {
    const auto &lane = profiles[camera].camera_lane;
    const auto *driver_switch =
        lane ? lane->lane_row.find_object_member("point_cloud_switch") : nullptr;
    if (driver_switch == nullptr) continue;
    auto node = component_namespace(intent.components[camera].component_id) + "/" +
                member(*driver_switch, "node").as_string();
    if (!topic->as_string().starts_with(node + "/")) continue;
    settings.emplace_back("switch_node", Value(std::move(node)));
    settings.emplace_back("switch_parameter", member(*driver_switch, "parameter"));
    break;
  }
  settings.emplace_back("topic", *topic);
  return Value(std::move(settings));
}

/// A finite number in [minimum, maximum] at `path`; `fallback` when the
/// member is absent and a fallback is given.
Value bounded_number(const std::string &component_id, const Value &object,
                     const std::string_view name, const std::string &path,
                     const double minimum, const double maximum,
                     const std::optional<double> fallback = std::nullopt,
                     const bool integral = false) {
  const auto *value = object.find_object_member(name);
  if (value == nullptr) {
    if (!fallback) refuse_sensor(component_id, path, core::ProblemKind::missing);
    return Value(*fallback);
  }
  const auto *number = std::get_if<double>(&value->storage());
  if (number == nullptr)
    refuse_sensor(component_id, path, core::ProblemKind::wrong_type);
  if (!std::isfinite(*number) || *number < minimum || *number > maximum ||
      (integral && std::floor(*number) != *number))
    refuse_sensor(component_id, path, core::ProblemKind::out_of_range);
  return *value;
}

/// A boolean at `path`; `fallback` when absent.
Value optional_flag(const std::string &component_id, const Value &object,
                    const std::string_view name, const std::string &path,
                    const bool fallback) {
  const auto *value = object.find_object_member(name);
  if (value == nullptr) return Value(fallback);
  if (!value->is_bool())
    refuse_sensor(component_id, path, core::ProblemKind::wrong_type);
  return *value;
}

/// One of `choices` at `path`; `fallback` (the first choice) when absent.
std::string optional_choice(const std::string &component_id, const Value &object,
                            const std::string_view name, const std::string &path,
                            std::initializer_list<std::string_view> choices) {
  const auto *value = object.find_object_member(name);
  if (value == nullptr) return std::string(*choices.begin());
  if (!value->is_string() ||
      std::find(choices.begin(), choices.end(), value->as_string()) == choices.end())
    refuse_sensor(component_id, path, core::ProblemKind::invalid_value);
  return value->as_string();
}

/// The camera's hand-eye record (OD-471 F4): beside a fixed camera's
/// `root_pose_in_cell`, or on the attachment that mounts it; null when none.
const Value *camera_calibration(const ActivationDeploymentIntent &intent,
                                const ActivationDeploymentComponent &camera) {
  if (camera.calibration) return &*camera.calibration;
  if (!intent.attachments.is_array()) return nullptr;
  for (const auto &row : intent.attachments.as_array()) {
    const auto *child = row.find_object_member("child");
    const auto *id = child == nullptr ? nullptr : child->find_object_member("component_id");
    if (id != nullptr && id->is_string() && id->as_string() == camera.component_id)
      return row.find_object_member("calibration");
  }
  return nullptr;
}

/// Whether an attachment mounts the camera (it rides on the robot).
bool camera_attached(const ActivationDeploymentIntent &intent,
                     const ActivationDeploymentComponent &camera) {
  if (!intent.attachments.is_array()) return false;
  for (const auto &row : intent.attachments.as_array()) {
    const auto *child = row.find_object_member("child");
    const auto *id = child == nullptr ? nullptr : child->find_object_member("component_id");
    if (id != nullptr && id->is_string() && id->as_string() == camera.component_id) return true;
  }
  return false;
}

/// The effective settings of one occupancy map (OD-649): its authored map
/// settings with their defaults, and per camera the camera component's lane,
/// depth topics and their optical frame, and `pose_trusted`.
///
/// Depth: the raw (unaligned) depth stream when the camera model declares
/// it (lane row topics `raw_depth_image`/`raw_depth_camera_info`, model
/// `camera.depth_optical_frame`), else its depth stream in
/// `camera.optical_frame`; the simulator's topics on Isaac; none on Mock. A
/// relative topic is in the camera's namespace (the adapter resolves it).
///
/// `pose_trusted` is the one calibration check: false for a Real camera
/// without an accepted hand-eye record while its
/// `require_accepted_handeye` (default true) is on. One map's cameras share
/// a stamp domain: Real and Isaac cameras are not mixed.
Value occupancy_map_settings(const ActivationDeploymentIntent &intent,
                             std::span<const ActivationComponentProfile> profiles,
                             const ActivationDeploymentComponent &component) {
  const auto &id = component.component_id;
  const auto &authored = member(component.configuration, "runtime_configuration");
  if (!authored.is_object())
    refuse_sensor(id, "runtime_configuration", core::ProblemKind::wrong_type);
  static const std::set<std::string, std::less<>> kMapMembers{
      "at_capacity", "cameras",          "clamp_max",          "clamp_min",
      "clear_robot_volume", "mask_scene_objects", "max_m", "max_nodes",
      "min_m",       "occupancy_threshold", "prob_hit",         "prob_miss",
      "publish_period_s", "resolution_m", "retention",         "retention_s",
      "viewer_failure"};
  for (const auto &[name, unused] : authored.as_object()) {
    static_cast<void>(unused);
    if (!kMapMembers.contains(name))
      refuse_sensor(id, "runtime_configuration." + name, core::ProblemKind::unknown_member);
  }
  const std::string root = "runtime_configuration.";
  Object settings;
  settings.emplace_back("resolution_m", bounded_number(id, authored, "resolution_m",
                                                       root + "resolution_m", 0.005, 0.5,
                                                       0.02));
  for (const auto *name : {"min_m", "max_m"}) {
    const auto *point = authored.find_object_member(name);
    if (point == nullptr) refuse_sensor(id, root + name, core::ProblemKind::missing);
    if (!point->is_array() || point->as_array().size() != 3U)
      refuse_sensor(id, root + name, core::ProblemKind::cardinality);
    for (const auto &coordinate : point->as_array()) {
      const auto *number = std::get_if<double>(&coordinate.storage());
      if (number == nullptr || !std::isfinite(*number) || std::abs(*number) > 100.0)
        refuse_sensor(id, root + name, core::ProblemKind::out_of_range);
    }
    settings.emplace_back(name, *point);
  }
  const auto &min = member(authored, "min_m").as_array();
  const auto &max = member(authored, "max_m").as_array();
  for (std::size_t axis = 0; axis != 3U; ++axis)
    if (!(min[axis].as_number() < max[axis].as_number()))
      refuse_sensor(id, root + "max_m", core::ProblemKind::out_of_range);
  {
    // OctoMap's key range (resolution x 2^15 either side of the origin) and
    // its ray buffer (KeyRay, 100 000 keys) over the bounds' Manhattan
    // extent: what the map checks when it starts.
    const double resolution = settings.front().second.as_number();
    const double limit = resolution * 32'768.0;
    double steps = 0.0;
    for (std::size_t axis = 0; axis != 3U; ++axis) {
      const double low = min[axis].as_number();
      const double high = max[axis].as_number();
      if (!(low >= -limit && high < limit))
        refuse_sensor(id, root + "max_m", core::ProblemKind::out_of_range);
      steps += std::ceil((high - low) / resolution) + 1.0;
    }
    if (!(steps + 2.0 < 100'000.0))
      refuse_sensor(id, root + "max_m", core::ProblemKind::out_of_range);
  }
  settings.emplace_back("max_nodes", bounded_number(id, authored, "max_nodes",
                                                    root + "max_nodes", 1'000.0, 4'000'000.0,
                                                    std::nullopt, true));
  settings.emplace_back("publish_period_s",
                        bounded_number(id, authored, "publish_period_s",
                                       root + "publish_period_s", 0.05, 10.0, 0.1));
  // OctoMap's sensor model (its stock values by default).
  const auto prob_hit = bounded_number(id, authored, "prob_hit", root + "prob_hit", 0.51, 0.99, 0.7);
  const auto prob_miss =
      bounded_number(id, authored, "prob_miss", root + "prob_miss", 0.01, 0.49, 0.4);
  const auto clamp_min =
      bounded_number(id, authored, "clamp_min", root + "clamp_min", 0.001, 0.49, 0.1192);
  const auto clamp_max =
      bounded_number(id, authored, "clamp_max", root + "clamp_max", 0.51, 0.999, 0.971);
  const auto threshold = bounded_number(id, authored, "occupancy_threshold",
                                        root + "occupancy_threshold", 0.5, 0.99, 0.5);
  if (!(threshold.as_number() < clamp_max.as_number()))
    refuse_sensor(id, root + "occupancy_threshold", core::ProblemKind::out_of_range);
  settings.emplace_back("prob_hit", prob_hit);
  settings.emplace_back("prob_miss", prob_miss);
  settings.emplace_back("clamp_min", clamp_min);
  settings.emplace_back("clamp_max", clamp_max);
  settings.emplace_back("occupancy_threshold", threshold);
  settings.emplace_back("clear_robot_volume",
                        optional_flag(id, authored, "clear_robot_volume",
                                      root + "clear_robot_volume", true));
  const auto retention =
      optional_choice(id, authored, "retention", root + "retention", {"permanent", "expire"});
  settings.emplace_back("retention", Value(retention));
  if (retention == "expire")
    settings.emplace_back("retention_s", bounded_number(id, authored, "retention_s",
                                                        root + "retention_s", 0.1, 86'400.0));
  else if (authored.find_object_member("retention_s") != nullptr)
    refuse_sensor(id, root + "retention_s", core::ProblemKind::not_allowed);
  settings.emplace_back("at_capacity",
                        Value(optional_choice(id, authored, "at_capacity", root + "at_capacity",
                                              {"evict_oldest", "refuse"})));
  settings.emplace_back("mask_scene_objects",
                        optional_flag(id, authored, "mask_scene_objects",
                                      root + "mask_scene_objects", true));
  // OD-649 D6: what a failure of the viewer's bridge does.
  settings.emplace_back("viewer_failure",
                        Value(optional_choice(id, authored, "viewer_failure",
                                              root + "viewer_failure",
                                              {"report_only", "component_fault"})));
  const auto *cameras = authored.find_object_member("cameras");
  if (cameras == nullptr) refuse_sensor(id, root + "cameras", core::ProblemKind::missing);
  if (!cameras->is_array() || cameras->as_array().empty() || cameras->as_array().size() > 8U)
    refuse_sensor(id, root + "cameras", core::ProblemKind::cardinality);
  static const std::set<std::string, std::less<>> kCameraMembers{
      "component_id",  "decimation",    "edge_jump_ratio", "max_angular_speed_rad_s",
      "max_range_m",   "max_rate_hz",   "max_speed_m_s",   "min_range_m",
      "padding_m",     "require_accepted_handeye",         "scale"};
  Array bound;
  std::set<std::string, std::less<>> seen;
  std::set<std::string, std::less<>> lanes;
  for (std::size_t index = 0; index != cameras->as_array().size(); ++index) {
    const auto &entry = cameras->as_array()[index];
    const auto path = root + "cameras[" + std::to_string(index) + "]";
    if (!entry.is_object()) refuse_sensor(id, path, core::ProblemKind::wrong_type);
    for (const auto &[name, unused] : entry.as_object()) {
      static_cast<void>(unused);
      if (!kCameraMembers.contains(name))
        refuse_sensor(id, path + "." + name, core::ProblemKind::unknown_member);
    }
    const auto *camera_id = entry.find_object_member("component_id");
    if (camera_id == nullptr || !camera_id->is_string())
      refuse_sensor(id, path + ".component_id", core::ProblemKind::missing);
    if (!seen.insert(camera_id->as_string()).second)
      refuse_sensor(id, path + ".component_id", core::ProblemKind::duplicate);
    std::size_t camera = 0U;
    while (camera != profiles.size() &&
           intent.components[camera].component_id != camera_id->as_string())
      ++camera;
    if (camera == profiles.size() || !profiles[camera].camera_lane)
      refuse_sensor(id, path + ".component_id", core::ProblemKind::unknown_reference);
    const auto &lane = *profiles[camera].camera_lane;
    lanes.insert(lane.lane);
    const auto &camera_component = intent.components[camera];
    const auto &model_camera = member(profiles[camera].model_descriptor, "camera");
    const auto prefix = published_frame_prefix(intent, profiles, camera_id->as_string());
    const auto row = camera_sensor_row(
        camera_id->as_string(), lane.lane, lane.lane_row, prefix,
        member(model_camera, "optical_frame").as_string(),
        member(camera_component.configuration, "runtime_configuration")
            .find_object_member("camera"));
    const auto camera_settings =
        content_identity::parse_canonical_json(member(row, "settings").as_string());
    auto optical_frame = member(camera_settings, "optical_frame");
    std::string depth;
    std::string info;
    if (const auto *topics = camera_settings.find_object_member("topics")) {
      // Isaac: the simulator's depth, rendered from the colour camera.
      depth = member(*topics, "depth_image").as_string();
      info = member(*topics, "depth_camera_info").as_string();
    } else if (const auto *topics = lane.lane_row.find_object_member("topics")) {
      const auto *raw = topics->find_object_member("raw_depth_image");
      const auto *raw_info = topics->find_object_member("raw_depth_camera_info");
      const auto *raw_frame = model_camera.find_object_member("depth_optical_frame");
      if (raw != nullptr && raw_info != nullptr && raw_frame != nullptr) {
        depth = raw->as_string();
        info = raw_info->as_string();
        optical_frame = Value(prefix + raw_frame->as_string());
      } else {
        depth = member(*topics, "depth_image").as_string();
        info = member(*topics, "depth_camera_info").as_string();
      }
    }
    // Lanes with streams have both topics; Mock has none.
    if ((lane.lane == "mock") != (depth.empty() || info.empty()))
      refuse_sensor(id, path + ".component_id", core::ProblemKind::unsupported);
    const bool require_handeye =
        optional_flag(id, entry, "require_accepted_handeye",
                      path + ".require_accepted_handeye", true)
            .as_bool();
    bool trusted = lane.lane != "real" || !require_handeye;
    if (!trusted) {
      const auto *record = camera_calibration(intent, camera_component);
      const auto *accepted = record == nullptr ? nullptr : record->find_object_member("accepted");
      trusted = accepted != nullptr && accepted->is_bool() && accepted->as_bool();
    }
    const auto min_range = bounded_number(id, entry, "min_range_m", path + ".min_range_m", 0.0,
                                          5.0, 0.1);
    const auto max_range = bounded_number(id, entry, "max_range_m", path + ".max_range_m", 0.05,
                                          20.0, 1.5);
    if (!(min_range.as_number() < max_range.as_number()))
      refuse_sensor(id, path + ".min_range_m", core::ProblemKind::out_of_range);
    bound.emplace_back(Object{
        {"camera_info_topic", Value(info)},
        {"component_id", *camera_id},
        {"decimation", bounded_number(id, entry, "decimation", path + ".decimation", 1.0, 16.0,
                                      4.0, true)},
        {"depth_topic", Value(depth)},
        {"edge_jump_ratio", bounded_number(id, entry, "edge_jump_ratio",
                                           path + ".edge_jump_ratio", 0.0, 1.0, 0.05)},
        {"lane", Value(lane.lane)},
        {"max_angular_speed_rad_s",
         bounded_number(id, entry, "max_angular_speed_rad_s", path + ".max_angular_speed_rad_s",
                        0.0, 20.0, 0.5)},
        {"max_range_m", max_range},
        {"max_rate_hz", bounded_number(id, entry, "max_rate_hz", path + ".max_rate_hz", 0.1,
                                       60.0, 10.0)},
        {"max_speed_m_s", bounded_number(id, entry, "max_speed_m_s", path + ".max_speed_m_s",
                                         0.0, 10.0, 0.25)},
        {"min_range_m", min_range},
        {"moving_mount", Value(camera_attached(intent, camera_component))},
        {"optical_frame", optical_frame},
        {"padding_m", bounded_number(id, entry, "padding_m", path + ".padding_m", 0.0, 0.5,
                                     0.02)},
        {"pose_trusted", Value(trusted)},
        {"scale", bounded_number(id, entry, "scale", path + ".scale", 1.0, 2.0, 1.0)},
    });
  }
  if (lanes.contains("real") && lanes.contains("isaac"))
    refuse_sensor(id, root + "cameras", core::ProblemKind::mismatch);
  settings.emplace_back("cameras", Value(std::move(bound)));
  std::sort(settings.begin(), settings.end(),
            [](const auto &left, const auto &right) { return left.first < right.first; });
  return Value(std::move(settings));
}

} // namespace

std::vector<ActivationPreparedIoType> prepare_activation_sensor_types(
    const ActivationDeploymentIntent &intent,
    std::span<const ActivationComponentProfile> profiles) {
  if (intent.components.size() != profiles.size()) invariant();
  std::vector<ActivationPreparedIoType> result;
  // One occupancy map per cell: every consumer reads the one map.
  bool occupancy_map = false;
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
        (sensor->as_string() != "pointcloud" && sensor->as_string() != "occupancy_map"))
      refuse_sensor(component.component_id, "model.sensor",
                    core::ProblemKind::unsupported);
    if (sensor->as_string() == "occupancy_map") {
      if (occupancy_map)
        refuse_sensor(component.component_id, "model.sensor", core::ProblemKind::duplicate);
      occupancy_map = true;
    }
    const auto settings =
        sensor->as_string() == "occupancy_map"
            ? occupancy_map_settings(intent, profiles, component)
            : pointcloud_settings(intent, profiles, component.component_id,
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
