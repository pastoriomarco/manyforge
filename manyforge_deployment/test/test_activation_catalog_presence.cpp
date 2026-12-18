#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <manyforge_core/types/typed_error.hpp>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <manyforge_core/types/capability_definition.hpp>
#include <manyforge_core/types/catalog.hpp>
#include <manyforge_core/types/provider_manifest.hpp>
#include <manyforge_deployment/artifact_codec.hpp>
#include <manyforge_deployment/canonical_value.hpp>
#include <manyforge_deployment/closed_schema.hpp>
#include <manyforge_deployment/apply_component_delta.hpp>
#include <manyforge_deployment/ros2_control_execution_runtime_contract.hpp>
#include <manyforge_deployment/prepared_catalog_source.hpp>
#include <manyforge_deployment/program_binding_compiler.hpp>

#include "activation_deployment_intent_internal.hpp"
#include "content_identity_internal.hpp"
#include "maintained_activation_fixture.hpp"
#include "prepared_activation_materialization_internal.hpp"

namespace {

namespace fs = std::filesystem;
namespace core = manyforge::core;
namespace deployment = manyforge::deployment;
namespace detail = manyforge::deployment::detail;
using deployment::CanonicalValue;

// The Apply path qualifies the maintained catalog by presence:
// extra records and extra offers are accepted, while each required lifecycle
// provider must still carry its Stop contract roles. Each test runs the normal
// activation materializer against a private copy of the catalog resources.
class CatalogCopy final {
public:
  explicit CatalogCopy(std::string_view name)
      : root_(fs::temp_directory_path() /
              ("manyforge_catalog_presence_" + std::string(name))) {
    fs::remove_all(root_);
    fs::create_directories(root_ / "manyforge_deployment");
    fs::copy(fs::path(MANYFORGE_WORKSPACE_ROOT) / "manyforge_deployment/resources",
             root_ / "manyforge_deployment/resources",
             fs::copy_options::recursive);
  }
  ~CatalogCopy() {
    std::error_code ignored;
    fs::remove_all(root_, ignored);
  }
  CatalogCopy(const CatalogCopy &) = delete;
  CatalogCopy &operator=(const CatalogCopy &) = delete;

  [[nodiscard]] const fs::path &root() const { return root_; }
  [[nodiscard]] fs::path catalog(std::string_view kind) const {
    return root_ / "manyforge_deployment/resources/maintained/catalog" /
           std::string(kind);
  }

private:
  fs::path root_;
};

std::string Read(const fs::path &path) {
  std::ifstream input(path, std::ios::binary);
  if (!input)
    throw std::logic_error("catalog presence fixture missing: " + path.string());
  return {std::istreambuf_iterator<char>(input),
          std::istreambuf_iterator<char>()};
}

void Write(const fs::path &path, const std::string &bytes) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  output << bytes;
  if (!output)
    throw std::logic_error("catalog presence fixture unwritable: " +
                           path.string());
}

CanonicalValue &MutableMember(CanonicalValue::Object &object, std::string_view name) {
  const auto found =
      std::find_if(object.begin(), object.end(),
                   [name](const auto &field) { return field.first == name; });
  if (found == object.end())
    throw std::logic_error("catalog presence fixture missing member: " +
                           std::string(name));
  return found->second;
}

// Rewrites one provider manifest with a recomputed content revision, so only
// the mutation under test differs from a valid maintained record.
void RewriteProviderManifest(
    const fs::path &source, const fs::path &target,
    const std::function<void(CanonicalValue::Object &)> &mutate) {
  auto members =
      deployment::parse_strict_json_model_yaml(Read(source)).root().as_object();
  mutate(members);
  const auto *schema =
      deployment::build_qualified_closed_schema_registry()
          .find_catalog_schema_family(core::CatalogRecordKind::kProviderManifest);
  ASSERT_NE(schema, nullptr);
  ASSERT_NE(schema->compiled_schema(), nullptr);
  const auto normalized =
      deployment::validate_and_normalize_unqualified_artifact_candidate(
          *schema->compiled_schema(),
          deployment::parse_strict_json_model_yaml(
              deployment::canonical_json(CanonicalValue(std::move(members)))));
  const std::string revision = detail::compute_content_identity(
      normalized.normalized_root(),
      {detail::catalog_record_identity_domain("provider_manifest"),
       std::string(core::kProviderManifestApiVersion),
       "provider_manifest_revision"});
  auto rewritten = normalized.normalized_root().as_object();
  MutableMember(rewritten, "provider_manifest_revision") = CanonicalValue(revision);
  Write(target, deployment::canonical_json(CanonicalValue(std::move(rewritten))));
}

detail::PreparedActivationMaterialization
MaterializeEmptyCell(const fs::path &root) {
  const CanonicalValue intent_value(CanonicalValue::Object{
      {"api_version", CanonicalValue("manyforge.deployment_intent.v4")},
      {"collision_rules",
       CanonicalValue(CanonicalValue::Array{CanonicalValue(CanonicalValue::Object{{"clearance_m", CanonicalValue(0.001)},
                   {"rule_id", CanonicalValue("everything")}})})},
      {"attachments", CanonicalValue(CanonicalValue::Array{})},
      {"components", CanonicalValue(CanonicalValue::Array{})},
      {"policies", CanonicalValue(CanonicalValue::Object{})},
  });
  const auto intent =
      detail::parse_activation_deployment_intent(intent_value, {});
  return detail::materialize_prepared_activation(
      root, {}, intent, core::CellId("catalog_presence_cell"), {});
}

constexpr std::string_view kSwitchableLite6 =
    "examples/real_lite6_pneumatic_valve_only.scenario";

TEST(ActivationLaneBlocks, OneDeploymentCompilesOnMockAndReal) {
  const CatalogCopy copy("lane_blocks_switch");
  using deployment::test::maintained_activation_fixture_detail::Member;
  using deployment::test::maintained_activation_fixture_detail::With;
  const auto mock_lane = [](CanonicalValue::Object &root) {
    auto rows = MutableMember(root, "components").as_array();
    rows.front() = With(std::move(rows.front()), "lane", CanonicalValue("mock"));
    MutableMember(root, "components") = CanonicalValue(std::move(rows));
  };
  const auto mock_with_real_edit = [](CanonicalValue::Object &root) {
    auto rows = MutableMember(root, "components").as_array();
    rows.front() = With(std::move(rows.front()), "lane", CanonicalValue("mock"));
    rows.front() = With(std::move(rows.front()), "lanes",
                        deployment::parse_strict_json_model_yaml(
                            R"({"real":{"device_address_ref":"another_robot"}})").root());
    MutableMember(root, "components") = CanonicalValue(std::move(rows));
  };
  for (const auto lane : {"mock", "real"}) {
    const auto candidate = deployment::test::MaterializeMaintainedInterruptDeployment(
        copy.root(), CanonicalValue(CanonicalValue::Object{}), kSwitchableLite6,
        std::string_view(lane) == "mock" ? +mock_lane : nullptr);
    const auto &bundle = *candidate.bundle;
    const auto &unit = bundle.value().cell_graph.runtime_units.front();
    const auto arm = deployment::ros2_control_execution_runtime_contract::
        require_component_configuration(bundle, unit.runtime_unit_id,
                                        core::ControllableComponentId("lite6_robot"));
    ASSERT_EQ(arm.controller_profiles.size(), 1U);
    EXPECT_EQ(arm.controller_profiles.front().lane, lane);
    const bool real = std::string_view(lane) == "real";
    EXPECT_EQ(arm.controller_profiles.front().device_address_ref.has_value(), real);
    EXPECT_EQ(arm.initial_joint_positions_rad.size(), real ? 0U : 6U);
    if (!real) {
      const auto edited = deployment::test::MaterializeMaintainedInterruptDeployment(
          copy.root(), CanonicalValue(CanonicalValue::Object{}), kSwitchableLite6,
          mock_with_real_edit);
      const auto delta = deployment::derive_apply_component_delta(
          bundle, *edited.bundle, deployment::SiteFacts{});
      ASSERT_TRUE(delta.valid());
      for (const auto &row : delta.components) {
        EXPECT_EQ(row.disposition, deployment::ApplyComponentDisposition::kRetain);
      }
    }
  }
}

TEST(ActivationLaneBlocks, RealArmNextToMockArmKeepsOnlyTheMockInitialState) {
  const CatalogCopy copy("lane_blocks_mixed");
  using deployment::test::maintained_activation_fixture_detail::Member;
  using deployment::test::maintained_activation_fixture_detail::With;
  const auto with_mock_peer = [](CanonicalValue::Object &root) {
    using Value = CanonicalValue;
    auto rows = MutableMember(root, "components").as_array();
    auto owner = With(rows[0], "component_id", Value("mock_lite6"));
    rows.push_back(With(std::move(owner), "lane", Value("mock")));
    auto arm = With(rows[1], "component_id", Value("mock_lite6_robot"));
    arm = With(std::move(arm), "owner", Value("mock_lite6"));
    arm = With(std::move(arm), "frame_prefix", Value("mock_lite6/"));
    const auto pose = deployment::parse_strict_json_model_yaml(
        R"({"orientation_xyzw":[0,0,0,1],"position_m":[2,0,0]})").root();
    arm = With(std::move(arm), "root_pose_in_cell", pose);
    auto configuration = Member(arm, "configuration");
    auto runtime = Member(configuration, "runtime_configuration");
    const auto streams = deployment::parse_strict_json_model_yaml(
        R"([{"budget_ns":250000000,"controllable_component_id":"mock_lite6_robot","stream_id":"measured_joints"}])").root();
    runtime = With(std::move(runtime), "component_streams", streams);
    configuration = With(std::move(configuration), "runtime_configuration", std::move(runtime));
    rows.push_back(With(std::move(arm), "configuration", std::move(configuration)));
    for (const std::size_t index : {2U, 3U}) {
      auto io = With(rows[index], "component_id",
                     Value("mock_" + Member(rows[index], "component_id").as_string()));
      rows.push_back(With(std::move(io), "owner", Value("mock_lite6")));
    }
    // A lane-free pneumatic tool has no feedback stream. Its authored budget
    // remains portable and disappears from the compiled unit.
    auto tool = rows[4];
    auto tool_configuration = Member(tool, "configuration");
    auto tool_runtime = Member(tool_configuration, "runtime_configuration");
    const auto idle_budget = deployment::parse_strict_json_model_yaml(
        R"([{"budget_ns":250000000,"controllable_component_id":"lite_gripper","stream_id":"gripper_feedback"}])").root();
    tool_runtime = With(std::move(tool_runtime), "component_streams", idle_budget);
    tool_configuration = With(std::move(tool_configuration), "runtime_configuration",
                              std::move(tool_runtime));
    rows[4] = With(std::move(tool), "configuration", std::move(tool_configuration));
    MutableMember(root, "components") = Value(std::move(rows));
  };
  const auto candidate = deployment::test::MaterializeMaintainedInterruptDeployment(
      copy.root(), CanonicalValue(CanonicalValue::Object{}), kSwitchableLite6,
      with_mock_peer);
  const auto &bundle = *candidate.bundle;
  const auto &unit = bundle.value().cell_graph.runtime_units.front();
  namespace contract = deployment::ros2_control_execution_runtime_contract;
  const auto real = contract::require_component_configuration(
      bundle, unit.runtime_unit_id, core::ControllableComponentId("lite6_robot"));
  const auto mock = contract::require_component_configuration(
      bundle, unit.runtime_unit_id, core::ControllableComponentId("mock_lite6_robot"));
  ASSERT_EQ(real.controller_profiles.size(), 1U);
  ASSERT_EQ(mock.controller_profiles.size(), 1U);
  EXPECT_EQ(real.controller_profiles.front().lane, "real");
  EXPECT_EQ(mock.controller_profiles.front().lane, "mock");
  EXPECT_TRUE(real.initial_joint_positions_rad.empty());
  ASSERT_EQ(mock.initial_joint_positions_rad.size(), 6U);
  EXPECT_DOUBLE_EQ(mock.initial_joint_positions_rad[2], 1.57);
  const auto tool = contract::require_component_configuration(
      bundle, unit.runtime_unit_id, core::ControllableComponentId("lite_gripper"));
  EXPECT_TRUE(tool.component_streams.empty());
}

TEST(ActivationCatalogPresence, CellsWithComponentsHaveQualifiedExecutionInterruptProvidersAndEmptyCellsNone) {
  const CatalogCopy copy("execution_interrupt_provider");
  // The maintained Lite6 Scenario gives the cell components, so the normal
  // activation path adds the execution-core provider rows for it.
  const auto materialized =
      deployment::test::MaterializeMaintainedInterruptDeployment(
          copy.root(),
          deployment::parse_strict_json_model_yaml(
              R"({"interrupt_rules":[]})")
              .root());
  ASSERT_NE(materialized.bundle, nullptr);
  const detail::PreparedCatalogSource catalog(materialized.catalog_artifacts);
  for (const std::string_view id : {"execution.interrupt.resource_scoped",
                                    "execution.interrupt.contact_rule"}) {
    const auto *definition = core::find_builtin_capability_definition(id);
    ASSERT_NE(definition, nullptr);
    const core::ProgramCapabilityRequirementDTO requirement{
        core::CapabilityId(std::string(id)),
        core::CapabilityDefinitionRevision(std::string(definition->capability_definition_revision)),
        core::ProgramCapabilityDisposition::kRequired};
    EXPECT_TRUE(deployment::probe_program_cell_capability(
        requirement, *materialized.bundle, catalog)) << id;
    const auto &rows = materialized.bundle->value().capability_provider_bindings;
    EXPECT_EQ(std::count_if(rows.begin(), rows.end(), [&](const auto &row) {
      return row.capability_id.value() == id &&
             row.provider_manifest_id.value() == "manyforge.provider.execution_core" &&
             row.scope == core::CapabilityScope::kCellGlobal;
    }), 1);
  }

  // An empty cell is infrastructure-only: it carries no capability or
  // provider rows at all.
  const auto empty = MaterializeEmptyCell(copy.root());
  ASSERT_NE(empty.bundle, nullptr);
  EXPECT_TRUE(empty.bundle->value().capability_provider_bindings.empty());
}

// The two cell-global native-projection bindings need a planning group of a
// selected command target. A grouped arm keeps both; so does a grouped tool
// alone (the Lite gripper's target names the arm model's gripper group).
std::ptrdiff_t CellGlobalBindings(
    const detail::PreparedActivationMaterialization &value, std::string_view id) {
  const auto &rows = value.bundle->value().capability_provider_bindings;
  return std::count_if(rows.begin(), rows.end(), [&](const auto &row) {
    return row.scope == core::CapabilityScope::kCellGlobal &&
           row.capability_id.value() == id;
  });
}

TEST(ActivationCatalogPresence, GroupedArmKeepsBothNativeProjectionBindings) {
  const CatalogCopy copy("projection_grouped_arm");
  const auto arm = deployment::test::MaterializeMaintainedInterruptDeployment(
      copy.root(), deployment::parse_strict_json_model_yaml(R"({"interrupt_rules":[]})").root());
  ASSERT_NE(arm.bundle, nullptr);
  EXPECT_EQ(CellGlobalBindings(arm, "collision.query.detailed"), 1);
  EXPECT_EQ(CellGlobalBindings(arm, "collision.query.pre_execution"), 1);
}

// The arm (and the rows that own it) is removed; the gripper stays with its
// own model group. The arm carried the execution unit's three scalars
// (planner_rng_seed, execution_tick_hz, collision_monitor_period_ms), so the
// mapper copies them onto the gripper's runtime_configuration as Composer does
// for an unmounted ros2_control row. Not built or run when prepared.
TEST(ActivationCatalogPresence, GroupedToolAloneKeepsBothNativeProjectionBindings) {
  const CatalogCopy copy("projection_grouped_tool");
  const auto tool_only = [](deployment::CanonicalValue::Object &authored) {
    const auto drop = [](const auto &id) {
      return id == "lite6" || id == "lite6_robot" ||
             id == "lite6_robot_controller_io" || id == "lite6_robot_tool_io";
    };
    for (auto &[name, value] : authored) {
      if (name == "attachments")
        value = deployment::CanonicalValue(deployment::CanonicalValue::Array{});
      if (name != "components") continue;
      deployment::CanonicalValue::Array kept;
      for (const auto &row : value.as_array()) {
        const auto id = row.find_object_member("component_id")->as_string();
        if (drop(id)) continue;
        if (id != "lite_gripper") {
          kept.push_back(row);
          continue;
        }
        auto fields = row.as_object();
        for (auto &[field, field_value] : fields) {
          if (field != "configuration") continue;
          auto configuration = field_value.as_object();
          for (auto &[member, member_value] : configuration) {
            if (member != "runtime_configuration") continue;
            auto runtime = member_value.as_object();
            runtime.emplace_back("collision_monitor_period_ms",
                                 deployment::CanonicalValue(50.0));
            runtime.emplace_back("execution_tick_hz",
                                 deployment::CanonicalValue(100.0));
            runtime.emplace_back("planner_rng_seed",
                                 deployment::CanonicalValue(12345.0));
            member_value = deployment::CanonicalValue(std::move(runtime));
          }
          field_value = deployment::CanonicalValue(std::move(configuration));
        }
        fields.emplace_back(
            "root_pose_in_cell",
            deployment::parse_strict_json_model_yaml(
                R"({"position_m":[0.0,0.0,0.0],"orientation_xyzw":[0.0,0.0,0.0,1.0]})")
                .root());
        kept.push_back(deployment::CanonicalValue(std::move(fields)));
      }
      value = deployment::CanonicalValue(std::move(kept));
    }
  };
  const auto tool = deployment::test::MaterializeMaintainedInterruptDeployment(
      copy.root(), deployment::parse_strict_json_model_yaml(R"({"interrupt_rules":[]})").root(),
      "examples/mock_lite6_pick_and_place.scenario", +tool_only);
  ASSERT_NE(tool.bundle, nullptr);
  EXPECT_EQ(CellGlobalBindings(tool, "collision.query.detailed"), 1);
  EXPECT_EQ(CellGlobalBindings(tool, "collision.query.pre_execution"), 1);
  // The runtime unit decodes (all three scalars are required on decode).
  const auto &units = tool.bundle->value().cell_graph.runtime_units;
  ASSERT_EQ(units.size(), 1U);
  EXPECT_NO_THROW((void)deployment::ros2_control_execution_runtime_contract::
                      require_configuration(*tool.bundle, units.front().runtime_unit_id));
}

// The arm's motion binding carries its runtime-scale qualification exactly
// when its lane row declares `runtime_scale: supported` (the maintained Lite6
// declares it; an adapter may declare `unsupported`).
std::size_t ArmScaleQualifications(const detail::PreparedActivationMaterialization &value) {
  const auto &bindings = value.bundle->value().cell_graph.control_bindings;
  const auto arm = std::find_if(bindings.begin(), bindings.end(), [](const auto &row) {
    return row.command_target_id.value() == "arm" &&
           row.capability_id.value() == "execution.trajectory.execute";
  });
  if (arm == bindings.end()) throw std::logic_error("maintained Lite6 has no arm motion binding");
  return arm->runtime_scale_route_qualifications.size();
}

void DeclareRuntimeScaleUnsupported(std::vector<detail::ActivationComponentProfile> &profiles) {
  for (auto &profile : profiles) {
    if (!profile.lane_row || profile.lane_row->find_object_member("runtime_scale") == nullptr)
      continue;
    auto row = profile.lane_row->as_object();
    for (auto &[key, value] : row)
      if (key == "runtime_scale") value = CanonicalValue("unsupported");
    profile.lane_row = CanonicalValue(std::move(row));
  }
}

TEST(ActivationCatalogPresence, ArmScaleQualificationFollowsTheLaneRowDeclaration) {
  const auto rules = deployment::parse_strict_json_model_yaml(R"({"interrupt_rules":[]})").root();
  const CatalogCopy supported("runtime_scale_supported");
  const auto declared =
      deployment::test::MaterializeMaintainedInterruptDeployment(supported.root(), rules);
  ASSERT_NE(declared.bundle, nullptr);
  EXPECT_EQ(ArmScaleQualifications(declared), 1U);

  const CatalogCopy unsupported("runtime_scale_unsupported");
  const auto omitted = deployment::test::MaterializeMaintainedInterruptDeployment(
      unsupported.root(), rules, "examples/mock_lite6_pick_and_place.scenario", nullptr,
      &DeclareRuntimeScaleUnsupported);
  ASSERT_NE(omitted.bundle, nullptr);
  EXPECT_EQ(ArmScaleQualifications(omitted), 0U);
}

constexpr std::string_view kRos2ControlManifest =
    "manyforge.provider.ros2_control.json";

TEST(ActivationCatalogPresence, AcceptsAnExtraCapabilityDefinitionSource) {
  const CatalogCopy copy("extra_capability");
  // A built-in target capability the maintained catalog does not carry yet.
  const auto extra = std::find_if(
      core::kBuiltinCapabilityDefinitionRegistry.begin(),
      core::kBuiltinCapabilityDefinitionRegistry.end(),
      [&copy](const auto &descriptor) {
        return descriptor.scope == core::CapabilityScope::kTargetBinding &&
               !descriptor.requirement_parameters_schema_ref.has_value() &&
               !fs::exists(copy.catalog("capability_definition") /
                           (std::string(descriptor.capability_id) + ".json"));
      });
  ASSERT_NE(extra, core::kBuiltinCapabilityDefinitionRegistry.end());
  Write(copy.catalog("capability_definition") /
            (std::string(extra->capability_id) + ".json"),
        deployment::canonical_json(CanonicalValue(CanonicalValue::Object{
            {"api_version",
             CanonicalValue(std::string(core::kCapabilityDefinitionApiVersion))},
            {"capability_definition_revision",
             CanonicalValue(std::string(extra->capability_definition_revision))},
            {"capability_id", CanonicalValue(std::string(extra->capability_id))},
            {"provider_binding_kind",
             CanonicalValue(
                 std::string(core::to_string(extra->provider_binding_kind)))},
            {"scope", CanonicalValue(std::string(core::to_string(extra->scope)))},
        })));

  const auto materialized = MaterializeEmptyCell(copy.root());
  EXPECT_NE(materialized.bundle, nullptr);
}

TEST(ActivationCatalogPresence, AcceptsAnExtraProviderManifestAndExtraOffer) {
  const CatalogCopy copy("extra_offer");
  const auto manifests = copy.catalog("provider_manifest");
  // An extra (unselected) provider manifest record.
  RewriteProviderManifest(
      manifests / "manyforge.provider.io_signals.json",
      manifests / "manyforge.provider.presence_extra.json",
      [](CanonicalValue::Object &members) {
        MutableMember(members, "provider_manifest_id") =
            CanonicalValue("manyforge.provider.presence_extra");
      });
  // An extra offer on a required lifecycle provider.
  RewriteProviderManifest(
      manifests / std::string(kRos2ControlManifest),
      manifests / std::string(kRos2ControlManifest),
      [](CanonicalValue::Object &members) {
        const auto *named = core::find_builtin_capability_definition(
            "planning.motion.named_target");
        ASSERT_NE(named, nullptr);
        auto offers = MutableMember(members, "offered_capabilities").as_array();
        ASSERT_TRUE(std::none_of(offers.begin(), offers.end(), [](const auto &row) {
          return row.find_object_member("capability_id")->as_string() ==
                 "planning.motion.named_target";
        }));
        offers.emplace_back(CanonicalValue::Object{
            {"capability_definition_revision",
             CanonicalValue(std::string(named->capability_definition_revision))},
            {"capability_id", CanonicalValue("planning.motion.named_target")},
            {"required_endpoint_role_ids",
             CanonicalValue(CanonicalValue::Array{})},
        });
        std::sort(offers.begin(), offers.end(),
                  [](const auto &left, const auto &right) {
                    return left.find_object_member("capability_id")->as_string() <
                           right.find_object_member("capability_id")->as_string();
                  });
        MutableMember(members, "offered_capabilities") =
            CanonicalValue(std::move(offers));
      });

  const auto materialized = MaterializeEmptyCell(copy.root());
  EXPECT_NE(materialized.bundle, nullptr);
}

TEST(ActivationCatalogPresence, RefusesALifecycleProviderWithoutItsStopContract) {
  const CatalogCopy copy("missing_stop_role");
  const auto manifest =
      copy.catalog("provider_manifest") / std::string(kRos2ControlManifest);
  RewriteProviderManifest(
      manifest, manifest, [](CanonicalValue::Object &members) {
        auto contracts = MutableMember(members, "provider_contracts").as_array();
        const auto before = contracts.size();
        std::erase_if(contracts, [](const auto &row) {
          return row.find_object_member("provider_contract_ref")
                     ->find_object_member("provider_contract_role_id")
                     ->as_string() == "stop_contract";
        });
        ASSERT_EQ(contracts.size() + 1U, before);
        MutableMember(members, "provider_contracts") =
            CanonicalValue(std::move(contracts));
      });

  try {
    (void)MaterializeEmptyCell(copy.root());
    FAIL() << "a lifecycle provider without its Stop contract was admitted";
  } catch (const core::ProblemError &error) {
    EXPECT_EQ(error.problem().path, "maintained.provider_manifest");
    EXPECT_EQ(error.problem().problem, core::ProblemKind::invalid_value);
  }
}

} // namespace
