#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <manyforge_core/types/capability_definition.hpp>
#include <manyforge_core/types/deployment_applicability.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/artifact_codec.hpp>
#include <manyforge_deployment/apply_component_delta.hpp>
#include <manyforge_deployment/perception_component.hpp>
#include <manyforge_deployment/prepared_activation_input.hpp>
#include <manyforge_deployment/ros2_control_execution_runtime_contract.hpp>
#include <manyforge_deployment/verified_retained_bundle.hpp>

#include "activation_component_profile_internal.hpp"
#include "activation_deployment_intent_internal.hpp"
#include "maintained_activation_fixture.hpp"
#include "prepared_activation_materialization_internal.hpp"
#include "verified_retained_bundle_internal.hpp"

// OD-460, OD-465 (1): a perception component (the model
// `manyforge.perception`, registered in the maintained sources'
// `component_models`) is an owner-less component with lanes like a
// simulator: the intent parse keeps its lane, its profile carries its model's
// lane row, and it compiles to a derived `perception` type whose one command
// target `perception` offers `perception.part_list` (one target provider
// binding, manifest `manyforge.provider.perception`, no endpoint) and one
// `sensors` row whose adapter row is that lane row and whose settings are its
// configuration, normalized by `manyforge.value_schema.runtime.perception.v1`
// and checked for the cross-field rules (spec 430 §3.2).
namespace {
namespace d = manyforge::deployment;
namespace c = manyforge::core;
namespace detail = manyforge::deployment::detail;
using Value = d::CanonicalValue;
using Object = Value::Object;
using Array = Value::Array;

Value Quaternion(double x, double y, double z, double w) {
  return Value(Array{Value(x), Value(y), Value(z), Value(w)});
}

Value BinRow(const char *class_name, Value orientation = Quaternion(0, 0, 0, 1)) {
  return Value(Object{
      {"class_name", Value(class_name)},
      {"pose_in_cell",
       Value(Object{{"orientation_xyzw", std::move(orientation)},
                    {"position_m", Value(Array{Value(0.4), Value(0.0), Value(0.05)})}})}});
}

// One row of `workpiece_model.meshes` (OD-469 P2-5).
Object Mesh(const char *mesh_id = "bracket", const char *uri = "meshes/bracket.stl",
            Array class_names = {Value("bracket")}, Array rotations = {Quaternion(0, 0, 0, 1)},
            Array axes = {}) {
  return Object{{"class_names", Value(std::move(class_names))},
                {"mesh_id", Value(mesh_id)},
                {"mesh_resource_uri", Value(uri)},
                {"symmetry", Value(Object{{"continuous_axes", Value(std::move(axes))},
                                          {"discrete_rotations_xyzw", Value(std::move(rotations))}})}};
}

Value WorkpieceModel(Array class_names = {Value("bracket")}, Array meshes = {Value(Mesh())}) {
  return Value(Object{{"class_names", Value(std::move(class_names))},
                      {"meshes", Value(std::move(meshes))},
                      {"model_id", Value("bracket")},
                      {"model_revision", Value("1")}});
}

// OD-477 (N3): every perception component references a camera, on every
// lane; the fixtures' camera is `bin_rs`, a RealSense D405 of the same lane.
constexpr const char *kCamera = "bin_rs";

Object Settings() {
  return Object{
      {"camera", Value(Object{{"component_id", Value(kCamera)}})},
      {"failed_mark_match_tolerance_m", Value(0.01)},
      {"max_instances", Value(16.0)},
      {"mock", Value(Object{{"bin_contents", Value(Array{BinRow("bracket")})}})},
      {"order_policy", Value("highest_first")},
      {"workpiece_model", WorkpieceModel()}};
}

Object With(Object settings, const std::string &name, std::optional<Value> value) {
  std::erase_if(settings, [&](const auto &field) { return field.first == name; });
  if (value) settings.emplace_back(name, std::move(*value));
  return settings;
}

Value Perception(const std::string &id = "bin_camera", const char *lane = "mock",
                 Object settings = Settings()) {
  return Value(Object{
      {"component_id", Value(id)},
      {"component_profile_id", Value("manyforge.perception")},
      {"lane", Value(lane)},
      {"target_settings", Value(Object{})},
      {"configuration",
       Value(Object{{"runtime_kind", Value("perception")},
                    {"runtime_configuration", Value(std::move(settings))}})}});
}

Value RobotScenarioMember(const char *name);

Value Intent(Array components) {
  // With the robot (a camera's cell): its Scenario's tool mount.
  const bool robot = std::any_of(components.begin(), components.end(), [](const Value &row) {
    return row.find_object_member("component_id")->as_string() == "lite6_robot";
  });
  Object intent{{"api_version", Value("manyforge.deployment_intent.v4")},
                {"collision_rules",
                 Value(Array{Value(Object{{"clearance_m", Value(0.001)},
                                          {"rule_id", Value("everything")}})})},
                {"attachments", robot ? RobotScenarioMember("attachments") : Value(Array{})},
                {"components", Value(std::move(components))},
                {"policies", Value(Object{})}};
  return Value(std::move(intent));
}

constexpr const char *kCameraProfile = "intel.realsense_d405";
const std::filesystem::path kWorkspace(MANYFORGE_WORKSPACE_ROOT);
const std::filesystem::path kCameraModel =
    kWorkspace / "manyforge_example_models/models/realsense_d405";

// A RealSense D405 camera component standing in the cell (spec 100 §6.9): no
// settings on Mock, the simulator's topics on Isaac, a serial on Real.
Value Camera(const std::string &id = kCamera, const std::string &lane = "mock") {
  Object camera;
  if (lane == "isaac")
    camera.emplace_back("topics", Value(Object{{"color_camera_info", Value("/rgb/camera_info")},
                                               {"color_image", Value("/rgb/image")},
                                               {"depth_camera_info", Value("/rgb/camera_info")},
                                               {"depth_image", Value("/depth")}}));
  if (lane == "real") camera.emplace_back("serial", Value("230322270012"));
  Object runtime;
  if (!camera.empty()) runtime.emplace_back("camera", Value(std::move(camera)));
  const auto file = [](const char *name) {
    return Value(Object{{"project_path",
                         Value("../manyforge_example_models/models/realsense_d405/" +
                               std::string(name))}});
  };
  return Value(Object{
      {"component_id", Value(id)},
      {"component_profile_id", Value(kCameraProfile)},
      {"configuration", Value(Object{{"runtime_configuration", Value(std::move(runtime))},
                                     {"runtime_kind", Value("ros2_control")}})},
      {"frame_prefix", Value("")},
      {"lane", Value(lane)},
      {"model_source",
       Value(Object{{"package_roots",
                     Value(Object{{"realsense_d405",
                                   Value(Object{{"project_path",
                                                 Value("../manyforge_example_models/models/"
                                                       "realsense_d405")}})}})},
                    {"srdf", file("realsense_d405.srdf")},
                    {"urdf", file("realsense_d405.urdf")}})},
      {"root_pose_in_cell",
       Value(Object{{"orientation_xyzw", Quaternion(0, 0, 0, 1)},
                    {"position_m", Value(Array{Value(0.4), Value(0.0), Value(0.6)})}})},
      {"target_settings", Value(Object{})}});
}

// The cell's robot: the maintained Mock Lite 6 (its controller, arm, I/O
// members and gripper), so the fixture cell is a controllable cell like every
// real one; the perception component and its camera are added to it.
const std::filesystem::path kRobotScenario = kWorkspace / "examples/mock_lite6_pick_and_place.scenario";

Value RobotScenarioMember(const char *name) {
  namespace fixture = d::test::maintained_activation_fixture_detail;
  const auto authored =
      d::parse_strict_json_model_yaml(fixture::Read(kRobotScenario / "deployment.yaml")).root();
  return fixture::Member(authored, name);
}

Array RobotRows() { return RobotScenarioMember("components").as_array(); }

// The captured model sources of the model components among `components`
// (the cameras' from their model folder, the robot's from its Scenario).
std::vector<detail::CapturedComponentModelSource> CapturedModels(const Array &components) {
  namespace fixture = d::test::maintained_activation_fixture_detail;
  std::vector<detail::CapturedComponentModelSource> captured;
  for (const auto &component : components) {
    const auto id = component.find_object_member("component_id")->as_string();
    if (component.find_object_member("component_profile_id")->as_string() == kCameraProfile) {
      captured.push_back(
          {id, fixture::Capture("urdf", "application/xml", kCameraModel / "realsense_d405.urdf"),
           fixture::Capture("srdf", "application/xml", kCameraModel / "realsense_d405.srdf"),
           {}});
      continue;
    }
    const auto *source = component.find_object_member("model_source");
    if (source == nullptr) continue;
    const auto path = [&](const char *kind) {
      return kRobotScenario / fixture::Member(fixture::Member(*source, kind), "project_path").as_string();
    };
    captured.push_back({id, fixture::Capture("urdf", "application/xml", path("urdf")),
                        fixture::Capture("srdf", "application/xml", path("srdf")), {}});
  }
  return captured;
}

// The prepared model of every model component: its maintained family's
// structural receipt (generated at configure time), as the preparer produces
// it; `captured` gets the receipt's resources.
std::vector<detail::PreparedComponentModelSource>
PreparedModels(const std::vector<detail::ActivationComponentProfile> &profiles,
               std::vector<detail::CapturedComponentModelSource> *captured = nullptr) {
  namespace fixture = d::test::maintained_activation_fixture_detail;
  const auto description = d::parse_strict_json_model_yaml(
                               fixture::Read(kWorkspace / "manyforge_deployment/resources/maintained/"
                                                          "maintained_deployment_sources.v1.json"))
                               .root();
  const auto &families = fixture::Member(description, "model_families").as_array();
  std::vector<detail::PreparedComponentModelSource> prepared;
  for (const auto &profile : profiles) {
    if (profile.model_asset_id.empty()) continue;
    const auto root = fixture::PreparedRoot(profile.model_asset_id);
    const auto receipt =
        d::parse_strict_json_model_yaml(fixture::Read(root / "preparation-manifest.json")).root();
    const auto &source = fixture::Member(receipt, "prepared_source");
    if (captured != nullptr) {
      const auto family = std::find_if(families.begin(), families.end(), [&](const auto &row) {
        return fixture::Member(row, "model_asset_id").as_string() == profile.model_asset_id;
      });
      const auto resources =
          kWorkspace / fixture::Member(fixture::Member(*family, "source"), "resource_root").as_string();
      for (auto &row : *captured) {
        if (row.component_id != profile.component_id) continue;
        for (const auto &rewrite : fixture::Member(receipt, "resource_rewrites").as_array())
          row.resources.push_back(
              fixture::Capture(fixture::Member(rewrite, "original_package_uri").as_string(),
                               fixture::Member(rewrite, "media_type").as_string(),
                               resources / fixture::Member(rewrite, "relative_path").as_string()));
      }
    }
    prepared.push_back(
        {profile.component_id, fixture::Member(receipt, "model_asset_id").as_string(),
         fixture::Member(receipt, "accepted_package_uri_prefix").as_string(), receipt,
         fixture::Capture(fixture::Member(source, "urdf_logical_uri").as_string(),
                          "application/xml", root / "model.urdf"),
         fixture::Capture(fixture::Member(source, "srdf_logical_uri").as_string(),
                          "application/xml", root / "model.srdf")});
  }
  return prepared;
}

// The intent with its model sources and their resources, as the Apply
// captures them.
detail::ActivationDeploymentIntent ParseIntent(const Value &intent) {
  auto captured = CapturedModels(intent.find_object_member("components")->as_array());
  const auto profiles = detail::resolve_activation_component_profiles(
      kWorkspace, detail::parse_activation_deployment_intent(intent, captured));
  static_cast<void>(PreparedModels(profiles, &captured));
  return detail::parse_activation_deployment_intent(intent, std::move(captured));
}

detail::ActivationDeploymentIntent Parse(Array components,
                                         std::optional<Value> attachments = std::nullopt) {
  // A cell with a camera also has the robot (a controllable cell).
  if (std::any_of(components.begin(), components.end(), [](const Value &row) {
        return row.find_object_member("component_profile_id")->as_string() == kCameraProfile;
      }))
    for (auto &row : RobotRows()) components.push_back(std::move(row));
  // A Deployment lists its components sorted by id.
  std::sort(components.begin(), components.end(), [](const Value &left, const Value &right) {
    return left.find_object_member("component_id")->as_string() <
           right.find_object_member("component_id")->as_string();
  });
  auto intent = Intent(std::move(components));
  if (attachments) intent = Value(With(intent.as_object(), "attachments", std::move(attachments)));
  return ParseIntent(intent);
}

// OD-625: a cell without a robot (`components` sorted by id, no robot rows
// added), as Composer saves it.
detail::ActivationDeploymentIntent ParseRobotLess(Array components) {
  return ParseIntent(Intent(std::move(components)));
}

// The fixture camera standing alone, with the robot runtime defaults Composer
// fills into every unmounted ros2_control row before compile
// (deployment_defaults.py, ROBOT_RUNTIME_DEFAULTS): without a robot they are
// the execution unit's own.
Value RobotLessCamera() {
  auto row = Camera().as_object();
  for (auto &[key, value] : row) {
    if (key != "configuration") continue;
    auto configuration = value.as_object();
    for (auto &[name, runtime] : configuration)
      if (name == "runtime_configuration")
        runtime = Value(Object{{"collision_monitor_period_ms", Value(50.0)},
                               {"execution_tick_hz", Value(100.0)},
                               {"planner_rng_seed", Value(12345.0)}});
    value = Value(std::move(configuration));
  }
  return Value(std::move(row));
}

std::vector<detail::ActivationComponentProfile>
Resolve(const detail::ActivationDeploymentIntent &intent) {
  return detail::resolve_activation_component_profiles(kWorkspace, intent);
}

detail::PreparedActivationMaterialization
Materialize(const detail::ActivationDeploymentIntent &intent,
            const std::vector<detail::ActivationComponentProfile> &profiles,
            const std::optional<detail::SceneMeshDigests> &mesh_digests = std::nullopt) {
  return detail::materialize_prepared_activation(
      kWorkspace, detail::qualify_activation_prepared_models(intent, profiles,
                                                             PreparedModels(profiles)),
      intent, c::CellId("perception_cell"), profiles, false, mesh_digests);
}

// `components` plus the camera `bin_rs` on the lane of the first perception
// component (every fixture Deployment has one lane).
detail::PreparedActivationMaterialization
Materialize(Array components,
            const std::optional<detail::SceneMeshDigests> &mesh_digests = std::nullopt) {
  std::string lane = "mock";
  for (const auto &component : components)
    if (component.find_object_member("component_profile_id")->as_string() ==
        "manyforge.perception") {
      lane = component.find_object_member("lane")->as_string();
      break;
    }
  components.push_back(Camera(kCamera, lane));
  const auto intent = Parse(std::move(components));
  return Materialize(intent, Resolve(intent), mesh_digests);
}

detail::PreparedActivationMaterialization Prepare(Object settings) {
  return Materialize(Array{Perception("bin_camera", "mock", std::move(settings))});
}

// The one compiled `sensors` row of `component`.
d::ros2_control_execution_runtime_contract::Configuration::Sensor
SensorRow(const d::RetainedBundle &bundle, const std::string &component) {
  namespace contract = d::ros2_control_execution_runtime_contract;
  for (const auto &unit : bundle.value().cell_graph.runtime_units) {
    if (unit.runtime_profile_id.value() != contract::kRuntimeProfileId) continue;
    for (const auto &row : contract::require_configuration(bundle, unit.runtime_unit_id).sensors)
      if (row.controllable_component_id.value() == component) return row;
  }
  throw std::logic_error("no sensors row for " + component);
}

template <class Call> std::string Code(Call call) {
  try {
    call();
  } catch (const c::TypedError &error) {
    return error.code();
  }
  return {};
}

// The refused field of a perception_configuration_invalid, or "" otherwise.
std::string RefusedField(Object settings) {
  try {
    (void)Prepare(std::move(settings));
  } catch (const c::TypedError &error) {
    if (error.code() != "perception_configuration_invalid") return {};
    const auto *details = error.error().details.Ascomponent_reference();
    if (details != nullptr && details->problem)
      return details->problem->path;
  }
  return {};
}

TEST(ActivationPerception, ParseKeepsItsLaneWithoutModelSource) {
  const auto intent = Parse(Array{Perception()});
  ASSERT_EQ(intent.components.size(), 1U);
  const auto &row = intent.components.front();
  EXPECT_EQ(row.lane, std::optional<std::string>("mock"));
  EXPECT_FALSE(row.model_source.has_value());
  EXPECT_FALSE(row.root_pose_in_cell.has_value());
  EXPECT_FALSE(row.owner.has_value());
  EXPECT_EQ(row.configuration.find_object_member("runtime_kind")->as_string(), "perception");
}

TEST(ActivationPerception, ParseRefusesTargetSettingsAndAMissingLane) {
  auto targets = Perception().as_object();
  for (auto &[name, value] : targets)
    if (name == "target_settings") value = Value(Object{{"perception", Value(Object{})}});
  EXPECT_THROW((void)Parse(Array{Value(std::move(targets))}), std::exception);
  auto laneless = Perception().as_object();
  std::erase_if(laneless, [](const auto &field) { return field.first == "lane"; });
  EXPECT_THROW((void)Parse(Array{Value(std::move(laneless))}), std::exception);
}

TEST(ActivationPerception, ProfileIsAPerceptionComponentWithItsModelsLaneRow) {
  const auto profiles = Resolve(Parse(Array{Perception()}));
  ASSERT_EQ(profiles.size(), 1U);
  const auto &profile = profiles.front();
  EXPECT_EQ(profile.runtime_kind, detail::ActivationRuntimeKind::kPerception);
  EXPECT_TRUE(detail::is_model_free_runtime_kind(profile.runtime_kind));
  EXPECT_EQ(profile.lane, std::optional<std::string>("mock"));
  ASSERT_TRUE(profile.lane_row.has_value());
  EXPECT_EQ(profile.lane_row->find_object_member("adapter")->as_string(), "perception");
}

TEST(ActivationPerception, RefusesAnUnknownLaneAndAWrongKind) {
  // Mock, Isaac and Real are its lanes (OD-469); any other is unknown.
  EXPECT_EQ(Code([] { (void)Resolve(Parse(Array{Perception("bin_camera", "sim")})); }),
            "component_lane_unknown");
  auto wrong_kind = Parse(Array{Perception()});
  wrong_kind.components.front().configuration =
      Value(Object{{"runtime_kind", Value("simulator")}, {"runtime_configuration", Value(Object{})}});
  EXPECT_THROW((void)Resolve(wrong_kind), std::exception);
}

// The perception components among the cell graph's controllable components
// (the fixtures' camera is one too).
long PerceptionComponents(const d::RetainedBundle &bundle) {
  const auto &components = bundle.value().cell_graph.controllable_components;
  return std::count_if(components.begin(), components.end(), [](const auto &component) {
    return component.component_type_id.value().starts_with(d::kPerceptionComponentTypePrefix);
  });
}

TEST(ActivationPerception, ADeploymentMayHaveSeveral) {
  const auto intent = Parse(Array{Perception("bin_a"), Perception("bin_b"), Camera()});
  const auto profiles = Resolve(intent);
  ASSERT_EQ(profiles.size(), 6U);  // with the camera and the robot's three
  const auto materialized = Materialize(intent, profiles);
  ASSERT_NE(materialized.bundle, nullptr);
  EXPECT_EQ(PerceptionComponents(*materialized.bundle), 2);
}

TEST(ActivationPerception, CompilesItsPartListTargetAndItsSensorsRow) {
  const auto materialized = Materialize(Array{Perception()});
  ASSERT_NE(materialized.bundle, nullptr);
  const auto &bundle = *materialized.bundle;
  EXPECT_TRUE(d::verify_retained_bundle_identity(bundle));
  const auto &graph = bundle.value().cell_graph;
  // The perception component selects no model and binds no control (the
  // camera it reads is a model component of its own).
  ASSERT_EQ(PerceptionComponents(bundle), 1);
  const auto component = std::find_if(
      graph.controllable_components.begin(), graph.controllable_components.end(),
      [](const auto &row) { return row.controllable_component_id.value() == "bin_camera"; });
  ASSERT_NE(component, graph.controllable_components.end());
  EXPECT_TRUE(component->component_type_id.value().starts_with(d::kPerceptionComponentTypePrefix));
  // Its one target offers the part list: one target provider binding, no
  // endpoint, from the perception provider (no provider domain: its
  // lifecycle is its adapter's, as a simulator's).
  const auto &providers = bundle.value().capability_provider_bindings;
  const auto part_list = std::find_if(providers.begin(), providers.end(), [](const auto &row) {
    return row.capability_id.value() == d::kPerceptionCapabilityId;
  });
  ASSERT_NE(part_list, providers.end());
  EXPECT_EQ(std::count_if(providers.begin(), providers.end(),
                          [](const auto &row) {
                            return row.capability_id.value() == d::kPerceptionCapabilityId;
                          }),
            1);
  EXPECT_EQ(part_list->scope, c::CapabilityScope::kTargetBinding);
  EXPECT_EQ(part_list->provider_manifest_id.value(), d::kPerceptionProviderManifestId);
  EXPECT_TRUE(part_list->endpoint_bindings.empty());
  const auto *target =
      std::get_if<c::ComponentTargetCapabilityProviderTargetDTO>(&part_list->target);
  ASSERT_NE(target, nullptr);
  EXPECT_EQ(target->controllable_component_id.value(), "bin_camera");
  EXPECT_EQ(target->command_target_id.value(), d::kPerceptionCommandTargetId);
  // Its sensors row: the lane row and the normalized configuration.
  const auto row = SensorRow(bundle, "bin_camera");
  const auto adapter = d::parse_strict_json_model_yaml(row.adapter_row).root();
  EXPECT_EQ(adapter.find_object_member("adapter")->as_string(), "perception");
  const auto *launch = adapter.find_object_member("provider_launch");
  ASSERT_NE(launch, nullptr);
  EXPECT_EQ(launch->find_object_member("package")->as_string(), "manyforge_perception_provider");
  EXPECT_EQ(launch->find_object_member("launch_file")->as_string(), "mock_provider.launch.py");
  // The settings are the normalized configuration: the schema materializes
  // the observe time limit's default.
  const auto settings = d::parse_strict_json_model_yaml(row.settings).root();
  EXPECT_EQ(settings.find_object_member("observe_time_limit_s")->as_number(), 120.0);
  EXPECT_EQ(settings.find_object_member("max_instances")->as_number(), 16.0);
  EXPECT_EQ(settings.find_object_member("workpiece_model")
                ->find_object_member("meshes")
                ->as_array()
                .front()
                .find_object_member("mesh_resource_uri")
                ->as_string(),
            "meshes/bracket.stl");
}

// OD-625 (option A): a perception component and its camera need no robot.
// The cell of the two compiles without the ros2_control provider manifest (no
// component creates a control domain), retention stores it with the camera's
// model, and the retained bundle loads again. Both are lane-free: their
// execution unit lists them under `sensors`; no controller profile exists.
TEST(ActivationPerception, ACameraOnlyPerceptionCellCompilesStoresAndLoads) {
  const auto intent = ParseRobotLess(Array{Perception(), RobotLessCamera()});
  const auto materialized = Materialize(intent, Resolve(intent));
  ASSERT_NE(materialized.bundle, nullptr);
  ASSERT_TRUE(materialized.model_map.has_value());
  const auto &bundle = *materialized.bundle;
  EXPECT_TRUE(d::verify_retained_bundle_identity(bundle));
  const auto &graph = bundle.value().cell_graph;
  EXPECT_TRUE(graph.control_domains.empty());
  EXPECT_TRUE(graph.control_bindings.empty());
  EXPECT_TRUE(bundle.value().desired_control_configurations.empty());
  ASSERT_EQ(graph.model_instances.size(), 1U);
  EXPECT_EQ(graph.model_instances.front().model_instance_id.value(), std::string(kCamera) + ".model");
  for (const auto &provider : bundle.value().capability_provider_bindings)
    EXPECT_NE(provider.provider_manifest_id.value(), "manyforge.provider.ros2_control");
  EXPECT_EQ(SensorRow(bundle, "bin_camera").controllable_component_id.value(), "bin_camera");
  EXPECT_EQ(SensorRow(bundle, kCamera).controllable_component_id.value(), kCamera);
  namespace contract = d::ros2_control_execution_runtime_contract;
  const auto configuration =
      contract::require_configuration(bundle, graph.runtime_units.front().runtime_unit_id);
  EXPECT_TRUE(configuration.controller_profiles.empty());
  EXPECT_TRUE(detail::lane_free_cell_shape(graph));
  const auto reloaded =
      detail::RetainedBundleReloadAuthority::reload(d::canonical_json(bundle.normalized_root()));
  ASSERT_NE(reloaded, nullptr);
  EXPECT_EQ(reloaded->retained_bundle_id(), bundle.retained_bundle_id());
}

// A cell whose selected command targets name no planning group (no robot; the
// camera and the perception component are body-only) cannot prepare the two
// cell-global native projections, so it offers neither collision.query.detailed
// nor collision.query.pre_execution. The other cell capabilities of the
// logical scene stay (their manifest's whole offer closure is retained).
TEST(ActivationPerception, ACellWithoutAPlanningGroupOffersNoNativeProjectionBindings) {
  const auto intent = ParseRobotLess(Array{Perception(), RobotLessCamera()});
  const auto materialized = Materialize(intent, Resolve(intent));
  ASSERT_NE(materialized.bundle, nullptr);
  const auto &bundle = *materialized.bundle;
  EXPECT_TRUE(d::verify_retained_bundle_identity(bundle));
  const auto count = [&](std::string_view id) {
    const auto &rows = bundle.value().capability_provider_bindings;
    return std::count_if(rows.begin(), rows.end(), [&](const auto &row) {
      return row.capability_id.value() == id &&
             row.scope == c::CapabilityScope::kCellGlobal;
    });
  };
  EXPECT_EQ(count("collision.query.detailed"), 0);
  EXPECT_EQ(count("collision.query.pre_execution"), 0);
  for (const std::string_view id :
       {"scene.object.query", "scene.edit.add", "scene.edit.remove",
        "scene.edit.upsert", "scene.reference.resolve", "scene.shape.mesh"})
    EXPECT_EQ(count(id), 1) << id;
}

// OD-625: store and load admit a cell without a control domain only in the
// lane-free shape (detail::lane_free_cell_shape, the one rule both check). A
// model component that is not lane-free (a robot) is never admitted without
// its domain, nor is a model no lane-free component binds.
TEST(ActivationPerception, ARobotWithoutAControlDomainIsNeverALaneFreeCell) {
  const auto robot_less = ParseRobotLess(Array{Perception(), RobotLessCamera()});
  const auto camera_cell = Materialize(robot_less, Resolve(robot_less));
  ASSERT_NE(camera_cell.bundle, nullptr);
  const auto &camera_graph = camera_cell.bundle->value().cell_graph;
  ASSERT_TRUE(detail::lane_free_cell_shape(camera_graph));

  // The camera no longer listed under `sensors`: a model component outside
  // the lane-free set, as a robot is.
  auto unlisted = camera_graph;
  for (auto &unit : unlisted.runtime_units) {
    const auto sensors = unit.configuration.find("sensors");
    if (sensors == unit.configuration.end()) continue;
    std::erase_if(std::get<c::JsonValueDTO::Array>(sensors->second.value), [](const auto &row) {
      return std::get<c::JsonObjectDTO>(row.value).at("controllable_component_id") ==
             c::JsonValueDTO{std::string(kCamera)};
    });
  }
  EXPECT_FALSE(detail::lane_free_cell_shape(unlisted));

  // A model instance no lane-free component binds.
  auto unbound = camera_graph;
  auto extra = unbound.model_instances.front();
  extra.model_instance_id = c::ModelInstanceId("unbound.model");
  unbound.model_instances.push_back(std::move(extra));
  EXPECT_FALSE(detail::lane_free_cell_shape(unbound));

  // The robot cell with its domains and bindings removed.
  const auto robot_cell = Materialize(Array{Perception()});
  ASSERT_NE(robot_cell.bundle, nullptr);
  auto stripped = robot_cell.bundle->value().cell_graph;
  ASSERT_FALSE(stripped.control_domains.empty());
  std::erase_if(stripped.control_domains,
                [](const auto &domain) { return domain.provider() == nullptr; });
  stripped.control_bindings.clear();
  EXPECT_FALSE(detail::lane_free_cell_shape(stripped));
}

TEST(ActivationPerception, RefusesEveryCrossFieldViolation) {
  EXPECT_EQ(RefusedField(With(Settings(), "mock", std::nullopt)), "runtime_configuration.mock");
  EXPECT_EQ(RefusedField(With(Settings(), "workpiece_model",
                              WorkpieceModel({Value("bracket"), Value("bracket")}))),
            "runtime_configuration.workpiece_model.class_names");
  EXPECT_EQ(RefusedField(With(Settings(), "mock",
                              Value(Object{{"bin_contents", Value(Array{BinRow("gear")})}}))),
            "runtime_configuration.mock.bin_contents[0].class_name");
  EXPECT_EQ(RefusedField(With(Settings(), "mock",
                              Value(Object{{"bin_contents",
                                            Value(Array{BinRow("bracket", Quaternion(0, 0, 0, 0))})}}))),
            "runtime_configuration.mock.bin_contents[0].pose_in_cell.orientation_xyzw");
  EXPECT_EQ(RefusedField(With(Settings(), "workpiece_model",
                              WorkpieceModel({Value("bracket")},
                                             {Value(Mesh("bracket", "meshes/bracket.stl",
                                                         {Value("bracket")},
                                                         {Quaternion(0, 0, 0, 1),
                                                          Quaternion(0, 0, 0, 0)}))}))),
            "runtime_configuration.workpiece_model.meshes[0].symmetry.discrete_rotations_xyzw[1]");
  // OD-469 P2-5: every class maps to exactly one mesh, meshes are distinct
  // and claim only listed classes.
  const Array two_classes{Value("bracket"), Value("gear")};
  EXPECT_EQ(RefusedField(With(Settings(), "workpiece_model", WorkpieceModel(two_classes))),
            "runtime_configuration.workpiece_model.class_names");
  EXPECT_EQ(RefusedField(With(Settings(), "workpiece_model",
                              WorkpieceModel(two_classes,
                                             {Value(Mesh("a", "meshes/a.stl", two_classes)),
                                              Value(Mesh("b", "meshes/b.stl", {Value("gear")}))}))),
            "runtime_configuration.workpiece_model.meshes[1].class_names");
  EXPECT_EQ(RefusedField(With(Settings(), "workpiece_model",
                              WorkpieceModel({Value("bracket")},
                                             {Value(Mesh("a", "meshes/a.stl",
                                                         {Value("bracket"), Value("gear")}))}))),
            "runtime_configuration.workpiece_model.meshes[0].class_names");
  EXPECT_EQ(RefusedField(With(Settings(), "workpiece_model",
                              WorkpieceModel(two_classes,
                                             {Value(Mesh("a", "meshes/a.stl", {Value("bracket")})),
                                              Value(Mesh("a", "meshes/b.stl", {Value("gear")}))}))),
            "runtime_configuration.workpiece_model.meshes[1].mesh_id");
  // A mesh without a class is refused by the closed schema.
  EXPECT_EQ(RefusedField(With(Settings(), "workpiece_model",
                              WorkpieceModel({Value("bracket")},
                                             {Value(Mesh("bracket", "meshes/bracket.stl",
                                                         {Value("bracket")})),
                                              Value(Mesh("empty", "meshes/e.stl", {}))}))),
            "runtime_configuration.manyforge.value_schema.runtime.perception.v1.workpiece_model.meshes[1].class_names");
  EXPECT_NE(Prepare(With(Settings(), "workpiece_model",
                         WorkpieceModel(two_classes,
                                        {Value(Mesh("a", "meshes/a.stl", {Value("bracket")})),
                                         Value(Mesh("b", "meshes/b.stl", {Value("gear")}))})))
                .bundle,
            nullptr);
  EXPECT_EQ(RefusedField(With(Settings(), "max_posed_per_observation", Value(17.0))),
            "runtime_configuration.max_posed_per_observation");
  // A shape or bound the closed schema refuses.
  EXPECT_EQ(RefusedField(With(Settings(), "max_instances", Value(0.0))),
            "runtime_configuration.manyforge.value_schema.runtime.perception.v1.max_instances");
  EXPECT_EQ(RefusedField(With(Settings(), "order_policy", Value("nearest"))),
            "runtime_configuration.manyforge.value_schema.runtime.perception.v1.order_policy");
  // Within the bounds it is accepted.
  EXPECT_NE(Prepare(With(Settings(), "max_posed_per_observation", Value(16.0))).bundle, nullptr);
}

TEST(ActivationPerception, RefusesMockSettingsOnAnotherLane) {
  // The model has only a Mock row today; the rule is the lane's, so the
  // resolved profile is moved to another lane.
  const auto intent = Parse(Array{Perception()});
  auto profiles = Resolve(intent);
  profiles.front().lane = "isaac";
  try {
    (void)Materialize(intent, profiles);
    FAIL() << "mock settings accepted on the isaac lane";
  } catch (const c::TypedError &error) {
    EXPECT_EQ(error.code(), "perception_configuration_invalid");
    const auto *details = error.error().details.Ascomponent_reference();
    ASSERT_NE(details, nullptr);
    EXPECT_EQ(details->component_id, "bin_camera");
    ASSERT_NE(details->problem, nullptr);
    EXPECT_EQ(details->problem->path, "runtime_configuration.mock");
    EXPECT_EQ(details->problem->problem, c::ProblemKind::not_allowed);
  }
}

// BIN_PICKING_PHASE2_PLAN §4.3: the Isaac ROS graph's settings on the isaac and
// real lanes (detector, FoundationPose, flip check, capture); the camera is the
// referenced camera component's (OD-471 F5).
Value IsaacRos(double input_width = 720.0, const char *fit = "tiles",
               const char *kind = nullptr) {
  Object detector{{"fit", Value(fit)},
                  {"input_height", Value(720.0)},
                  {"input_width", Value(input_width)},
                  {"model_uri", Value("models/rfdetr-seg-medium.onnx")},
                  {"score_threshold", Value(0.5)}};
  if (kind != nullptr) detector = With(std::move(detector), "kind", Value(kind));
  return Value(Object{
      {"detector", Value(std::move(detector))},
      {"foundationpose", Value(Object{{"refine_model_uri", Value("models/refine_model.onnx")},
                                      {"score_model_uri", Value("models/score_model.onnx")}})}});
}

// OD-477 N1: the warm-start thresholds (test values, not defaults).
Value WarmStart(double unchanged_max_fraction = 0.02) {
  return Value(Object{{"colour_small_change_max_fraction", Value(0.2)},
                      {"colour_tol", Value(0.1)},
                      {"colour_unchanged_max_fraction", Value(0.02)},
                      {"crop_side", Value(64.0)},
                      {"max_reuse", Value(3.0)},
                      {"prior_center_px", Value(4.0)},
                      {"prior_iou", Value(0.85)},
                      {"prior_size_ratio", Value(0.05)},
                      {"refine_max_rotation_deg", Value(10.0)},
                      {"refine_max_translation_m", Value(0.01)},
                      {"small_change_max_fraction", Value(0.2)},
                      {"small_change_max_m", Value(0.005)},
                      {"unchanged_max_fraction", Value(unchanged_max_fraction)},
                      {"unchanged_tol_m", Value(0.002)}});
}

Object GraphSettings(Value graph = IsaacRos()) {
  return With(With(Settings(), "mock", std::nullopt), "isaac_ros", std::move(graph));
}

std::string RefusedOnLane(const char *lane, Object settings) {
  try {
    (void)Materialize(Array{Perception("bin_camera", lane, std::move(settings))});
  } catch (const c::TypedError &error) {
    if (error.code() != "perception_configuration_invalid") return error.code();
    const auto *details = error.error().details.Ascomponent_reference();
    if (details != nullptr && details->problem) return details->problem->path;
    return {};
  }
  return {};
}

TEST(ActivationPerception, IsaacAndRealLanesPassTheirRowAndGraphSettingsThrough) {
  for (const char *lane : {"isaac", "real"}) {
    SCOPED_TRACE(lane);
    const auto materialized = Materialize(Array{Perception("bin_camera", lane, GraphSettings())});
    ASSERT_NE(materialized.bundle, nullptr);
    const auto row = SensorRow(*materialized.bundle, "bin_camera");
    // The lane row as the model declares it: the container and the engines.
    const auto adapter = d::parse_strict_json_model_yaml(row.adapter_row).root();
    const auto *container = adapter.find_object_member("container");
    ASSERT_NE(container, nullptr);
    EXPECT_EQ(container->find_object_member("launch")->find_object_member("launch_file")
                  ->as_string(),
              "isaac_ros_provider.launch.py");
    EXPECT_EQ(adapter.find_object_member("engines")->as_array().size(), 3U);
    // The settings with the schema's defaults materialized.
    const auto settings = d::parse_strict_json_model_yaml(row.settings).root();
    const auto *camera = settings.find_object_member("camera");
    ASSERT_NE(camera, nullptr);
    const auto *freshness = camera->find_object_member("stream_budget_s");
    ASSERT_NE(freshness, nullptr);
    EXPECT_EQ(freshness->as_number(), 1.0);
    const auto &graph = *settings.find_object_member("isaac_ros");
    EXPECT_EQ(graph.find_object_member("settle_frames")->as_number(), 0.0);
    EXPECT_EQ(graph.find_object_member("foundationpose")
                  ->find_object_member("refine_iterations")->as_number(),
              3.0);
    EXPECT_EQ(graph.find_object_member("flip_check_depth_tolerance_m")->as_number(), 0.002);
    // OD-472: the RF-DETR-Seg instance masks and no warm/refine reuse by default.
    EXPECT_EQ(graph.find_object_member("detector")->find_object_member("kind")->as_string(),
              "instance_masks");
    EXPECT_EQ(settings.find_object_member("reuse_policy")->as_string(), "none");
  }
}

TEST(ActivationPerception, GraphSettingsBelongToTheGraphLanesOnly) {
  EXPECT_EQ(RefusedOnLane("isaac", With(Settings(), "mock", std::nullopt)),
            "runtime_configuration.isaac_ros");
  EXPECT_EQ(RefusedOnLane("mock", With(Settings(), "isaac_ros", IsaacRos())),
            "runtime_configuration.isaac_ros");
  EXPECT_EQ(RefusedOnLane("real", GraphSettings(IsaacRos(722.0))),
            "runtime_configuration.isaac_ros.detector.input_width");
  // OD-472 X2: a boxes detector is letterboxed into a square input; the
  // instance-mask decoder never is.
  EXPECT_EQ(RefusedOnLane("isaac", GraphSettings(IsaacRos(720.0, "letterbox", "boxes"))), "");
  EXPECT_EQ(RefusedOnLane("isaac", GraphSettings(IsaacRos(720.0, "tiles", "boxes"))),
            "runtime_configuration.isaac_ros.detector.fit");
  EXPECT_EQ(RefusedOnLane("isaac", GraphSettings(IsaacRos(720.0, "letterbox"))),
            "runtime_configuration.isaac_ros.detector.fit");
  EXPECT_EQ(RefusedOnLane("real", GraphSettings(IsaacRos(640.0, "letterbox", "boxes"))),
            "runtime_configuration.isaac_ros.detector.input_width");
  EXPECT_EQ(RefusedOnLane("isaac", GraphSettings(IsaacRos(720.0, "tiles", "rectangles"))),
            "runtime_configuration.manyforge.value_schema.runtime.perception.v1.isaac_ros.detector.kind");
  // OD-472 X1: the reuse policy is one of three; OD-477 N1: a policy other
  // than none needs the warm-start thresholds.
  EXPECT_EQ(RefusedOnLane("isaac", With(GraphSettings(), "reuse_policy", Value("refine"))),
            "runtime_configuration.warm_start");
  EXPECT_EQ(RefusedOnLane("isaac", With(With(GraphSettings(), "reuse_policy", Value("refine")),
                                        "warm_start", WarmStart())),
            "");
  EXPECT_EQ(RefusedOnLane("isaac", With(GraphSettings(), "reuse_policy", Value("always"))),
            "runtime_configuration.manyforge.value_schema.runtime.perception.v1.reuse_policy");
  // Shapes and bounds are the closed schema's (refused at the schema path of the field).
  EXPECT_EQ(RefusedOnLane("isaac", GraphSettings(Value(Object{{"detector", Value(Object{})}}))),
            "runtime_configuration.manyforge.value_schema.runtime.perception.v1.isaac_ros.detector.fit");
}

// OD-471 F5: `camera.component_id` names a camera component of this
// Deployment on the same lane; anything else is refused typed with the field.
TEST(ActivationPerception, RefusesACameraReferenceThatIsNoCameraOfThisDeployment) {
  const auto camera = [](const char *id) {
    return Value(Object{{"component_id", Value(id)}});
  };
  const auto refused = [&](Array components) {
    try {
      (void)Materialize(std::move(components));
    } catch (const c::TypedError &error) {
      EXPECT_EQ(error.code(), "perception_configuration_invalid");
      const auto *details = error.error().details.Ascomponent_reference();
      return details != nullptr && details->problem ? details->problem->path : std::string{};
    }
    return std::string("accepted");
  };
  // Unknown.
  EXPECT_EQ(refused(Array{Perception("bin_camera", "mock",
                                     With(Settings(), "camera", camera("wrist_camera")))}),
            "runtime_configuration.camera.component_id");
  // Another component that is no camera (a second perception component).
  EXPECT_EQ(refused(Array{Perception("bin_camera", "mock",
                                     With(Settings(), "camera", camera("other_bin"))),
                          Perception("other_bin")}),
            "runtime_configuration.camera.component_id");
  // The schema: only `component_id`, a portable id.
  EXPECT_EQ(RefusedField(With(Settings(), "camera",
                              Value(Object{{"component_id", Value("Wrist Camera")}}))),
            "runtime_configuration.manyforge.value_schema.runtime.perception.v1.camera.component_id");
}

TEST(ActivationPerception, SceneConfigurationsReadEveryPerceptionComponentOfTheBundle) {
  auto second = With(Settings(), "max_instances", Value(4.0));
  second = With(std::move(second), "workpiece_model",
                WorkpieceModel({Value("bracket"), Value("cap")},
                               {Value(Mesh("gear", "meshes/gear.stl", {Value("bracket")},
                                           {Quaternion(0, 0, 0, 1)}, {Value("z")})),
                                Value(Mesh("cap", "meshes/cap.stl", {Value("cap")}))}));
  const auto candidate =
      Materialize(Array{Perception("bin_a"), Perception("bin_b", "mock", std::move(second))});
  ASSERT_NE(candidate.bundle, nullptr);
  const auto &bundle = *candidate.bundle;
  // Each stays a controllable component of the cell graph.
  EXPECT_EQ(PerceptionComponents(bundle), 2);
  const auto scene = d::PerceptionSceneConfigurations(bundle);
  ASSERT_EQ(scene.size(), 2U);
  EXPECT_EQ(scene[0].controllable_component_id.value(), "bin_a");
  EXPECT_EQ(scene[0].max_instances, 16U);
  EXPECT_EQ(scene[0].workpiece_mesh_resource_uris,
            (std::vector<std::string>{"meshes/bracket.stl"}));
  EXPECT_EQ(scene[1].controllable_component_id.value(), "bin_b");
  EXPECT_EQ(scene[1].max_instances, 4U);
  // One URI per mesh, by mesh index (OD-469 P2-5).
  EXPECT_EQ(scene[1].workpiece_mesh_resource_uris,
            (std::vector<std::string>{"meshes/gear.stl", "meshes/cap.stl"}));
  // The Apply captures their workpiece meshes with the Program's.
  EXPECT_EQ(d::activation_scene_mesh_uris(Value(nullptr), bundle),
            (std::vector<std::string>{"meshes/bracket.stl", "meshes/cap.stl", "meshes/gear.stl"}));
}

// OD-471 H1, OD-478 (Q7): an Apply that changes any setting of a perception
// component removes its observed set. The Manager selects the replacements
// from the same delta it gives the host.
TEST(ActivationPerception, ApplyDeltaSelectsOnlyReplacedPerceptionComponents) {
  const auto revised = [](const char *revision) {
    auto model = WorkpieceModel().as_object();
    return Value(With(std::move(model), "model_revision", Value(revision)));
  };
  const auto active = Materialize(
      Array{Perception("bin_a"), Perception("bin_b"), Perception("bin_c"), Perception("bin_d")});
  // bin_a: a new revision; bin_b: unchanged; bin_c: removed; bin_d: another
  // mesh URI; bin_e: added.
  const auto candidate = Materialize(Array{
      Perception("bin_a", "mock", With(Settings(), "workpiece_model", revised("2"))),
      Perception("bin_b"),
      Perception("bin_d", "mock",
                 With(Settings(), "workpiece_model",
                      WorkpieceModel({Value("bracket")},
                                     {Value(Mesh("bracket", "meshes/bracket_v2.stl"))}))),
      Perception("bin_e")});
  ASSERT_NE(active.bundle, nullptr);
  ASSERT_NE(candidate.bundle, nullptr);
  const auto changed =
      d::perception_observed_set_invalidations(
          *active.bundle, *candidate.bundle,
          d::derive_apply_component_delta(*active.bundle, *candidate.bundle, d::SiteFacts{}));
  ASSERT_EQ(changed.size(), 2U);
  EXPECT_EQ(changed[0].value(), "bin_a");
  EXPECT_EQ(changed[1].value(), "bin_d");
  // Any other setting rebuilds the element too (OD-478 Q7); equal settings
  // change nothing.
  const auto bound = Materialize(
      Array{Perception("bin_a", "mock", With(Settings(), "max_instances", Value(4.0)))});
  const auto same = Materialize(Array{Perception("bin_a")});
  ASSERT_NE(bound.bundle, nullptr);
  ASSERT_NE(same.bundle, nullptr);
  const auto rebuilt = d::perception_observed_set_invalidations(
          *same.bundle, *bound.bundle,
          d::derive_apply_component_delta(*same.bundle, *bound.bundle, d::SiteFacts{}));
  ASSERT_EQ(rebuilt.size(), 1U);
  EXPECT_EQ(rebuilt[0].value(), "bin_a");
  EXPECT_TRUE(d::perception_observed_set_invalidations(
          *same.bundle, *bound.bundle,
          d::derive_apply_component_delta(*same.bundle, *same.bundle, d::SiteFacts{})).empty());
}

TEST(ActivationPerception, CameraCalibrationPlacementInvalidatesOnlyItsObservedSets) {
  const auto materialize = [](const double camera_x) {
    auto camera = Camera().as_object();
    const auto pose = Value(Object{
        {"orientation_xyzw", Quaternion(0, 0, 0, 1)},
        {"position_m", Value(Array{Value(camera_x), Value(0.0), Value(0.5)})}});
    const auto other_camera =
        Value(With(Camera("bin_other").as_object(), "frame_prefix", Value("other/")));
    const auto intent = Parse(Array{
        Perception("bin_a"),
        Perception("bin_b", "mock", With(Settings(), "camera",
            Value(Object{{"component_id", Value("bin_other")}}))),
        Value(With(std::move(camera), "root_pose_in_cell", pose)),
        other_camera,
    });
    return Materialize(intent, Resolve(intent));
  };
  const auto active = materialize(0.1);
  const auto candidate = materialize(0.2);
  ASSERT_NE(active.bundle, nullptr);
  ASSERT_NE(candidate.bundle, nullptr);
  const auto delta =
      d::derive_apply_component_delta(*active.bundle, *candidate.bundle, d::SiteFacts{});
  for (const auto &row : delta.components) {
    if (row.controllable_component_id.value() == "bin_a" ||
        row.controllable_component_id.value() == "bin_b") {
      EXPECT_EQ(row.disposition, d::ApplyComponentDisposition::kRetain);
    }
  }
  EXPECT_EQ(d::perception_observed_set_invalidations(*active.bundle, *candidate.bundle, delta),
            (std::vector{c::ControllableComponentId("bin_a")}));
}

TEST(ActivationPerception, CameraObservedSetsClearWhenADirectOrAncestorMountMoves) {
  const auto pose = [](double x) {
    return Value(Object{{"orientation_xyzw", Quaternion(0, 0, 0, 1)},
                        {"position_m", Value(Array{Value(x), Value(0.0), Value(0.0)})}});
  };
  const auto endpoint = [](const char *component, const char *role) {
    return Value(Object{{"component_id", Value(component)}, {"interface", Value(role)}});
  };
  const auto edge = [&](const char *child, const char *parent, const char *interface, double x) {
    return Value(Object{{"child", endpoint(child, "mount")}, {"parent", endpoint(parent, interface)},
                        {"pose", pose(x)}});
  };
  const auto materialize = [&](double camera_x, double bracket_x) {
    auto attachments = RobotScenarioMember("attachments").as_array();
    for (auto &row : attachments) {
      auto fields = With(row.as_object(), "collision_exclusions", std::nullopt);
      row = Value(With(std::move(fields), "parent", endpoint("camera_bracket", "flange")));
    }
    attachments.push_back(edge(kCamera, "camera_bracket", "camera_seat", camera_x));
    auto bracket_mount = edge("camera_bracket", "lite6_robot", "flange", bracket_x);
    attachments.push_back(Value(With(bracket_mount.as_object(), "primary", Value(true))));
    const auto path = [](const char *name) {
      return Value(Object{{"project_path", Value("../../manyforge_example_models/models/d435_bracket/" +
                                                std::string(name))}});
    };
    const Value bracket(Object{
        {"component_id", Value("camera_bracket")},
        {"component_profile_id", Value("ufactory.d435_bracket")},
        {"configuration", Value(Object{{"runtime_configuration", Value(Object{})},
                                       {"runtime_kind", Value("ros2_control")}})},
        {"frame_prefix", Value("")},
        {"model_source",
         Value(Object{{"package_roots",
                       Value(Object{{"d435_bracket",
                                     Value(Object{{"project_path",
                                                   Value("../../manyforge_example_models/models/"
                                                         "d435_bracket")}})}})},
                      {"srdf", path("d435_bracket.srdf")},
                      {"urdf", path("d435_bracket.urdf")}})},
        {"target_settings", Value(Object{})},
    });
    const auto intent = Parse(
        Array{Perception("bin_a"), Value(With(Camera().as_object(), "root_pose_in_cell", std::nullopt)),
              bracket},
        Value(std::move(attachments)));
    return Materialize(intent, Resolve(intent));
  };
  const auto active = materialize(0.0, 0.0);
  ASSERT_NE(active.bundle, nullptr);
  for (const auto &[camera_x, bracket_x] : {std::pair{0.1, 0.0}, std::pair{0.0, 0.1}}) {
    const auto candidate = materialize(camera_x, bracket_x);
    ASSERT_NE(candidate.bundle, nullptr);
    const auto delta =
        d::derive_apply_component_delta(*active.bundle, *candidate.bundle, d::SiteFacts{});
    const auto change = std::ranges::find_if(delta.components, [](const auto &row) {
      return row.controllable_component_id.value() == "bin_a";
    });
    ASSERT_NE(change, delta.components.end());
    EXPECT_EQ(change->disposition, d::ApplyComponentDisposition::kRetain);
    EXPECT_EQ(d::perception_observed_set_invalidations(*active.bundle, *candidate.bundle, delta),
              (std::vector{c::ControllableComponentId("bin_a")}));
  }
}

// OD-469 P2-6, P2-3: a grasp set and a flip check on a workpiece mesh.
Value Grasp(const char *tool_kind, Value orientation = Quaternion(1, 0, 0, 0),
            Value approach = Value(Array{Value(0.0), Value(0.0), Value(1.0)}),
            std::optional<double> width = std::nullopt) {
  Object grasp{{"approach_direction", std::move(approach)},
               {"tcp_pose_in_part",
                Value(Object{{"orientation_xyzw", std::move(orientation)},
                             {"position_m", Value(Array{Value(0.0), Value(0.0), Value(0.01)})}})},
               {"tool_kind", Value(tool_kind)}};
  if (width) grasp.emplace_back("width_m", Value(*width));
  return Value(std::move(grasp));
}

// Settings whose one mesh carries `name: value`.
Object WithMeshField(const std::string &name, Value value) {
  auto mesh = Mesh();
  mesh.emplace_back(name, std::move(value));
  return With(Settings(), "workpiece_model", WorkpieceModel({Value("bracket")}, {Value(mesh)}));
}

TEST(ActivationPerception, RefusesAZeroGraspOrFlipAxisAndAWidthOffFingers) {
  EXPECT_EQ(RefusedField(WithMeshField("grasp_set",
                                       Value(Array{Grasp("fingers"),
                                                   Grasp("fingers", Quaternion(0, 0, 0, 0))}))),
            "runtime_configuration.workpiece_model.meshes[0].grasp_set[1].tcp_pose_in_part."
            "orientation_xyzw");
  EXPECT_EQ(RefusedField(WithMeshField(
                "grasp_set", Value(Array{Grasp("fingers", Quaternion(1, 0, 0, 0),
                                               Value(Array{Value(0.0), Value(0.0), Value(0.0)}))}))),
            "runtime_configuration.workpiece_model.meshes[0].grasp_set[0].approach_direction");
  EXPECT_EQ(RefusedField(WithMeshField(
                "grasp_set", Value(Array{Grasp("suction", Quaternion(1, 0, 0, 0),
                                               Value(Array{Value(0.0), Value(0.0), Value(1.0)}),
                                               0.015)}))),
            "runtime_configuration.workpiece_model.meshes[0].grasp_set[0].width_m");
  const auto zero = Value(Array{Value(0.0), Value(0.0), Value(0.0)});
  EXPECT_EQ(RefusedField(WithMeshField(
                "flip_check",
                Value(Object{{"accept_score", Value(0.5)},
                             {"ambiguity", Value(Object{{"angle_deg", Value(180.0)},
                                                        {"axis", zero},
                                                        {"point", zero}})}}))),
            "runtime_configuration.workpiece_model.meshes[0].flip_check.ambiguity.axis");
  EXPECT_NE(Prepare(WithMeshField(
                        "grasp_set",
                        Value(Array{Grasp("fingers", Quaternion(1, 0, 0, 0),
                                          Value(Array{Value(0.0), Value(0.0), Value(1.0)}), 0.015),
                                    Grasp("suction")})))
                .bundle,
            nullptr);
}

TEST(ActivationPerception, GraspModelsReadEveryWorkpieceMeshWithAGraspSet) {
  // Mesh 0 (bracket) has no grasp set; mesh 1 (cap) has one.
  auto cap = Mesh("cap", "meshes/cap.stl", {Value("cap")},
                  {Quaternion(0, 0, 0, 1), Quaternion(0, 0, 1, 0)}, {Value("z"), Value("x")});
  cap.emplace_back("grasp_set",
                   Value(Array{Grasp("fingers", Quaternion(1, 0, 0, 0),
                                     Value(Array{Value(0.0), Value(0.0), Value(2.0)}), 0.015)}));
  const auto model =
      WorkpieceModel({Value("bracket"), Value("cap")}, {Value(Mesh()), Value(std::move(cap))});
  const auto candidate = Materialize(
      Array{Perception("bin_b", "mock", With(Settings(), "workpiece_model", model)),
            Perception("bin_a")});
  ASSERT_NE(candidate.bundle, nullptr);
  const auto models = d::PerceptionGraspModels(*candidate.bundle);
  // bin_a and bin_b's mesh 0 have no grasp set: their parts use the default grasp.
  ASSERT_EQ(models.size(), 1U);
  EXPECT_EQ(models[0].perception_component_id.value(), "bin_b");
  EXPECT_EQ(models[0].mesh_index, 1U);
  ASSERT_EQ(models[0].model.grasps.size(), 1U);
  const auto &grasp = models[0].model.grasps[0];
  EXPECT_EQ(grasp.tcp_pose_in_part.position_m.z_m, 0.01);
  EXPECT_EQ(grasp.tcp_pose_in_part.orientation, (c::QuaternionDTO{1.0, 0.0, 0.0, 0.0}));
  EXPECT_EQ(grasp.approach_direction, (std::array<double, 3>{0.0, 0.0, 2.0}));
  EXPECT_EQ(models[0].model.discrete_rotations,
            (std::vector<c::QuaternionDTO>{{0.0, 0.0, 0.0, 1.0}, {0.0, 0.0, 1.0, 0.0}}));
  // The closed schema keeps the axis set in its canonical order.
  EXPECT_EQ(models[0].model.continuous_axes,
            (std::vector<std::array<double, 3>>{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}}));
}

} // namespace

namespace {

// OD-477 N3: the camera is required on every lane (the closed schema refuses
// its absence) and must be a camera of the same lane.
TEST(ActivationPerception, EveryLaneNeedsItsCamera) {
  EXPECT_EQ(RefusedField(With(Settings(), "camera", std::nullopt)),
            "runtime_configuration.manyforge.value_schema.runtime.perception.v1.camera");
  EXPECT_EQ(RefusedOnLane("isaac", With(GraphSettings(), "camera", std::nullopt)),
            "runtime_configuration.manyforge.value_schema.runtime.perception.v1.camera");
  // The fixture camera on Mock, the perception component on Isaac.
  const auto intent = Parse(Array{Perception("bin_camera", "isaac", GraphSettings()), Camera()});
  try {
    (void)Materialize(intent, Resolve(intent));
    FAIL() << "a camera of another lane was accepted";
  } catch (const c::TypedError &error) {
    EXPECT_EQ(error.code(), "perception_configuration_invalid");
    const auto *details = error.error().details.Ascomponent_reference();
    ASSERT_NE(details, nullptr);
    ASSERT_NE(details->problem, nullptr);
    EXPECT_EQ(details->problem->path, "runtime_configuration.camera.component_id");
  }
  // On Mock the binding carries the camera's optical frame (the Mock provider
  // answers in it, OD-471 M) and no topics.
  const auto materialized = Prepare(Settings());
  ASSERT_NE(materialized.bundle, nullptr);
  const auto settings =
      d::parse_strict_json_model_yaml(SensorRow(*materialized.bundle, "bin_camera").settings)
          .root();
  const auto &camera = *settings.find_object_member("camera");
  EXPECT_EQ(camera.find_object_member("component_id")->as_string(), kCamera);
  EXPECT_EQ(camera.find_object_member("optical_frame")->as_string(), "camera_color_optical_frame");
  EXPECT_EQ(camera.find_object_member("topics"), nullptr);
  EXPECT_EQ(camera.find_object_member("stream_budget_s"), nullptr);
}

// OD-477 N1: the warm-start thresholds' order rules (the schema bounds each).
TEST(ActivationPerception, WarmStartThresholdsAreOrdered) {
  const auto warm = With(With(GraphSettings(), "reuse_policy", Value("reuse_and_refine")),
                         "warm_start", WarmStart(0.5));
  EXPECT_EQ(RefusedOnLane("isaac", warm), "runtime_configuration.warm_start.unchanged_max_fraction");
  // Thresholds without a reuse policy are kept (the provider then uses none).
  EXPECT_EQ(RefusedOnLane("isaac", With(GraphSettings(), "warm_start", WarmStart())), "");
}

// OD-477 N2: the compiled settings carry each workpiece mesh's captured
// content digest; a mesh the activation did not capture is refused.
TEST(ActivationPerception, CompiledMeshesCarryTheirCapturedDigest) {
  const auto digest = "sha256:" + std::string(64U, 'a');
  const auto materialized = Materialize(Array{Perception()},
                                        detail::SceneMeshDigests{{"meshes/bracket.stl", digest}});
  ASSERT_NE(materialized.bundle, nullptr);
  const auto settings =
      d::parse_strict_json_model_yaml(SensorRow(*materialized.bundle, "bin_camera").settings)
          .root();
  EXPECT_EQ(settings.find_object_member("workpiece_model")
                ->find_object_member("meshes")
                ->as_array()
                .front()
                .find_object_member("content_digest")
                ->as_string(),
            digest);
  EXPECT_THROW((void)Materialize(Array{Perception()},
                                 detail::SceneMeshDigests{{"meshes/other.stl", digest}}),
               c::TypedError);
  // A mesh changed behind the same name is another digest: another bundle.
  const auto changed = Materialize(Array{Perception()},
                                   detail::SceneMeshDigests{{"meshes/bracket.stl",
                                                             "sha256:" + std::string(64U, 'b')}});
  ASSERT_NE(changed.bundle, nullptr);
  EXPECT_NE(SensorRow(*changed.bundle, "bin_camera").settings,
            SensorRow(*materialized.bundle, "bin_camera").settings);
}

} // namespace
