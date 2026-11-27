#include <gtest/gtest.h>

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/artifact_codec.hpp>

#include "activation_component_profile_internal.hpp"
#include "activation_deployment_intent_internal.hpp"
#include "activation_io_provider_internal.hpp"

// OD-427: a simulator (the Isaac Sim model `nvidia.isaac_sim`, registered in
// the maintained sources' `component_models`) is an owner-less, target-less
// component that names the lane it simulates: the intent parse keeps its
// lane and requires empty settings, its profile carries its model's lane row,
// and it compiles to a derived `simulator` type without targets and one
// `sensors` row whose adapter row is that lane row (the host builds its
// adapter from it through the adapter registry).
namespace {
namespace d = manyforge::deployment;
namespace c = manyforge::core;
namespace detail = manyforge::deployment::detail;
using Value = d::CanonicalValue;
using Object = Value::Object;
using Array = Value::Array;

Value Simulator(const std::string &id = "isaac_sim", const char *lane = "isaac",
                Object settings = {}) {
  return Value(Object{
      {"component_id", Value(id)},
      {"component_profile_id", Value("nvidia.isaac_sim")},
      {"lane", Value(lane)},
      {"target_settings", Value(Object{})},
      {"configuration",
       Value(Object{{"runtime_kind", Value("simulator")},
                    {"runtime_configuration", Value(std::move(settings))}})}});
}

Value Intent(Array components) {
  return Value(Object{{"api_version", Value("manyforge.deployment_intent.v3")},
                      {"collision_rules",
                       Value(Array{Value(Object{{"clearance_m", Value(0.001)},
                                                {"rule_id", Value("everything")}})})},
                      {"attachments", Value(Array{})},
                      {"components", Value(std::move(components))},
                      {"policies", Value(Object{})}});
}

detail::ActivationDeploymentIntent Parse(Array components) {
  return detail::parse_activation_deployment_intent(Intent(std::move(components)), {});
}

std::vector<detail::ActivationComponentProfile>
Resolve(const detail::ActivationDeploymentIntent &intent) {
  return detail::resolve_activation_component_profiles(
      std::filesystem::path(MANYFORGE_WORKSPACE_ROOT), intent);
}

template <class Call> std::string Code(Call call) {
  try {
    call();
  } catch (const c::TypedError &error) {
    return error.code();
  }
  return {};
}

TEST(ActivationSimulator, ParseKeepsItsLaneWithoutModelSource) {
  const auto intent = Parse(Array{Simulator()});
  ASSERT_EQ(intent.components.size(), 1U);
  const auto &row = intent.components.front();
  EXPECT_EQ(row.lane, std::optional<std::string>("isaac"));
  EXPECT_FALSE(row.model_source.has_value());
  EXPECT_FALSE(row.root_pose_in_cell.has_value());
  EXPECT_FALSE(row.owner.has_value());
  EXPECT_EQ(row.configuration.find_object_member("runtime_kind")->as_string(), "simulator");
}

TEST(ActivationSimulator, ParseRefusesSettingsTargetSettingsAndAMissingLane) {
  EXPECT_THROW((void)Parse(Array{Simulator("isaac_sim", "isaac",
                                           Object{{"response_timeout_s", Value(1.0)}})}),
               std::exception);
  auto targets = Simulator().as_object();
  for (auto &[name, value] : targets)
    if (name == "target_settings") value = Value(Object{{"tcp", Value(Object{})}});
  EXPECT_THROW((void)Parse(Array{Value(std::move(targets))}), std::exception);
  auto laneless = Simulator().as_object();
  std::erase_if(laneless, [](const auto &field) { return field.first == "lane"; });
  EXPECT_THROW((void)Parse(Array{Value(std::move(laneless))}), std::exception);
}

TEST(ActivationSimulator, ProfileIsASimulatorWithItsModelsLaneRow) {
  const auto profiles = Resolve(Parse(Array{Simulator()}));
  ASSERT_EQ(profiles.size(), 1U);
  const auto &profile = profiles.front();
  EXPECT_EQ(profile.runtime_kind, detail::ActivationRuntimeKind::kSimulator);
  EXPECT_TRUE(detail::is_model_free_runtime_kind(profile.runtime_kind));
  EXPECT_EQ(profile.lane, std::optional<std::string>("isaac"));
  ASSERT_TRUE(profile.lane_row.has_value());
  EXPECT_EQ(profile.lane_row->find_object_member("adapter")->as_string(),
            "simulation_interfaces");
}

TEST(ActivationSimulator, RefusesAnUnknownLaneAWrongKindAndASecondSimulator) {
  EXPECT_EQ(Code([] { (void)Resolve(Parse(Array{Simulator("isaac_sim", "real")})); }),
            "component_lane_unknown");
  auto wrong_kind = Parse(Array{Simulator()});
  wrong_kind.components.front().configuration =
      Value(Object{{"runtime_kind", Value("sensor")}, {"runtime_configuration", Value(Object{})}});
  EXPECT_THROW((void)Resolve(wrong_kind), std::exception);
  EXPECT_THROW((void)Resolve(Parse(Array{Simulator("isaac_sim"), Simulator("second_sim")})),
               std::exception);
}

TEST(ActivationSimulator, CompilesOneTargetLessSensorsRowWithItsLaneRow) {
  const auto intent = Parse(Array{Simulator()});
  const auto types = detail::prepare_activation_simulator_types(intent, Resolve(intent));
  ASSERT_EQ(types.size(), 1U);
  const auto &type = types.front().type.value();
  EXPECT_TRUE(type.command_targets.empty());
  EXPECT_TRUE(type.model_roles.empty());
  EXPECT_EQ(type.tags, std::vector<std::string>{"simulator"});
  // The engine reads "the Scenario has a simulator component" from this id.
  EXPECT_EQ(type.component_type_id.value().rfind("manyforge.simulator.", 0), 0U);
  const auto &rows =
      types.front().normalized_configuration.find_object_member("sensors")->as_array();
  ASSERT_EQ(rows.size(), 1U);
  const auto &row = rows.front();
  EXPECT_EQ(row.find_object_member("controllable_component_id")->as_string(), "isaac_sim");
  EXPECT_EQ(row.find_object_member("settings")->as_string(), "{}");
  const auto adapter =
      d::parse_strict_json_model_yaml(row.find_object_member("adapter_row")->as_string()).root();
  EXPECT_EQ(adapter.find_object_member("adapter")->as_string(), "simulation_interfaces");
  EXPECT_EQ(adapter.find_object_member("reset_service")->as_string(), "/reset_simulation");
  EXPECT_EQ(adapter.find_object_member("step_service")->as_string(), "/step_simulation");
  EXPECT_EQ(adapter.find_object_member("set_entity_state_service")->as_string(),
            "/set_entity_state");
  EXPECT_EQ(adapter.find_object_member("response_timeout_s")->as_number(), 10.0);
  // The other derived kinds leave it alone.
  EXPECT_TRUE(detail::prepare_activation_sensor_types(intent, Resolve(intent)).empty());
}

} // namespace
