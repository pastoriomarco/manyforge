#include <algorithm>
#include <array>
#include <manyforge_deployment/build_manifest.hpp>
#include <manyforge_deployment/canonical_empty_admission.hpp>
#include <manyforge_deployment/prepared_activation_repository.hpp>
#include <manyforge_deployment/program_binding.hpp>
#include <manyforge_deployment/program_binding_compiler.hpp>
#include <manyforge_deployment/program_binding_outcome.hpp>
#include <manyforge_deployment/program_contract.hpp>
#include <manyforge_deployment/retained_bundle.hpp>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "build_manifest_internal.hpp"
#include "canonical_empty_admission_internal.hpp"
#include "maintained_activation_fixture.hpp"
#include "program_root_fixture.hpp"

namespace {

namespace core = manyforge::core;
namespace deployment = manyforge::deployment;
namespace detail = manyforge::deployment::detail;
using deployment::CanonicalValue;
using deployment::test::maintained_activation_fixture_detail::Member;
using deployment::test::maintained_activation_fixture_detail::Read;
using deployment::test::maintained_activation_fixture_detail::With;

/// One example Scenario cell and the exact command target used in its Program.
struct Profile final {
  std::string_view scenario;
  void (*authored_mapper)(CanonicalValue::Object &);
  std::string_view component_id;
  std::string_view command_target_id;
  bool initial_scene;
};

/// A cell holding only one of the Scenario's tools, placed in the cell
/// instead of mounted: every other component, mount and assistant goes.
void KeepOnlyTool(CanonicalValue::Object &root, const std::string_view tool) {
  // The cell-wide execution settings the removed robot carried (the
  // compiler requires them on the runtime unit; Composer fills them per robot).
  constexpr std::array<std::string_view, 3> kCellSettings{
      "execution_tick_hz", "collision_monitor_period_ms", "planner_rng_seed"};
  CanonicalValue::Object cell_settings;
  for (const auto &[name, value] : root) {
    if (name != "components") continue;
    for (const auto &row : value.as_array()) {
      const auto *configuration = row.find_object_member("configuration");
      const auto *runtime = configuration == nullptr
                                ? nullptr
                                : configuration->find_object_member("runtime_configuration");
      if (runtime == nullptr || !runtime->is_object()) continue;
      for (const auto &[key, setting] : runtime->as_object())
        if (std::find(kCellSettings.begin(), kCellSettings.end(), key) != kCellSettings.end())
          cell_settings.emplace_back(key, setting);
      if (!cell_settings.empty()) break;
    }
  }
  // The tool-only cell has no assistant.
  std::erase_if(root, [](const auto &member) {
    return member.first == "assistant_model_components";
  });
  for (auto &[name, value] : root) {
    if (name == "attachments") {
      value = CanonicalValue(CanonicalValue::Array{});
    } else if (name == "assistant_profile_id") {
      value = CanonicalValue(nullptr);
    } else if (name == "components") {
      CanonicalValue::Array kept;
      for (const auto &row : value.as_array()) {
        if (Member(row, "component_id").as_string() != tool) continue;
        auto placed = With(row, "root_pose_in_cell",
                           deployment::parse_strict_json_model_yaml(
                               R"({"position_m":[0.0,0.0,0.0],"orientation_xyzw":[0.0,0.0,0.0,1.0]})")
                               .root());
        auto configuration = Member(placed, "configuration").as_object();
        for (auto &[key, field] : configuration) {
          if (key != "runtime_configuration") continue;
          auto runtime = field.as_object();
          for (const auto &[setting, setting_value] : cell_settings)
            if (std::none_of(runtime.begin(), runtime.end(),
                             [&](const auto &member) { return member.first == setting; }))
              runtime.emplace_back(setting, setting_value);
          field = CanonicalValue(std::move(runtime));
        }
        kept.push_back(With(placed, "configuration", CanonicalValue(std::move(configuration))));
      }
      value = CanonicalValue(std::move(kept));
    }
  }
}
void KeepOnlyLiteGripper(CanonicalValue::Object &root) {
  KeepOnlyTool(root, "lite_gripper");
}
void KeepOnlyRobotiq(CanonicalValue::Object &root) {
  KeepOnlyTool(root, "robotiq_2f_85");
}

void AddSceneObservers(CanonicalValue::Object &root) {
  const auto authored = deployment::parse_strict_json_model_yaml(R"({
    "components": [
      {
        "component_id": "pose_observer", "component_profile_id": "pose_source_v0",
        "target_settings": {},
        "configuration": {"runtime_kind": "pose_source", "runtime_configuration": {
          "stream_budget_ns": 1000000000,
          "simulation": {"poll_period_ms": 250, "source_coordinate_frame_id": "universe", "target_frame_id": "universe"},
          "robot_overlay": {"robot_component_id": "lite6_robot", "joint_state": {
            "topic": "/scene_observer_process_test/joint_states",
            "required_joint_names": ["joint1", "joint2", "joint3", "joint4", "joint5", "joint6"]
          }}
        }}
      },
      {
        "component_id": "pose_planning_observer", "component_profile_id": "pose_source_v0",
        "target_settings": {},
        "configuration": {"runtime_kind": "pose_source", "runtime_configuration": {
          "stream_budget_ns": 1000000000,
          "simulation": {"poll_period_ms": 250, "source_coordinate_frame_id": "universe", "target_frame_id": "universe"}
        }}
      },
      {
        "component_id": "pose_writer", "component_profile_id": "pose_source_v0",
        "target_settings": {},
        "configuration": {"runtime_kind": "pose_source", "runtime_configuration": {
          "stream_budget_ns": 1000000000,
          "simulation": {"poll_period_ms": 250, "source_coordinate_frame_id": "universe", "target_frame_id": "universe"}
        }}
      }
    ],
    "scene_pose_sources": [
      {"source_id": "pose_observer", "scene_resource_id": "registration-box", "apply_policy": "observe_only",
       "source_key": {"simulation_entity": {"entity": "/registration-box", "source_header_frame_id": "universe"}}},
      {"source_id": "pose_planning_observer", "scene_resource_id": "scene-process-box", "apply_policy": "observe_only",
       "source_key": {"simulation_entity": {"entity": "/box", "source_header_frame_id": "universe"}}},
      {"source_id": "pose_writer", "scene_resource_id": "scene_object", "apply_policy": "continuous",
       "source_key": {"simulation_entity": {"entity": "/scene_object", "source_header_frame_id": "universe"}}}
    ]
  })").root();
  const auto &additional_components = Member(authored, "components").as_array();
  for (auto &[name, value] : root) {
    if (name == "components") {
      auto components = value.as_array();
      components.insert(components.end(), additional_components.begin(), additional_components.end());
      value = CanonicalValue(std::move(components));
    } else if (name == "policies") {
      value = With(value, "scene_pose_sources", Member(authored, "scene_pose_sources"));
    }
  }
}

constexpr std::string_view kUsage =
    "usage: generate_manager_apply_package --package-root <path> "
    "--metadata <path> --profile ros2-control|assistant-ros2-control|"
    "assistant-ros2-control-stoppable-motion|"
    "gripper-pneumatic-commanded|gripper-only-robotiq-position|scene-observers";

/// The profile whose Program's one joint move runs long enough to be stopped:
/// the assistant-ros2-control cell with that Program instead of the probe.
constexpr std::string_view kStoppableMotionProfile =
    "assistant-ros2-control-stoppable-motion";

[[nodiscard]] Profile SelectProfile(const std::string_view name) {
  // The Lite 6 robot controller (owner `lite6`, arm member `lite6_robot`) with its
  // mounted pneumatic Lite gripper.
  if (name == "ros2-control")
    return {"examples/mock_lite6_pick_and_place.scenario", nullptr, "lite6_robot", "arm", true};
  if (name == "scene-observers")
    return {"examples/mock_lite6_pick_and_place.scenario", AddSceneObservers, "lite6_robot", "arm", false};
  // The UR10e + Robotiq 2F-140 cell with its scene-authoring assistant.
  if (name == "assistant-ros2-control" || name == kStoppableMotionProfile)
    return {"examples/mock_ur10e_assistant_scene_authoring.scenario", nullptr, "ur10e_robot", "arm", false};
  // The Lite gripper alone: pneumatic, commanded output, with feedback.
  if (name == "gripper-pneumatic-commanded")
    return {"examples/mock_lite6_pick_and_place.scenario", KeepOnlyLiteGripper, "lite_gripper", "gripper", false};
  // The Robotiq 2F-85 alone: a Position gripper with no arm.
  if (name == "gripper-only-robotiq-position")
    return {"examples/mock_ur5_semantic_object_pick.scenario", KeepOnlyRobotiq, "robotiq_2f_85", "gripper", false};
  throw std::invalid_argument(std::string(kUsage));
}

/// Store everything one materialized activation produced, including its
/// cell-scoped canonical-empty predecessor when one was prepared.
void Publish(const std::filesystem::path &package_root,
             const detail::PreparedActivationMaterialization &result) {
  deployment::FilesystemCatalogArtifactStore catalogs(package_root);
  for (const auto &artifact : result.catalog_artifacts)
    static_cast<void>(catalogs.put_if_absent(
        artifact.content_addressed_store_key, artifact.content_digest,
        artifact.bytes));
  deployment::FilesystemRawArtifactStore raw(package_root);
  for (const auto &artifact : result.raw_artifacts)
    static_cast<void>(raw.put_if_absent(artifact.bytes));
  deployment::FilesystemRetainedBundleRepository bundles(package_root);
  static_cast<void>(bundles.put_if_absent(result.bundle));
  if (result.canonical_empty_bundle != nullptr)
    static_cast<void>(bundles.put_if_absent(result.canonical_empty_bundle));
}

struct ProgramPublication final {
  core::ProgramBindingId binding_id;
  core::ProgramRevision program_revision;
  std::shared_ptr<const deployment::ProgramBindingContract> program;
};

/// The UR10e arm's one slow joint move: the shoulder pan from its start
/// position (the Scenario's initial joint positions) through 1.5 rad at 5 %
/// velocity and acceleration, no automatic retry. It runs for many seconds in
/// the Mock lane, so a test can stop it while it executes.
[[nodiscard]] CanonicalValue StoppableJointMove(const Profile &profile) {
  using V = CanonicalValue;
  const auto joint = [](const std::string_view name, const double position) {
    return V(V::Object{{"joint_name", V(std::string(name))},
                       {"position_rad", V(position)}});
  };
  return V(V::Object{
      {"node_id", V("motion.move_to_joint_target")},
      {"instance_id", V("stoppable_joint_move")},
      {"parameters",
       V(V::Object{
           {"target", V(V::Object{{"component_id", V(std::string(profile.component_id))},
                                  {"command_target_id",
                                   V(std::string(profile.command_target_id))}})},
           {"base_frame", V(V::Object{{"component_id", V(std::string(profile.component_id))},
                                      {"frame_id", V("base")}})},
           {"goal", V(V::Array{joint("shoulder_pan_joint", 1.5),
                               joint("shoulder_lift_joint", -1.57),
                               joint("elbow_joint", 1.57),
                               joint("wrist_1_joint", -1.57),
                               joint("wrist_2_joint", -1.57),
                               joint("wrist_3_joint", 0.0)})},
           {"velocity_scale", V(0.05)},
           {"acceleration_scale", V(0.05)},
           {"execution_timeout_s", V(120.0)},
           {"automatic_retries", V(0.0)}})},
      {"children", V(V::Array{})}});
}

/// A timer-first Program that retains the exact v3 target/frame test inputs.
/// The fallback succeeds on the timer and never executes the following node.
/// With `stoppable_motion`, a sequence of the one slow joint move instead.
[[nodiscard]] ProgramPublication PublishProgram(
    const std::filesystem::path &package_root,
    const detail::PreparedActivationMaterialization &physical,
    const Profile &profile, const bool stoppable_motion) {
  using V = CanonicalValue;
  deployment::test::ProgramOptions options;
  options.catalog_content_version =
      physical.bundle->value().catalogs.node_environment.content_version;
  auto authored = deployment::test::make_program_root(options);
  const V target(V::Object{{"component_id", V(std::string(profile.component_id))},
                           {"command_target_id", V(std::string(profile.command_target_id))}});
  V::Object selected_parameters{{"target", target}};
  const bool arm = profile.command_target_id == "arm";
  if (arm) {
    const V base(V::Object{{"component_id", V(std::string(profile.component_id))},
                            {"frame_id", V("base")}});
    const V flange(V::Object{{"component_id", V(std::string(profile.component_id))},
                              {"frame_id", V("flange")}});
    selected_parameters.emplace_back("base_frame", base);
    selected_parameters.emplace_back("goal", V(V::Object{
        {"frame_ref", V(V::Object{{"kind", V("target_frame")}, {"frame", flange}})},
        {"position_m", V(V::Array{V(0.0), V(0.0), V(0.0)})},
        {"orientation", V(V::Object{{"xyzw", V(V::Array{V(0.0), V(0.0), V(0.0), V(1.0)})}})}}));
  } else {
    selected_parameters.emplace_back("expected_state", V("idle"));
  }
  const V selected(V::Object{
      {"node_id", V(arm ? "motion.move_to_pose" : "gripper.check_status")},
      {"instance_id", V("retained_target_probe")},
      {"parameters", V(std::move(selected_parameters))}, {"children", V(V::Array{})}});
  const auto timer = deployment::parse_strict_json_model_yaml(
      R"({"node_id":"timer","instance_id":"apply_fixture_timer","parameters":{"duration_s":0.001},"children":[]})").root();
  authored = With(std::move(authored), "tree",
                  stoppable_motion
                      ? V(V::Object{{"node_id", V("sequence")},
                                    {"instance_id", V("stoppable_motion_root")},
                                    {"parameters", V(V::Object{})},
                                    {"children", V(V::Array{StoppableJointMove(profile)})}})
                      : V(V::Object{{"node_id", V("fallback")},
                                    {"instance_id", V("apply_fixture_root")},
                                    {"parameters", V(V::Object{})},
                                    {"children", V(V::Array{timer, selected})}}));
  if (profile.initial_scene) {
    // Apply never loads a Program's scene; the marker proves it stays out.
    authored = With(std::move(authored), "scene",
                    deployment::parse_strict_json_model_yaml(R"([
        {"scene_resource_id":"apply_fixture_marker",
         "shape":{"type":"box","box_dimensions_m":[0.1,0.1,0.1]},
         "pose":{"frame_ref":{"kind":"cell_frame"},
                 "position_m":[3.0,0.0,0.0],
                 "orientation":{"xyzw":[0.0,0.0,0.0,1.0]}}}])")
                        .root());
  }
  authored = deployment::test::with_program_revision(
      deployment::normalize_program_authoring(authored));
  deployment::FilesystemCatalogArtifactStore catalogs(package_root);
  const auto program = deployment::verify_program_binding_contract(
      deployment::canonical_json(authored), *physical.bundle, physical.model_map, catalogs);
  const auto binding = deployment::compile_program_binding(
      *program, *physical.bundle, *physical.model_map, catalogs);
  const core::ProgramTargetReferenceDTO expected_target{
      core::ControllableComponentId(std::string(profile.component_id)),
      core::CommandTargetId(std::string(profile.command_target_id))};
  if (std::none_of(binding->value().target_bindings.begin(),
                   binding->value().target_bindings.end(), [&](const auto &row) {
                     return row.target == expected_target;
                   }))
    throw std::logic_error("fixture binding lost its exact authored target");
  if (arm)
    for (const auto *id : {"base", "flange"}) {
      // The joint move states only its base frame.
      if (stoppable_motion && std::string_view(id) == "flange") continue;
      const core::ProgramFrameReferenceDTO frame{expected_target.component_id,
                                                  core::FrameRoleId(id)};
      if (std::none_of(binding->value().frame_bindings.begin(),
                       binding->value().frame_bindings.end(), [&](const auto &row) {
                         return row.reference == frame;
                       }))
        throw std::logic_error("fixture binding lost an authored arm frame");
    }
  static_cast<void>(deployment::FilesystemProgramRepository(package_root)
                        .put_if_absent(program, *physical.bundle));
  static_cast<void>(
      deployment::FilesystemProgramBindingRepository(package_root)
          .put_if_absent(binding, *physical.bundle, *physical.model_map,
                         catalogs));
  return {binding->program_binding_id(), program->value().program_revision, program};
}

/// Publish one real prepared activation of the physical cell per Scenario ID
/// the process tests submit, and return their Apply summaries by Scenario ID.
/// The Manager admits only stored, reverified prepared values.
[[nodiscard]] CanonicalValue PublishPreparedActivations(
    const std::filesystem::path &package_root,
    const detail::PreparedActivationMaterialization &physical,
    const ProgramPublication &program) {
  deployment::FilesystemCatalogArtifactStore catalogs(package_root);
  deployment::FilesystemRawArtifactStore raw_artifacts(package_root);
  const deployment::FilesystemPreparedActivationRepository repository(
      package_root);
  CanonicalValue::Object summaries;
  for (const std::string_view scenario_id :
       {"assistant_native_process_fixture", "program_apply_fixture"}) {
    const auto prepared = deployment::assemble_prepared_activation(
        deployment::PreparedActivationAssemblyInput{
            deployment::PreparedScenarioOrigin{
                std::string(scenario_id),
                core::ContentDigest("sha256:" + std::string(64U, 'e')),
                "/fixtures/" + std::string(scenario_id) + ".scenario"},
            core::ContentDigest("sha256:" + std::string(64U, '2')),
            "optional",
        },
        *physical.bundle, *physical.model_map, *program.program,
        catalogs, raw_artifacts);
    static_cast<void>(repository.put_if_absent(prepared));
    CanonicalValue::Object summary;
    for (const auto &[name, value] : prepared.normalized_root().as_object()) {
      if (name != "activation_payload") summary.emplace_back(name, value);
    }
    summaries.emplace_back(std::string(scenario_id),
                           CanonicalValue(std::move(summary)));
  }
  return CanonicalValue(std::move(summaries));
}

void WriteMetadata(
    const std::filesystem::path &path,
    const deployment::CanonicalEmptyRetainedBundleAdmission &admission,
    const std::filesystem::path &admission_filename,
    const deployment::RetainedBundle &close,
    const deployment::RetainedBundle &physical,
    const ProgramPublication &program, CanonicalValue prepared_activations) {
  using V = CanonicalValue;
  const auto bytes = deployment::canonical_json(V(V::Object{
      {"admission_filename", V(admission_filename.string())},
      {"cell_id", V(admission.cell_id().value())},
      // Close: the Apply of the empty intent, compiled the normal way.
      {"close_deployment_revision", V(close.value().deployment_revision.value())},
      {"close_retained_bundle_id", V(close.retained_bundle_id().value())},
      {"physical_candidate_retained_bundle_id",
       V(physical.retained_bundle_id().value())},
      {"physical_deployment_revision",
       V(physical.value().deployment_revision.value())},
      {"physical_graph_revision",
       V(physical.value().cell_graph.graph_revision.value())},
      {"predecessor_graph_revision", V(admission.graph_revision().value())},
      {"predecessor_retained_bundle_id",
       V(admission.retained_bundle_id().value())},
      {"prepared_activations", std::move(prepared_activations)},
      {"program_binding_id", V(program.binding_id.value())},
      {"program_revision", V(program.program_revision.value())},
  }));
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  if (!stream) {
    throw std::runtime_error("cannot create Manager Apply fixture metadata");
  }
  stream << bytes;
  stream.flush();
  if (!stream) {
    throw std::runtime_error("cannot persist Manager Apply fixture metadata");
  }
}

} // namespace

int main(int argc, char **argv) {
  try {
    if (argc != 7 || std::string_view(argv[1]) != "--package-root" ||
        std::string_view(argv[3]) != "--metadata" ||
        std::string_view(argv[5]) != "--profile") {
      throw std::invalid_argument(std::string(kUsage));
    }
    const std::filesystem::path package_root(argv[2]);
    const std::filesystem::path metadata_path(argv[4]);
    const auto profile = SelectProfile(argv[6]);
    const bool stoppable_motion =
        std::string_view(argv[6]) == kStoppableMotionProfile;
    std::filesystem::create_directories(package_root);
    const std::filesystem::path workspace(MANYFORGE_WORKSPACE_ROOT);

    // The physical cell: the example Scenario through the normal activation
    // qualifier and materializer.
    const auto physical =
        deployment::test::MaterializeMaintainedInterruptDeployment(
            package_root, CanonicalValue(CanonicalValue::Object{}),
            profile.scenario, profile.authored_mapper);
    const auto &cell_id = physical.bundle->value().cell_graph.cell_id;

    // Close is an Apply of the empty intent (the built-in Untitled Scenario)
    // in the same cell. Its preparation also yields the cell-scoped
    // canonical-empty predecessor the Manager starts from.
    const auto empty_intent = detail::parse_activation_deployment_intent(
        deployment::parse_strict_json_model_yaml(
            Read(workspace / "manyforge_composer/backend/resources/"
                             "Untitled.scenario/deployment.yaml"))
            .root(),
        {});
    const auto close = detail::materialize_prepared_activation(
        workspace, {}, empty_intent, cell_id, {},
        /*prepare_canonical_empty=*/true);
    Publish(package_root, close);
    // The package verifier reads the persisted build authorities before it
    // admits the empty predecessor.
    deployment::FilesystemBuildManifestRepository manifests(package_root);
    static_cast<void>(
        detail::BuildQualifiedRetentionAuthority::qualify_persisted(manifests));
    const auto admission_filename =
        deployment::cell_scoped_canonical_empty_admission_filename(cell_id);
    const auto admission = detail::publish_cell_scoped_canonical_empty_admission(
        package_root, admission_filename, *close.canonical_empty_bundle);

    const auto program =
        PublishProgram(package_root, physical, profile, stoppable_motion);
    WriteMetadata(metadata_path, admission, admission_filename, *close.bundle,
                  *physical.bundle, program,
                  PublishPreparedActivations(package_root, physical, program));
    return 0;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
