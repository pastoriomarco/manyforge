#include <manyforge_core/testing/heap_resource_addressed_kernel.hpp>
#include <manyforge_core/testing/request_key_fixture.hpp>

#include <gtest/gtest.h>
#include <sqlite3.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <manyforge_core/resource_addressed_execution_kernel.hpp>
#include <manyforge_core/sqlite_operation_journal.hpp>
#include <manyforge_core/time/fake_clock.hpp>
#include <manyforge_core/time/manual_scheduler.hpp>
#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_deployment/build_manifest.hpp>
#include <manyforge_deployment/apply_affected_scope.hpp>
#include <manyforge_deployment/apply_component_delta.hpp>
#include <manyforge_deployment/io_signal_catalog.hpp>
#include <manyforge_deployment/retained_bundle.hpp>
#include <manyforge_deployment/ros2_control_execution_runtime_contract.hpp>
#include <manyforge_persistence/sqlite_record_writer.hpp>
#include <memory>
#include <mutex>
#include <set>
#include <manyforge_scene/logical_scene_owner.hpp>
#include <manyforge_scene/logical_scene_value_codec.hpp>
#include <manyforge_core/ports/iplanner_scene_projection.hpp>
#include <manyforge_core/logical_scene_identity.hpp>
#include <manyforge_core/types/native_projection_capability.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "manyforge_component_manager/manager_apply_fence_release_coordinator.hpp"
#include "manyforge_component_manager/manager_named_apply_coordinator.hpp"
#include "manyforge_component_manager/manager_runtime_convergence_coordinator.hpp"
#include "manyforge_component_manager/manager_selected_bundle_transition_coordinator.hpp"
#include "manyforge_component_manager/manager_selected_runtime_composition_coordinator.hpp"
#include "manyforge_component_manager/retained_execution_host_unit_adapter.hpp"
#include "gripper_only_retention_fixture.hpp"
#include "lite6_controllable_retention_fixture.hpp"
#include "runtime_only_retention_fixture.hpp"
#include "canonical_empty_admission_internal.hpp"

namespace manyforge::component_manager {
namespace {

using namespace manyforge::core;

constexpr std::string_view kDigestOne =
    "sha256:1111111111111111111111111111111111111111111111111111111111111111";
constexpr std::string_view kDigestTwo =
    "sha256:2222222222222222222222222222222222222222222222222222222222222222";
constexpr std::string_view kSceneId =
    "sha256:3333333333333333333333333333333333333333333333333333333333333333";

class ScopedPackageRoot final {
public:
  ScopedPackageRoot() {
    auto pattern = (std::filesystem::temp_directory_path() /
                    "manyforge-runtime-convergence-test-XXXXXX")
                       .string();
    buffer_.assign(pattern.begin(), pattern.end());
    buffer_.push_back('\0');
    const auto *created = mkdtemp(buffer_.data());
    if (created == nullptr) {
      throw std::runtime_error("runtime-convergence fixture mkdtemp failed");
    }
    path_ = created;
  }

  ~ScopedPackageRoot() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  [[nodiscard]] const std::filesystem::path &path() const noexcept {
    return path_;
  }

private:
  std::vector<char> buffer_;
  std::filesystem::path path_;
};

struct RuntimePackage final {
  std::shared_ptr<const deployment::RetainedBundle> bundle;
  std::unique_ptr<deployment::FilesystemVerifiedRetainedBundleSource>
      bundle_source;
  std::unique_ptr<deployment::FilesystemVerifiedRetainedProductArtifactSource>
      artifact_source;
};

class RefusingBundleReloadSource final
    : public deployment::IVerifiedRetainedBundleSource {
public:
  explicit RefusingBundleReloadSource(
      const deployment::IVerifiedRetainedBundleSource &source)
      : source_(source) {}

  [[nodiscard]] std::shared_ptr<const deployment::RetainedBundle>
  get_verified(const RetainedBundleId &id) const override {
    ++read_calls;
    if (refuse_reads) {
      throw std::runtime_error("accepted bundle was reloaded");
    }
    return source_.get_verified(id);
  }

  mutable int read_calls{0};
  bool refuse_reads{false};

private:
  const deployment::IVerifiedRetainedBundleSource &source_;
};

[[nodiscard]] RuntimePackage
MaterializeRuntimePackage(const std::filesystem::path &root,
                          const bool empty_runtime = false) {
  auto fixture = [&] {
    if (!empty_runtime) {
      return deployment::test::make_runtime_only_retention_fixture();
    }
    auto profile = deployment::test::qualify_runtime_only_profile();
    const std::string graph =
        "{\"runtime_units\":[],\"model_instances\":[],"
        "\"controllable_components\":[],\"control_domains\":[],"
        "\"control_bindings\":[],\"component_attachments\":[]}";
    auto deployment = deployment::compute_deployment_artifact_revision(
        deployment::parse_strict_json_model_yaml(
            deployment::test::runtime_only_deployment_document(
                profile, graph, "{\"records\":[]}")),
        std::span<const deployment::QualifiedRuntimeProfile>{});
    const auto composition = deployment::compose_cell_occurrences(
        deployment.graph(),
        std::span<const deployment::SourceVerifiedModelAsset>{},
        std::span<const deployment::QualifiedComponentType>{});
    const auto selected_overlay =
        deployment::select_site_overlay_for_deployment(
            deployment.applicability_inputs().value().site_overlay_ref,
            deployment.applicability_inputs().value().external_resources,
            nullptr);
    const auto applicability = deployment::qualify_cell_applicability(
        composition, deployment.applicability_inputs(),
        std::span<const deployment::QualifiedRuntimeProfile>{}, {}, {}, {},
        {}, {}, {}, {}, {}, selected_overlay);
    auto compiler = deployment::compile_cell_ir(applicability);
    auto qualified =
        deployment::qualify_deployment_for_retention(deployment, compiler);
    return deployment::test::RuntimeOnlyRetentionFixture{
        std::move(profile), std::move(deployment), std::move(compiler),
        std::move(qualified)};
  }();
  const deployment::test::RuntimeOnlyCompilerInputArtifactSource input_source(
      fixture.runtime_profile);
  deployment::FilesystemBuildManifestRepository manifests(root);
  deployment::FilesystemCatalogArtifactStore catalogs(root);
  deployment::FilesystemRawArtifactStore raw_artifacts(root);
  deployment::FilesystemRetainedBundleRepository bundles(root);
  auto bundle = deployment::detail::RetainedBundleMaterializer::
      materialize_store_and_reload_production(fixture.qualified, manifests,
                                              input_source, {}, catalogs,
                                              raw_artifacts, bundles);
  if (bundle == nullptr) {
    throw std::runtime_error(
        "runtime-convergence fixture produced no retained bundle");
  }
  return {
      std::move(bundle),
      std::make_unique<deployment::FilesystemVerifiedRetainedBundleSource>(
          root),
      std::make_unique<
          deployment::FilesystemVerifiedRetainedProductArtifactSource>(root),
  };
}

[[nodiscard]] RuntimePackage
MaterializeRosRuntimePackage(const std::filesystem::path &root,
                             bool empty = false,
                             std::string_view motion_limit_target =
                                 deployment::test::kLite6ArmTargetId,
                             std::string_view lifecycle_digest = {},
                             bool distinct_authoring = false,
                             std::optional<double> initial_joint1_position_rad = std::nullopt) {
  auto fixture = deployment::test::make_lite6_controllable_retention_fixture(
      false, false, 1U, "runtime_only_cell", false, false,
      "resource", false, lifecycle_digest, {}, false, false,
      initial_joint1_position_rad, motion_limit_target);
  const deployment::test::Lite6ControllableCompilerInputArtifactSource
      input_source(fixture);
  auto qualified = fixture.qualified;
  if (empty) {
    const std::vector<deployment::QualifiedRuntimeProfile> profiles{
        *fixture.ros2_control_execution_runtime_profile};
    auto derived =
        deployment::detail::derive_cell_scoped_canonical_empty_deployment(
            fixture.qualified.deployment(), profiles);
    if (distinct_authoring) {
      // Produce a distinct authoring revision through the actual compiler;
      // keep the host graph/profile/infrastructure and zero component closure.
      // A Deployment has no name (OD-369) and no labels (OD-643): the
      // distinct value is a present, empty external resource list.
      auto authored = derived.normalized_authored_root().as_object();
      std::erase_if(authored,
                    [](const auto &field) { return field.first == "external_resources"; });
      authored.emplace_back(
          "external_resources",
          deployment::CanonicalValue(deployment::CanonicalValue::Array{}));
      derived = deployment::compute_deployment_artifact_revision(
          deployment::parse_strict_json_model_yaml(deployment::canonical_json(
              deployment::CanonicalValue(std::move(authored)))), profiles);
    }
    const auto composition = deployment::compose_cell_occurrences(
        derived.graph(), {}, {});
    const auto overlay = deployment::select_site_overlay_for_deployment(
        derived.applicability_inputs().value().site_overlay_ref,
        derived.applicability_inputs().value().external_resources, nullptr);
    const auto applicability = deployment::qualify_cell_applicability(
        composition, derived.applicability_inputs(), profiles, {}, {}, {},
        {}, {}, {}, {}, {}, overlay);
    qualified = deployment::qualify_deployment_for_retention(
        derived, deployment::compile_cell_ir(applicability));
  }
  deployment::FilesystemBuildManifestRepository manifests(root);
  deployment::FilesystemCatalogArtifactStore catalogs(root);
  deployment::FilesystemRawArtifactStore artifacts(root);
  deployment::FilesystemRetainedBundleRepository bundles(root);
  auto bundle = deployment::detail::RetainedBundleMaterializer::
      materialize_store_and_reload_production(
          qualified, manifests, input_source,
          empty ? std::span<const deployment::BuildQualifiedStructuralModelPreparation>{}
                : fixture.structural_preparations(),
          catalogs, artifacts, bundles);
  if (bundle == nullptr) {
    throw std::runtime_error("ROS continuity fixture produced no retained bundle");
  }
  if (empty) {
    const auto configuration =
        deployment::ros2_control_execution_runtime_contract::
            require_configuration(*bundle, bundle->value().cell_graph.runtime_units.front().runtime_unit_id);
    if (!configuration.controller_profiles.empty() ||
        !configuration.initial_joint_positions_rad.empty() ||
        !configuration.motion_target_limits.empty() ||
        !configuration.default_fault_stop_profiles.empty()) {
      throw std::runtime_error(
          "derived canonical-empty ROS host retained component configuration");
    }
  }
  return {
      std::move(bundle),
      std::make_unique<deployment::FilesystemVerifiedRetainedBundleSource>(root),
      std::make_unique<deployment::FilesystemVerifiedRetainedProductArtifactSource>(root),
  };
}

[[nodiscard]] RuntimePackage MaterializeNoneInventoryPackage(
    const std::filesystem::path &root, std::string_view output_mode = "none",
    std::string_view actuation_kind = "pneumatic", bool empty = false,
    bool feedback_alias = false) {
  // The Lite gripper as its own Mock ROS component.
  auto fixture = deployment::test::make_lite_gripper_only_retention_fixture(
      {}, actuation_kind, 0.2, output_mode, feedback_alias);
  const deployment::test::Lite6ControllableCompilerInputArtifactSource inputs(fixture);
  auto qualified = fixture.qualified;
  if (empty) {
    const std::vector<deployment::QualifiedRuntimeProfile> profiles{*fixture.ros2_control_execution_runtime_profile};
    auto authored = deployment::detail::derive_cell_scoped_canonical_empty_deployment(
        fixture.qualified.deployment(), profiles);
    const auto composition = deployment::compose_cell_occurrences(authored.graph(), {}, {});
    const auto overlay = deployment::select_site_overlay_for_deployment(
        authored.applicability_inputs().value().site_overlay_ref,
        authored.applicability_inputs().value().external_resources, nullptr);
    const auto applicable = deployment::qualify_cell_applicability(
        composition, authored.applicability_inputs(), profiles, {}, {}, {}, {}, {}, {}, {}, {}, overlay);
    qualified = deployment::qualify_deployment_for_retention(authored, deployment::compile_cell_ir(applicable));
  }
  deployment::FilesystemBuildManifestRepository manifests(root);
  deployment::FilesystemCatalogArtifactStore catalogs(root);
  deployment::FilesystemRawArtifactStore artifacts(root);
  deployment::FilesystemRetainedBundleRepository bundles(root);
  auto bundle = deployment::detail::RetainedBundleMaterializer::materialize_store_and_reload_production(
      qualified, manifests, inputs,
      empty ? std::span<const deployment::BuildQualifiedStructuralModelPreparation>{}
            : fixture.structural_preparations(), catalogs, artifacts, bundles);
  if (!bundle) throw std::runtime_error("None inventory fixture produced no verified retained bundle");
  return {std::move(bundle),
          std::make_unique<deployment::FilesystemVerifiedRetainedBundleSource>(root),
          std::make_unique<deployment::FilesystemVerifiedRetainedProductArtifactSource>(root)};
}

TEST(ManagerRuntimeConvergenceFixture,
     PopulatedDeploymentDerivesADecodableCanonicalEmptyRosHost) {
  ScopedPackageRoot package_root;
  const auto package = MaterializeRosRuntimePackage(package_root.path(), true);
  ASSERT_NE(package.bundle, nullptr);
  const auto &graph = package.bundle->value().cell_graph;
  EXPECT_TRUE(graph.controllable_components.empty());
  EXPECT_TRUE(graph.control_bindings.empty());
  ASSERT_EQ(graph.runtime_units.size(), 1U);
  const auto configuration =
      deployment::ros2_control_execution_runtime_contract::
          require_configuration(*package.bundle,
                                graph.runtime_units.front().runtime_unit_id);
  EXPECT_TRUE(configuration.controller_profiles.empty());
  EXPECT_TRUE(configuration.initial_joint_positions_rad.empty());
  EXPECT_TRUE(configuration.motion_target_limits.empty());
  EXPECT_TRUE(configuration.default_fault_stop_profiles.empty());
}

[[nodiscard]] ManagerApplyIntentDTO
ApplyIntent(const deployment::RetainedBundle &bundle) {
  const auto &graph = bundle.value().cell_graph;
  return {
      PublicRequestContextDTO{
          TestRequestKey("request-1"),
          "runtime-convergence-test",
      },
      ApplyId(1U),
      ApplyGeneration(1U),
      graph.cell_id,
      ProjectionRevisionDTO{
          bundle.retained_bundle_id(),
          graph.graph_revision,
          SceneRevision{
              SceneId(std::string(kSceneId)),
              1U,
              ContentDigest(std::string(kDigestOne)),
          },
      },
      bundle.retained_bundle_id(),
      graph.graph_revision,
      ManagerApplyPreparedActivationDTO{
          ContentDigest(std::string(kDigestOne)),
          bundle.value().deployment_revision,
          ProgramBindingId(std::string(kDigestOne)),
          ContentDigest(std::string(kDigestTwo)),
          "{\"program_revision\":\"" +
              std::string(kDigestTwo) + "\"}",
      },
      AdmissionGeneration(7U),
      std::nullopt,
  };
}

[[nodiscard]] ActiveBundlePublicationReceiptDTO
PredecessorPublication(const ManagerApplyIntentDTO &apply_intent) {
  return {
      ActiveBundlePublicationRequestDTO{
          BootstrapPublicationTransactionDTO{
              BootstrapId("bootstrap-1"),
              BootstrapGeneration(1U),
          },
          apply_intent.expected_active_projection_revision,
          apply_intent.expected_active_projection_revision.retained_bundle_id,
          apply_intent.expected_active_projection_revision.graph_revision,
          std::nullopt,
          ContentDigest(std::string(kDigestOne)),
      },
      ActiveBundlePublicationGeneration(3U),
      ContentDigest(std::string(kDigestTwo)),
  };
}

[[nodiscard]] ExecutionHostEpochDTO HostEpoch() {
  return {
      RuntimeUnitId("runtime.kernel"),
      RuntimeEpoch("kernel-runtime-1"),
      ContentDigest(std::string(kDigestOne)),
      ActiveBundlePublicationGeneration(3U),
  };
}

class CurrentPublicationReader final : public IActiveBundlePublicationReader {
public:
  explicit CurrentPublicationReader(ActiveBundlePublicationReceiptDTO receipt)
      : receipt_(std::move(receipt)) {}

  [[nodiscard]] Result<ActiveBundlePublicationReceiptDTO>
  ReadActiveBundlePublication(
      const ActiveBundlePublicationGeneration generation) const override {
    ++read_calls;
    if ((fail_on_call > 0 && read_calls == fail_on_call) ||
        generation != receipt_.publication_generation) {
      return Result<ActiveBundlePublicationReceiptDTO>::Err(
          core::MakeError("publication_not_current"));
    }
    return Result<ActiveBundlePublicationReceiptDTO>::Ok(receipt_);
  }

  mutable int read_calls{0};
  int fail_on_call{0};

private:
  ActiveBundlePublicationReceiptDTO receipt_;
};

class ScriptedPublicationStore final : public IActiveBundlePublicationStore {
public:
  explicit ScriptedPublicationStore(
      ActiveBundlePublicationReceiptDTO predecessor,
      SqliteManagerApplyJournal *independent_reader = nullptr)
      : current_(std::move(predecessor)),
        independent_reader_(independent_reader) {}

  [[nodiscard]] ActiveBundlePublicationReceiptDTO PublishActiveBundle(
      const ActiveBundlePublicationRequestDTO &request) override {
    ++publish_calls;
    if (!request.valid() ||
        request.expected_previous_publication_generation !=
            std::optional<ActiveBundlePublicationGeneration>{
                current_.publication_generation}) {
      throw std::runtime_error("publication fixture rejected stale request");
    }
    const auto *named = std::get_if<NamedApplyPublicationTransactionDTO>(
        &request.transaction_ref);
    if (independent_reader_ != nullptr && named != nullptr) {
      const auto materialization =
          independent_reader_->ReadPrivateMaterialization(
              named->apply_id, named->apply_generation);
      saw_prerequisites_before_publish =
          materialization.has_value() &&
          materialization->private_materialization_content_digest ==
              request.private_materialization_content_digest;
    }
    current_ = {
        request,
        ActiveBundlePublicationGeneration(
            current_.publication_generation.value() + 1U),
        ContentDigest(std::string(kDigestOne)),
    };
    if (throw_after_publish_effect) {
      fail_next_read = true;
      throw std::runtime_error("simulated lost publication response");
    }
    return current_;
  }

  [[nodiscard]] Result<ActiveBundlePublicationReceiptDTO>
  ReadActiveBundlePublication(
      const ActiveBundlePublicationGeneration generation) const override {
    ++read_calls;
    if (fail_next_read) {
      fail_next_read = false;
      return Result<ActiveBundlePublicationReceiptDTO>::Err(
          core::MakeError("publication_read_uncertain"));
    }
    if (generation != current_.publication_generation) {
      return Result<ActiveBundlePublicationReceiptDTO>::Err(
          core::MakeError("publication_not_current"));
    }
    return Result<ActiveBundlePublicationReceiptDTO>::Ok(current_);
  }

  void SetCurrent(ActiveBundlePublicationReceiptDTO receipt) { current_ = std::move(receipt); }

  bool throw_after_publish_effect{false};
  bool saw_prerequisites_before_publish{false};
  mutable bool fail_next_read{false};
  int publish_calls{0};
  mutable int read_calls{0};

private:
  ActiveBundlePublicationReceiptDTO current_;
  SqliteManagerApplyJournal *independent_reader_;
};

class FixedActiveRuntimePlanSource final
    : public IManagerActiveRuntimePlanSource {
public:
  FixedActiveRuntimePlanSource(
      ActiveBundlePublicationReceiptDTO publication,
      std::vector<RuntimeUnitConvergencePlanRowDTO> runtime_units)
      : plan_{std::move(publication), ContentDigest(std::string(kDigestOne)),
              std::move(runtime_units)} {
    if (!plan_.valid()) {
      throw std::runtime_error("fixed active runtime plan is invalid");
    }
  }

  [[nodiscard]] ManagerActiveRuntimePlanDTO ReadCurrentPlan() const override {
    ++read_calls;
    return plan_;
  }

  mutable int read_calls{0};

private:
  ManagerActiveRuntimePlanDTO plan_;
};

class AlwaysIdleMaintenanceGate final : public IPlannedMaintenanceGate {
public:
  [[nodiscard]] ManagementIdleState ReadIdleState() const override {
    if (on_read) on_read();
    return idle_state;
  }

  [[nodiscard]] AdmissionCloseState
  CloseAdmissionAndProveClosed(bool) override {
    if (on_close) on_close();
    return close_succeeds ? AdmissionCloseState::kClosed
                          : AdmissionCloseState::kNotClosed;
  }

  bool close_succeeds{true};
  ManagementIdleState idle_state{ManagementIdleState::kIdle};
  std::function<void()> on_close;
  std::function<void()> on_read;
};

class ExactFencePort final : public IManagerKernelApplyFencePort {
public:
  [[nodiscard]] ConfigurationFenceAdmissionSnapshotDTO
  ObserveAdmission(const ConfigurationFenceAdmissionQueryDTO &) const override {
    throw std::runtime_error("admission observation is outside this fixture");
  }

  [[nodiscard]] ConfigurationFenceAcceptedDTO
  Acquire(const ApplyConfigurationFenceIntentDTO &intent) override {
    ++acquire_calls;
    return {
        ConfigurationFenceId("fence-1"),
        ConfigurationFenceGeneration(intent.expected_fence_generation.value() +
                                     1U),
        intent.scope,
        100,
        RequestReplayStatusDTO::kAcceptedNew,
    };
  }

  [[nodiscard]] ApplyFenceAcquireAttemptReconcileResultDTO
  ReconcileAcquireAttempt(
      const ApplyFenceAcquireAttemptQueryDTO &query) const override {
    ++reconcile_calls;
    return {
        HostEpoch(),
        query,
        ApplyFenceAcquireAttemptReconcileState::kNotSeen,
        std::nullopt,
        false,
        "",
        ContentDigest(std::string(kDigestOne)),
        std::nullopt,
    };
  }

  [[nodiscard]] ConfigurationFenceStatusDTO
  QueryStatus(const ConfigurationFenceStatusQueryDTO &) const override {
    throw std::runtime_error("release status is outside this fixture");
  }

  [[nodiscard]] ConfigurationFenceReleasedDTO
  Release(const ConfigurationFenceReleaseDTO &) override {
    throw std::runtime_error("release is outside this fixture");
  }

  int acquire_calls{0};
  mutable int reconcile_calls{0};
};

class ScriptedFenceReleasePort final : public IManagerKernelApplyFencePort {
public:
  explicit ScriptedFenceReleasePort(
      SqliteManagerApplyJournal &independent_reader)
      : independent_reader_(independent_reader) {}

  [[nodiscard]] ConfigurationFenceAdmissionSnapshotDTO
  ObserveAdmission(const ConfigurationFenceAdmissionQueryDTO &) const override {
    throw std::runtime_error("admission observation is outside this fixture");
  }

  [[nodiscard]] ConfigurationFenceAcceptedDTO
  Acquire(const ApplyConfigurationFenceIntentDTO &) override {
    throw std::runtime_error("Acquire is outside the release fixture");
  }

  [[nodiscard]] ApplyFenceAcquireAttemptReconcileResultDTO
  ReconcileAcquireAttempt(
      const ApplyFenceAcquireAttemptQueryDTO &) const override {
    throw std::runtime_error(
        "Acquire reconciliation is outside the release fixture");
  }

  [[nodiscard]] ConfigurationFenceStatusDTO
  QueryStatus(const ConfigurationFenceStatusQueryDTO &query) const override {
    ++status_calls;
    const auto publication = independent_reader_.ReadPublicationReceipt(
        query.owner_transaction.apply_id,
        query.owner_transaction.apply_generation);
    if (!publication.has_value()) {
      throw std::runtime_error("release fixture lacks completed publication");
    }
    const auto &receipt = publication->publication.publication_receipt;
    const auto &candidate = receipt.request.candidate_projection_revision;
    ConfigurationFenceReconciliationEvidenceDTO evidence{
        ExecutionHostEpochDTO{
            RuntimeUnitId("runtime.kernel"),
            RuntimeEpoch("kernel-runtime-release-1"),
            ContentDigest(std::string(kDigestOne)),
            receipt.publication_generation,
        },
        query.owner_transaction,
        query.configuration_fence_id,
        query.configuration_fence_generation,
        query.expected_scope,
        1U,
        candidate.graph_revision,
        candidate,
        receipt.publication_generation,
        foreign_public_pointer ? ContentDigest(std::string(kDigestTwo))
                               : receipt.durable_public_pointer_content_digest,
        {},
        0U,
        0U,
        ContentDigest(std::string(kDigestTwo)),
    };
    if (state == ConfigurationFenceState::kReleased && !released_.has_value()) {
      throw std::runtime_error("released fixture lacks its exact receipt");
    }
    return {
        query,
        std::move(evidence),
        state,
        state != ConfigurationFenceState::kReleased,
        state == ConfigurationFenceState::kReleased ? released_ : std::nullopt,
        "",
        ContentDigest(std::string(kDigestOne)),
        std::nullopt,
    };
  }

  [[nodiscard]] ConfigurationFenceReleasedDTO
  Release(const ConfigurationFenceReleaseDTO &request) override {
    ++release_calls;
    const auto &owner = request.reconciliation_evidence.owner_transaction;
    const auto intent = independent_reader_.ReadFenceReleaseIntent(
        owner.apply_id, owner.apply_generation);
    saw_durable_intent_before_release =
        intent.has_value() &&
        intent->fence_release_intent.release_request == request;
    released_ = ConfigurationFenceReleasedDTO{
        request,
        request.reconciliation_evidence.execution_host_epoch,
        1'234'567LL,
        RequestReplayStatusDTO::kAcceptedNew,
        ContentDigest(std::string(kDigestTwo)),
    };
    state = ConfigurationFenceState::kReleased;
    if (throw_after_release_effect) {
      throw std::runtime_error("simulated lost Release response");
    }
    return *released_;
  }

  ConfigurationFenceState state{ConfigurationFenceState::kHeld};
  bool throw_after_release_effect{false};
  bool foreign_public_pointer{false};
  bool saw_durable_intent_before_release{false};
  mutable int status_calls{0};
  int release_calls{0};

private:
  SqliteManagerApplyJournal &independent_reader_;
  std::optional<ConfigurationFenceReleasedDTO> released_;
};

class AggregateFencePort final : public IManagerKernelApplyFencePort {
public:
  AggregateFencePort(SqliteManagerApplyJournal &independent_reader,
                     ActiveBundlePublicationReceiptDTO predecessor)
      : independent_reader_(independent_reader),
        predecessor_(std::move(predecessor)) {}

  [[nodiscard]] ConfigurationFenceAdmissionSnapshotDTO ObserveAdmission(
      const ConfigurationFenceAdmissionQueryDTO &query) const override {
    ++observe_admission_calls;
    auto epoch = original_execution_host.value_or(ExecutionHostEpochDTO{
        RuntimeUnitId("runtime.kernel"),
        RuntimeEpoch("kernel-runtime-aggregate-1"),
        ContentDigest(std::string(kDigestOne)),
        predecessor_.publication_generation});
    epoch.publication_generation = predecessor_.publication_generation;
    return {
        query,
        std::move(epoch),
        predecessor_.request.candidate_projection_revision,
        predecessor_.durable_public_pointer_content_digest,
        0U,
        ConfigurationFenceGeneration(0U),
        predecessor_configurations,
        0U,
        0U,
        ContentDigest(std::string(kDigestTwo)),
    };
  }

  [[nodiscard]] ConfigurationFenceAcceptedDTO
  Acquire(const ApplyConfigurationFenceIntentDTO &intent) override {
    ++acquire_calls;
    if (requests) requests->push_back("fence.acquire");
    captured_intent_ = intent;
    if (refuse_acquire) throw std::runtime_error("scripted Acquire refused before any effect");
    accepted_ = ConfigurationFenceAcceptedDTO{
        ConfigurationFenceId("fence.aggregate.1"),
        ConfigurationFenceGeneration(intent.expected_fence_generation.value() +
                                     1U),
        intent.scope,
        100U,
        RequestReplayStatusDTO::kAcceptedNew,
    };
    if (lose_acquire_reply) throw std::runtime_error("scripted lost Acquire reply");
    return *accepted_;
  }

  [[nodiscard]] ApplyFenceAcquireAttemptReconcileResultDTO
  ReconcileAcquireAttempt(
      const ApplyFenceAcquireAttemptQueryDTO &query) const override {
    ++reconcile_calls;
    if (requests) requests->push_back("fence.reconcile");
    if (captured_intent_ && query.persisted_intent != *captured_intent_) {
      throw std::runtime_error("acquire-attempt query differs from the actual acquired intent");
    }
    auto epoch = original_execution_host.value_or(HostEpoch());
    epoch.publication_generation = predecessor_.publication_generation;
    if (stale_attempt_host) epoch.runtime_epoch = RuntimeEpoch("replaced-host");
    auto echoed = query;
    if (foreign_attempt_digest) echoed.persisted_attempt_digest = ContentDigest(std::string(kDigestTwo));
    auto acceptance = accepted_;
    if (foreign_attempt_acceptance && acceptance) {
      acceptance->configuration_fence_generation = ConfigurationFenceGeneration(
          acceptance->configuration_fence_generation.value() + 1U);
    }
    // As the Kernel: a released row answers conflicting for its own request.
    if (released_attempt || released_) {
      return {epoch, echoed, ApplyFenceAcquireAttemptReconcileState::kConflicting,
              std::nullopt, true, "keep affected admission closed and reconcile the exact durable "
                                  "Kernel request ledger",
              ContentDigest(std::string(kDigestOne)),
              core::MakeError("configuration_fence_request_conflict")};
    }
    return {
        epoch, echoed,
        acceptance ? ApplyFenceAcquireAttemptReconcileState::kAcceptedExact
                   : ApplyFenceAcquireAttemptReconcileState::kNotSeen,
        acceptance, acceptance.has_value(), "",
        ContentDigest(std::string(kDigestOne)), std::nullopt,
    };
  }

  [[nodiscard]] ConfigurationFenceStatusDTO
  QueryStatus(const ConfigurationFenceStatusQueryDTO &query) const override {
    ++status_calls;
    if (requests) requests->push_back("fence.status");
    if (std::exchange(throw_next_status, false) ||
        (throw_status_after_calls >= 0 && throw_status_after_calls-- == 0))
      throw std::runtime_error("actual parent fence lookup unavailable");
    const auto publication = independent_reader_.ReadPublicationReceipt(
        query.owner_transaction.apply_id,
        query.owner_transaction.apply_generation);
    if (!publication.has_value()) {
      if (!allow_prepublication_status || !accepted_ ||
          query.configuration_fence_id != accepted_->configuration_fence_id ||
          query.configuration_fence_generation != accepted_->configuration_fence_generation ||
          query.expected_scope != accepted_->captured_scope) {
        throw std::runtime_error(
            "aggregate fence status lacks completed publication");
      }
    }
    const auto &receipt = publication ? publication->publication.publication_receipt : predecessor_;
    const auto &candidate = receipt.request.candidate_projection_revision;
    auto epoch = original_execution_host.value_or(ExecutionHostEpochDTO{
        RuntimeUnitId("runtime.kernel"), RuntimeEpoch("kernel-runtime-aggregate-1"),
        ContentDigest(std::string(kDigestOne)),
        receipt.publication_generation});
    epoch.publication_generation = receipt.publication_generation;
    ConfigurationFenceReconciliationEvidenceDTO evidence{
        epoch,
        query.owner_transaction,
        query.configuration_fence_id,
        query.configuration_fence_generation,
        query.expected_scope,
        1U,
        candidate.graph_revision,
        candidate,
        receipt.publication_generation,
        receipt.durable_public_pointer_content_digest,
        installed_configurations,
        0U,
        affected_active_operations,
        ContentDigest(std::string(kDigestTwo)),
    };
    return {
        query,
        std::move(evidence),
        released_.has_value() ? ConfigurationFenceState::kReleased
                              : ConfigurationFenceState::kHeld,
        !released_.has_value(),
        released_,
        "",
        ContentDigest(std::string(kDigestOne)),
        std::nullopt,
    };
  }

  [[nodiscard]] ConfigurationFenceReleasedDTO
  Release(const ConfigurationFenceReleaseDTO &request) override {
    ++release_calls;
    if (requests) requests->push_back("fence.release");
    if (refuse_release) throw std::runtime_error("scripted Release refused before any effect");
    released_ = ConfigurationFenceReleasedDTO{
        request,
        request.reconciliation_evidence.execution_host_epoch,
        1'234'567LL,
        RequestReplayStatusDTO::kAcceptedNew,
        ContentDigest(std::string(kDigestTwo)),
    };
    if (lose_release_reply)
      throw std::runtime_error("scripted lost release reply");
    return *released_;
  }

  // These rows are produced by the fake Host's actual Prepare installation,
  // never by a desired configuration or pre-install held observation.
  std::vector<DomainActiveControlConfigurationDTO> predecessor_configurations{};
  std::vector<DomainActiveControlConfigurationDTO> installed_configurations{};
  std::optional<ExecutionHostEpochDTO> original_execution_host{};
  bool foreign_attempt_digest{}, stale_attempt_host{}, released_attempt{}, foreign_attempt_acceptance{};
  mutable bool throw_next_status{false};
  // Status calls answered before one throws (a late host); negative: none.
  mutable int throw_status_after_calls{-1};
  bool allow_prepublication_status{false};
  bool lose_release_reply{false};
  // Acquire: refused before any effect, or held with its reply lost.
  bool refuse_acquire{false}, lose_acquire_reply{false};
  bool refuse_release{false};
  // The Kernel requests in order, when a test collects them.
  std::vector<std::string> *requests{nullptr};
  std::uint64_t affected_active_operations{0};
  mutable int observe_admission_calls{0};
  int acquire_calls{0};
  mutable int reconcile_calls{0};
  mutable int status_calls{0};
  int release_calls{0};

private:
  SqliteManagerApplyJournal &independent_reader_;
  ActiveBundlePublicationReceiptDTO predecessor_;
  std::optional<ApplyConfigurationFenceIntentDTO> captured_intent_{};
  std::optional<ConfigurationFenceAcceptedDTO> accepted_;
  std::optional<ConfigurationFenceReleasedDTO> released_;
};

class ScriptedRuntimePorts final : public IRuntimeUnitProcessPort,
                                   public IRuntimeUnitProgressPort {
public:
  explicit ScriptedRuntimePorts(SqliteManagerApplyJournal &independent_reader)
      : independent_reader_(independent_reader) {}

  [[nodiscard]] ProcessPresenceObservation
  ObserveProcess(const RuntimeUnitConvergenceQueryDTO &query) override {
    ++observe_calls;
    last_query = query;
    return Presence(query);
  }

  [[nodiscard]] ProcessPresenceObservation
  EnsureRunning(const RuntimeUnitConvergenceQueryDTO &query) override {
    ++ensure_calls;
    const auto *owner =
        std::get_if<RuntimeUnitConvergenceApplyOwnerDTO>(&query.owner);
    if (owner == nullptr) {
      throw std::invalid_argument(
          "named Apply fixture received a bootstrap runtime query");
    }
    const auto durable = independent_reader_.ReadRuntimeConvergenceIntent(
        owner->apply_id, owner->apply_generation);
    saw_durable_intent_before_ensure =
        durable.has_value() &&
        durable->runtime_convergence_intent_digest ==
            query.runtime_convergence_intent_digest &&
        durable->runtime_convergence_intent.runtime_units.size() == 1U &&
        durable->runtime_convergence_intent.runtime_units.front() == query.plan;
    if (state_ != ProcessPresenceState::kPresent) {
      ++start_effect_calls;
    }
    state_ = ProcessPresenceState::kPresent;
    ++observation_sequence_;
    if (throw_after_ensure_effect) {
      throw std::runtime_error("simulated lost process-start response");
    }
    if (ensure_typed_error) {
      auto error = *ensure_typed_error;
      error.producer = "component_manager";
      throw core::TypedError(std::move(error));
    }
    return Presence(query);
  }

  [[nodiscard]] ProcessPresenceObservation
  EnsureStopped(const RuntimeUnitConvergenceQueryDTO &query) override {
    ++stop_calls;
    if (!stop_remains_present) {
      state_ = ProcessPresenceState::kAbsent;
    }
    ++observation_sequence_;
    return Presence(query);
  }

  // An Apply's evidence (OD-470 (bh) 115), scripted by the knobs below.
  [[nodiscard]] std::optional<RuntimeUnitSourceReport>
  EnsuredReadiness(const RuntimeUnitConvergenceQueryDTO &query) override {
    ++readiness_calls;
    if (!report_available) {
      return std::nullopt;
    }
    last_report = Report(query, 1U);
    return last_report;
  }

  // The steady-state observation's reports: `status_replies` more are
  // there, each a new sequence (the Apply never reads them).
  [[nodiscard]] std::optional<RuntimeUnitSourceReport>
  ObserveProgress(const RuntimeUnitConvergenceQueryDTO &query,
                  const RuntimeEpoch &runtime_epoch) override {
    ++status_reads;
    if (runtime_epoch.value() != process_incarnation_) {
      throw std::runtime_error("progress query has the wrong runtime epoch");
    }
    if (status_replies == 0U) return std::nullopt;
    --status_replies;
    return Report(query, ++status_sequence_);
  }

  void ReplaceProcess(std::string process_incarnation) {
    process_incarnation_ = std::move(process_incarnation);
    state_ = ProcessPresenceState::kPresent;
    ++observation_sequence_;
  }

  void LoseProcess() {
    state_ = ProcessPresenceState::kAbsent;
    ++observation_sequence_;
  }

  void RefreshCurrentProcessObservation() { ++observation_sequence_; }

  bool throw_after_ensure_effect{false};
  std::optional<ErrorDTO> ensure_typed_error;
  bool stop_remains_present{false};
  bool report_available{true};
  bool saw_durable_intent_before_ensure{false};
  std::optional<std::string> progress_report_incarnation;
  std::optional<std::string> progress_configuration_identity;
  std::optional<std::string> progress_offer_digest;
  std::optional<RuntimeUnitSourceReport> last_report;
  // Status replies the steady-state observation still finds.
  std::uint64_t status_replies{0U};
  int observe_calls{0};
  int ensure_calls{0};
  int start_effect_calls{0};
  int readiness_calls{0};
  int status_reads{0};
  int stop_calls{0};
  std::optional<RuntimeUnitConvergenceQueryDTO> last_query;

private:
  [[nodiscard]] RuntimeUnitSourceReport
  Report(const RuntimeUnitConvergenceQueryDTO &query,
         const std::uint64_t sequence) const {
    std::vector<std::string> roles;
    for (const auto &role : query.plan.required_runtime_role_ids) {
      roles.push_back(role.value());
    }
    return RuntimeUnitSourceReport(
        query.plan.runtime_unit_id.value(),
        progress_report_incarnation.value_or(process_incarnation_), sequence,
        1U, RuntimeSourcePhase::kServing, RuntimeSourceHealth::kHealthy,
        query.plan.product_identity.value(),
        progress_configuration_identity.value_or(
            query.plan.configuration_identity.value()),
        std::move(roles), ManagedCommandSurfaceState::kClosedNoActiveEffect, {},
        progress_offer_digest.value_or(
            query.plan.runtime_contract_offer_digest.value()));
  }

  [[nodiscard]] ProcessPresenceObservation
  Presence(const RuntimeUnitConvergenceQueryDTO &query) const {
    return ProcessPresenceObservation(
        query.plan.runtime_unit_id.value(), "process-observer-1",
        observation_sequence_, state_,
        state_ == ProcessPresenceState::kPresent ? process_incarnation_ : "");
  }

  SqliteManagerApplyJournal &independent_reader_;
  ProcessPresenceState state_{ProcessPresenceState::kAbsent};
  std::uint64_t observation_sequence_{1U};
  std::uint64_t status_sequence_{0U};
  std::string process_incarnation_{"process-epoch-1"};
};

class ScriptedRuntimeCompositionPort final
    : public IManagerSelectedRuntimeCompositionPort {
public:
  [[nodiscard]] Result<ManagerComponentProcessInventoryResultDTO>
  InspectInstalledComponentProcesses(
      const ManagerComponentProcessInventoryRequestDTO &request) override {
    if (installed_processes) return installed_processes(request);
    return IManagerSelectedRuntimeCompositionPort::
        InspectInstalledComponentProcesses(request);
  }

  std::function<Result<ManagerComponentProcessInventoryResultDTO>(
      const ManagerComponentProcessInventoryRequestDTO &)> installed_processes;

  // Fake host: records each Apply and answers succeeded, or
  // the scripted result, or throws on the scripted call (a lost exchange).
  [[nodiscard]] Result<HostApplyResult>
  ApplyOnHost(const RuntimeUnitId &runtime_unit_id,
              const HostApplyRequest &request) override {
    ++calls;
    last_runtime_unit = runtime_unit_id;
    last_request = request;
    if (calls == fail_on_call) {
      if (before_failure) before_failure(request);
      if (failure_error) throw *failure_error;
      throw std::runtime_error("scripted exact host Apply failure");
    }
    if (error_result) {
      if (before_failure) before_failure(request);
      return Result<HostApplyResult>::Err(*error_result);
    }
    if (result) {
      if (before_failure) before_failure(request);
      return Result<HostApplyResult>::Ok(*result);
    }
    if (installed) installed(request);
    return Result<HostApplyResult>::Ok({HostApplyOutcome::kSucceeded, std::nullopt});
  }

  int fail_on_call{0};
  // The typed failure the exchange throws instead of the generic one.
  std::optional<core::TypedError> failure_error;
  /// The adapter's own error answer (e.g. a late host).
  std::optional<core::ErrorDTO> error_result;
  // A host decision returned instead of success.
  std::optional<HostApplyResult> result;
  std::function<void(const HostApplyRequest &)> installed;
  std::function<void(const HostApplyRequest &)> before_failure;
  int calls{0};
  std::optional<RuntimeUnitId> last_runtime_unit;
  std::optional<HostApplyRequest> last_request;
};

// The installed inventory of a predecessor that runs the execution host and
// has launched no component process, answered only for the exact request the
// Apply forms from AggregateFencePort's default host epoch.
[[nodiscard]] std::function<Result<ManagerComponentProcessInventoryResultDTO>(
    const ManagerComponentProcessInventoryRequestDTO &)>
NoInstalledProcesses(const ActiveBundlePublicationReceiptDTO &predecessor) {
  const ManagerComponentProcessInventoryRequestDTO expected{
      predecessor.request.candidate_projection_revision,
      predecessor.publication_generation,
      predecessor.durable_public_pointer_content_digest,
      RuntimeUnitId("runtime.kernel"),
      RuntimeEpoch("kernel-runtime-aggregate-1"),
      true};
  return [expected](const ManagerComponentProcessInventoryRequestDTO &request) {
    if (!request.valid() || request != expected) {
      return Result<ManagerComponentProcessInventoryResultDTO>::Err(
          core::MakeError("fixture_installed_inventory_foreign"));
    }
    return Result<ManagerComponentProcessInventoryResultDTO>::Ok(
        {request, {}, std::nullopt});
  };
}

class ScriptedCellAdmissionPort final : public core::IKernelCellAdmissionPort {
public:
  [[nodiscard]] core::AuthoringAdmissionDTO
  GetAuthoringAdmission() const override {
    return {!held_claim_.has_value() && earlier_held_.empty() && !external_block,
            core::AdmissionGeneration(generation_)};
  }

  [[nodiscard]] core::Result<core::AuthoringAdmissionDTO>
  UpdateCellAdmissionReadiness(
      const core::CellAdmissionReadinessSnapshotDTO &,
      std::shared_ptr<core::IIoSignalService>* actual_retired_service = nullptr) override {
    if (actual_retired_service) actual_retired_service->reset();
    return core::Result<core::AuthoringAdmissionDTO>::Ok(
        GetAuthoringAdmission());
  }

  [[nodiscard]] core::Result<core::CellAdmissionClaimDTO>
  AcquireCellAdmissionClaim(
      const core::CellAdmissionClaimIntentDTO &intent) override {
    ++acquire_calls;
    if (requests) requests->push_back("claim.acquire");
    if (refuse_acquire.has_value()) {
      return core::Result<core::CellAdmissionClaimDTO>::Err(*refuse_acquire);
    }
    if (lose_acquire_reply) {
      throw std::runtime_error("managed Kernel cell-admission response timed out");
    }
    if (concurrent_claims && held_claim_.has_value() && held_claim_->intent != intent) {
      earlier_held_.push_back(*held_claim_);
      held_claim_.reset();
    }
    if (!held_claim_.has_value()) {
      // The expected generation is evidence only; the Kernel records the
      // claim at its current generation, which a Disable may have moved.
      held_claim_ = core::CellAdmissionClaimDTO{
          intent, core::CellAdmissionClaimGeneration(1U),
          acquire_at_current_generation ? core::AdmissionGeneration(generation_)
                                        : intent.expected_admission_generation,
          1};
      ++generation_;
    }
    // The Kernel recorded the claim and its reply was lost.
    if (lose_acquire_reply_after_record) {
      throw std::runtime_error("managed Kernel cell-admission response timed out");
    }
    return core::Result<core::CellAdmissionClaimDTO>::Ok(*held_claim_);
  }

  [[nodiscard]] core::Result<core::AuthoringAdmissionDTO>
  ReleaseCellAdmissionClaim(
      const core::CellAdmissionClaimReleaseDTO &release) override {
    ++release_calls;
    if (requests) requests->push_back("claim.release");
    if (refuse_release) {
      return core::Result<core::AuthoringAdmissionDTO>::Err(
          core::MakeError("fixture_release_rejected"));
    }
    const auto earlier = std::find_if(earlier_held_.begin(), earlier_held_.end(), [&](const auto &claim) {
      return claim.intent.owner_transaction_id == release.owner_transaction_id;
    });
    if (earlier != earlier_held_.end()) {
      last_release = release;
      earlier_released_.push_back(*earlier);
      earlier_held_.erase(earlier);
      ++generation_;
      return core::Result<core::AuthoringAdmissionDTO>::Ok(GetAuthoringAdmission());
    }
    last_release = release;
    released_claim_ = held_claim_;
    held_claim_.reset();
    ++generation_;
    return core::Result<core::AuthoringAdmissionDTO>::Ok(
        GetAuthoringAdmission());
  }

  // Records the Apply's outcome, then releases like the Kernel.
  [[nodiscard]] core::Result<core::AuthoringAdmissionDTO>
  ReleaseManagerApplyClaim(
      const core::CellAdmissionClaimReleaseDTO &release,
      const core::ManagerApplyReleaseOutcomeDTO &outcome) override {
    last_release_outcome = outcome;
    return ReleaseCellAdmissionClaim(release);
  }

  [[nodiscard]] core::Result<core::CellAdmissionRecoveryReceiptDTO>
  GetCellAdmissionRecoveryReceipt(
      const core::CellAdmissionRecoveryReceiptQueryDTO &query) const override {
    lookup_intents.push_back(query.intent);
    if (requests) requests->push_back("claim.receipt");
    if (refuse_lookup)
      return core::Result<core::CellAdmissionRecoveryReceiptDTO>::Err(*refuse_lookup);
    core::CellAdmissionRecoveryReceiptDTO receipt{
        core::CellAdmissionRecoveryReceiptStatusDTO::kUnknown,
        core::AdmissionGeneration(generation_),
        std::nullopt,
        std::nullopt,
        {},
    };
    if (return_invalid_held_generation) {
      receipt.status = core::CellAdmissionRecoveryReceiptStatusDTO::kHeldExact;
      receipt.matched_claim = core::CellAdmissionClaimDTO{
          query.intent, core::CellAdmissionClaimGeneration(0U),
          query.intent.expected_admission_generation, 1};
      receipt.held_claims.push_back(*receipt.matched_claim);
    } else if (held_claim_.has_value() && held_claim_->intent == query.intent) {
      receipt.status = core::CellAdmissionRecoveryReceiptStatusDTO::kHeldExact;
      receipt.matched_claim = held_claim_;
      receipt.held_claims.push_back(*held_claim_);
    } else if (released_claim_.has_value() &&
               released_claim_->intent == query.intent) {
      receipt.status =
          core::CellAdmissionRecoveryReceiptStatusDTO::kReleasedExact;
      receipt.matched_claim = released_claim_;
    } else {
      const auto same = [&](const auto &claim) { return claim.intent == query.intent; };
      const auto held = std::find_if(earlier_held_.begin(), earlier_held_.end(), same);
      const auto released = std::find_if(earlier_released_.begin(), earlier_released_.end(), same);
      if (held != earlier_held_.end()) {
        receipt.status = core::CellAdmissionRecoveryReceiptStatusDTO::kHeldExact;
        receipt.matched_claim = *held;
        receipt.held_claims.push_back(*held);
      } else if (released != earlier_released_.end()) {
        receipt.status = core::CellAdmissionRecoveryReceiptStatusDTO::kReleasedExact;
        receipt.matched_claim = *released;
      }
    }
    return core::Result<core::CellAdmissionRecoveryReceiptDTO>::Ok(
        std::move(receipt));
  }

  std::optional<core::CellAdmissionClaimReleaseDTO> last_release;
  std::optional<core::ManagerApplyReleaseOutcomeDTO> last_release_outcome;
  int acquire_calls{0};
  int release_calls{0};
  bool refuse_release{false};
  bool external_block{false};
  std::optional<core::ErrorDTO> refuse_acquire;
  std::optional<core::ErrorDTO> refuse_lookup;
  bool lose_acquire_reply{false};
  bool lose_acquire_reply_after_record{false};
  bool return_invalid_held_generation{false};
  bool acquire_at_current_generation{false};
  // Direct Manager claims of different Applies coexist, as at the Kernel.
  bool concurrent_claims{false};
  std::vector<std::string> *requests{nullptr};
  mutable std::vector<core::CellAdmissionClaimIntentDTO> lookup_intents;

private:
  std::uint64_t generation_{7U};
  std::optional<core::CellAdmissionClaimDTO> held_claim_;
  std::optional<core::CellAdmissionClaimDTO> released_claim_;
  std::vector<core::CellAdmissionClaimDTO> earlier_held_;
  std::vector<core::CellAdmissionClaimDTO> earlier_released_;
};

class MaintenanceSceneOwner final
    : public core::IManagerSceneProjectionMaintenancePort {
public:
  explicit MaintenanceSceneOwner(core::ProjectionRevisionDTO current)
      : current_(std::move(current)) {}

  [[nodiscard]] core::ProjectionRevisionDTO
  CurrentProjectionRevision() const override {
    auto current = current_;
    if (foreign_current_projection) current.graph_revision = GraphRevision("foreign-graph");
    return current;
  }

  [[nodiscard]] core::ProjectionMaintenanceInitializationStatusDTO
  BeginMaintenanceInitialization(
      const core::ProjectionMaintenanceInitializationRequestDTO &request)
      override {
    ++begin_calls;
    last_request = request;
    if (!request.valid()) {
      throw std::runtime_error("scene fixture received an invalid request");
    }
    const core::ProjectionRevisionDTO target{
        request.candidate_retained_bundle.retained_bundle_id,
        request.candidate_retained_bundle.cell_graph.graph_revision,
        request.expected_active_projection_revision.scene_revision,
    };
    status_ = core::ProjectionMaintenanceInitializationStatusDTO{
        request.apply_id,
        request.apply_generation,
        core::ProjectionMaintenanceInitializationState::kInitialized,
        request.expected_active_projection_revision,
        target,
        core::LogicalSceneSnapshotIdentityDTO{
            target.scene_revision,
            request.candidate_retained_bundle.cell_graph.cell_id,
        },
        request.execution_host_bindings,
        std::nullopt,
        std::nullopt,
        false,
        false,
    };
    return *status_;
  }

  [[nodiscard]] core::ProjectionMaintenanceInitializationStatusDTO
  InstallInitialScene(
      const core::ProjectionMaintenanceInitializationRequestDTO &request)
      override {
    ++install_scene_calls;
    if (!status_.has_value() || !last_request.has_value() ||
        request != *last_request || status_->initial_scene_installed) {
      throw std::runtime_error("scene fixture received foreign baseline");
    }
    ++status_->target_projection_revision.scene_revision.revision_id;
    status_->authoritative_snapshot_identity.revision =
        status_->target_projection_revision.scene_revision;
    status_->initial_scene_installed = true;
    return *status_;
  }

  [[nodiscard]] core::ProjectionMaintenanceInitializationStatusDTO
  CompleteMaintenanceInitialization(
      const core::ProjectionMaintenanceCompletionDTO &completion) override {
    ++complete_calls;
    if (!status_.has_value() || !completion.valid() ||
        completion.apply_id != status_->apply_id ||
        completion.apply_generation != status_->apply_generation ||
        completion.target_projection_revision !=
            status_->target_projection_revision ||
        completion.authoritative_snapshot_identity !=
            status_->authoritative_snapshot_identity) {
      throw std::runtime_error("scene fixture received foreign completion");
    }
    status_->state =
        core::ProjectionMaintenanceInitializationState::kCompleted;
    status_->publication_receipt = completion.publication_receipt;
    current_ = status_->target_projection_revision;
    return *status_;
  }

  [[nodiscard]] std::optional<
      core::ProjectionMaintenanceInitializationStatusDTO>
  ReadMaintenanceInitialization(
      const core::ProjectionMaintenanceInitializationQueryDTO &query) const
      override {
    ++read_calls;
    if (!status_.has_value() || status_->apply_id != query.apply_id ||
        status_->apply_generation != query.apply_generation) {
      return std::nullopt;
    }
    return status_;
  }

  // This fixture opens no original configuration adoption to end.
  void EndOriginalManagerConfigurationAdoption(
      const core::ApplyId &, const core::ApplyGeneration,
      const std::optional<core::ActiveBundlePublicationReceiptDTO> &) override {
    ++end_calls;
  }

  [[nodiscard]] core::ProjectionAggregateHealthDTO
  ActiveProjectionHealth() const override {
    if (!status_.has_value()) {
      throw std::runtime_error(
          "scene fixture has no maintenance projection health");
    }
    return {
        core::MaintenanceProjectionSetSourceDTO{
            status_->apply_id, status_->apply_generation,
            status_->target_projection_revision},
        core::ProjectionHealthState::kHealthy,
        {},
        std::nullopt,
    };
  }

  int begin_calls{0};
  bool foreign_current_projection{false};
  int install_scene_calls{0};
  int complete_calls{0};
  int end_calls{0};
  mutable int read_calls{0};
  std::optional<core::ProjectionMaintenanceInitializationRequestDTO>
      last_request;

private:
  core::ProjectionRevisionDTO current_;
  std::optional<core::ProjectionMaintenanceInitializationStatusDTO> status_;
};

struct CoordinatorFixture final {
  explicit CoordinatorFixture(const std::filesystem::path &root)
      : package(MaterializeRuntimePackage(root)),
        apply_intent(ApplyIntent(*package.bundle)),
        journal(root / "apply.sqlite3",
                package.bundle->value().cell_graph.cell_id),
        independent_reader(journal),
        publication(PredecessorPublication(apply_intent)),
        runtime_ports(independent_reader),
        fence_coordinator(journal, kernel),
        coordinator(journal, publication,
                    *package.artifact_source, runtime_ports, runtime_ports,
                    "linux",
                    std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract),
                    [] { return 1'000U; }) {}

  [[nodiscard]] ManagerApplyRuntimeConvergenceResult Run() {
    if (!journal.ReadFenceAcceptance(apply_intent.apply_id,
                                     apply_intent.apply_generation)
             .has_value()) {
      static_cast<void>(fence_coordinator.AcquireOrRecoverFence(
          apply_intent, *package.bundle, *package.bundle,
          ManagerApplyFenceExpectationDTO{
              0U, ConfigurationFenceGeneration(0U), {}}));
    }
    return coordinator.ConvergeOrRecover(apply_intent, *package.bundle,
                                         *package.bundle,
                                         ActiveBundlePublicationGeneration(3U));
  }

  RuntimePackage package;
  ManagerApplyIntentDTO apply_intent;
  SqliteManagerApplyJournal journal;
  SqliteManagerApplyJournal &independent_reader;
  CurrentPublicationReader publication;
  ExactFencePort kernel;
  ScriptedRuntimePorts runtime_ports;
  ManagerApplyFenceCoordinator fence_coordinator;
  ManagerApplyRuntimeConvergenceCoordinator coordinator;
};

TEST(ManagerApplyRuntimeConvergenceCoordinator,
     MissingAcceptedFenceRejectsBeforeRuntimeEffect) {
  ScopedPackageRoot root;
  CoordinatorFixture fixture(root.path());

  EXPECT_THROW(static_cast<void>(fixture.coordinator.ConvergeOrRecover(
                   fixture.apply_intent, *fixture.package.bundle,
                   *fixture.package.bundle,
                   ActiveBundlePublicationGeneration(3U))),
               ManagerRuntimeConvergenceCoordinatorError);
  EXPECT_EQ(fixture.kernel.acquire_calls, 0);
  EXPECT_EQ(fixture.runtime_ports.observe_calls, 0);
  EXPECT_EQ(fixture.runtime_ports.ensure_calls, 0);
  EXPECT_FALSE(fixture.journal
                   .ReadRuntimeConvergenceIntent(ApplyId(1U),
                                                 ApplyGeneration(1U))
                   .has_value());
}


TEST(ManagerApplyRuntimeConvergenceCoordinator,
     PersistsBeforeStartStagesAndReplaysWithoutASecondEffect) {
  ScopedPackageRoot root;
  CoordinatorFixture fixture(root.path());

  const auto first = fixture.Run();
  ASSERT_EQ(first.state, ManagerRuntimeConvergenceResultState::kStagedReady);
  EXPECT_TRUE(first.durable_runtime_intent.inserted);
  ASSERT_TRUE(first.durable_staged_ready.has_value());
  EXPECT_TRUE(first.durable_staged_ready->inserted);
  EXPECT_EQ(
      first.durable_staged_ready->record.staged_ready.staged_ready_generation,
      1U);
  ASSERT_EQ(first.durable_runtime_intent.record.runtime_convergence_intent
                .runtime_units.size(),
            1U);
  EXPECT_EQ(first.durable_runtime_intent.record.runtime_convergence_intent
                .runtime_units.front()
                .candidate_disposition,
            RuntimeUnitCandidateDisposition::kRetainedExact);
  EXPECT_TRUE(fixture.runtime_ports.saw_durable_intent_before_ensure);
  EXPECT_EQ(fixture.runtime_ports.ensure_calls, 1);
  EXPECT_EQ(fixture.runtime_ports.start_effect_calls, 1);
  EXPECT_EQ(fixture.kernel.acquire_calls, 1);
  EXPECT_EQ(fixture.publication.read_calls, 3);

  const auto replay = fixture.Run();
  ASSERT_EQ(replay.state, ManagerRuntimeConvergenceResultState::kStagedReady);
  EXPECT_FALSE(replay.durable_runtime_intent.inserted);
  ASSERT_TRUE(replay.durable_staged_ready.has_value());
  EXPECT_FALSE(replay.durable_staged_ready->inserted);
  EXPECT_EQ(replay.durable_staged_ready->record,
            first.durable_staged_ready->record);
  EXPECT_EQ(fixture.runtime_ports.ensure_calls, 1);
  EXPECT_EQ(fixture.runtime_ports.start_effect_calls, 1);
  EXPECT_EQ(fixture.kernel.acquire_calls, 1);
}

// OD-470 (bh) 115 (the E1 race): an Apply pass after its staged-ready record
// needed a status reply newer than its mark, from the same slot the periodic
// observation consumes; an observation between two passes failed the Apply.
// The Apply now takes its evidence from its EnsureRunning (ready handshake,
// Prepare replies) and never reads the status slot.
TEST(ManagerApplyRuntimeConvergenceCoordinator,
     ObservationConsumingTheStatusReplyBetweenPassesDoesNotFailTheApply) {
  ScopedPackageRoot root;
  CoordinatorFixture fixture(root.path());
  FixedActiveRuntimePlanSource active_plan_source(
      PredecessorPublication(fixture.apply_intent),
      BuildVerifiedRuntimeConvergencePlan(
          *fixture.package.bundle, *fixture.package.artifact_source, "linux",
          {std::string(deployment::ros2_control_execution_runtime_contract::
                           kLaunchEnvironmentContract)}));
  ManagerActiveRuntimeCoordinator active_runtime(
      active_plan_source, fixture.runtime_ports, fixture.runtime_ports,
      [] { return 1'000U; });

  const auto first = fixture.Run();
  ASSERT_EQ(first.state, ManagerRuntimeConvergenceResultState::kStagedReady);
  ASSERT_TRUE(first.durable_staged_ready.has_value());
  // The one status reply there is: the periodic observation takes it.
  fixture.runtime_ports.status_replies = 1U;
  static_cast<void>(active_runtime.Observe());
  EXPECT_EQ(fixture.runtime_ports.status_replies, 0U);

  const auto second = fixture.Run();
  EXPECT_EQ(second.state, ManagerRuntimeConvergenceResultState::kStagedReady);
  ASSERT_TRUE(second.durable_staged_ready.has_value());
  EXPECT_FALSE(second.durable_staged_ready->inserted);
  EXPECT_EQ(second.durable_staged_ready->record,
            first.durable_staged_ready->record);
  EXPECT_EQ(fixture.runtime_ports.readiness_calls, 2);
  EXPECT_EQ(fixture.runtime_ports.status_reads, 1);
}

// OD-270: the adapter's typed answer keeps its code and producer through the
// Ensure boundary, so it reaches the Apply record's cause.
TEST(ManagerApplyRuntimeConvergenceCoordinator,
     TypedEnsureFailureKeepsItsCodeAndProducer) {
  ScopedPackageRoot root;
  CoordinatorFixture fixture(root.path());
  // application_stopping has no details arm in the frozen catalog.
  fixture.runtime_ports.ensure_typed_error =
      core::MakeError("application_stopping");
  try {
    static_cast<void>(fixture.Run());
    FAIL() << "expected the typed Ensure failure";
  } catch (const core::TypedError &error) {
    EXPECT_EQ(error.code(), "application_stopping");
    EXPECT_EQ(error.producer(), "component_manager");
  }
}

TEST(ManagerApplyRuntimeConvergenceCoordinator,
     LostStartResponseRecoversByObservationWithoutDuplicateStart) {
  ScopedPackageRoot root;
  CoordinatorFixture fixture(root.path());
  fixture.runtime_ports.throw_after_ensure_effect = true;

  try {
    static_cast<void>(fixture.Run());
    FAIL() << "expected an effect-uncertain start result";
  } catch (const ManagerRuntimeProcessEffectUncertainError &error) {
    EXPECT_TRUE(error.recovery_query().valid());
    const auto *owner = std::get_if<RuntimeUnitConvergenceApplyOwnerDTO>(
        &error.recovery_query().owner);
    ASSERT_NE(owner, nullptr);
    EXPECT_EQ(owner->apply_id, fixture.apply_intent.apply_id);
  }
  EXPECT_TRUE(fixture.runtime_ports.saw_durable_intent_before_ensure);
  EXPECT_EQ(fixture.runtime_ports.ensure_calls, 1);
  EXPECT_EQ(fixture.runtime_ports.start_effect_calls, 1);
  EXPECT_FALSE(
      fixture.journal
          .ReadLatestRuntimeStagedReady(ApplyId(1U), ApplyGeneration(1U))
          .has_value());

  fixture.runtime_ports.throw_after_ensure_effect = false;
  const auto recovered = fixture.Run();
  EXPECT_EQ(recovered.state,
            ManagerRuntimeConvergenceResultState::kStagedReady);
  EXPECT_EQ(fixture.runtime_ports.ensure_calls, 2);
  EXPECT_EQ(fixture.runtime_ports.start_effect_calls, 1);
  EXPECT_EQ(fixture.kernel.acquire_calls, 1);
}

TEST(ManagerApplyRuntimeConvergenceCoordinator,
     MissingProgressRemainsPendingWithoutStagedReadyEvidence) {
  ScopedPackageRoot root;
  CoordinatorFixture fixture(root.path());
  fixture.runtime_ports.report_available = false;

  const auto result = fixture.Run();
  EXPECT_EQ(result.state, ManagerRuntimeConvergenceResultState::kPending);
  EXPECT_FALSE(result.durable_staged_ready.has_value());
  EXPECT_EQ(fixture.publication.read_calls, 2);
  EXPECT_FALSE(
      fixture.journal
          .ReadLatestRuntimeStagedReady(ApplyId(1U), ApplyGeneration(1U))
          .has_value());
}

TEST(ManagerApplyRuntimeConvergenceCoordinator,
     StaleRuntimeEpochEvidenceFailsAfterObservedStartWithoutStagedReady) {
  ScopedPackageRoot root;
  CoordinatorFixture fixture(root.path());
  fixture.runtime_ports.progress_report_incarnation = "stale-process-epoch";

  EXPECT_THROW(static_cast<void>(fixture.Run()),
               ManagerRuntimeConvergenceCoordinatorError);
  ASSERT_TRUE(fixture.runtime_ports.last_report.has_value());
  EXPECT_EQ(fixture.runtime_ports.last_report->process_incarnation(),
            "stale-process-epoch");
  EXPECT_EQ(fixture.runtime_ports.last_report->command_surface_state(),
            ManagedCommandSurfaceState::kClosedNoActiveEffect);
  EXPECT_EQ(fixture.kernel.acquire_calls, 1);
  EXPECT_EQ(fixture.runtime_ports.ensure_calls, 1);
  EXPECT_EQ(fixture.runtime_ports.start_effect_calls, 1);
  EXPECT_EQ(fixture.runtime_ports.readiness_calls, 1);
  EXPECT_TRUE(
      fixture.journal
          .ReadRuntimeConvergenceIntent(ApplyId(1U), ApplyGeneration(1U))
          .has_value());
  EXPECT_FALSE(
      fixture.journal
          .ReadLatestRuntimeStagedReady(ApplyId(1U), ApplyGeneration(1U))
          .has_value());
  const auto report = fixture.journal.VerifyIntegrity();
  EXPECT_EQ(report.fence_acceptance_count, 1);
  EXPECT_EQ(report.runtime_convergence_intent_count, 1);
  EXPECT_EQ(report.runtime_staged_ready_count, 0);
}

TEST(ManagerApplyRuntimeConvergenceCoordinator,
     MissingRetainedEpochFailsClosedWithoutRelaunch) {
  ScopedPackageRoot root;
  CoordinatorFixture fixture(root.path());
  const auto first = fixture.Run();
  ASSERT_EQ(first.state, ManagerRuntimeConvergenceResultState::kStagedReady);
  fixture.runtime_ports.LoseProcess();

  try {
    static_cast<void>(fixture.Run());
    FAIL() << "expected terminal retained component loss";
  } catch (const ManagerRuntimeConvergenceCoordinatorError &error) {
    EXPECT_EQ(error.problem().path, "runtime_staged_ready.runtime_epoch");
    EXPECT_EQ(error.problem().problem, core::ProblemKind::stale);
  }
  EXPECT_EQ(fixture.runtime_ports.ensure_calls, 1);
  EXPECT_EQ(fixture.runtime_ports.start_effect_calls, 1);
  EXPECT_EQ(fixture.journal.VerifyIntegrity().runtime_staged_ready_count, 1);
}

TEST(ManagerApplyRuntimeConvergenceCoordinator,
     InjectedChildOfferMismatchFailsBeforeNewStagedReadyOrEligibility) {
  ScopedPackageRoot root;
  CoordinatorFixture fixture(root.path());
  // This is injected progress-port evidence. The retained POSIX/native
  // adapters derive the child echo from the sealed package and cannot
  // honestly emit this mismatch while package integrity holds.
  fixture.runtime_ports.progress_offer_digest = std::string(kDigestTwo);

  EXPECT_THROW(static_cast<void>(fixture.Run()),
               ManagerRuntimeConvergenceCoordinatorError);
  EXPECT_THROW(static_cast<void>(fixture.Run()),
               ManagerRuntimeConvergenceCoordinatorError);
  ASSERT_TRUE(fixture.runtime_ports.last_report.has_value());
  EXPECT_EQ(fixture.runtime_ports.last_report
                ->offered_runtime_contract_offer_digest(),
            std::string(kDigestTwo));
  ASSERT_TRUE(fixture.runtime_ports.last_query.has_value());
  EXPECT_NE(fixture.runtime_ports.last_report
                ->offered_runtime_contract_offer_digest(),
            fixture.runtime_ports.last_query->plan.runtime_contract_offer_digest
                .value());
  EXPECT_EQ(fixture.runtime_ports.last_report->command_surface_state(),
            ManagedCommandSurfaceState::kClosedNoActiveEffect);
  EXPECT_EQ(fixture.kernel.acquire_calls, 1);
  EXPECT_EQ(fixture.runtime_ports.ensure_calls, 2);
  EXPECT_EQ(fixture.runtime_ports.start_effect_calls, 1);
  EXPECT_EQ(fixture.runtime_ports.readiness_calls, 2);
  const auto intent = fixture.journal.ReadRuntimeConvergenceIntent(
      ApplyId(1U), ApplyGeneration(1U));
  ASSERT_TRUE(intent.has_value());
  EXPECT_EQ(intent->runtime_convergence_intent.runtime_units.size(), 1U);
  EXPECT_EQ(intent->runtime_convergence_intent.runtime_units.front()
                .runtime_contract_offer_digest.value(),
            fixture.runtime_ports.last_query->plan.runtime_contract_offer_digest
                .value());
  EXPECT_EQ(intent->runtime_convergence_intent.runtime_units.front(),
            fixture.runtime_ports.last_query->plan);
  EXPECT_FALSE(
      fixture.journal
          .ReadLatestRuntimeStagedReady(ApplyId(1U), ApplyGeneration(1U))
          .has_value());
  EXPECT_EQ(fixture.journal.VerifyIntegrity().runtime_staged_ready_count, 0);
}

TEST(ManagerApplyRuntimeConvergenceCoordinator,
     ConfigurationIdentityMismatchRemainsUnavailableWithoutStagedReady) {
  ScopedPackageRoot root;
  CoordinatorFixture fixture(root.path());
  fixture.runtime_ports.progress_configuration_identity = std::string(
      "sha256:"
      "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");

  const auto result = fixture.Run();
  EXPECT_EQ(result.state, ManagerRuntimeConvergenceResultState::kPending);
  ASSERT_TRUE(fixture.runtime_ports.last_query.has_value());
  const auto runtime_unit_id =
      fixture.runtime_ports.last_query->plan.runtime_unit_id.value();
  ASSERT_NE(result.observations.observation(runtime_unit_id), nullptr);
  const auto *observation = result.observations.observation(runtime_unit_id);
  EXPECT_FALSE(observation->converged());
  EXPECT_EQ(
      observation->reason_codes(),
      std::vector<std::string>{"runtime_configuration_identity_mismatch"});
  EXPECT_EQ(observation->command_surface_state(),
            ManagedCommandSurfaceState::kClosedNoActiveEffect);
  EXPECT_EQ(fixture.runtime_ports.start_effect_calls, 1);
  EXPECT_TRUE(
      fixture.journal
          .ReadRuntimeConvergenceIntent(ApplyId(1U), ApplyGeneration(1U))
          .has_value());
  EXPECT_FALSE(
      fixture.journal
          .ReadLatestRuntimeStagedReady(ApplyId(1U), ApplyGeneration(1U))
          .has_value());
  EXPECT_EQ(fixture.journal.VerifyIntegrity().runtime_staged_ready_count, 0);
}

TEST(ManagerApplyRuntimeConvergenceCoordinator,
     PublicationDriftAfterStartPreventsStagedReadyCommit) {
  ScopedPackageRoot root;
  CoordinatorFixture fixture(root.path());
  fixture.publication.fail_on_call = 3;

  EXPECT_THROW(static_cast<void>(fixture.Run()),
               ManagerRuntimeConvergenceCoordinatorError);
  EXPECT_EQ(fixture.runtime_ports.ensure_calls, 1);
  EXPECT_FALSE(
      fixture.journal
          .ReadLatestRuntimeStagedReady(ApplyId(1U), ApplyGeneration(1U))
          .has_value());
}

TEST(ManagerApplyRuntimeConvergenceCoordinator,
     IncompatibleSelectedLaunchContractRejectsBeforeFenceOrProcessEffect) {
  ScopedPackageRoot root;
  CoordinatorFixture fixture(root.path());
  // The sealed product is valid, but the selected host launch contract is
  // not offered by that product. This must fail before any owner effect.
  ManagerApplyRuntimeConvergenceCoordinator incompatible(
      fixture.journal, fixture.publication,
      *fixture.package.artifact_source, fixture.runtime_ports,
      fixture.runtime_ports, "linux", "foreign.shell", [] { return 1'000U; });

  EXPECT_THROW(static_cast<void>(incompatible.ConvergeOrRecover(
                   fixture.apply_intent, *fixture.package.bundle,
                   *fixture.package.bundle,
                   ActiveBundlePublicationGeneration(3U))),
               ManagerRuntimeConvergenceCoordinatorError);
  EXPECT_EQ(fixture.kernel.acquire_calls, 0);
  EXPECT_EQ(fixture.kernel.reconcile_calls, 0);
  EXPECT_EQ(fixture.runtime_ports.observe_calls, 0);
  EXPECT_EQ(fixture.runtime_ports.ensure_calls, 0);
  EXPECT_EQ(fixture.runtime_ports.readiness_calls, 0);
  EXPECT_FALSE(fixture.runtime_ports.last_query.has_value());
  EXPECT_FALSE(
      fixture.journal.ReadIntent(ApplyId(1U), ApplyGeneration(1U))
          .has_value());
  EXPECT_FALSE(
      fixture.journal.ReadAffectedScope(ApplyId(1U), ApplyGeneration(1U))
          .has_value());
  EXPECT_FALSE(
      fixture.journal.ReadFenceAttempt(ApplyId(1U), ApplyGeneration(1U))
          .has_value());
  EXPECT_FALSE(fixture.journal
                   .ReadFenceAcceptance(ApplyId(1U), ApplyGeneration(1U))
                   .has_value());
  EXPECT_FALSE(
      fixture.journal
          .ReadRuntimeConvergenceIntent(ApplyId(1U), ApplyGeneration(1U))
          .has_value());
  EXPECT_FALSE(
      fixture.journal
          .ReadLatestRuntimeStagedReady(ApplyId(1U), ApplyGeneration(1U))
          .has_value());
}

TEST(ManagerApplyRuntimeConvergenceCoordinator,
     ExecutionHostRemovalRejectsBeforeRuntimeEffect) {
  ScopedPackageRoot native_root;
  ScopedPackageRoot candidate_root;
  ScopedPackageRoot state_root;
  auto predecessor =
      MaterializeRosRuntimePackage(native_root.path());
  auto candidate = MaterializeRuntimePackage(candidate_root.path(), true);
  ASSERT_EQ(predecessor.bundle->value().cell_graph.cell_id,
            candidate.bundle->value().cell_graph.cell_id);
  ASSERT_EQ(predecessor.bundle->value().cell_graph.runtime_units.size(), 1U);
  ASSERT_EQ(predecessor.bundle->value().cell_graph.runtime_units.front()
                .runtime_profile_id.value(),
            deployment::ros2_control_execution_runtime_contract::
                kRuntimeProfileId);

  auto intent = ApplyIntent(*predecessor.bundle);
  intent.candidate_retained_bundle_id = candidate.bundle->retained_bundle_id();
  intent.candidate_graph_revision =
      candidate.bundle->value().cell_graph.graph_revision;
  const auto continuity = VerifyExecutionHostContinuity(
      *predecessor.bundle, *candidate.bundle, *predecessor.artifact_source);
  ASSERT_FALSE(continuity.ok());
  EXPECT_EQ(continuity.error().code,
            "execution_host_incompatible");
  const auto *continuity_link =
      core::DetailsOf<link::ErrorDetailsLinkVersionT>(continuity.error());
  ASSERT_NE(continuity_link, nullptr);
  EXPECT_EQ(continuity_link->expected_runtime_unit_id,
            predecessor.bundle->value().cell_graph.runtime_units.front()
                .runtime_unit_id.value());
  EXPECT_EQ(continuity_link->candidate_runtime_unit_id, "<missing>");
  EXPECT_TRUE(core::HasReason(continuity.error(),
                              core::ErrorReason::candidate_native_host_missing));
  const auto database = state_root.path() / "native-host-removal.sqlite3";
  SqliteManagerApplyJournal journal(
      database, predecessor.bundle->value().cell_graph.cell_id);
  SqliteManagerApplyJournal independent_reader(
      database, predecessor.bundle->value().cell_graph.cell_id);
  CurrentPublicationReader publication(PredecessorPublication(intent));
  ScriptedRuntimePorts runtime_ports(independent_reader);
  ManagerApplyRuntimeConvergenceCoordinator coordinator(
      journal, publication, *predecessor.artifact_source, runtime_ports,
      runtime_ports, "linux",
      {std::string(deployment::ros2_control_execution_runtime_contract::
                       kLaunchEnvironmentContract)},
      [] { return 1'000U; });

  EXPECT_THROW(static_cast<void>(coordinator.ConvergeOrRecover(
                   intent, *predecessor.bundle, *candidate.bundle,
                   ActiveBundlePublicationGeneration(3U))),
               ManagerRuntimeConvergenceCoordinatorError);
  EXPECT_EQ(publication.read_calls, 0);
  EXPECT_EQ(runtime_ports.observe_calls, 0);
  EXPECT_EQ(runtime_ports.ensure_calls, 0);
  EXPECT_FALSE(journal.ReadFenceAttempt(intent.apply_id,
                                        intent.apply_generation)
                   .has_value());
  EXPECT_FALSE(journal.ReadFenceAcceptance(intent.apply_id,
                                           intent.apply_generation)
                   .has_value());
  EXPECT_FALSE(journal.ReadRuntimeConvergenceIntent(intent.apply_id,
                                                   intent.apply_generation)
                   .has_value());
}

TEST(ManagerApplyRuntimeConvergenceCoordinator,
     RosExecutionHostDerivedEmptyRetainsExactCandidateProduct) {
  ScopedPackageRoot root;
  const auto predecessor = MaterializeRosRuntimePackage(root.path(), true);
  const auto candidate = MaterializeRosRuntimePackage(root.path());
  EXPECT_TRUE(predecessor.bundle->value().cell_graph.controllable_components.empty());
  EXPECT_FALSE(candidate.bundle->value().cell_graph.controllable_components.empty());
  const auto &old_units = predecessor.bundle->value().cell_graph.runtime_units;
  const auto &new_units = candidate.bundle->value().cell_graph.runtime_units;
  ASSERT_EQ(old_units.size(), 1U);
  ASSERT_EQ(new_units.size(), 1U);
  EXPECT_EQ(old_units.front().runtime_unit_id, new_units.front().runtime_unit_id);
  EXPECT_EQ(old_units.front().runtime_profile_id, new_units.front().runtime_profile_id);
  EXPECT_EQ(old_units.front().runtime_profile_revision, new_units.front().runtime_profile_revision);
  EXPECT_EQ(old_units.front().dependency_runtime_unit_ids,
            new_units.front().dependency_runtime_unit_ids);
  EXPECT_EQ(predecessor.bundle->value().compiled_products.runtime_unit_products,
            candidate.bundle->value().compiled_products.runtime_unit_products);
  for (const auto *package : {&predecessor, &candidate}) {
    const auto product = deployment::verify_runtime_unit_product(
        *package->bundle,
        package->bundle->value().cell_graph.runtime_units.front().runtime_unit_id,
        *package->artifact_source);
    ASSERT_TRUE(product.has_value());
  }
  EXPECT_TRUE(VerifyExecutionHostContinuity(
      *predecessor.bundle, *candidate.bundle, *predecessor.artifact_source).ok());
}

TEST(ManagerApplyRuntimeConvergenceCoordinator,
     RosExecutionHostRemovalRejectsBeforeRuntimeEffect) {
  ScopedPackageRoot root;
  ScopedPackageRoot state_root;
  const auto predecessor = MaterializeRosRuntimePackage(root.path(), true);
  const auto removed = MaterializeRuntimePackage(root.path(), true);
  const auto drifted = MaterializeRosRuntimePackage(root.path(), false, "unhosted_arm");
  // One host profile remains (Q1): only removal of the host is refused here.
  EXPECT_TRUE(removed.bundle->value().cell_graph.runtime_units.empty());
  for (const auto *candidate : {&removed}) {
    auto intent = ApplyIntent(*predecessor.bundle);
    intent.candidate_retained_bundle_id = candidate->bundle->retained_bundle_id();
    intent.candidate_graph_revision = candidate->bundle->value().cell_graph.graph_revision;
    const auto continuity = VerifyExecutionHostContinuity(
        *predecessor.bundle, *candidate->bundle, *predecessor.artifact_source);
    ASSERT_FALSE(continuity.ok());
    EXPECT_EQ(continuity.error().code, "execution_host_incompatible");
    EXPECT_TRUE(core::HasReason(continuity.error(),
                                core::ErrorReason::candidate_native_host_missing));
    const auto database = state_root.path() /
        (candidate->bundle->retained_bundle_id().value().substr(7U) + ".sqlite3");
    SqliteManagerApplyJournal journal(database, intent.cell_id);
    SqliteManagerApplyJournal reader(database, intent.cell_id);
    CurrentPublicationReader publication(PredecessorPublication(intent));
    ScriptedRuntimePorts ports(reader);
    ManagerApplyRuntimeConvergenceCoordinator coordinator(
        journal, publication, *predecessor.artifact_source, ports, ports,
        "linux", std::string(deployment::ros2_control_execution_runtime_contract::
                                 kLaunchEnvironmentContract),
        [] { return 1'000U; });
    EXPECT_THROW(static_cast<void>(coordinator.ConvergeOrRecover(
        intent, *predecessor.bundle, *candidate->bundle,
        ActiveBundlePublicationGeneration(3U))),
        ManagerRuntimeConvergenceCoordinatorError);
    EXPECT_EQ(publication.read_calls, 0);
    EXPECT_EQ(ports.observe_calls, 0);
    EXPECT_EQ(ports.ensure_calls, 0);
    EXPECT_FALSE(journal.ReadIntent(intent.apply_id, intent.apply_generation).has_value());
    EXPECT_FALSE(journal.ReadFenceAttempt(intent.apply_id, intent.apply_generation).has_value());
    EXPECT_FALSE(journal.ReadFenceAcceptance(intent.apply_id, intent.apply_generation).has_value());
    EXPECT_FALSE(journal.ReadRuntimeConvergenceIntent(intent.apply_id, intent.apply_generation).has_value());
  }
  // The ROS runtime manifest is infrastructure-only, like native's:
  // a controller-configuration change is not a host-product change, so host
  // continuity holds. The drifted candidate's motion-limit table names a
  // target its component does not host; that configuration must still be
  // refused before any fence or runtime effect.
  {
    auto intent = ApplyIntent(*predecessor.bundle);
    intent.candidate_retained_bundle_id = drifted.bundle->retained_bundle_id();
    intent.candidate_graph_revision = drifted.bundle->value().cell_graph.graph_revision;
    EXPECT_TRUE(VerifyExecutionHostContinuity(
        *predecessor.bundle, *drifted.bundle, *predecessor.artifact_source).ok());
    const auto database = state_root.path() /
        (drifted.bundle->retained_bundle_id().value().substr(7U) + ".sqlite3");
    SqliteManagerApplyJournal journal(database, intent.cell_id);
    ExactFencePort kernel;
    ManagerApplyFenceCoordinator fence_coordinator(journal, kernel);
    try {
      static_cast<void>(fence_coordinator.AcquireOrRecoverFence(
          intent, *predecessor.bundle, *drifted.bundle,
          ManagerApplyFenceExpectationDTO{
              0U, ConfigurationFenceGeneration(0U), {}}));
      ADD_FAILURE() << "unhosted motion-limit target reached the Apply fence";
    } catch (const core::ProblemError &error) {
      // The selected ROS runtime's TCP-speed rows must name exactly its hosted
      // motion targets (ros2_control_execution_runtime_unit_internal.cpp):
      // the table at its path, its set not the hosted one.
      EXPECT_EQ(error.problem().path, "motion_target_limits") << error.what();
      EXPECT_EQ(error.problem().problem, core::ProblemKind::mismatch)
          << error.what();
    }
    EXPECT_EQ(kernel.acquire_calls, 0);
    EXPECT_FALSE(journal.ReadIntent(intent.apply_id, intent.apply_generation).has_value());
    EXPECT_FALSE(journal.ReadFenceAttempt(intent.apply_id, intent.apply_generation).has_value());
    EXPECT_FALSE(journal.ReadFenceAcceptance(intent.apply_id, intent.apply_generation).has_value());
    EXPECT_FALSE(journal.ReadRuntimeConvergenceIntent(intent.apply_id, intent.apply_generation).has_value());
  }
}

TEST(ManagerNamedApplyCoordinator,
     StalePredecessorIsRefusedBeforeAnyDurableRecordOrEffect) {
  ScopedPackageRoot package_root;
  ScopedPackageRoot state_root;
  auto package = MaterializeRuntimePackage(package_root.path());
  const auto intent_template = ApplyIntent(*package.bundle);
  const auto predecessor = PredecessorPublication(intent_template);
  const auto database = state_root.path() / "stale-predecessor.sqlite3";
  SqliteManagerApplyJournal journal(database,
                                    package.bundle->value().cell_graph.cell_id);
  SqliteManagerApplyJournal independent_reader(
      database, package.bundle->value().cell_graph.cell_id);
  ScriptedPublicationStore publication_store(predecessor, &independent_reader);
  FixedActiveRuntimePlanSource active_plan_source(
      predecessor, BuildVerifiedRuntimeConvergencePlan(
                       *package.bundle, *package.artifact_source, "linux",
                       {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)}));
  ScriptedRuntimePorts runtime_ports(independent_reader);
  MaintenanceSceneOwner scene_owner(
      predecessor.request.candidate_projection_revision);
  AggregateFencePort kernel_fence(independent_reader, predecessor);
  ScriptedRuntimeCompositionPort runtime_composition;
  ScriptedCellAdmissionPort cell_admission;
  ManagerActiveRuntimeCoordinator active_runtime(
      active_plan_source, runtime_ports, runtime_ports, [] { return 1'000U; });
  AlwaysIdleMaintenanceGate maintenance_gate;
  ManagerPlannedMaintenanceCoordinator planned_maintenance(
      active_plan_source, maintenance_gate);
  ManagerNamedApplyCoordinator coordinator(
      journal, active_plan_source, *package.bundle_source,
      *package.artifact_source, publication_store, scene_owner,
      kernel_fence, cell_admission, runtime_composition, runtime_ports,
      runtime_ports, planned_maintenance,
      "linux", {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)},
      [] { return 1'000U; }, [] { return ApplyId(1U); });
  // The caller previewed against a predecessor that is no longer active.
  auto stale_bundle =
      predecessor.request.candidate_retained_bundle_id.value();
  stale_bundle.back() = stale_bundle.back() == '0' ? '1' : '0';
  const ManagerNamedApplyRequestDTO request{
      intent_template.request_context,
      package.bundle->value().deployment_revision,
      RetainedBundleId(stale_bundle),
      predecessor.request.candidate_graph_revision,
      package.bundle->retained_bundle_id(),
      intent_template.prepared_activation,
      core::AdmissionGeneration(7U),
      std::nullopt,
      ManagerSceneInitialization::kPreserve, ManagerApplyKind::kApply, core::RequestAttributionDTO{},
  };

  EXPECT_THROW(static_cast<void>(coordinator.AcceptOrReplay(request)),
               ManagerNamedApplyCoordinatorError);
  EXPECT_FALSE(journal.ReadRequest(request.request_context.request_key)
                   .has_value());
  EXPECT_EQ(runtime_ports.ensure_calls, 0);
  EXPECT_EQ(scene_owner.begin_calls, 0);
  EXPECT_EQ(kernel_fence.acquire_calls, 0);
  EXPECT_EQ(runtime_composition.calls, 0);
  EXPECT_EQ(publication_store.publish_calls, 0);
}

TEST(ManagerNamedApplyCoordinator,
     AcknowledgementStatusDoesNotWaitForInFlightMaintenance) {
  ScopedPackageRoot package_root;
  ScopedPackageRoot state_root;
  auto package = MaterializeRuntimePackage(package_root.path());
  const auto prototype = ApplyIntent(*package.bundle);
  const auto predecessor = PredecessorPublication(prototype);
  const auto database = state_root.path() / "status-responsive.sqlite3";
  SqliteManagerApplyJournal journal(database, package.bundle->value().cell_graph.cell_id);
  auto &reader = journal;
  ScriptedPublicationStore publication(predecessor, &reader);
  FixedActiveRuntimePlanSource plan(predecessor, BuildVerifiedRuntimeConvergencePlan(
      *package.bundle, *package.artifact_source, "linux", {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)}));
  ScriptedRuntimePorts runtime(reader);
  MaintenanceSceneOwner scene(predecessor.request.candidate_projection_revision);
  AggregateFencePort fence(reader, predecessor);
  ScriptedRuntimeCompositionPort composition;
  composition.installed_processes = NoInstalledProcesses(predecessor);
  ScriptedCellAdmissionPort admission;
  AlwaysIdleMaintenanceGate gate;
  gate.close_succeeds = false;
  std::promise<void> entered;
  std::promise<void> release;
  auto entered_future = entered.get_future();
  auto release_future = release.get_future().share();
  gate.on_close = [&] { entered.set_value(); release_future.wait(); };
  ManagerPlannedMaintenanceCoordinator maintenance(plan, gate);
  ManagerNamedApplyCoordinator coordinator(
      journal, plan, *package.bundle_source, *package.artifact_source,
      publication, scene, fence, admission, composition, runtime, runtime,
      maintenance, "linux", {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)},
      [] { return 1'000U; }, [] { return ApplyId(1U); });
  const ManagerNamedApplyRequestDTO request{
      prototype.request_context,
      package.bundle->value().deployment_revision, package.bundle->retained_bundle_id(),
      package.bundle->value().cell_graph.graph_revision, package.bundle->retained_bundle_id(),
      prototype.prepared_activation, admission.GetAuthoringAdmission().admission_generation,
      std::nullopt, ManagerSceneInitialization::kPreserve, ManagerApplyKind::kApply, core::RequestAttributionDTO{}};
  const auto accepted = coordinator.AcceptOrReplay(request);
  auto progressing = std::async(std::launch::async, [&] { return coordinator.RecoverIncompleteApply(); });
  const auto entered_status = entered_future.wait_for(std::chrono::seconds(10));
  if (entered_status != std::future_status::ready) {
    release.set_value();
    progressing.wait();
    FAIL() << "Apply did not enter maintenance";
    return;
  }
  auto status = std::async(std::launch::async, [&] {
    return coordinator.FailedApplyAcknowledgementStatus(accepted.apply_id, accepted.apply_generation);
  });
  const auto ready = status.wait_for(std::chrono::seconds(10));
  release.set_value(); // Always release the fixture before joining, even on failure.
  EXPECT_EQ(ready, std::future_status::ready);
  EXPECT_EQ(status.get(), FailedApplyAcknowledgementState::kUnavailable);
  EXPECT_TRUE(progressing.get());
}

TEST(ManagerNamedApplyCoordinator,
     AcknowledgedBeforeEffectFailureReleasesOnceAndKeepsItsFailure) {
  // 0: normal release; 1: lost fence reply; 2: claim release refused;
  // 3: before-effect Scene initialization; 4: another admission block;
  // 5: the original pre-fence refusal releases automatically;
  // 6: a Composer authoring-parent claim is settled after the fence.
  // 7: restart after the fence receipt, before claim settlement.
  // 8: the claim was acquired at a newer generation than the request named
  //    (a Disable moved it first); it is still acknowledged and settled.
  for (const int scenario : {0, 1, 2, 3, 4, 5, 6, 7, 8}) {
    SCOPED_TRACE(scenario);
    ScopedPackageRoot package_root;
    ScopedPackageRoot state_root;
    auto package = MaterializeRuntimePackage(package_root.path());
    const auto prototype = ApplyIntent(*package.bundle);
    const auto predecessor = PredecessorPublication(prototype);
    const auto database = state_root.path() / "acknowledge.sqlite3";
    // The journal answers from memory and its writer writes the file
    // afterwards. Scenario 7 reads the file (raw SQL, restart), so the test
    // owns the writer and drains it first; the guard drains it before Close.
    persistence::SqliteRecordWriter writer;
    SqliteManagerApplyJournal journal(database, package.bundle->value().cell_graph.cell_id,
                                      &writer);
    struct DrainBeforeClose {
      persistence::SqliteRecordWriter &writer;
      ~DrainBeforeClose() { writer.DrainAndStop(); }
    } drain_before_close{writer};
    auto &reader = journal;
    ScriptedPublicationStore publication(predecessor, &reader);
    FixedActiveRuntimePlanSource plan(predecessor, BuildVerifiedRuntimeConvergencePlan(
        *package.bundle, *package.artifact_source, "linux", {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)}));
    ScriptedRuntimePorts runtime(reader);
    MaintenanceSceneOwner scene(predecessor.request.candidate_projection_revision);
    AggregateFencePort fence(reader, predecessor);
    fence.allow_prepublication_status = true;
    fence.lose_release_reply = scenario == 1;
    ScriptedRuntimeCompositionPort composition;
    composition.installed_processes = NoInstalledProcesses(predecessor);
    ScriptedCellAdmissionPort admission;
    admission.refuse_release = scenario == 2;
    admission.acquire_at_current_generation = scenario == 8;
    AlwaysIdleMaintenanceGate gate;
    gate.close_succeeds = false;
    if (scenario == 5) gate.idle_state = ManagementIdleState::kActive;
    ManagerPlannedMaintenanceCoordinator maintenance(plan, gate);
    ManagerNamedApplyCoordinator coordinator(
        journal, plan, *package.bundle_source, *package.artifact_source,
        publication, scene, fence, admission, composition, runtime, runtime,
        maintenance, "linux", {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)},
        [] { return 1'000U; }, [] { return ApplyId(1U); });
    ManagerNamedApplyRequestDTO request{
        prototype.request_context,
        package.bundle->value().deployment_revision, package.bundle->retained_bundle_id(),
        package.bundle->value().cell_graph.graph_revision, package.bundle->retained_bundle_id(),
        prototype.prepared_activation, admission.GetAuthoringAdmission().admission_generation,
        std::nullopt, ManagerSceneInitialization::kPreserve, ManagerApplyKind::kApply, core::RequestAttributionDTO{}};
    if (scenario == 3) request.scene_initialization = ManagerSceneInitialization::kInitialize;
    if (scenario == 8)
      request.expected_admission_generation = core::AdmissionGeneration(
          admission.GetAuthoringAdmission().admission_generation.value() - 1U);
    if (scenario == 6) {
      const CellAdmissionClaimIntentDTO parent_intent{
          CellAdmissionClaimKindDTO::kAuthoringMutation,
          ApplicationRole::kAuthoringOwner,
          std::nullopt, TestRequestKey("composer-apply"),
          admission.GetAuthoringAdmission().admission_generation, {}, std::nullopt, std::nullopt};
      ASSERT_TRUE(ValidateCellAdmissionClaimIntent(parent_intent).ok());
      const auto parent = admission.AcquireCellAdmissionClaim(parent_intent);
      ASSERT_TRUE(parent.ok());
      request.expected_admission_generation.reset();
      request.parent_authoring_claim = parent.value();
    }
    const auto accepted = coordinator.AcceptOrReplay(request);
    const PublicRequestContextDTO acknowledgement_context{
        TestRequestKey("operator-ack.1"), "composer_ui"};
    ASSERT_EQ(accepted.state, ManagerNamedApplyResultState::kPending);
    const auto result = coordinator.RecoverIncompleteApply();
    ASSERT_TRUE(result);
    ASSERT_EQ(result->state, ManagerNamedApplyResultState::kFailed);
    const auto before = journal.ReadStatus(accepted.apply_id, accepted.apply_generation);
    ASSERT_TRUE(before && before->terminal_outcome && before->terminal_outcome->terminal_outcome.failure);
    EXPECT_EQ(before->terminal_outcome->terminal_outcome.failure->effect_boundary,
              ManagerApplyEffectBoundary::kBeforeEffect);
    if (scenario == 5) {
      EXPECT_EQ(fence.acquire_calls, 0);
      EXPECT_EQ(admission.release_calls, 1);
      EXPECT_TRUE(admission.GetAuthoringAdmission().authoring_allowed);
      EXPECT_EQ(coordinator.FailedApplyAcknowledgementStatus(accepted.apply_id, accepted.apply_generation),
                FailedApplyAcknowledgementState::kUnavailable);
      EXPECT_FALSE(journal.ReadFailedApplyRelease(accepted.apply_id, accepted.apply_generation));
      continue;
    }
    EXPECT_EQ(coordinator.FailedApplyAcknowledgementStatus(accepted.apply_id, accepted.apply_generation),
              FailedApplyAcknowledgementState::kAvailable);
    auto unknown_boundary = *before;
    unknown_boundary.terminal_outcome->terminal_outcome.failure->effect_boundary =
        ManagerApplyEffectBoundary::kUnknown;
    EXPECT_FALSE(FailedApplyAcknowledgementEligible(unknown_boundary));
    auto unknown_disposition = *before;
    unknown_disposition.terminal_outcome->terminal_outcome.failure->effect_disposition =
        ManagerApplyEffectDisposition::kUnknown;
    EXPECT_FALSE(FailedApplyAcknowledgementEligible(unknown_disposition));
    auto scene_changed = *before;
    ASSERT_TRUE(scene_changed.affected_scope);
    scene_changed.affected_scope->affected_scope.component_delta.shared_scene_projection_changed = true;
    EXPECT_TRUE(FailedApplyAcknowledgementEligible(scene_changed));
    auto attachment_changed = *before;
    attachment_changed.affected_scope->affected_scope.component_delta
        .attachment_changed_components.push_back(ControllableComponentId("component.changed"));
    ASSERT_TRUE(attachment_changed.affected_scope->affected_scope.component_delta.valid());
    EXPECT_TRUE(FailedApplyAcknowledgementEligible(attachment_changed));
    auto added_component = *before;
    auto &added_delta = added_component.affected_scope->affected_scope.component_delta;
    added_delta.components = {deployment::ApplyComponentChangeDTO{
        ControllableComponentId("component.new"), deployment::ApplyComponentDisposition::kAdd,
        std::nullopt, ContentDigest(std::string(kDigestOne)), {}, {}, {}}};
    ASSERT_TRUE(added_delta.valid());
    EXPECT_TRUE(FailedApplyAcknowledgementEligible(added_component));
    ASSERT_FALSE(admission.lookup_intents.empty());
    const auto held = admission.GetCellAdmissionRecoveryReceipt(
        {admission.lookup_intents.back(), std::nullopt, std::nullopt});
    ASSERT_TRUE(held.ok());
    ASSERT_TRUE(held.value().matched_claim);
    const auto &claim = *held.value().matched_claim;
    if (scenario == 8) {
      EXPECT_GT(claim.acquired_admission_generation.value(),
                claim.intent.expected_admission_generation.value());
    }
    const CellAdmissionClaimReleaseDTO proposed{
        claim.intent.owner_role, claim.intent.owner_transaction_id,
        claim.intent.request_key,
        claim.acquired_admission_generation, claim.claim_generation,
        {scenario == 6 ? CellAdmissionSettlementKindDTO::kOwnerCommit
                       : CellAdmissionSettlementKindDTO::kTerminalEffectsSettled,
         before->terminal_outcome->terminal_outcome_digest}};
    // The Kernel accepts a release naming the claim by role, typed transaction
    // id, both generations and a settlement kind fit for the claim kind.
    const auto expect_release_names_claim = [&](const CellAdmissionClaimReleaseDTO &release) {
      EXPECT_TRUE(ValidateCellAdmissionClaimRelease(release).ok());
      EXPECT_EQ(release.owner_role, proposed.owner_role);
      EXPECT_EQ(release.owner_transaction_id, proposed.owner_transaction_id);
      EXPECT_EQ(release.acquired_admission_generation, proposed.acquired_admission_generation);
      EXPECT_EQ(release.claim_generation, proposed.claim_generation);
      EXPECT_EQ(release.settlement.settlement_kind, proposed.settlement.settlement_kind);
    };
    EXPECT_FALSE(admission.last_release.has_value());

    if (scenario == 0) {
      const auto expect_refusal = [&](const RequestKey &id, const std::string &code) {
        try {
          coordinator.AcknowledgeFailedApply(accepted.apply_id, accepted.apply_generation,
                                              id, acknowledgement_context.source_label);
          ADD_FAILURE() << "pre-attempt refusal unexpectedly succeeded";
        } catch (const core::TypedError &error) {
          EXPECT_EQ(error.code(), code);
          if (code == "fixture_lookup_refused") {
            EXPECT_EQ(error.producer(), "kernel");
          } else {
            const auto *details =
                core::DetailsOf<link::ErrorDetailsComponentActionT>(error.error());
            ASSERT_NE(details, nullptr);
            EXPECT_EQ(details->effect, "none");
          }
        }
        EXPECT_FALSE(journal.ReadFailedApplyRelease(accepted.apply_id, accepted.apply_generation));
        EXPECT_EQ(fence.release_calls, 0);
        EXPECT_EQ(admission.release_calls, 0);
      };
      admission.refuse_lookup = core::MakeError("fixture_lookup_refused");
      expect_refusal(acknowledgement_context.request_key, "fixture_lookup_refused");
      admission.refuse_lookup.reset();
      scene.foreign_current_projection = true;
      expect_refusal(acknowledgement_context.request_key, "manager_command_rejected");
      scene.foreign_current_projection = false;
      fence.affected_active_operations = 1;
      expect_refusal(acknowledgement_context.request_key, "manager_command_rejected");
      fence.affected_active_operations = 0;
      fence.throw_next_status = true;
      expect_refusal(acknowledgement_context.request_key, "manager_command_rejected");
    }

    if (scenario == 7) {
      const auto &accepted_fence = before->fence_acceptance->accepted_fence;
      const ConfigurationFenceStatusQueryDTO query{
          {accepted.apply_id, accepted.apply_generation}, accepted_fence.configuration_fence_id,
          accepted_fence.configuration_fence_generation, accepted_fence.captured_scope};
      const ConfigurationFenceReleaseDTO release_request{
          fence.QueryStatus(query).reconciliation_evidence};
      EXPECT_THROW(journal.CompleteFailedApplyAcknowledgement(accepted.apply_id, accepted.apply_generation),
                   ManagerApplyJournalConflictError);
      journal.BeginFailedApplyRelease(accepted.apply_id, accepted.apply_generation,
                                      acknowledgement_context.request_key,
                                      acknowledgement_context.source_label, release_request);
      EXPECT_THROW(journal.CompleteFailedApplyAcknowledgement(accepted.apply_id, accepted.apply_generation),
                   ManagerApplyJournalConflictError);
      EXPECT_THROW(journal.BeginFailedApplyRelease(accepted.apply_id, accepted.apply_generation,
                                                   acknowledgement_context.request_key,
                                                   acknowledgement_context.source_label, release_request),
                   ManagerApplyJournalConflictError);
      {
        auto &pending_reader = journal;
        static_cast<void>(pending_reader.VerifyIntegrity());
        const auto pending = pending_reader.ReadFailedApplyRelease(accepted.apply_id, accepted.apply_generation);
        ASSERT_TRUE(pending);
        EXPECT_FALSE(pending->released);
        EXPECT_FALSE(pending->acknowledged);
      }
      const auto receipt = fence.Release(release_request);
      journal.CompleteFailedApplyRelease(accepted.apply_id, accepted.apply_generation, receipt);
      // A restart reads the file: every accepted record is written first.
      writer.DrainAndStop();
      sqlite3 *raw = nullptr;
      ASSERT_EQ(sqlite3_open_v2(database.string().c_str(), &raw,
                                SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr), SQLITE_OK);
      EXPECT_NE(sqlite3_exec(raw, "UPDATE manager_apply_failed_release SET acknowledgement_source_label='other'",
                             nullptr, nullptr, nullptr), SQLITE_OK);
      sqlite3_stmt *schema_count = nullptr;
      ASSERT_EQ(sqlite3_prepare_v2(raw, "SELECT count(*) FROM sqlite_master WHERE name NOT LIKE 'sqlite_%'",
                                   -1, &schema_count, nullptr), SQLITE_OK);
      ASSERT_EQ(sqlite3_step(schema_count), SQLITE_ROW);
      EXPECT_EQ(sqlite3_column_int64(schema_count, 0), 27);
      EXPECT_EQ(sqlite3_finalize(schema_count), SQLITE_OK);
      EXPECT_EQ(sqlite3_close(raw), SQLITE_OK);
      SqliteManagerApplyJournal reopened(database, journal.cell_id());
      static_cast<void>(reopened.VerifyIntegrity());
      const auto retained = reopened.ReadFailedApplyRelease(accepted.apply_id, accepted.apply_generation);
      ASSERT_TRUE(retained && retained->released);
      EXPECT_FALSE(retained->acknowledged);
      ManagerNamedApplyCoordinator restarted(
          reopened, plan, *package.bundle_source, *package.artifact_source,
          publication, scene, fence, admission, composition, runtime, runtime,
          maintenance, "linux", {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)},
          [] { return 1'000U; }, [] { return ApplyId(1U); });
      EXPECT_EQ(restarted.FailedApplyAcknowledgementStatus(accepted.apply_id, accepted.apply_generation),
                FailedApplyAcknowledgementState::kUnavailable);
      EXPECT_THROW(restarted.AcknowledgeFailedApply(accepted.apply_id, accepted.apply_generation,
                                                    acknowledgement_context.request_key,
                                                    acknowledgement_context.source_label),
                   core::TypedError);
      EXPECT_EQ(fence.release_calls, 1);
      EXPECT_EQ(admission.release_calls, 0);
      continue;
    }

    if (scenario == 0 || scenario == 3 || scenario == 4 || scenario == 6 || scenario == 8) {
      admission.external_block = scenario == 4;
      EXPECT_NO_THROW(coordinator.AcknowledgeFailedApply(accepted.apply_id, accepted.apply_generation,
                                                         acknowledgement_context.request_key,
                                                         acknowledgement_context.source_label));
      if (scenario != 6) {
        ASSERT_TRUE(admission.last_release);
        expect_release_names_claim(*admission.last_release);
      }
      EXPECT_EQ(admission.release_calls, 1);
      EXPECT_EQ(admission.GetAuthoringAdmission().authoring_allowed, scenario != 4);
      if (scenario == 6) {
        ASSERT_TRUE(admission.last_release);
        EXPECT_EQ(admission.last_release->settlement.settlement_kind,
                  CellAdmissionSettlementKindDTO::kOwnerCommit);
      }
    } else {
      try {
        coordinator.AcknowledgeFailedApply(accepted.apply_id, accepted.apply_generation,
                                           acknowledgement_context.request_key,
                                           acknowledgement_context.source_label);
        FAIL() << "uncertain release unexpectedly succeeded";
      } catch (const core::TypedError &error) {
        EXPECT_EQ(error.code(), "apply_acknowledgement_outcome_unknown");
        const auto *details =
            core::DetailsOf<link::ErrorDetailsApplyT>(error.error());
        ASSERT_NE(details, nullptr);
        EXPECT_EQ(details->stage, scenario == 1 ? "fence_release" : "claim_release");
      }
      EXPECT_FALSE(admission.GetAuthoringAdmission().authoring_allowed);
      EXPECT_EQ(admission.release_calls, scenario == 1 ? 0 : 1);
    }
    const auto retained = journal.ReadFailedApplyRelease(accepted.apply_id, accepted.apply_generation);
    ASSERT_TRUE(retained);
    EXPECT_EQ(retained->acknowledgement_request_key, acknowledgement_context.request_key);
    EXPECT_EQ(retained->acknowledgement_source_label, acknowledgement_context.source_label);
    EXPECT_EQ(retained->released.has_value(), scenario != 1);
    const bool acknowledged = scenario == 0 || scenario == 3 || scenario == 4 || scenario == 6 || scenario == 8;
    EXPECT_EQ(retained->acknowledged, acknowledged);
    const auto reopened = reader.ReadFailedApplyRelease(accepted.apply_id, accepted.apply_generation);
    ASSERT_TRUE(reopened);
    EXPECT_EQ(reopened->acknowledged, acknowledged);
    static_cast<void>(reader.VerifyIntegrity());
    EXPECT_EQ(coordinator.FailedApplyAcknowledgementStatus(accepted.apply_id, accepted.apply_generation),
              acknowledged ? FailedApplyAcknowledgementState::kAcknowledged
                           : FailedApplyAcknowledgementState::kUnavailable);
    EXPECT_EQ(fence.release_calls, 1);
    EXPECT_NE(coordinator.FailedApplyAcknowledgementStatus(accepted.apply_id, accepted.apply_generation),
              FailedApplyAcknowledgementState::kAvailable);
    EXPECT_THROW(coordinator.AcknowledgeFailedApply(accepted.apply_id, accepted.apply_generation,
                                                    acknowledgement_context.request_key,
                                                    acknowledgement_context.source_label),
                 core::TypedError);
    EXPECT_EQ(fence.release_calls, 1);
    const auto after = journal.ReadStatus(accepted.apply_id, accepted.apply_generation);
    ASSERT_TRUE(after && after->terminal_outcome);
    EXPECT_EQ(after->terminal_outcome->terminal_outcome_digest,
              before->terminal_outcome->terminal_outcome_digest);
    EXPECT_EQ(runtime.start_effect_calls, 0);
    EXPECT_EQ(runtime.stop_calls, 0);
    EXPECT_EQ(scene.begin_calls, 0);
    EXPECT_EQ(publication.publish_calls, 0);
  }
}


// Real Scene owner protocol with native participant test clients. Production
// host registration is separately qualified; no Scene row/status is faked.
class AdoptionProjection final : public IPlannerSceneProjection {
public:
  explicit AdoptionProjection(ProjectionExecutionHostBindingDTO binding)
      : health_{std::move(binding), 1U, ProjectionHealthState::kUninitialized,
                std::nullopt, 1U, ContentDigest(std::string(kDigestOne)), std::nullopt} {}
  void Qualify(const ProjectionRevisionDTO &target) {
    health_.state = ProjectionHealthState::kHealthy;
    health_.active_projection_revision = target;
    ++health_.source_sequence;
  }
  ProjectionHealthDTO ProjectionHealth() const override { return health_; }
  ProjectionCommitResultDTO ApplyTransaction(const SceneTransactionDTO &request) override {
    ++effect_calls;
    Qualify(request.proposed_projection_revision);
    ++*health_.native_projection_generation;
    return {request.transaction_sequence, request.proposed_projection_revision,
            ProjectionCommitResultStateDTO::kCommitted, request.proposed_projection_revision,
            health_.native_projection_generation, false, health_, std::nullopt};
  }
  ProjectionCommitResultDTO RebuildProjection(const NativeProjectionRebuildDTO &request) override {
    if (!request.valid() || request.expected_execution_host_binding != health_.execution_host_binding)
      throw std::runtime_error("foreign test native rebuild");
    ++effect_calls;
    if (std::exchange(accept_next_rebuild, false)) {
      pending_target = request.target_projection_revision;
      health_.state = ProjectionHealthState::kRebuilding;
      health_.active_projection_revision = std::nullopt;
      ++health_.source_sequence;
      return {std::nullopt, request.target_projection_revision, ProjectionCommitResultStateDTO::kAccepted,
              std::nullopt, health_.native_projection_generation, false, health_, std::nullopt};
    }
    Qualify(request.target_projection_revision);
    ++*health_.native_projection_generation;
    return {std::nullopt, request.target_projection_revision, ProjectionCommitResultStateDTO::kCommitted,
            request.target_projection_revision, health_.native_projection_generation, false,
            health_, std::nullopt};
  }
  NativeProjectionBootstrapRebuildResultDTO RebuildBootstrapProjection(
      const NativeProjectionBootstrapRebuildDTO &) override { throw std::logic_error("native bootstrap unused"); }
  NativeProjectionBootstrapStatusDTO BootstrapProjectionStatus(
      const NativeProjectionBootstrapStatusQueryDTO &) const override { throw std::logic_error("native bootstrap unused"); }
  Result<CollisionWorldLeaseInventory> RetainProjection(const ProjectionRevisionDTO &, ProjectionLeaseId) override {
    return Result<CollisionWorldLeaseInventory>::Err(core::MakeError("unsupported_capability"));
  }
  Result<ProjectionLeaseBindingDTO> RetainProjectionBinding(
      const ProjectionRevisionDTO &revision, ProjectionLeaseId lease) override {
    if (!health_.healthy_for_target(revision) || lease.empty() || !leases_.insert(lease).second)
      return Result<ProjectionLeaseBindingDTO>::Err(core::MakeError("live_scene_snapshot_unavailable"));
    return Result<ProjectionLeaseBindingDTO>::Ok({revision, std::move(lease)});
  }
  void ReleaseProjection(const ProjectionLeaseId &lease) override { leases_.erase(lease); }
  Result<SceneFrameResolutionReceiptDTO> ResolveSceneFrame(const SceneFrameResolutionQueryDTO &query) const override {
    if (!query.valid() || !leases_.contains(query.projection_binding.projection_lease_id))
      return Result<SceneFrameResolutionReceiptDTO>::Err(core::MakeError("live_scene_snapshot_unavailable"));
    const auto *carrier = std::get_if<TargetCarrierSceneFrameRefDTO>(&query.selector);
    if (!carrier) return Result<SceneFrameResolutionReceiptDTO>::Err(core::MakeError("missing_reference"));
    const SceneFrameResolutionReceiptDTO receipt{
        ResolvedComponentModelFrameDTO{carrier->controllable_component_id, ModelInstanceId("model.1"),
                                      FrameRoleId("asset_tool_frame"), "compiled_asset_tool_frame",
                                      ModelRevision("model-revision-1")},
        Pose3DTO{}, {ComponentAttachmentRevision("component-attachment-revision-1")},
        query.projection_binding, std::nullopt, ContentDigest(std::string(kDigestTwo))};
    return Result<SceneFrameResolutionReceiptDTO>::Ok(receipt);
  }
  Result<CollisionPolicySnapshot> ProjectEffectiveCollisionPolicy(
      const LogicalSceneSnapshotDTO &snapshot, std::uint64_t revision) const override {
    auto policy = snapshot.configured_collision_policy;
    policy.revision.revision_id = revision;
    policy.revision.content_hash = logical_scene_identity::ComputeCollisionPolicyContentDigest(policy).value();
    return Result<CollisionPolicySnapshot>::Ok(std::move(policy));
  }
  void CompletePendingRebuild() {
    if (!pending_target) throw std::logic_error("no native job to complete");
    Qualify(*pending_target);
    pending_target.reset();
  }
  bool accept_next_rebuild{};
  std::optional<ProjectionRevisionDTO> pending_target{};
  std::size_t effect_calls{};
private:
  ProjectionHealthDTO health_;
  std::set<ProjectionLeaseId> leases_;
};

class AdoptionProjectionResolver final : public IPlannerSceneProjectionResolver {
public:
  Result<std::shared_ptr<IPlannerSceneProjection>> ResolveProjection(
      const ProjectionExecutionHostBindingDTO &binding) const override {
    for (const auto &client : clients) {
      if (client->ProjectionHealth().execution_host_binding == binding)
        return Result<std::shared_ptr<IPlannerSceneProjection>>::Ok(client);
    }
    return Result<std::shared_ptr<IPlannerSceneProjection>>::Err(core::MakeError("missing_reference"));
  }
  std::vector<std::shared_ptr<AdoptionProjection>> clients;
};

std::vector<ProjectionExecutionHostBindingDTO> AdoptionBindings(
    const deployment::RetainedBundle &bundle, const RuntimeEpoch &epoch) {
  std::vector<ProjectionExecutionHostBindingDTO> result;
  for (const auto &provider : bundle.value().capability_provider_bindings) {
    if (!core::RequiresNativeSceneProjection(provider.capability_id, provider.capability_definition_revision)) continue;
    std::set<RuntimeUnitId> units;
    for (const auto &endpoint : provider.endpoint_bindings) {
      if (endpoint.source_kind == CapabilityEndpointSourceKind::kRuntimeUnit) {
        const auto *unit = std::get_if<RuntimeUnitId>(&endpoint.source_id);
        if (!unit) throw std::runtime_error("malformed native fixture endpoint");
        units.insert(*unit);
      }
    }
    if (units.size() != 1U) throw std::runtime_error("fixture native provider lacks exact unit");
    result.push_back({provider.capability_provider_binding_id, provider.capability_provider_binding_revision,
                      *units.begin(), epoch});
  }
  std::sort(result.begin(), result.end(), CanonicalProjectionNativeBindingLess);
  return result;
}

class OriginalSceneAdapter final : public IManagerSceneProjectionMaintenancePort {
public:
  OriginalSceneAdapter(scene::LogicalSceneOwner &owner, AggregateFencePort &fence)
      : owner_(owner), fence_(fence) {}
  ProjectionRevisionDTO CurrentProjectionRevision() const override { return owner_.CurrentProjectionRevision(); }
  ProjectionAggregateHealthDTO ActiveProjectionHealth() const override { return owner_.ActiveProjectionHealth(); }
  ProjectionMaintenanceInitializationStatusDTO BeginMaintenanceInitialization(
      const ProjectionMaintenanceInitializationRequestDTO &) override {
    ++ordinary_begin_calls; throw std::logic_error("linked path called ordinary Scene Begin");
  }
  ProjectionMaintenanceInitializationStatusDTO InstallInitialScene(
      const ProjectionMaintenanceInitializationRequestDTO &) override {
    ++ordinary_install_calls; throw std::logic_error("linked path called ordinary Scene Install");
  }
  ProjectionMaintenanceInitializationStatusDTO CompleteMaintenanceInitialization(
      const ProjectionMaintenanceCompletionDTO &) override {
    ++ordinary_complete_calls; throw std::logic_error("linked path called ordinary Scene Complete");
  }
  std::optional<ProjectionMaintenanceInitializationStatusDTO> ReadMaintenanceInitialization(
      const ProjectionMaintenanceInitializationQueryDTO &query) const override {
    return owner_.ReadMaintenanceInitialization(query);
  }
  std::vector<ProjectionHealthDTO> StageOriginalManagerConfigurationAdoption(
      const core::QualifiedSceneConfigurationAdoptionRequestDTO &request,
      const core::ApplyFenceAcquireAttemptQueryDTO &attempt) override {
    ++stage_calls;
    if (before_configuration_stage) before_configuration_stage(request);
    auto result = owner_.StageOriginalManagerConfigurationAdoption(request, fence_, attempt);
    if (after_configuration_stage) after_configuration_stage();
    return result;
  }
  std::vector<ProjectionHealthDTO> ReadOriginalManagerConfigurationAdoptionProjectionHealth(
      const core::QualifiedSceneConfigurationAdoptionRequestDTO &request,
      const core::ApplyFenceAcquireAttemptQueryDTO &attempt) override {
    ++stage_read_calls;
    if (configuration_event) configuration_event("Read");
    return owner_.ReadOriginalManagerConfigurationAdoptionProjectionHealth(request, fence_, attempt);
  }
  ProjectionMaintenanceInitializationStatusDTO BeginOriginalManagerConfigurationAdoption(
      const core::QualifiedSceneConfigurationAdoptionRequestDTO &request) override {
    ++begin_calls;
    if (configuration_event) configuration_event("Begin");
    return owner_.BeginOriginalManagerConfigurationAdoption(request, fence_);
  }
  ProjectionMaintenanceInitializationStatusDTO CompleteOriginalManagerConfigurationAdoption(
      const core::QualifiedSceneConfigurationAdoptionRequestDTO &request,
      const core::ActiveBundlePublicationReceiptDTO &receipt) override {
    ++complete_calls;
    if (configuration_event) configuration_event("Complete");
    return owner_.CompleteOriginalManagerConfigurationAdoption(request, receipt, fence_);
  }
  void EndOriginalManagerConfigurationAdoption(
      const ApplyId &apply_id, const ApplyGeneration apply_generation,
      const std::optional<ActiveBundlePublicationReceiptDTO> &publication) override {
    ++end_calls;
    owner_.EndOriginalManagerConfigurationAdoption(apply_id, apply_generation, publication);
  }
  int end_calls{};
  std::function<void(const core::QualifiedSceneConfigurationAdoptionRequestDTO &)> before_configuration_stage;
  std::function<void()> after_configuration_stage;
  std::function<void(const std::string &)> configuration_event;
  int ordinary_begin_calls{}, ordinary_install_calls{}, ordinary_complete_calls{},
      stage_calls{}, stage_read_calls{}, begin_calls{}, complete_calls{};
private:
  scene::LogicalSceneOwner &owner_;
  AggregateFencePort &fence_;
};

ActiveBundlePublicationReceiptDTO EstablishActualScenePredecessor(
    scene::LogicalSceneOwner &owner, ScriptedPublicationStore &publication,
    const deployment::CanonicalEmptyRetainedBundleAdmission &admission,
    const deployment::RetainedBundle &predecessor,
    const std::vector<ProjectionExecutionHostBindingDTO> &bindings) {
  const auto accepted = owner.BeginProjectionBootstrap(
      {BootstrapId("actual-scene-bootstrap"), BootstrapGeneration(1U), admission.cell_id(),
       admission.retained_bundle().value(), {}});
  static_cast<void>(owner.RebuildProjectionBootstrap(
      {accepted.bootstrap_id, accepted.bootstrap_generation, accepted.canonical_empty_target}));
  const ActiveBundlePublicationReceiptDTO bootstrap{
      {BootstrapPublicationTransactionDTO{accepted.bootstrap_id, accepted.bootstrap_generation},
       accepted.canonical_empty_target, accepted.canonical_empty_target.retained_bundle_id,
       accepted.canonical_empty_target.graph_revision, std::nullopt, ContentDigest(std::string(kDigestOne))},
      ActiveBundlePublicationGeneration(1U), ContentDigest(std::string(kDigestTwo))};
  publication.SetCurrent(bootstrap);
  const auto finalized = owner.FinalizeProjectionBootstrap(
      {accepted.bootstrap_id, accepted.bootstrap_generation, accepted.canonical_empty_target, bootstrap});
  if (finalized.state != ProjectionBootstrapFinalizeResultState::kFinalized)
    throw std::runtime_error("actual Scene bootstrap did not finalize");
  if (predecessor.retained_bundle_id() == admission.retained_bundle().retained_bundle_id()) return bootstrap;
  const ProjectionMaintenanceInitializationRequestDTO request{
      ApplyId(99U), ApplyGeneration(1U), accepted.canonical_empty_target,
      predecessor.value(), bindings};
  static_cast<void>(owner.BeginMaintenanceInitialization(request));
  const auto installed = owner.InstallInitialScene(request);
  const ActiveBundlePublicationReceiptDTO receipt{
      {NamedApplyPublicationTransactionDTO{request.apply_id, request.apply_generation},
       installed.target_projection_revision, predecessor.retained_bundle_id(),
       predecessor.value().cell_graph.graph_revision, bootstrap.publication_generation,
       ContentDigest(std::string(kDigestOne))},
      ActiveBundlePublicationGeneration(2U), ContentDigest(std::string(kDigestTwo))};
  publication.SetCurrent(receipt);
  const auto completed = owner.CompleteMaintenanceInitialization(
      {request.apply_id, request.apply_generation, installed.target_projection_revision,
       installed.authoritative_snapshot_identity, receipt});
  if (completed.state != ProjectionMaintenanceInitializationState::kCompleted)
    throw std::runtime_error("actual Scene predecessor did not complete");
  return receipt;
}

// Runtime-only regression fixture: establish a real Scene over the
// admitted canonical-empty predecessor, then preserve it through M Apply.
struct RuntimeConfigurationSceneFixture final {
  RuntimeConfigurationSceneFixture(const std::filesystem::path &package_root,
      const RuntimePackage &package, ScriptedPublicationStore &publication,
      IKernelCellAdmissionPort &cell_admission)
      : empty(MaterializeRosRuntimePackage(package_root, true)),
        admission(deployment::detail::publish_cell_scoped_canonical_empty_admission(
            package_root,
            deployment::cell_scoped_canonical_empty_admission_filename(
                package.bundle->value().cell_graph.cell_id), *empty.bundle)),
        owner(admission, publication, *package.bundle_source, resolver,
              cell_admission),
        predecessor(EstablishActualScenePredecessor(
            owner, publication, admission, *empty.bundle, {})),
        snapshot_bytes(scene::EncodeLogicalSceneSnapshot(*owner.LogicalSnapshot())) {}

  RuntimePackage empty;
  deployment::CanonicalEmptyRetainedBundleAdmission admission;
  AdoptionProjectionResolver resolver;
  scene::LogicalSceneOwner owner;
  ActiveBundlePublicationReceiptDTO predecessor;
  std::string snapshot_bytes;
};

TEST(ManagerNamedApplyCoordinator,
     CapturesOnceProgressesWithoutBundleReloadAndReplaysWithoutEffects) {
  for (const int settlement_scenario : {0, 1, 2, 3}) {
    SCOPED_TRACE(settlement_scenario);
    const bool defer_renewal = settlement_scenario != 0;
    const bool fail_release = settlement_scenario == 2;
    const bool fail_journal_read = settlement_scenario == 3;
    ScopedPackageRoot package_root;
    ScopedPackageRoot state_root;
    auto package = MaterializeRosRuntimePackage(
        package_root.path(), true, deployment::test::kLite6ArmTargetId, {},
        true);
    RefusingBundleReloadSource bundle_source(*package.bundle_source);
    const auto intent_template = ApplyIntent(*package.bundle);
    const auto initial_predecessor = PredecessorPublication(intent_template);
    SqliteManagerApplyJournal journal(state_root.path() / "named-apply.sqlite3",
                                      package.bundle->value().cell_graph.cell_id);
    auto &independent_reader = journal;
    ScriptedPublicationStore publication_store(initial_predecessor, &independent_reader);
    ScriptedCellAdmissionPort cell_admission;
    RuntimeConfigurationSceneFixture actual_scene(
        package_root.path(), package, publication_store, cell_admission);
    const auto &predecessor = actual_scene.predecessor;
    ASSERT_NE(predecessor.request.candidate_retained_bundle_id, package.bundle->retained_bundle_id());
    ASSERT_EQ(actual_scene.empty.bundle->value().cell_graph.cell_id, package.bundle->value().cell_graph.cell_id);
    ASSERT_TRUE(package.bundle->value().cell_graph.controllable_components.empty());
    ASSERT_TRUE(package.bundle->value().cell_graph.control_domains.empty());
    const auto continuity = VerifyExecutionHostContinuity(
        *actual_scene.empty.bundle, *package.bundle, *package.artifact_source);
    ASSERT_TRUE(continuity.ok()) << core::ErrorJson(continuity.error());
    FixedActiveRuntimePlanSource active_plan_source(
        predecessor, BuildVerifiedRuntimeConvergencePlan(
            *actual_scene.empty.bundle, *actual_scene.empty.artifact_source, "linux",
            {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)}));
    ScriptedRuntimePorts runtime_ports(independent_reader);
    AggregateFencePort kernel_fence(independent_reader, predecessor);
    OriginalSceneAdapter scene_owner(actual_scene.owner, kernel_fence);
    const auto actual_runtime_plan = BuildVerifiedRuntimeConvergencePlan(
        *package.bundle, *package.artifact_source, "linux",
        {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)});
    ASSERT_EQ(actual_runtime_plan.size(), 1U);
    kernel_fence.original_execution_host = ExecutionHostEpochDTO{
        actual_runtime_plan.front().runtime_unit_id,
        RuntimeEpoch("process-epoch-1"),
        ContentDigest(std::string(kDigestOne)), predecessor.publication_generation};
    kernel_fence.allow_prepublication_status = true;
    ScriptedRuntimeCompositionPort runtime_composition;
    ASSERT_TRUE(deployment::verify_retained_bundle_identity(*actual_scene.empty.bundle));
    const auto &installed_graph = actual_scene.empty.bundle->value().cell_graph;
    ASSERT_TRUE(installed_graph.controllable_components.empty());
    ASSERT_TRUE(installed_graph.control_domains.empty());
    ASSERT_TRUE(installed_graph.control_bindings.empty());
    // This fresh scripted owner has launched no component processes. Its exact
    // verified predecessor and host/Manager epochs qualify that known inventory;
    // an uncomposed inspection on any other fixture still refuses.
    const ManagerComponentProcessInventoryRequestDTO installed_scope{
        predecessor.request.candidate_projection_revision,
        predecessor.publication_generation,
        predecessor.durable_public_pointer_content_digest,
        kernel_fence.original_execution_host->runtime_unit_id,
        kernel_fence.original_execution_host->runtime_epoch, true};
    ASSERT_TRUE(installed_scope.valid());
    ASSERT_EQ(installed_scope.predecessor_projection_revision.retained_bundle_id,
              actual_scene.empty.bundle->retained_bundle_id());
    ASSERT_EQ(installed_scope.predecessor_projection_revision.graph_revision,
              installed_graph.graph_revision);
    const std::vector<ManagerComponentProcessOccurrenceDTO> installed_processes{};
    runtime_composition.installed_processes =
        [installed_scope, installed_processes](
            const ManagerComponentProcessInventoryRequestDTO &request) {
          if (!request.valid() || request != installed_scope) {
            return Result<ManagerComponentProcessInventoryResultDTO>::Err(
                core::MakeError("fixture_installed_inventory_foreign"));
          }
          return Result<ManagerComponentProcessInventoryResultDTO>::Ok(
              {request, installed_processes, std::nullopt});
        };
    ManagerActiveRuntimeCoordinator active_runtime(
        active_plan_source, runtime_ports, runtime_ports, [] { return 1'000U; });
    AlwaysIdleMaintenanceGate maintenance_gate;
    ManagerPlannedMaintenanceCoordinator planned_maintenance(
        active_plan_source, maintenance_gate);
    // Release calls the Kernel refused; a refused release leaves the
    // settlement pending and the next heartbeat proves it again (OD-188 P1).
    int refused_release_calls = 0;
    std::vector<std::pair<std::string, std::string>> recorded_failures;
    ErrorReferenceSource record_references(1U);
    bool successor_renewal_available = !defer_renewal;
    std::vector<ManagerApplySettlementAttempt> settlement_attempts;
    std::optional<ManagerApplyIntentDTO> settlement_successor;
    // OD-387: replays made inside the success settlement, while the Apply
    // step holds the lane and the success is already journaled.
    std::optional<ManagerNamedApplyRequestDTO> replay_in_window;
    std::vector<ManagerNamedApplyResult> replays_in_window;
    ManagerNamedApplyCoordinator coordinator(
        journal, active_plan_source, bundle_source,
        *package.artifact_source, publication_store, scene_owner,
        kernel_fence, cell_admission, runtime_composition, runtime_ports,
        runtime_ports, planned_maintenance, "linux",
        {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)},
        [] { return 1'000U; },
        [] { return ApplyId(1U); },
        {},
        [&](const ManagerApplyIntentDTO &intent,
            const ManagerApplySettlementAttempt attempt) {
          settlement_attempts.push_back(attempt);
          if (settlement_successor) {
            EXPECT_EQ(intent, *settlement_successor);
          } else {
            settlement_successor = intent;
          }
          EXPECT_EQ(intent.candidate_retained_bundle_id,
                    package.bundle->retained_bundle_id());
          EXPECT_EQ(intent.candidate_graph_revision,
                    package.bundle->value().cell_graph.graph_revision);
          const auto terminal = independent_reader.ReadTerminalOutcome(
              intent.apply_id, intent.apply_generation);
          EXPECT_TRUE(terminal.has_value());
          if (!terminal) return false;
          EXPECT_TRUE(terminal->terminal_outcome.succeeded());
          EXPECT_TRUE(independent_reader.ReadPublicationReceipt(
              intent.apply_id, intent.apply_generation).has_value());
          EXPECT_EQ(publication_store.publish_calls, 1);
          EXPECT_EQ(cell_admission.release_calls, refused_release_calls);
          EXPECT_FALSE(cell_admission.GetAuthoringAdmission().authoring_allowed);
          // Status reads the journal, then this fact: still `pending`.
          EXPECT_TRUE(coordinator.SuccessSettlementPending(intent.apply_id));
          if (replay_in_window)
            replays_in_window.push_back(coordinator.AcceptOrReplay(*replay_in_window));
          return successor_renewal_available;
        },
        {},
        [&](const ErrorDTO &error, const std::string_view event_type) {
          recorded_failures.emplace_back(error.code, event_type);
          auto kept = error;
          SetReference(kept, record_references.Next());
          return kept;
        });
    const ManagerNamedApplyRequestDTO request{
        intent_template.request_context,
        package.bundle->value().deployment_revision,
        predecessor.request.candidate_retained_bundle_id,
        predecessor.request.candidate_graph_revision,
        package.bundle->retained_bundle_id(),
        intent_template.prepared_activation,
        cell_admission.GetAuthoringAdmission().admission_generation,
        std::nullopt,
        ManagerSceneInitialization::kPreserve, ManagerApplyKind::kApply, core::RequestAttributionDTO{},
    };
    replay_in_window = request;

    int prepare_acknowledgements = 0;
    const auto accepted = coordinator.AcceptOrReplay(request,
        [&](const auto &original, const auto &candidate, const auto &acknowledgement) {
          ++prepare_acknowledgements;
          EXPECT_EQ(original.request_context, request.request_context);
          EXPECT_EQ(candidate.canonical_bytes(), package.bundle->canonical_bytes());
          EXPECT_TRUE(acknowledgement.valid());
          EXPECT_EQ(acknowledgement.outcome, HostApplyOutcome::kSucceeded);
          ASSERT_TRUE(runtime_composition.last_request.has_value());
          EXPECT_EQ(runtime_composition.last_request->apply,
                    (NamedApplyPublicationTransactionDTO{original.apply_id,
                                                         original.apply_generation}));
          EXPECT_EQ(scene_owner.ordinary_install_calls, 0);
          EXPECT_EQ(publication_store.publish_calls, 0);
          EXPECT_EQ(runtime_composition.calls, 1);
        });
    ASSERT_EQ(accepted.state, ManagerNamedApplyResultState::kPending);
    EXPECT_FALSE(accepted.request_replayed);
    ASSERT_TRUE(journal.ReadRequest(request.request_context.request_key));
    const auto pending_replay = coordinator.AcceptOrReplay(request,
        [](const auto &, const auto &, const auto &) {
          ADD_FAILURE() << "pending replay replaced the original capture";
        });
    EXPECT_EQ(pending_replay.state, ManagerNamedApplyResultState::kPending);
    EXPECT_TRUE(pending_replay.request_replayed);
    EXPECT_EQ(prepare_acknowledgements, 0);
    EXPECT_EQ(runtime_ports.ensure_calls, 0);
    EXPECT_EQ(scene_owner.begin_calls, 0);

    // Continue must use the accepted bundles, not look them up again. Retained
    // executable products remain available for their separate verification and
    // process initialization.
    const auto accepted_bundle_reads = bundle_source.read_calls;
    bundle_source.refuse_reads = true;
    EXPECT_FALSE(coordinator.PendingSettlementForHeartbeat().has_value());
    auto completed = coordinator.RecoverIncompleteApply();
    ASSERT_TRUE(completed.has_value());
    const NamedApplyPublicationTransactionDTO completed_reference{
        completed->apply_id, completed->apply_generation};
    if (defer_renewal) {
      EXPECT_EQ(completed->state, ManagerNamedApplyResultState::kPending);
      EXPECT_TRUE(completed->settlement_pending);
      EXPECT_FALSE(completed->terminal_outcome.has_value());
      EXPECT_EQ(settlement_attempts,
                (std::vector<ManagerApplySettlementAttempt>{
                    ManagerApplySettlementAttempt::kInitial}));
      ASSERT_TRUE(settlement_successor.has_value());
      const auto heartbeat_reference = coordinator.PendingSettlementForHeartbeat();
      ASSERT_TRUE(heartbeat_reference.has_value());
      EXPECT_EQ(*heartbeat_reference, completed_reference);
      const auto durable_success = independent_reader.ReadTerminalOutcome(
          completed->apply_id, completed->apply_generation);
      ASSERT_TRUE(durable_success.has_value());
      ASSERT_TRUE(durable_success->terminal_outcome.succeeded());
      EXPECT_EQ(cell_admission.release_calls, 0);
      EXPECT_FALSE(cell_admission.GetAuthoringAdmission().authoring_allowed);
      // OD-387: the success is journaled but its claim is not released, so
      // Apply status (journal, then this fact) reads `pending` and the
      // published Apply record is not yet terminal.
      EXPECT_TRUE(coordinator.SuccessSettlementPending(completed->apply_id));
      EXPECT_EQ(coordinator.SuccessSettlementPendingApply(),
                std::optional(completed->apply_id));

      // Apply progression and request replay do not invent another heartbeat.
      const auto progression = coordinator.RecoverIncompleteApply();
      ASSERT_TRUE(progression.has_value());
      EXPECT_TRUE(progression->settlement_pending);
      const auto waiting_replay = coordinator.AcceptOrReplay(request);
      EXPECT_EQ(waiting_replay.state, ManagerNamedApplyResultState::kPending);
      EXPECT_TRUE(waiting_replay.settlement_pending);
      EXPECT_FALSE(waiting_replay.terminal_outcome.has_value());
      EXPECT_EQ(settlement_attempts.size(), 1U);
      EXPECT_EQ(runtime_ports.ensure_calls, 1);
      EXPECT_EQ(runtime_composition.calls, 1);
      EXPECT_EQ(publication_store.publish_calls, 1);
      auto another_request = request;
      another_request.request_context.request_key =
          TestRequestKey("request.while-settlement-held");
      EXPECT_THROW(static_cast<void>(coordinator.AcceptOrReplay(another_request)),
                   ManagerNamedApplyBusyError);
      const NamedApplyPublicationTransactionDTO foreign_reference{
          ApplyId(completed->apply_id.value() + 1U), completed->apply_generation};
      EXPECT_FALSE(coordinator.RetryPendingSettlementOnHeartbeat(
          foreign_reference).has_value());
      auto stale_generation = *heartbeat_reference;
      stale_generation.apply_generation = ApplyGeneration(
          stale_generation.apply_generation.value() + 1U);
      EXPECT_FALSE(coordinator.RetryPendingSettlementOnHeartbeat(
          stale_generation).has_value());
      EXPECT_EQ(settlement_attempts.size(), 1U);
      EXPECT_EQ(cell_admission.release_calls, 0);
      EXPECT_EQ(coordinator.PendingSettlementForHeartbeat(), heartbeat_reference);
      EXPECT_EQ(runtime_composition.calls, 1);
      EXPECT_EQ(publication_store.publish_calls, 1);

      // A failed ordinary-heartbeat proof keeps the exact successful operation
      // and claim pending; the next ordinary heartbeat can reuse current proof.
      const auto still_waiting = coordinator.RetryPendingSettlementOnHeartbeat(
          *heartbeat_reference);
      ASSERT_TRUE(still_waiting.has_value());
      EXPECT_TRUE(still_waiting->settlement_pending);
      EXPECT_EQ(cell_admission.release_calls, 0);
      EXPECT_FALSE(cell_admission.GetAuthoringAdmission().authoring_allowed);
      EXPECT_EQ(independent_reader.ReadTerminalOutcome(
                    completed->apply_id, completed->apply_generation),
                durable_success);
      EXPECT_EQ(coordinator.PendingSettlementForHeartbeat(), heartbeat_reference);
      successor_renewal_available = true;
      if (fail_journal_read) {
        const auto attempts_before_read_error = settlement_attempts;
        journal.Close();
        SqliteManagerApplyJournal reopened_reader(state_root.path() / "named-apply.sqlite3",
                                                  package.bundle->value().cell_graph.cell_id);
        const auto metadata = coordinator.RecoverIncompleteApply();
        ASSERT_TRUE(metadata.has_value());
        EXPECT_EQ(metadata->state, ManagerNamedApplyResultState::kPending);
        EXPECT_EQ(metadata->apply_id, heartbeat_reference->apply_id);
        EXPECT_EQ(metadata->apply_generation, heartbeat_reference->apply_generation);
        EXPECT_TRUE(metadata->settlement_pending);
        EXPECT_FALSE(metadata->terminal_outcome.has_value());
        EXPECT_EQ(coordinator.PendingSettlementForHeartbeat(), heartbeat_reference);
        EXPECT_EQ(settlement_attempts, attempts_before_read_error);
        EXPECT_EQ(cell_admission.release_calls, 0);
        // OD-188 P1 (ported): a failed retry no longer drops the settlement
        // and throws into the lane; it stays pending for the next heartbeat.
        const auto unreadable = coordinator.RetryPendingSettlementOnHeartbeat(
            *heartbeat_reference);
        ASSERT_TRUE(unreadable.has_value());
        EXPECT_TRUE(unreadable->settlement_pending);
        EXPECT_TRUE(coordinator.SuccessSettlementPending(completed->apply_id));
        EXPECT_EQ(coordinator.PendingSettlementForHeartbeat(), heartbeat_reference);
        EXPECT_EQ(settlement_attempts, attempts_before_read_error);
        EXPECT_EQ(cell_admission.release_calls, 0);
        EXPECT_FALSE(cell_admission.GetAuthoringAdmission().authoring_allowed);
        EXPECT_EQ(reopened_reader.ReadTerminalOutcome(
                      completed->apply_id, completed->apply_generation),
                  durable_success);
        EXPECT_TRUE(coordinator.RetryPendingSettlementOnHeartbeat(
            *heartbeat_reference)->settlement_pending);
        EXPECT_EQ(settlement_attempts, attempts_before_read_error);
        // Recorded once, however often the heartbeat retries it.
        ASSERT_EQ(recorded_failures.size(), 1U);
        EXPECT_EQ(recorded_failures.front().second, "apply_settlement_deferred");
        EXPECT_EQ(publication_store.publish_calls, 1);
        EXPECT_EQ(runtime_composition.calls, 1);
        continue;
      }
      if (fail_release) {
        // OD-188 P1 (ported): a refused release stays the pending
        // settlement; the next heartbeat retries it and it settles.
        cell_admission.refuse_release = true;
        const auto refused = coordinator.RetryPendingSettlementOnHeartbeat(
            *heartbeat_reference);
        ASSERT_TRUE(refused.has_value());
        EXPECT_TRUE(refused->settlement_pending);
        EXPECT_TRUE(coordinator.SuccessSettlementPending(completed->apply_id));
        EXPECT_EQ(coordinator.PendingSettlementForHeartbeat(), heartbeat_reference);
        EXPECT_EQ(cell_admission.release_calls, 1);
        EXPECT_FALSE(cell_admission.last_release.has_value());
        EXPECT_FALSE(cell_admission.GetAuthoringAdmission().authoring_allowed);
        EXPECT_EQ(independent_reader.ReadTerminalOutcome(
                      completed->apply_id, completed->apply_generation),
                  durable_success);
        refused_release_calls = cell_admission.release_calls;
        cell_admission.refuse_release = false;
        const auto settled = coordinator.RetryPendingSettlementOnHeartbeat(
            *heartbeat_reference);
        ASSERT_TRUE(settled.has_value());
        EXPECT_EQ(settled->state, ManagerNamedApplyResultState::kSucceeded);
        EXPECT_FALSE(settled->settlement_pending);
        EXPECT_FALSE(coordinator.SuccessSettlementPending(completed->apply_id));
        EXPECT_EQ(coordinator.AcceptOrReplay(request).state,
                  ManagerNamedApplyResultState::kSucceeded);
        EXPECT_FALSE(coordinator.PendingSettlementForHeartbeat().has_value());
        EXPECT_EQ(cell_admission.release_calls, 2);
        EXPECT_TRUE(cell_admission.GetAuthoringAdmission().authoring_allowed);
        // The lane never parked: a later Apply is no longer refused as busy
        // by the settlement (it fails later on its own fixture inputs).
        auto later_request = request;
        later_request.request_context.request_key = TestRequestKey("request.after-settlement");
        try {
          static_cast<void>(coordinator.AcceptOrReplay(later_request));
        } catch (const ManagerNamedApplyBusyError &) {
          ADD_FAILURE() << "a settled release still refused the next Apply as busy";
        } catch (const std::exception &) {
        }
        EXPECT_EQ(runtime_composition.calls, 1);
        EXPECT_EQ(publication_store.publish_calls, 1);
        continue;
      }
      completed = coordinator.RetryPendingSettlementOnHeartbeat(*heartbeat_reference);
      ASSERT_TRUE(completed.has_value());
      EXPECT_EQ(settlement_attempts,
                (std::vector<ManagerApplySettlementAttempt>{
                    ManagerApplySettlementAttempt::kInitial,
                    ManagerApplySettlementAttempt::kOrdinaryHeartbeat,
                    ManagerApplySettlementAttempt::kOrdinaryHeartbeat}));
      EXPECT_EQ(completed->terminal_outcome,
                std::optional(durable_success->terminal_outcome));
    } else {
      EXPECT_EQ(settlement_attempts,
                (std::vector<ManagerApplySettlementAttempt>{
                    ManagerApplySettlementAttempt::kInitial}));
    }
    EXPECT_FALSE(completed->settlement_pending);
    EXPECT_EQ(cell_admission.release_calls, 1);
    EXPECT_TRUE(cell_admission.GetAuthoringAdmission().authoring_allowed);
    // OD-387: released, so status and replay now read `succeeded`; every
    // replay inside the settlement window answered `pending`.
    EXPECT_FALSE(coordinator.SuccessSettlementPending(completed->apply_id));
    EXPECT_FALSE(coordinator.SuccessSettlementPendingApply().has_value());
    EXPECT_EQ(replays_in_window.size(), settlement_attempts.size());
    for (const auto &in_window : replays_in_window) {
      EXPECT_EQ(in_window.state, ManagerNamedApplyResultState::kPending);
      EXPECT_TRUE(in_window.settlement_pending);
      EXPECT_TRUE(in_window.request_replayed);
      EXPECT_FALSE(in_window.terminal_outcome.has_value());
    }
    const auto settled_attempts = settlement_attempts;
    EXPECT_FALSE(coordinator.PendingSettlementForHeartbeat().has_value());
    EXPECT_FALSE(coordinator.RetryPendingSettlementOnHeartbeat(
        completed_reference).has_value());
    const auto failure_detail =
        completed->terminal_outcome.has_value() &&
                completed->terminal_outcome->failure.has_value()
            ? core::ErrorJson(completed->terminal_outcome->failure->error)
            : std::string("no terminal failure");
    SCOPED_TRACE(failure_detail);
    EXPECT_EQ(completed->state, ManagerNamedApplyResultState::kSucceeded);
    EXPECT_TRUE(completed->request_replayed);
    ASSERT_TRUE(completed->terminal_outcome.has_value());
    EXPECT_EQ(prepare_acknowledgements, 1);
    EXPECT_EQ(runtime_ports.ensure_calls, 1);
    EXPECT_EQ(scene_owner.begin_calls, 1);
    EXPECT_EQ(scene_owner.ordinary_install_calls, 0);
    EXPECT_EQ(scene_owner.complete_calls, 1);
    EXPECT_EQ(scene_owner.stage_calls, 1);
    EXPECT_EQ(scene_owner.ordinary_begin_calls, 0);
    EXPECT_EQ(scene::EncodeLogicalSceneSnapshot(*actual_scene.owner.LogicalSnapshot()),
              actual_scene.snapshot_bytes);
    // One host Apply, before publication; no Finalize.
    EXPECT_EQ(runtime_composition.calls, 1);
    ASSERT_TRUE(runtime_composition.last_request.has_value());
    EXPECT_TRUE(runtime_composition.last_request->valid());
    EXPECT_EQ(runtime_composition.last_request->candidate_retained_bundle_id,
              package.bundle->retained_bundle_id());
    EXPECT_EQ(runtime_composition.last_request->candidate_graph_revision,
              package.bundle->value().cell_graph.graph_revision);
    // The empty candidate keeps, adds and removes nothing.
    EXPECT_TRUE(runtime_composition.last_request->components.empty());
    EXPECT_TRUE(runtime_composition.last_request->retained_components.empty());
    EXPECT_TRUE(runtime_composition.last_request->removed_components.empty());
    EXPECT_TRUE(runtime_composition.last_request->removed_domains.empty());
    // The prepared activation's bound Program travels with the host Apply.
    EXPECT_EQ(runtime_composition.last_request->program,
              std::optional(HostApplyProgramSelection{
                  ProgramRevision(std::string(kDigestTwo)),
                  ProgramBindingId(std::string(kDigestOne))}));
    EXPECT_EQ(runtime_composition.last_runtime_unit,
              std::optional(kernel_fence.original_execution_host->runtime_unit_id));
    EXPECT_TRUE(journal.ReadPrivateMaterialization(
        completed->terminal_outcome->apply_id,
        completed->terminal_outcome->apply_generation).has_value());
    EXPECT_EQ(publication_store.publish_calls, 1);
    EXPECT_EQ(kernel_fence.acquire_calls, 1);
    EXPECT_EQ(kernel_fence.release_calls, 1);
    EXPECT_EQ(bundle_source.read_calls, accepted_bundle_reads);

    const auto replayed = coordinator.AcceptOrReplay(request,
        [&](const auto &, const auto &, const auto &) {
          ADD_FAILURE() << "replay reconstructed the original Prepare continuation";
        });
    EXPECT_EQ(replayed.state, ManagerNamedApplyResultState::kSucceeded);
    EXPECT_TRUE(replayed.request_replayed);
    EXPECT_EQ(replayed.terminal_outcome, completed->terminal_outcome);
    EXPECT_EQ(runtime_ports.ensure_calls, 1);
    EXPECT_EQ(scene_owner.begin_calls, 1);
    EXPECT_EQ(scene_owner.ordinary_install_calls, 0);
    EXPECT_EQ(scene_owner.complete_calls, 1);
    EXPECT_EQ(scene_owner.stage_calls, 1);
    EXPECT_EQ(scene_owner.ordinary_begin_calls, 0);
    EXPECT_EQ(scene::EncodeLogicalSceneSnapshot(*actual_scene.owner.LogicalSnapshot()),
              actual_scene.snapshot_bytes);
    EXPECT_EQ(runtime_composition.calls, 1);  // Replay repeats no effect.
    EXPECT_EQ(publication_store.publish_calls, 1);
    EXPECT_EQ(kernel_fence.acquire_calls, 1);
    EXPECT_EQ(kernel_fence.release_calls, 1);
    EXPECT_FALSE(coordinator.RecoverIncompleteApply().has_value());
    EXPECT_EQ(prepare_acknowledgements, 1);
    EXPECT_EQ(settlement_attempts, settled_attempts);
    EXPECT_EQ(cell_admission.release_calls, 1);
    EXPECT_FALSE(coordinator.PendingSettlementForHeartbeat().has_value());
    EXPECT_FALSE(coordinator.RetryPendingSettlementOnHeartbeat(
        completed_reference).has_value());
  }
}

TEST(ManagerNamedApplyCoordinator,
     HostApplyFailuresRetainDistinctOriginalTerminalEvidence) {
  // 1: the host exchange is lost; 3: the original acknowledgement fails after
  // the host accepted; 4: the host's typed Scenario composition refusal;
  // 5: the host refuses an enabled replaced or removed component, a
  // known failure with no publication; 6: a host failure the host
  // caught before changing anything installed (`effect: none`).
  // 7: the Apply meets the late host and is refused before anything is sent
  // (`effect: none`); 8: the Apply's own exchange timed out (outcome unknown).
  for (const int failing_call : {1, 3, 4, 5, 6, 7, 8}) {
    SCOPED_TRACE(failing_call);
    ScopedPackageRoot package_root;
    ScopedPackageRoot state_root;
    auto package = MaterializeRosRuntimePackage(
        package_root.path(), true, deployment::test::kLite6ArmTargetId, {},
        true);
    const auto intent_template = ApplyIntent(*package.bundle);
    const auto initial_predecessor = PredecessorPublication(intent_template);
    const auto database = state_root.path() / "failed-composition.sqlite3";
    const auto cell_id = package.bundle->value().cell_graph.cell_id;
    SqliteManagerApplyJournal journal(database, cell_id);
    auto &independent_reader = journal;
    ScriptedPublicationStore publication_store(initial_predecessor, &independent_reader);
    core::FakeClock kernel_clock;
    kernel_clock.set(1'000U);
    core::ManualScheduler kernel_scheduler;
    core::SqliteOperationJournal operation_journal(
        state_root.path() / "kernel-operation.sqlite3", cell_id);
    const auto kernel_empty = MaterializeRosRuntimePackage(package_root.path(), true);
    core::ResourceAddressedExecutionKernelConfig kernel_config{
        core::kTestApplicationStartId, cell_id, 64U};
    kernel_config.empty_runtime_retained_bundle_id = kernel_empty.bundle->retained_bundle_id();
    kernel_config.empty_runtime_graph_revision = kernel_empty.bundle->value().cell_graph.graph_revision;
    core::ManagerLivenessRequiredSetDTO liveness{
        cell_id, kernel_empty.bundle->retained_bundle_id(),
        core::ComputeRequiredRuntimeSetDigest({}),
        core::RuntimeUnitId("manager.failed-composition"), {}};
    kernel_config.manager_liveness_required_set = liveness;
    int settlement_calls = 0;
    // Like the host: a Manager Apply release is proven by the Kernel's own exact
    // identity and settlement-kind checks; no Manager store is read.
    kernel_config.cell_admission_settlement_validator =
        [&settlement_calls](const core::CellAdmissionClaimDTO &claim,
                            const core::CellAdmissionClaimReleaseDTO &release) {
          ++settlement_calls;
          if (claim.intent.claim_kind == core::CellAdmissionClaimKindDTO::kManagerApply &&
              release.owner_transaction_id == claim.intent.owner_transaction_id)
            return core::Result<void>::Ok();
          return core::Result<void>::Err(
              core::MakeError("fixture_settlement_refused"));
        };
    auto cell_admission_heap_test_owner = manyforge::core::testing::make_heap_resource_addressed_kernel(
        {}, kernel_clock, kernel_scheduler, operation_journal, std::move(kernel_config));
    auto& cell_admission = *cell_admission_heap_test_owner;
    const core::ProgramCycleStatusDTO idle{
        1U, core::ProgramCycleStateDTO::kIdleAfterReset,
        std::nullopt, std::nullopt, std::nullopt};
    const core::CellAdmissionReadinessSnapshotDTO ready{
        true, idle, true, 0U, 0U, true, true, 0U, 0U, 0U};
    ASSERT_TRUE(cell_admission.UpdateCellAdmissionReadiness(ready).ok());
    RuntimeConfigurationSceneFixture actual_scene(
        package_root.path(), package, publication_store, cell_admission);
    const auto &predecessor = actual_scene.predecessor;
    ASSERT_NE(predecessor.request.candidate_retained_bundle_id, package.bundle->retained_bundle_id());
    ASSERT_EQ(actual_scene.empty.bundle->value().cell_graph.cell_id, package.bundle->value().cell_graph.cell_id);
    ASSERT_TRUE(package.bundle->value().cell_graph.controllable_components.empty());
    ASSERT_TRUE(package.bundle->value().cell_graph.control_domains.empty());
    const auto continuity = VerifyExecutionHostContinuity(
        *actual_scene.empty.bundle, *package.bundle, *package.artifact_source);
    ASSERT_TRUE(continuity.ok()) << core::ErrorJson(continuity.error());
    FixedActiveRuntimePlanSource active_plan_source(
        predecessor, BuildVerifiedRuntimeConvergencePlan(
          *actual_scene.empty.bundle, *actual_scene.empty.artifact_source, "linux",
          {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)}));
    ScriptedRuntimePorts runtime_ports(independent_reader);
    AggregateFencePort kernel_fence(independent_reader, predecessor);
    OriginalSceneAdapter scene_owner(actual_scene.owner, kernel_fence);
    const auto actual_runtime_plan = BuildVerifiedRuntimeConvergencePlan(
        *package.bundle, *package.artifact_source, "linux",
        {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)});
    ASSERT_EQ(actual_runtime_plan.size(), 1U);
    kernel_fence.original_execution_host = ExecutionHostEpochDTO{
        actual_runtime_plan.front().runtime_unit_id, RuntimeEpoch("process-epoch-1"),
        ContentDigest(std::string(kDigestOne)), predecessor.publication_generation};
    kernel_fence.allow_prepublication_status = true;
    ScriptedRuntimeCompositionPort runtime_composition;
    ASSERT_TRUE(deployment::verify_retained_bundle_identity(*actual_scene.empty.bundle));
    const auto &installed_graph = actual_scene.empty.bundle->value().cell_graph;
    ASSERT_TRUE(installed_graph.controllable_components.empty());
    ASSERT_TRUE(installed_graph.control_domains.empty());
    ASSERT_TRUE(installed_graph.control_bindings.empty());
    // This fresh scripted owner has launched no component processes. Its exact
    // verified predecessor and host/Manager epochs qualify that known inventory;
    // an uncomposed inspection on any other fixture still refuses.
    const ManagerComponentProcessInventoryRequestDTO installed_scope{
        predecessor.request.candidate_projection_revision,
        predecessor.publication_generation,
        predecessor.durable_public_pointer_content_digest,
        kernel_fence.original_execution_host->runtime_unit_id,
        kernel_fence.original_execution_host->runtime_epoch, true};
    ASSERT_TRUE(installed_scope.valid());
    ASSERT_EQ(installed_scope.predecessor_projection_revision.retained_bundle_id,
              actual_scene.empty.bundle->retained_bundle_id());
    ASSERT_EQ(installed_scope.predecessor_projection_revision.graph_revision,
              installed_graph.graph_revision);
    const std::vector<ManagerComponentProcessOccurrenceDTO> installed_processes{};
    runtime_composition.installed_processes =
        [installed_scope, installed_processes](
            const ManagerComponentProcessInventoryRequestDTO &request) {
          if (!request.valid() || request != installed_scope) {
            return Result<ManagerComponentProcessInventoryResultDTO>::Err(
                core::MakeError("fixture_installed_inventory_foreign"));
          }
          return Result<ManagerComponentProcessInventoryResultDTO>::Ok(
              {request, installed_processes, std::nullopt});
        };
    runtime_composition.fail_on_call =
        failing_call == 1 || failing_call == 4 ? 1 : 0;
    if (failing_call == 5)
      runtime_composition.result = HostApplyResult{
          HostApplyOutcome::kFailed,
          [] {
            link::ErrorDetailsApplyT details;
            details.component_id = "arm.1";
            return core::MakeError("apply_requires_inactive_component",
                                   std::move(details));
          }()};
    if (failing_call == 6)
      runtime_composition.result = HostApplyResult{
          HostApplyOutcome::kFailed,
          [] {
            link::ErrorDetailsApplyT details;
            details.effect = "none";
            return core::MakeError(
                "selected_runtime_composition_request_failed",
                std::move(details));
          }()};
    if (failing_call == 7 || failing_call == 8) {
      // execution_host_late carries the peer_transport arm; refused before
      // anything was sent (7) it names `effect: none`, a timed-out exchange
      // (8) names no effect.
      core::ErrorDTO late = core::MakeError(kExecutionHostLateCode);
      if (failing_call == 7)
        core::DetailsOf<link::ErrorDetailsPeerTransportT>(late)->effect =
            link::ErrorDetailsControllerCallEffect::none;
      runtime_composition.error_result = std::move(late);
    }
    if (failing_call == 4) {
      auto error = core::MakeError(kScenarioCompositionRefusedCode);
      error.producer = std::string(kExecutionHostProducer);
      runtime_composition.failure_error = core::TypedError(std::move(error));
    }
    const auto original_admission = cell_admission.GetAuthoringAdmission();
    ASSERT_TRUE(original_admission.authoring_allowed);
    std::optional<HostApplyRequest> failed_request;
    std::optional<core::CellAdmissionClaimDTO> original_claim_before_failure;
    std::optional<core::ConfigurationFenceAcceptedDTO> original_fence_before_failure;
    runtime_composition.before_failure = [&](const auto &composition_request) {
      failed_request = composition_request;
      original_claim_before_failure = cell_admission.ReadHeldCellAdmissionClaim(
          core::CellAdmissionClaimKindDTO::kManagerApply,
          core::CellAdmissionOwnerTransactionId(composition_request.apply.apply_id));
      const auto parent = journal.ReadStatus(composition_request.apply.apply_id,
                                            composition_request.apply.apply_generation);
      if (!original_claim_before_failure || !parent || !parent->fence_acceptance)
        throw std::runtime_error("fixture lost the original claim or accepted fence before injection");
      original_fence_before_failure = parent->fence_acceptance->accepted_fence;
    };
    AlwaysIdleMaintenanceGate maintenance_gate;
    ManagerPlannedMaintenanceCoordinator planned_maintenance(
        active_plan_source, maintenance_gate);
    ManagerNamedApplyCoordinator coordinator(
        journal, active_plan_source, *package.bundle_source,
        *package.artifact_source, publication_store, scene_owner,
        kernel_fence, cell_admission, runtime_composition, runtime_ports,
        runtime_ports, planned_maintenance, "linux",
        {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)},
        [] { return 1'000U; },
        [] { return ApplyId(1U); });
    const ManagerNamedApplyRequestDTO request{
        intent_template.request_context,
        package.bundle->value().deployment_revision,
        predecessor.request.candidate_retained_bundle_id,
        predecessor.request.candidate_graph_revision,
        package.bundle->retained_bundle_id(),
        intent_template.prepared_activation,
        original_admission.admission_generation,
        std::nullopt,
        ManagerSceneInitialization::kPreserve, ManagerApplyKind::kApply, core::RequestAttributionDTO{},
    };
    int prepare_acknowledgements = 0;
    ManagerNamedApplyCoordinator::OriginalPrepareAcknowledgement original_acknowledgement;
    if (failing_call == 3) {
      original_acknowledgement = [&](const auto &, const auto &, const auto &acknowledgement) {
        ++prepare_acknowledgements;
        EXPECT_EQ(acknowledgement.outcome, HostApplyOutcome::kSucceeded);
        runtime_composition.before_failure(*runtime_composition.last_request);
        throw std::runtime_error("original observer transition could not be qualified");
      };
    }
    ASSERT_EQ(coordinator.AcceptOrReplay(request, original_acknowledgement).state,
              ManagerNamedApplyResultState::kPending);
    const auto failed = coordinator.RecoverIncompleteApply();
    ASSERT_TRUE(failed.has_value());
    // Only the host's typed refusals prove the candidate was never installed.
    const bool known =
        failing_call == 4 || failing_call == 5 || failing_call == 6 || failing_call == 7;
    ASSERT_EQ(failed->state, known ? ManagerNamedApplyResultState::kFailed
                                   : ManagerNamedApplyResultState::kUnknownEffect);
    ASSERT_TRUE(failed->terminal_outcome.has_value());
    ASSERT_TRUE(failed->terminal_outcome->failure.has_value());
    const auto &failure = *failed->terminal_outcome->failure;
    // Ordinary M preserves the single configuration-failure code. Exact
    // dispatch history and callback evidence identify the attempted stage.
    EXPECT_EQ(failure.error.code, "configuration_preservation_failed");
    // The inner failure is the phase error's typed cause (C18).
    const auto cause_of = [&](const auto &evidence) -> std::optional<core::ErrorDTO> {
      if (!evidence.error.cause) return std::nullopt;
      return core::ErrorOf(*evidence.error.cause);
    };
    if (failing_call == 7 || failing_call == 8) {
      // The late answer is the Manager adapter's own, never the host's.
      const auto cause = cause_of(failure);
      ASSERT_TRUE(cause.has_value());
      EXPECT_EQ(cause->code, kExecutionHostLateCode);
      EXPECT_EQ(failure.error.producer, "component_manager");
    }
    if (failing_call == 4) {
      EXPECT_EQ(failed->terminal_outcome->state, ManagerApplyTerminalOutcomeState::kFailed);
      const auto cause = cause_of(failure);
      ASSERT_TRUE(cause.has_value());
      EXPECT_EQ(cause->code, kScenarioCompositionRefusedCode);
      EXPECT_EQ(cause->producer, kExecutionHostProducer);
    }
    // A host refusal changed nothing: it is before-effect and releases its
    // fence and claim at once, so authoring and New work again.
    EXPECT_EQ(failure.effect_boundary, known ? ManagerApplyEffectBoundary::kBeforeEffect
                                             : ManagerApplyEffectBoundary::kUnknown);
    if (failing_call == 5) {
      EXPECT_EQ(failed->terminal_outcome->state, ManagerApplyTerminalOutcomeState::kFailed);
      const auto cause = cause_of(failure);
      ASSERT_TRUE(cause.has_value());
      EXPECT_EQ(cause->code, "apply_requires_inactive_component");
      EXPECT_EQ(cause->producer, kExecutionHostProducer);
      EXPECT_EQ(publication_store.publish_calls, 0);
    }
    EXPECT_EQ(runtime_composition.calls, 1);
    ASSERT_TRUE(failed_request);
    EXPECT_EQ(failed_request->apply.apply_id, failed->apply_id);
    EXPECT_EQ(failed_request->apply.apply_generation, failed->apply_generation);
    // Only a succeeded host Apply records the private materialization; every
    // failure precedes publication.
    EXPECT_EQ(failure.phase, failing_call == 3 ? ManagerApplyPhase::kComposed
                                               : ManagerApplyPhase::kRuntimeConverged);
    EXPECT_EQ(failure.effect_disposition, known
                                              ? ManagerApplyEffectDisposition::kKnown
                                              : ManagerApplyEffectDisposition::kUnknown);
    const auto status = journal.ReadStatus(failed->apply_id, failed->apply_generation);
    ASSERT_TRUE(status.has_value());
    EXPECT_EQ(failure.intent_digest, status->intent.intent_digest);
    ASSERT_TRUE(status->fence_acceptance.has_value());
    EXPECT_EQ(status->fence_acceptance->accepted_fence, original_fence_before_failure);
    EXPECT_TRUE(status->latest_runtime_staged_ready.has_value());
    EXPECT_EQ(status->private_materialization.has_value(), failing_call == 3);
    EXPECT_FALSE(status->publication_receipt.has_value());
    EXPECT_FALSE(status->fence_released.has_value());
    const auto host_refusal_release =
        journal.ReadFailedApplyRelease(failed->apply_id, failed->apply_generation);
    EXPECT_EQ(host_refusal_release.has_value() && host_refusal_release->acknowledged, known);
    EXPECT_EQ(scene_owner.ordinary_install_calls, 0);
    EXPECT_EQ(scene_owner.ordinary_begin_calls, 0);
    EXPECT_EQ(scene_owner.stage_calls, 1);
    EXPECT_EQ(scene_owner.begin_calls, 0);
    const auto preserved = actual_scene.owner.ReadActiveSnapshot();
    ASSERT_TRUE(preserved);
    EXPECT_EQ(scene::EncodeLogicalSceneSnapshot(*preserved->shared()), actual_scene.snapshot_bytes);
    EXPECT_EQ(prepare_acknowledgements, failing_call == 3 ? 1 : 0);
    EXPECT_EQ(kernel_fence.release_calls, known ? 1 : 0);
    EXPECT_EQ(settlement_calls, known ? 1 : 0);
    if (known) {
      EXPECT_FALSE(cell_admission.ReadHeldCellAdmissionClaim(
          core::CellAdmissionClaimKindDTO::kManagerApply));
      EXPECT_TRUE(cell_admission.GetAuthoringAdmission().authoring_allowed);
      const auto replay = coordinator.AcceptOrReplay(request, original_acknowledgement);
      EXPECT_EQ(replay.terminal_outcome, failed->terminal_outcome);
      EXPECT_FALSE(coordinator.RecoverIncompleteApply().has_value());
      EXPECT_EQ(runtime_composition.calls, 1);
      EXPECT_EQ(kernel_fence.release_calls, 1);
      continue;
    }
    const auto original_claim = cell_admission.ReadHeldCellAdmissionClaim(
        core::CellAdmissionClaimKindDTO::kManagerApply,
        core::CellAdmissionOwnerTransactionId(failed->apply_id));
    ASSERT_TRUE(original_claim.has_value());
    EXPECT_EQ(original_claim, original_claim_before_failure);
    ASSERT_TRUE(status->fence_attempt);
    const core::ApplyFenceAcquireAttemptQueryDTO actual_attempt{
        status->fence_attempt->fence_intent, status->fence_attempt->fence_attempt_digest};
    const auto actual_fence = kernel_fence.ReconcileAcquireAttempt(actual_attempt);
    ASSERT_TRUE(actual_fence.matches(actual_attempt));
    EXPECT_EQ(actual_fence.state, core::ApplyFenceAcquireAttemptReconcileState::kAcceptedExact);
    EXPECT_EQ(actual_fence.accepted_fence, original_fence_before_failure);
    EXPECT_TRUE(actual_fence.admission_fenced);
    const core::CellAdmissionRecoveryReceiptQueryDTO held_query{
        original_claim->intent, *original_claim, std::nullopt};
    const auto held = cell_admission.GetCellAdmissionRecoveryReceipt(held_query);
    ASSERT_TRUE(held.ok());
    EXPECT_EQ(held.value().status, core::CellAdmissionRecoveryReceiptStatusDTO::kHeldExact);
    EXPECT_FALSE(cell_admission.GetAuthoringAdmission().authoring_allowed);
    const auto calls = runtime_composition.calls;
    const auto replay = coordinator.AcceptOrReplay(request, original_acknowledgement);
    EXPECT_EQ(replay.terminal_outcome, failed->terminal_outcome);
    EXPECT_FALSE(coordinator.RecoverIncompleteApply().has_value());
    const auto replayed_claim = cell_admission.GetCellAdmissionRecoveryReceipt(held_query);
    ASSERT_TRUE(replayed_claim.ok());
    EXPECT_EQ(replayed_claim.value().matched_claim, original_claim_before_failure);
    EXPECT_EQ(replayed_claim.value().status, core::CellAdmissionRecoveryReceiptStatusDTO::kHeldExact);
    EXPECT_EQ(settlement_calls, 0);
    EXPECT_EQ(runtime_composition.calls, calls);
    EXPECT_EQ(prepare_acknowledgements, failing_call == 3 ? 1 : 0);
    // Acknowledgement stays before-effect only.
    EXPECT_EQ(coordinator.FailedApplyAcknowledgementStatus(failed->apply_id, failed->apply_generation),
              FailedApplyAcknowledgementState::kUnavailable);
    EXPECT_THROW(coordinator.AcknowledgeFailedApply(failed->apply_id, failed->apply_generation,
                                                    TestRequestKey("ack.unknown"), "operator"),
                 core::TypedError);
    // New releases the fence and claim the failed
    // Apply still holds, whatever it changed; the failure stays retained.
    const auto released =
        coordinator.ReleaseFailedApplyForNew(TestRequestKey("composer-new.1"), "manyforge_composer");
    ASSERT_TRUE(released.has_value());
    EXPECT_EQ(released->apply_id, failed->apply_id);
    EXPECT_EQ(released->apply_generation, failed->apply_generation);
    EXPECT_EQ(kernel_fence.release_calls, 1);
    EXPECT_EQ(settlement_calls, 1);
    EXPECT_FALSE(cell_admission.ReadHeldCellAdmissionClaim(
        core::CellAdmissionClaimKindDTO::kManagerApply));
    EXPECT_TRUE(cell_admission.GetAuthoringAdmission().authoring_allowed);
    EXPECT_EQ(coordinator.FailedApplyAcknowledgementStatus(failed->apply_id, failed->apply_generation),
              FailedApplyAcknowledgementState::kUnavailable);
    // Nothing holds the cell any more: the next New releases nothing.
    EXPECT_FALSE(coordinator
                     .ReleaseFailedApplyForNew(TestRequestKey("composer-new.2"), "manyforge_composer")
                     .has_value());
    EXPECT_EQ(kernel_fence.release_calls, 1);
    journal.Close();
    independent_reader.Close();
    SqliteManagerApplyJournal reopened(database, cell_id);
    const auto retained = reopened.ReadStatus(failed->apply_id, failed->apply_generation);
    ASSERT_TRUE(retained.has_value());
    EXPECT_EQ(retained->terminal_outcome, status->terminal_outcome);
    EXPECT_EQ(retained->private_materialization.has_value(), failing_call == 3);
    EXPECT_FALSE(retained->fence_released.has_value());
    const auto new_release = reopened.ReadFailedApplyRelease(failed->apply_id, failed->apply_generation);
    ASSERT_TRUE(new_release.has_value());
    EXPECT_TRUE(new_release->acknowledged);
    const auto reopened_claim = cell_admission.GetCellAdmissionRecoveryReceipt(held_query);
    ASSERT_TRUE(reopened_claim.ok());
    EXPECT_EQ(reopened_claim.value().status, core::CellAdmissionRecoveryReceiptStatusDTO::kReleasedExact);
    EXPECT_EQ(settlement_calls, 1);
  }
}

// `streaming` commits pose-only updates after the request and before Begin;
// Apply binds identity only and adopts the latest Scene.
void ExerciseOriginalConfigurationScene(const bool lose_stage_response, const int eligibility = 0,
                                        const bool streaming = false) {
    ScopedPackageRoot package_root;
    ScopedPackageRoot state_root;
    auto empty = MaterializeRosRuntimePackage(package_root.path(), true);
    // The two products differ by the arm's initial joint position.
    auto previous = MaterializeRosRuntimePackage(package_root.path(), false, deployment::test::kLite6ArmTargetId, kDigestOne, {}, 0.1);
    auto package = MaterializeRosRuntimePackage(package_root.path(), false, deployment::test::kLite6ArmTargetId, kDigestTwo, {}, 0.2);
    const auto prototype = ApplyIntent(*package.bundle);
    ASSERT_NE(previous.bundle->retained_bundle_id(), package.bundle->retained_bundle_id());
    ASSERT_FALSE(package.bundle->value().cell_graph.controllable_components.empty());
    ASSERT_FALSE(package.bundle->value().cell_graph.control_bindings.empty());
    ASSERT_FALSE(package.bundle->value().desired_control_configurations.empty());
    ASSERT_EQ(package.bundle->value().cell_graph.control_bindings.front().controllable_component_id,
              package.bundle->value().cell_graph.controllable_components.front().controllable_component_id);
    const auto path = state_root.path() / "original-configuration.sqlite3";
    SqliteManagerApplyJournal journal(path, package.bundle->value().cell_graph.cell_id);
    auto &independent_reader = journal;
    ScriptedPublicationStore publication_store(PredecessorPublication(ApplyIntent(*empty.bundle)), &independent_reader);
    ScriptedCellAdmissionPort cell_admission;
    const auto admission = deployment::detail::publish_cell_scoped_canonical_empty_admission(
        package_root.path(), deployment::cell_scoped_canonical_empty_admission_filename(journal.cell_id()), *empty.bundle);
    AdoptionProjectionResolver resolver;
    const auto old_bindings = AdoptionBindings(*previous.bundle, RuntimeEpoch("predecessor-projection-epoch-1"));
    ASSERT_FALSE(old_bindings.empty());
    for (const auto &binding : old_bindings) resolver.clients.push_back(std::make_shared<AdoptionProjection>(binding));
    scene::LogicalSceneOwner actual_scene(admission, publication_store,
        *package.bundle_source, resolver, cell_admission);
    const auto predecessor = EstablishActualScenePredecessor(
        actual_scene, publication_store, admission, *previous.bundle, old_bindings);
    // The Manager daemon normally configures the scene's attachment limits
    // from the active bundle. This fixture drives the scene owner directly.
    const ControllableComponentId holder("component.1");
    const CommandTargetId target("arm");
    actual_scene.ConfigureAttachedObjectLimits({{holder, target, 1U}});
    auto current = actual_scene.CurrentProjectionRevision();
    SceneTransactionRequestDTO add{
        {TestRequestKey("actual-add"), "Manager regression"},
        {}, current, AddObjectRequestDTO{SceneResourceId("scene-box"), BoxShapeDTO{{0.1, 0.2, 0.3}},
                                        Pose3DTO{}, CellSceneFrameRefDTO{journal.cell_id()}},
        cell_admission.GetAuthoringAdmission().admission_generation};
    const auto added = actual_scene.Commit(add);
    ASSERT_TRUE(added.success) << (added.error ? core::ErrorJson(*added.error) : "missing error");
    ASSERT_TRUE(added.committed_projection_revision);
    current = *added.committed_projection_revision;
    SceneTransactionRequestDTO attach{
        {TestRequestKey("actual-attach"), "Manager regression"},
        {}, current,
        AttachCarriedObjectRequestDTO{CarriedObjectAttachmentId("attachment.1"), SceneResourceId("scene-box"),
            holder, target, FrameRoleId("tool_frame"),
            {CollisionBodyRoleId("finger")}, {ComponentAttachmentRevision("component-attachment-revision-1")}},
        cell_admission.GetAuthoringAdmission().admission_generation};
    attach.program_node_evidence = ProgramNodeAdmissionEvidenceDTO{
        ProgramRunNumber(2U), CellAdmissionClaimGeneration(9U),
        "attach", NodeAttemptNumber(1U), "scene.carried_attachment"};
    const auto attached = actual_scene.Commit(attach);
    ASSERT_TRUE(attached.success) << (attached.error ? core::ErrorJson(*attached.error) : "missing error");
    if (streaming) {
      SceneTransactionRequestDTO add_streamed{
          {TestRequestKey("actual-add-streamed"), "Manager regression"},
          {}, actual_scene.CurrentProjectionRevision(),
          AddObjectRequestDTO{SceneResourceId("streamed-box"), BoxShapeDTO{{0.1, 0.1, 0.1}},
                              Pose3DTO{}, CellSceneFrameRefDTO{journal.cell_id()}},
          cell_admission.GetAuthoringAdmission().admission_generation};
      const auto streamed = actual_scene.Commit(add_streamed);
      ASSERT_TRUE(streamed.success) << (streamed.error ? core::ErrorJson(*streamed.error) : "missing error");
    }
    cell_admission.last_release.reset();
    const auto preserved = actual_scene.LogicalSnapshot();
    ASSERT_EQ(preserved->objects.size(), streaming ? 2U : 1U);
    ASSERT_EQ(preserved->carried_object_attachments.size(), 1U);
    // The adopted Scene: the latest one, after any streamed pose commit.
    auto preserved_bytes = scene::EncodeLogicalSceneSnapshot(*preserved);
    std::uint64_t streamed_sequence = 0U;
    const auto stream_pose = [&](const double x_m) {
      Pose3DTO pose;
      pose.position_m.x_m = x_m;
      ++streamed_sequence;
      const SceneTransactionRequestDTO update{
          {TestRequestKey("streamed-pose-" + std::to_string(streamed_sequence)),
           "pose source"},
          {}, actual_scene.CurrentProjectionRevision(),
          UpdateObjectPoseRequestDTO{
              SceneResourceId("streamed-box"), pose, CellSceneFrameRefDTO{journal.cell_id()},
              SceneObjectProviderEvidenceDTO{ProviderInstanceId("stream-provider"),
                                             ProviderManifestId("stream-manifest"),
                                             ProviderManifestRevision(std::string(kDigestOne)),
                                             "stream-epoch"},
              false},
          std::nullopt};
      const auto committed = actual_scene.Commit(update);
      ASSERT_TRUE(committed.success) << (committed.error ? core::ErrorJson(*committed.error) : "missing error");
      preserved_bytes = scene::EncodeLogicalSceneSnapshot(*actual_scene.LogicalSnapshot());
    };
    FixedActiveRuntimePlanSource active_plan_source(
        predecessor, BuildVerifiedRuntimeConvergencePlan(
                         *previous.bundle, *previous.artifact_source, "linux",
                         {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)}));
    ScriptedRuntimePorts runtime_ports(independent_reader);
    AggregateFencePort kernel_fence(independent_reader, predecessor);
    OriginalSceneAdapter scene_owner(actual_scene, kernel_fence);
    ScriptedRuntimeCompositionPort runtime_composition;
    kernel_fence.original_execution_host = ExecutionHostEpochDTO{
        package.bundle->value().cell_graph.control_bindings.front().provider_runtime_unit_id,
        RuntimeEpoch("process-epoch-1"),
        ContentDigest(std::string(kDigestOne)), predecessor.publication_generation};
    kernel_fence.allow_prepublication_status = true;
    ASSERT_TRUE(deployment::verify_retained_bundle_identity(*previous.bundle));
    const auto &installed_graph = previous.bundle->value().cell_graph;
    ASSERT_EQ(installed_graph.controllable_components.size(), 1U);
    ASSERT_FALSE(installed_graph.control_bindings.empty());
    const auto component = installed_graph.controllable_components.front().controllable_component_id;
    ASSERT_EQ(installed_graph.control_bindings.front().controllable_component_id, component);
    ASSERT_EQ(installed_graph.control_bindings.front().provider_runtime_unit_id,
              kernel_fence.original_execution_host->runtime_unit_id);
    const auto installed_identity =
        deployment::derive_component_runtime_identity(*previous.bundle, deployment::SiteFacts{}, component);
    ASSERT_TRUE(installed_identity.has_value());
    const ManagerComponentProcessInventoryRequestDTO installed_scope{
        predecessor.request.candidate_projection_revision,
        predecessor.publication_generation,
        predecessor.durable_public_pointer_content_digest,
        kernel_fence.original_execution_host->runtime_unit_id,
        kernel_fence.original_execution_host->runtime_epoch, true};
    ASSERT_TRUE(installed_scope.valid());
    ASSERT_EQ(installed_scope.predecessor_projection_revision.retained_bundle_id,
              previous.bundle->retained_bundle_id());
    ASSERT_EQ(installed_scope.predecessor_projection_revision.graph_revision,
              installed_graph.graph_revision);
    // Initial observations in this controlled fake owner, not POSIX evidence:
    // the original host and this component occurrence are already present.
    // Their installed identity comes from the previous sealed product.
    runtime_ports.ReplaceProcess("process-epoch-1");
    // eligibility 4: the component reads Active but its launch process group
    // is drained (gone); every other case has a live process.
    const std::vector<ManagerComponentProcessOccurrenceDTO> installed_processes{
        eligibility == 4
            ? ManagerComponentProcessOccurrenceDTO{
                  component, "fixture-original-configuration-component", 42,
                  ProcessPresenceState::kAbsent, core::ControllerLaunchCleanupState::kDrained,
                  core::ControllerLaunchGroupDrainReceipt{
                      42, component.value(), "fixture-original-configuration-component",
                      1793491200000000000LL},
                  installed_identity}
            : ManagerComponentProcessOccurrenceDTO{
                  component, "fixture-original-configuration-component", 42,
                  ProcessPresenceState::kPresent, core::ControllerLaunchCleanupState::kNotRequested,
                  std::nullopt, installed_identity}};
    ASSERT_TRUE((ManagerComponentProcessInventoryResultDTO{
        installed_scope, installed_processes, std::nullopt}).valid());
    runtime_composition.installed_processes =
        [installed_scope, installed_processes, component, eligibility](
            const ManagerComponentProcessInventoryRequestDTO &request) {
          if (!request.valid() || request != installed_scope) {
            return Result<ManagerComponentProcessInventoryResultDTO>::Err(
                core::MakeError("fixture_installed_inventory_foreign"));
          }
          return Result<ManagerComponentProcessInventoryResultDTO>::Ok(
              {request, installed_processes, std::nullopt, eligibility == 3
                  ? std::vector<ManagerComponentLifecycleObservationDTO>{}
                  : std::vector<ManagerComponentLifecycleObservationDTO>{{component, ComponentLifecycleGeneration(3U),
                      eligibility == 0 ? ComponentLifecycleStateDTO::kDisabled
                      : eligibility == 5 ? ComponentLifecycleStateDTO::kFaulted
                                         : ComponentLifecycleStateDTO::kActive}}});
        };
    for (const auto &desired : previous.bundle->value().desired_control_configurations) {
      kernel_fence.predecessor_configurations.push_back({
          desired.control_domain_id,
          ActiveControlConfigurationId("predecessor." + desired.control_domain_id.value()),
          ActiveControlConfigurationGeneration(1U)});
    }
    std::vector<std::string> events;
    scene_owner.configuration_event = [&](const auto &event) {
      events.push_back(event);
      if (streaming && event == "Begin") stream_pose(0.35);  // after Stage, before adoption
    };
    scene_owner.before_configuration_stage = [&](const auto &input) {
      events.push_back("Stage");
      const auto stored = journal.ReadIntent(input.authority.owner.apply_id, input.authority.owner.apply_generation);
      ASSERT_TRUE(stored);
      EXPECT_EQ(input.authority.held_cell_claim.intent.owner_transaction_id,
                std::optional(core::CellAdmissionOwnerTransactionId(input.authority.owner.apply_id)));
      EXPECT_EQ(input.authority.held_cell_claim.intent.claim_kind, CellAdmissionClaimKindDTO::kManagerApply);
      EXPECT_TRUE(input.authority.held_cell_claim.intent.scope.resources.empty());
      EXPECT_TRUE(input.authority.held_cell_claim.intent.scope.configurations.empty());
      EXPECT_EQ(input.expected_snapshot_identity.revision, preserved->revision);
      EXPECT_EQ(input.candidate_retained_bundle, package.bundle->value());
      EXPECT_TRUE(kernel_fence.installed_configurations.empty());
      EXPECT_EQ(kernel_fence.status_calls, 0);
      EXPECT_GT(kernel_fence.reconcile_calls, 0);
      for (const auto &binding : input.execution_host_bindings) {
        auto projection = std::make_shared<AdoptionProjection>(binding);
        projection->accept_next_rebuild = true;
        resolver.clients.push_back(std::move(projection));
      }
      if (streaming) stream_pose(0.30);  // after the request, before Stage
    };
    scene_owner.after_configuration_stage = [&] {
      if (lose_stage_response) throw std::runtime_error("lost original configuration Stage response");
    };
    // The one host Apply runs before Scene Begin and
    // publication; the host installs the candidate routes under the fence.
    runtime_composition.installed = [&](const HostApplyRequest &input) {
      events.push_back("HostApply");
      EXPECT_FALSE(actual_scene.ReadMaintenanceInitialization({input.apply.apply_id, input.apply.apply_generation}));
      EXPECT_EQ(publication_store.publish_calls, 0);
      const auto fence = journal.ReadFenceAcceptance(input.apply.apply_id, input.apply.apply_generation);
      ASSERT_TRUE(fence);
      for (const auto &domain : fence->accepted_fence.captured_scope.domains) {
        if (domain.candidate_control_domain_revision) {
          kernel_fence.installed_configurations.push_back({
              domain.control_domain_id,
              ActiveControlConfigurationId("installed." + domain.control_domain_id.value()),
              ActiveControlConfigurationGeneration(1U)});
        }
      }
    };
    AlwaysIdleMaintenanceGate maintenance_gate;
    ManagerPlannedMaintenanceCoordinator planned_maintenance(active_plan_source, maintenance_gate);
    ManagerNamedApplyCoordinator coordinator(
        journal, active_plan_source, *package.bundle_source, *package.artifact_source,
        publication_store, scene_owner, kernel_fence, cell_admission,
        runtime_composition, runtime_ports, runtime_ports, planned_maintenance, "linux",
        {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)},
        [] { return 1'000U; }, [] { return ApplyId(1U); });
    std::optional<CellAdmissionClaimDTO> parent;
    if (eligibility == 2) {
      const CellAdmissionClaimIntentDTO intent{CellAdmissionClaimKindDTO::kAuthoringMutation,
          ApplicationRole::kAuthoringOwner,
          std::nullopt, TestRequestKey("composer-confirmed-apply"),
          cell_admission.GetAuthoringAdmission().admission_generation, {}, std::nullopt, std::nullopt};
      ASSERT_TRUE(ValidateCellAdmissionClaimIntent(intent).ok());
      const auto acquired = cell_admission.AcquireCellAdmissionClaim(intent);
      ASSERT_TRUE(acquired.ok());
      parent = acquired.value();
    }
    const ManagerNamedApplyRequestDTO request{
        prototype.request_context,
        package.bundle->value().deployment_revision, predecessor.request.candidate_retained_bundle_id,
        predecessor.request.candidate_graph_revision, package.bundle->retained_bundle_id(),
        prototype.prepared_activation, parent ? std::nullopt : std::optional(cell_admission.GetAuthoringAdmission().admission_generation), parent,
        ManagerSceneInitialization::kPreserve, ManagerApplyKind::kApply, core::RequestAttributionDTO{}};
    // The real Scene setup already settled its add/attach admission claims.
    const auto initial_release_calls = cell_admission.release_calls;
    const auto accepted = coordinator.AcceptOrReplay(request);
    ASSERT_EQ(accepted.state, ManagerNamedApplyResultState::kPending);
    const auto stored = journal.ReadIntent(accepted.apply_id, accepted.apply_generation);
    ASSERT_TRUE(stored);
    EXPECT_EQ(stored->intent_digest, ComputeManagerApplyIntentDigest(stored->intent));
    const auto first = coordinator.RecoverIncompleteApply();
    ASSERT_TRUE(first);
    const auto failure_detail = first->terminal_outcome && first->terminal_outcome->failure
        ? core::ErrorJson(first->terminal_outcome->failure->error)
        : std::string("no terminal failure");
    SCOPED_TRACE(failure_detail);
    if (eligibility == 4) {
      // A component whose process is gone is replaced without a
      // clean Disable; the Apply passes the refusal and acquires its fence.
      EXPECT_FALSE(first->terminal_outcome && first->terminal_outcome->failure &&
                   first->terminal_outcome->failure->error.code ==
                       "apply_requires_inactive_component");
      EXPECT_TRUE(journal.ReadFenceAttempt(accepted.apply_id, accepted.apply_generation));
      return;
    }
    if (eligibility >= 1 && eligibility <= 3) {
      ASSERT_TRUE(first->terminal_outcome && first->terminal_outcome->failure);
      const bool expected_active = eligibility != 3;
      // Both stop before any fence attempt: a known pre-effect failure that
      // releases the admission claim (core rule 3).
      EXPECT_EQ(first->state, ManagerNamedApplyResultState::kFailed);
      EXPECT_EQ(first->terminal_outcome->failure->error.code,
          expected_active ? "apply_requires_inactive_component" : "apply_fence_evidence_failed");
      EXPECT_EQ(first->terminal_outcome->failure->effect_disposition, ManagerApplyEffectDisposition::kKnown);
      EXPECT_EQ(kernel_fence.acquire_calls, 0);
      EXPECT_FALSE(journal.ReadFenceAttempt(accepted.apply_id, accepted.apply_generation));
      EXPECT_EQ(runtime_ports.ensure_calls, 0);
      EXPECT_EQ(runtime_composition.calls, 0);
      EXPECT_EQ(scene_owner.stage_calls, 0);
      EXPECT_EQ(scene_owner.begin_calls, 0);
      EXPECT_EQ(publication_store.publish_calls, 0);
      EXPECT_EQ(cell_admission.release_calls, initial_release_calls + 1);
      EXPECT_TRUE(cell_admission.GetAuthoringAdmission().authoring_allowed);
      EXPECT_EQ(scene::EncodeLogicalSceneSnapshot(*actual_scene.LogicalSnapshot()), preserved_bytes);
      if (parent) {
        EXPECT_EQ(stored->intent.parent_authoring_claim, parent);
      }
      EXPECT_TRUE(coordinator.AcceptOrReplay(request).request_replayed);
      EXPECT_EQ(kernel_fence.acquire_calls, 0);
      return;
    }
    EXPECT_EQ(scene_owner.stage_calls, 1);
    EXPECT_EQ(scene_owner.stage_read_calls, 0);
    EXPECT_EQ(runtime_composition.calls, 0);
    EXPECT_EQ(scene_owner.begin_calls, 0);
    EXPECT_FALSE(actual_scene.ReadMaintenanceInitialization({accepted.apply_id, accepted.apply_generation}));
    EXPECT_EQ(publication_store.publish_calls, 0);
    if (lose_stage_response) {
      ASSERT_EQ(first->state, ManagerNamedApplyResultState::kUnknownEffect);
      ASSERT_TRUE(first->terminal_outcome && first->terminal_outcome->failure);
      EXPECT_EQ(first->terminal_outcome->failure->error.code, "configuration_preservation_failed");
      EXPECT_EQ(first->terminal_outcome->failure->effect_disposition, ManagerApplyEffectDisposition::kUnknown);
      EXPECT_TRUE(coordinator.AcceptOrReplay(request).request_replayed);
      EXPECT_FALSE(coordinator.RecoverIncompleteApply());
      EXPECT_EQ(events, std::vector<std::string>({"Stage"}));
    } else {
      ASSERT_EQ(first->state, ManagerNamedApplyResultState::kPending);
      // Complete the fake native producer's existing accepted job; READ itself
      // performs no rebuild and this is not native-worker qualification.
      std::size_t completed_jobs = 0;
      for (const auto &projection : resolver.clients) {
        if (projection->pending_target) {
          EXPECT_EQ(projection->effect_calls, 1U);
          projection->CompletePendingRebuild();
          ++completed_jobs;
        }
      }
      ASSERT_GT(completed_jobs, 0U);
      const auto progressed = coordinator.RecoverIncompleteApply();
      ASSERT_TRUE(progressed);
      const auto progressed_detail = progressed->terminal_outcome && progressed->terminal_outcome->failure
          ? core::ErrorJson(progressed->terminal_outcome->failure->error)
          : std::string("no terminal failure");
      SCOPED_TRACE(progressed_detail);
      // No Finalize or post-publication exchange: the Apply completes.
      ASSERT_EQ(progressed->state, ManagerNamedApplyResultState::kSucceeded);
      EXPECT_TRUE(progressed->terminal_outcome);
      EXPECT_EQ(events, std::vector<std::string>({"Stage", "Read", "HostApply", "Begin", "Complete"}));
      EXPECT_EQ(runtime_composition.calls, 1);
      ASSERT_TRUE(runtime_composition.last_request);
      EXPECT_EQ(runtime_composition.last_request->components,
                std::vector<ControllableComponentId>({component}));
      EXPECT_TRUE(runtime_composition.last_request->retained_components.empty());
      EXPECT_TRUE(runtime_composition.last_request->removed_components.empty());
      EXPECT_EQ(scene_owner.stage_calls, 1);
      EXPECT_EQ(scene_owner.stage_read_calls, 1);
      EXPECT_EQ(scene_owner.begin_calls, 1);
      EXPECT_EQ(scene_owner.complete_calls, 1);
      EXPECT_EQ(publication_store.publish_calls, 1);
      const auto completed = actual_scene.ReadMaintenanceInitialization({accepted.apply_id, accepted.apply_generation});
      ASSERT_TRUE(completed);
      ASSERT_EQ(completed->state, ProjectionMaintenanceInitializationState::kCompleted);
      const auto publication = journal.ReadPublicationReceipt(accepted.apply_id, accepted.apply_generation);
      ASSERT_TRUE(publication);
      // The Scene owner names the Scene it adopted; the publication keeps the
      // request's revision as evidence.
      EXPECT_TRUE(SamePublicationIdentity(completed->publication_receipt,
                                          publication->publication.publication_receipt));
      EXPECT_EQ(completed->authoritative_snapshot_identity.revision,
                actual_scene.LogicalSnapshot()->revision);
      EXPECT_EQ(completed->authoritative_snapshot_identity.revision == preserved->revision, !streaming);
      const auto head = publication_store.ReadActiveBundlePublication(publication->publication.publication_receipt.publication_generation);
      ASSERT_TRUE(head.ok());
      EXPECT_EQ(head.value(), publication->publication.publication_receipt);
      EXPECT_TRUE(SameProjectionIdentity(
          actual_scene.CurrentProjectionRevision(),
          publication->publication.publication_receipt.request.candidate_projection_revision));
      EXPECT_EQ(actual_scene.CurrentProjectionRevision().scene_revision,
                completed->target_projection_revision.scene_revision);
    }
    const auto status = journal.ReadStatus(accepted.apply_id, accepted.apply_generation);
    ASSERT_TRUE(status);
    EXPECT_EQ(scene_owner.ordinary_begin_calls, 0);
    EXPECT_EQ(scene_owner.ordinary_install_calls, 0);
    EXPECT_EQ(scene_owner.ordinary_complete_calls, 0);
    const auto snapshot = actual_scene.ReadActiveSnapshot();
    ASSERT_TRUE(snapshot);
    EXPECT_EQ(scene::EncodeLogicalSceneSnapshot(*snapshot->shared()), preserved_bytes);
    if (!lose_stage_response) {
      // The successful Apply released its fence and settled its claim.
      EXPECT_EQ(kernel_fence.release_calls, 1);
      EXPECT_TRUE(cell_admission.last_release);
      EXPECT_EQ(cell_admission.last_release_outcome,
                std::optional(core::ManagerApplyReleaseOutcomeDTO{
                    accepted.apply_id, accepted.apply_generation, true}));
      return;
    }
    EXPECT_EQ(kernel_fence.release_calls, 0);
    EXPECT_FALSE(cell_admission.last_release);
    const auto held_claim = cell_admission.GetCellAdmissionRecoveryReceipt({
        {CellAdmissionClaimKindDTO::kManagerApply, ApplicationRole::kManager,
         core::CellAdmissionOwnerTransactionId(stored->intent.apply_id),
         stored->intent.request_context.request_key,
         *stored->intent.expected_admission_generation, {}, std::nullopt, std::nullopt},
        std::nullopt, std::nullopt});
    ASSERT_TRUE(held_claim.ok());
    EXPECT_EQ(held_claim.value().status, CellAdmissionRecoveryReceiptStatusDTO::kHeldExact);
    const auto prior_events = events;
    const auto prior_composition_calls = runtime_composition.calls;
    const auto prior_reconcile_calls = kernel_fence.reconcile_calls;
    const auto prior_lookup_calls = cell_admission.lookup_intents.size();
    ManagerNamedApplyCoordinator replacement(
        journal, active_plan_source, *package.bundle_source, *package.artifact_source,
        publication_store, scene_owner, kernel_fence, cell_admission,
        runtime_composition, runtime_ports, runtime_ports, planned_maintenance, "linux",
        {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)},
        [] { return 1'000U; }, [] { return ApplyId(999U); });
    const auto replay = replacement.AcceptOrReplay(request);
    EXPECT_TRUE(replay.request_replayed);
    EXPECT_EQ(replay.state, ManagerNamedApplyResultState::kUnknownEffect);
    EXPECT_FALSE(replacement.RecoverIncompleteApply());
    EXPECT_EQ(events, prior_events);
    EXPECT_EQ(runtime_composition.calls, prior_composition_calls);
    EXPECT_EQ(kernel_fence.reconcile_calls, prior_reconcile_calls);
    EXPECT_EQ(cell_admission.lookup_intents.size(), prior_lookup_calls);
    ASSERT_TRUE(held_claim.value().matched_claim);
    const auto still_held = cell_admission.GetCellAdmissionRecoveryReceipt({
        held_claim.value().matched_claim->intent, held_claim.value().matched_claim, std::nullopt});
    ASSERT_TRUE(still_held.ok());
    EXPECT_EQ(still_held.value().status, CellAdmissionRecoveryReceiptStatusDTO::kHeldExact);
    EXPECT_EQ(still_held.value().matched_claim, held_claim.value().matched_claim);
    EXPECT_EQ(kernel_fence.release_calls, 0);
    EXPECT_FALSE(cell_admission.last_release);
}

TEST(ManagerNamedApplyCoordinator,
     OriginalConfigurationApplyPreservesActualSceneAndCompletesWithOneHostApply) {
  ExerciseOriginalConfigurationScene(false);
}

TEST(ManagerNamedApplyCoordinator,
     OriginalConfigurationStageUncertaintyKeepsParentHeldWithoutReplacementRecapture) {
  ExerciseOriginalConfigurationScene(true);
}

TEST(ManagerNamedApplyCoordinator,
     OriginalConfigurationApplyAdoptsLatestSceneAfterPoseOnlyCommits) {
  ExerciseOriginalConfigurationScene(false, 0, true);
}

} // namespace

namespace {

[[nodiscard]] ManagerComponentProcessOccurrenceDTO NoneInventoryOccurrence(
    const deployment::RetainedBundle &bundle) {
  const auto &bindings = bundle.value().cell_graph.control_bindings;
  const auto gripper = std::find_if(bindings.begin(), bindings.end(),
      [](const auto &binding) { return binding.capability_id == CapabilityId("tool.gripper.command"); });
  const auto &binding = gripper == bindings.end() ? bindings.front() : *gripper;
  return {binding.controllable_component_id, {}, 0, ProcessPresenceState::kAbsent,
          ControllerLaunchCleanupState::kNotRequested, std::nullopt,
          deployment::derive_component_runtime_identity(bundle, deployment::SiteFacts{}, binding.controllable_component_id),
          ManagerComponentProcessOwnerKindDTO::kPneumaticNoneLocal,
          ManagerPneumaticNoneProcessOwnerDTO{binding.command_target_id, binding.control_binding_id,
                                             binding.control_binding_revision}};
}

[[nodiscard]] ManagerComponentProcessInventoryRequestDTO NoneInventoryRequest(
    const deployment::RetainedBundle &bundle) {
  const auto publication = PredecessorPublication(ApplyIntent(bundle));
  return {publication.request.candidate_projection_revision, publication.publication_generation,
          publication.durable_public_pointer_content_digest,
          bundle.value().cell_graph.control_bindings.front().provider_runtime_unit_id,
          RuntimeEpoch("none-host.original")};
}

} // namespace

// A tool with several gripper targets has one local owner per target: one
// current owner of the component, not several.
TEST(ManagerNamedApplyCoordinator, LocalOwnersOfOneComponentCountAsOneOwner) {
  const ControllableComponentId tool("gripper");
  const std::optional<ContentDigest> identity{ContentDigest(std::string(kDigestOne))};
  const auto local = [&](const std::string &target) {
    ManagerComponentProcessOccurrenceDTO row{.controllable_component_id = tool, .launch_identity = {}};
    row.installed_runtime_identity = identity;
    row.process_owner_kind = ManagerComponentProcessOwnerKindDTO::kPneumaticNoneLocal;
    row.pneumatic_none_owner = ManagerPneumaticNoneProcessOwnerDTO{
        CommandTargetId(target), ControlBindingId("gripper." + target + ".tool-gripper-command"),
        ControlBindingRevision("revision")};
    return row;
  };
  auto present = local("outer");
  present.process_owner_kind = ManagerComponentProcessOwnerKindDTO::kControllerLaunch;
  present.pneumatic_none_owner.reset();
  present.process_presence = ProcessPresenceState::kPresent;
  EXPECT_EQ(CurrentComponentProcessOwners(tool, identity, {local("outer"), local("inner")}),
            std::optional<std::size_t>(1U));
  EXPECT_EQ(CurrentComponentProcessOwners(tool, identity, {present}), std::optional<std::size_t>(1U));
  EXPECT_EQ(CurrentComponentProcessOwners(tool, identity, {}), std::optional<std::size_t>(0U));
  EXPECT_EQ(CurrentComponentProcessOwners(ControllableComponentId("other"), identity,
                                          {local("outer")}),
            std::optional<std::size_t>(0U));
  EXPECT_FALSE(CurrentComponentProcessOwners(tool, identity, {local("outer"), local("outer")}));
  EXPECT_FALSE(CurrentComponentProcessOwners(tool, identity, {present, present}));
  EXPECT_FALSE(CurrentComponentProcessOwners(tool, identity, {present, local("inner")}));
}

TEST(ManagerNamedApplyCoordinator, NoneProcessOwnerRequiresExactImmutablePneumaticComponentClosure) {
  ScopedPackageRoot root;
  const auto none = MaterializeNoneInventoryPackage(root.path());
  const auto request = NoneInventoryRequest(*none.bundle);
  const auto exact = NoneInventoryOccurrence(*none.bundle);
  ASSERT_TRUE(request.valid());
  ASSERT_TRUE(exact.valid());
  ASSERT_TRUE(ValidateManagerPneumaticNoneProcessOwner(*none.bundle, {}, request, exact).ok());
  EXPECT_TRUE(exact.launch_identity.empty());
  EXPECT_EQ(exact.leader_pid, 0);
  EXPECT_EQ(exact.process_presence, ProcessPresenceState::kAbsent);
  EXPECT_FALSE(exact.receipt);
  const auto reject = [&](auto row) {
    EXPECT_FALSE(ValidateManagerPneumaticNoneProcessOwner(*none.bundle, {}, request, row).ok());
  };
  auto foreign = exact;
  foreign.installed_runtime_identity = ContentDigest(std::string(kDigestOne));
  ASSERT_TRUE(foreign.valid());
  reject(foreign);
  foreign = exact;
  foreign.pneumatic_none_owner->command_target_id = CommandTargetId("foreign-target");
  ASSERT_TRUE(foreign.valid());
  reject(foreign);
  foreign = exact;
  foreign.pneumatic_none_owner->control_binding_id = ControlBindingId("foreign-binding");
  ASSERT_TRUE(foreign.valid());
  reject(foreign);
  foreign = exact;
  foreign.pneumatic_none_owner->control_binding_revision = ControlBindingRevision("foreign-revision");
  ASSERT_TRUE(foreign.valid());
  reject(foreign);
  auto foreign_source = request;
  foreign_source.runtime_unit_id = RuntimeUnitId("foreign-runtime");
  ASSERT_TRUE(foreign_source.valid());
  EXPECT_FALSE(ValidateManagerPneumaticNoneProcessOwner(*none.bundle, {}, foreign_source, exact).ok());
  const auto commanded = MaterializeNoneInventoryPackage(root.path(), "commanded");
  const auto position = MaterializeNoneInventoryPackage(root.path(), "commanded", "position_commanded");
  // Each negative first matches its own real sealed runtime identity and graph:
  // the strict output/actuation check, rather than a foreign digest, refuses it.
  for (const auto &package : {&commanded, &position}) {
    const auto physical_row = NoneInventoryOccurrence(*package->bundle);
    ASSERT_TRUE(physical_row.valid());
    EXPECT_FALSE(ValidateManagerPneumaticNoneProcessOwner(
        *package->bundle, {}, NoneInventoryRequest(*package->bundle), physical_row).ok());
  }
  const auto arm = MaterializeRosRuntimePackage(root.path());
  auto arm_row = NoneInventoryOccurrence(*arm.bundle);
  ASSERT_TRUE(arm_row.valid());
  EXPECT_FALSE(ValidateManagerPneumaticNoneProcessOwner(
      *arm.bundle, {}, NoneInventoryRequest(*arm.bundle), arm_row).ok());
}

TEST(ManagerNamedApplyCoordinator, NoneFeedbackAliasRequiresItsExactVerifiedCommandOwner) {
  ScopedPackageRoot root;
  const auto package = MaterializeNoneInventoryPackage(root.path(), "none", "pneumatic", false, true);
  const auto row = NoneInventoryOccurrence(*package.bundle);
  const auto request = NoneInventoryRequest(*package.bundle);
  const auto &bindings = package.bundle->value().cell_graph.control_bindings;
  ASSERT_EQ(bindings.size(), 2U);
  const auto command = std::find_if(bindings.begin(), bindings.end(),
      [](const auto &entry) { return entry.capability_id == CapabilityId("tool.gripper.command"); });
  const auto feedback = std::find_if(bindings.begin(), bindings.end(),
      [](const auto &entry) { return entry.capability_id == CapabilityId("tool.gripper.feedback"); });
  ASSERT_NE(command, bindings.end());
  ASSERT_NE(feedback, bindings.end());
  EXPECT_NE(command->control_binding_id, feedback->control_binding_id);
  ASSERT_NE(command->control_binding_revision, feedback->control_binding_revision);
  EXPECT_EQ(command->command_target_id, feedback->command_target_id);
  EXPECT_EQ(command->resource_bindings, feedback->resource_bindings);
  EXPECT_EQ(command->provider_instance_id, feedback->provider_instance_id);
  EXPECT_EQ(command->provider_manifest_revision, feedback->provider_manifest_revision);
  EXPECT_EQ(command->provider_runtime_unit_id, feedback->provider_runtime_unit_id);
  ASSERT_TRUE(row.valid());
  const auto validated = ValidateManagerPneumaticNoneProcessOwner(*package.bundle, {}, request, row);
  ASSERT_TRUE(validated.ok()) << core::ErrorJson(validated.error());
  EXPECT_EQ(row.process_presence, ProcessPresenceState::kAbsent);
  EXPECT_EQ(row.leader_pid, 0);
  EXPECT_TRUE(row.launch_identity.empty());
  EXPECT_FALSE(row.receipt);
  // Even a real, independently qualified feedback binding cannot substitute
  // for the exact command-binding proof of the installed local owner.
  auto forged = row;
  forged.pneumatic_none_owner->control_binding_id = feedback->control_binding_id;
  forged.pneumatic_none_owner->control_binding_revision = feedback->control_binding_revision;
  ASSERT_TRUE(forged.valid());
  EXPECT_FALSE(ValidateManagerPneumaticNoneProcessOwner(*package.bundle, {}, request, forged).ok());
  forged = row;
  forged.pneumatic_none_owner->control_binding_revision = feedback->control_binding_revision;
  ASSERT_TRUE(forged.valid());
  EXPECT_FALSE(ValidateManagerPneumaticNoneProcessOwner(*package.bundle, {}, request, forged).ok());
  forged = row;
  forged.pneumatic_none_owner->command_target_id = CommandTargetId("foreign-progress-target");
  ASSERT_TRUE(forged.valid());
  EXPECT_FALSE(ValidateManagerPneumaticNoneProcessOwner(*package.bundle, {}, request, forged).ok());
}

// A generated tool with two jaw pairs has one local owner per gripper target.
// Each owner's proof qualifies its own target's route; the other target's
// bindings are proven by that target's own owner, never a refusal here.
TEST(ManagerNamedApplyCoordinator, NoneOwnerOfOneJawPairAcceptsTheOtherPairsBindings) {
  ScopedPackageRoot root;
  const auto package = MaterializeNoneInventoryPackage(root.path(), "none", "pneumatic", false, true);
  const auto row = NoneInventoryOccurrence(*package.bundle);
  const auto request = NoneInventoryRequest(*package.bundle);
  const auto &graph = package.bundle->value().cell_graph;
  const auto selected = deployment::ros2_control_execution_runtime_contract::require_component_configuration(
      *package.bundle, request.runtime_unit_id, row.controllable_component_id);
  ASSERT_EQ(selected.gripper_target_configurations.size(), 1U);
  const auto command = std::find_if(graph.control_bindings.begin(), graph.control_bindings.end(),
      [](const auto &entry) { return entry.capability_id == CapabilityId("tool.gripper.command"); });
  ASSERT_NE(command, graph.control_bindings.end());
  // Single target: the extracted qualification is the validator's.
  ASSERT_TRUE(ValidateManagerPneumaticNoneProcessOwner(*package.bundle, {}, request, row).ok());
  EXPECT_TRUE(PneumaticNoneComponentBindingsQualify(
      graph.control_bindings, selected.gripper_target_configurations, *command));

  // The second jaw pair: its own target, route resources and binding ids.
  const CommandTargetId inner("inner");
  auto bindings = graph.control_bindings;
  auto targets = selected.gripper_target_configurations;
  for (const auto &entry : graph.control_bindings) {
    auto pair = entry;
    pair.command_target_id = inner;
    pair.control_binding_id = ControlBindingId(entry.control_binding_id.value() + ".inner");
    pair.control_domain_id = ControlDomainId(entry.control_domain_id.value() + ".inner");
    for (auto &resource : pair.resource_bindings)
      resource.resource_id = ResourceId(resource.resource_id.value() + "_inner");
    bindings.push_back(std::move(pair));
  }
  auto inner_target = targets.front();
  inner_target.command_target_id = inner;
  targets.push_back(inner_target);
  const auto inner_command = std::find_if(bindings.begin(), bindings.end(), [&](const auto &entry) {
    return entry.command_target_id == inner && entry.capability_id == CapabilityId("tool.gripper.command");
  });
  ASSERT_NE(inner_command, bindings.end());
  ASSERT_NE(inner_command->resource_bindings, command->resource_bindings);
  EXPECT_TRUE(PneumaticNoneComponentBindingsQualify(bindings, targets, *command));
  EXPECT_TRUE(PneumaticNoneComponentBindingsQualify(bindings, targets, *inner_command));

  // The other pair must still be a configured gripper target of this provider.
  EXPECT_FALSE(PneumaticNoneComponentBindingsQualify(bindings, selected.gripper_target_configurations,
                                                     *command));
  auto foreign = bindings;
  foreign.back().provider_runtime_unit_id = RuntimeUnitId("foreign-runtime");
  EXPECT_FALSE(PneumaticNoneComponentBindingsQualify(foreign, targets, *command));
  foreign = bindings;
  foreign.back().capability_id = CapabilityId("io.digital_output.write");
  EXPECT_FALSE(PneumaticNoneComponentBindingsQualify(foreign, targets, *command));
  auto twice = targets;
  twice.push_back(inner_target);
  EXPECT_FALSE(PneumaticNoneComponentBindingsQualify(bindings, twice, *command));
  // Its own pair's aliases still share its exact route.
  auto split = bindings;
  for (auto &entry : split)
    if (entry.command_target_id == inner && entry.capability_id != CapabilityId("tool.gripper.command"))
      entry.resource_bindings = command->resource_bindings;
  EXPECT_FALSE(PneumaticNoneComponentBindingsQualify(split, targets, *inner_command));
  EXPECT_TRUE(PneumaticNoneComponentBindingsQualify(split, targets, *command));

  // Both owners form one valid inventory and count as one current owner;
  // the same target twice does not.
  auto inner_row = row;
  inner_row.pneumatic_none_owner = ManagerPneumaticNoneProcessOwnerDTO{
      inner, inner_command->control_binding_id, inner_command->control_binding_revision};
  std::vector<ManagerComponentProcessOccurrenceDTO> rows{row, inner_row};
  std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) {
    return ComponentProcessOccurrenceKey(a) < ComponentProcessOccurrenceKey(b);
  });
  EXPECT_TRUE((ManagerComponentProcessInventoryResultDTO{request, rows}.valid()));
  EXPECT_EQ(CurrentComponentProcessOwners(row.controllable_component_id, row.installed_runtime_identity, rows),
            std::optional<std::size_t>(1U));
  EXPECT_FALSE((ManagerComponentProcessInventoryResultDTO{request, {row, row}}.valid()));
}

TEST(ManagerNamedApplyCoordinator, NoneInstalledOwnerRetainReplaceRemoveUsesExactFenceWithoutChildProcessEffects) {
  for (const int variant : {0, 1, 2, 3}) {
    SCOPED_TRACE(variant);
    ScopedPackageRoot root;
    ScopedPackageRoot state;
    const bool feedback_alias = variant == 3;
    auto previous = MaterializeNoneInventoryPackage(root.path(), "none", "pneumatic", false, feedback_alias);
    auto candidate = (variant == 0 || feedback_alias)
        ? MaterializeNoneInventoryPackage(root.path(), "none", "pneumatic", false, feedback_alias)
        : MaterializeNoneInventoryPackage(root.path(), variant == 1 ? "commanded" : "none", "pneumatic", variant == 2);
    const auto row = NoneInventoryOccurrence(*previous.bundle);
    const auto inventory = NoneInventoryRequest(*previous.bundle);
    ASSERT_TRUE(ValidateManagerPneumaticNoneProcessOwner(*previous.bundle, {}, inventory, row).ok());
    const auto delta = deployment::derive_apply_component_delta(*previous.bundle, *candidate.bundle, deployment::SiteFacts{});
    ASSERT_EQ(delta.components.size(), 1U);
    EXPECT_EQ(delta.components.front().disposition, (variant == 0 || feedback_alias) ? deployment::ApplyComponentDisposition::kRetain
        : variant == 1 ? deployment::ApplyComponentDisposition::kReplace : deployment::ApplyComponentDisposition::kRemove);
    const auto continuity = VerifyExecutionHostContinuity(
        *previous.bundle, *candidate.bundle, *candidate.artifact_source);
    ASSERT_TRUE(continuity.ok()) << core::ErrorJson(continuity.error());
    const auto predecessor = PredecessorPublication(ApplyIntent(*previous.bundle));
    SqliteManagerApplyJournal journal(state.path() / "none.sqlite3", previous.bundle->value().cell_graph.cell_id);
    auto &reader = journal;
    ScriptedPublicationStore publication(predecessor, &reader);
    FixedActiveRuntimePlanSource plan(predecessor, BuildVerifiedRuntimeConvergencePlan(
        *previous.bundle, *previous.artifact_source, "linux",
        {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)}));
    ScriptedRuntimePorts runtime(reader);
    runtime.ReplaceProcess(inventory.runtime_epoch.value()); // The existing host, not a gripper child.
    runtime.report_available = false; // Stop at actual host convergence, before Scene effects.
    AggregateFencePort fence(reader, predecessor);
    fence.original_execution_host = ExecutionHostEpochDTO{inventory.runtime_unit_id, inventory.runtime_epoch,
        ContentDigest(std::string(kDigestOne)), predecessor.publication_generation};
    const auto expected_fence_scope = deployment::derive_apply_configuration_fence_scope(
        *previous.bundle, *candidate.bundle);
    ASSERT_TRUE(expected_fence_scope.valid());
    for (const auto &domain : expected_fence_scope.domains) {
      if (!domain.predecessor_control_domain_revision) continue;
      const auto &desired = previous.bundle->value().desired_control_configurations;
      const auto configured = std::find_if(desired.begin(), desired.end(), [&](const auto &value) {
        return value.control_domain_id == domain.control_domain_id &&
            value.control_domain_revision == *domain.predecessor_control_domain_revision;
      });
      ASSERT_TRUE(configured != desired.end());
      // Existing scripted host observation grammar, qualified by this exact
      // predecessor's configured domain; no candidate/None-mode inference.
      fence.predecessor_configurations.push_back({
          configured->control_domain_id,
          ActiveControlConfigurationId("predecessor." + configured->control_domain_id.value()),
          ActiveControlConfigurationGeneration(1U)});
    }
    const ConfigurationFenceAdmissionQueryDTO admission_query{expected_fence_scope};
    ASSERT_TRUE(admission_query.valid());
    ASSERT_TRUE(fence.ObserveAdmission(admission_query).matches(admission_query));
    MaintenanceSceneOwner scene_owner(predecessor.request.candidate_projection_revision);
    ScriptedRuntimeCompositionPort composition;
    composition.installed_processes = [inventory, row](const auto &request) {
      auto expected = inventory;
      expected.include_component_lifecycles = true;
      if (request != expected) return Result<ManagerComponentProcessInventoryResultDTO>::Err(
          core::MakeError("fixture_foreign_inventory"));
      return Result<ManagerComponentProcessInventoryResultDTO>::Ok({request, {row}, std::nullopt, {{row.controllable_component_id, ComponentLifecycleGeneration(1U), ComponentLifecycleStateDTO::kDisabled}}});
    };
    ScriptedCellAdmissionPort admission;
    AlwaysIdleMaintenanceGate gate;
    ManagerPlannedMaintenanceCoordinator maintenance(plan, gate);
    ManagerNamedApplyCoordinator coordinator(journal, plan, *candidate.bundle_source, *candidate.artifact_source,
        publication, scene_owner, fence, admission, composition, runtime, runtime, maintenance,
        "linux",
        {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)},
        [] { return 1'000U; }, [] { return ApplyId(1U); });
    auto prototype = ApplyIntent(*candidate.bundle);
    const ManagerNamedApplyRequestDTO request{prototype.request_context, candidate.bundle->value().deployment_revision,
        previous.bundle->retained_bundle_id(), previous.bundle->value().cell_graph.graph_revision,
        candidate.bundle->retained_bundle_id(), prototype.prepared_activation,
        admission.GetAuthoringAdmission().admission_generation, std::nullopt, ManagerSceneInitialization::kPreserve, ManagerApplyKind::kApply, core::RequestAttributionDTO{}};
    const auto accepted = coordinator.AcceptOrReplay(request);
    ASSERT_EQ(accepted.state, ManagerNamedApplyResultState::kPending);
    const auto progress = coordinator.RecoverIncompleteApply();
    ASSERT_TRUE(progress);
    ASSERT_EQ(progress->state, ManagerNamedApplyResultState::kPending)
        << (progress->terminal_outcome && progress->terminal_outcome->failure
            ? core::ErrorJson(progress->terminal_outcome->failure->error)
            : std::string("no failure"));
    const auto attempt = journal.ReadFenceAttempt(accepted.apply_id, accepted.apply_generation);
    ASSERT_TRUE(attempt);
    EXPECT_EQ(attempt->fence_intent.scope,
              deployment::derive_apply_configuration_fence_scope(*previous.bundle, *candidate.bundle));
    EXPECT_EQ(fence.acquire_calls, 1);
    EXPECT_EQ(runtime.start_effect_calls, 0);
    EXPECT_EQ(runtime.stop_calls, 0);
    EXPECT_EQ(composition.calls, 0);
    EXPECT_EQ(scene_owner.begin_calls, 0);
    EXPECT_EQ(publication.publish_calls, 0);
    EXPECT_EQ(row.process_presence, ProcessPresenceState::kAbsent);
    EXPECT_FALSE(row.receipt);
    EXPECT_TRUE(coordinator.AcceptOrReplay(request).request_replayed);
    EXPECT_EQ(fence.acquire_calls, 1);
  }
}

TEST(ManagerNamedApplyCoordinator, NoneInventoryForeignEpochOrBindingStopsBeforeFenceAndEffects) {
  for (const int variant : {0, 2, 3, 4}) {
    SCOPED_TRACE(variant);
    ScopedPackageRoot root;
    ScopedPackageRoot state;
    const auto package = MaterializeNoneInventoryPackage(root.path());
    const auto inventory = NoneInventoryRequest(*package.bundle);
    const auto exact = NoneInventoryOccurrence(*package.bundle);
    ASSERT_TRUE(ValidateManagerPneumaticNoneProcessOwner(*package.bundle, {}, inventory, exact).ok());
    const auto predecessor = PredecessorPublication(ApplyIntent(*package.bundle));
    SqliteManagerApplyJournal journal(state.path() / "foreign-none.sqlite3", package.bundle->value().cell_graph.cell_id);
    auto &reader = journal;
    ScriptedPublicationStore publication(predecessor, &reader);
    FixedActiveRuntimePlanSource plan(predecessor, BuildVerifiedRuntimeConvergencePlan(
        *package.bundle, *package.artifact_source, "linux",
        {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)}));
    ScriptedRuntimePorts runtime(reader);
    AggregateFencePort fence(reader, predecessor);
    fence.original_execution_host = ExecutionHostEpochDTO{inventory.runtime_unit_id, inventory.runtime_epoch,
        ContentDigest(std::string(kDigestOne)), predecessor.publication_generation};
    MaintenanceSceneOwner scene_owner(predecessor.request.candidate_projection_revision);
    ScriptedRuntimeCompositionPort composition;
    composition.installed_processes = [inventory, exact, variant](const auto &request) {
      auto response = inventory;
      response.include_component_lifecycles = request.include_component_lifecycles;
      auto row = exact;
      if (variant == 0) response.runtime_epoch = RuntimeEpoch("foreign-host");
      if (variant == 2) row.pneumatic_none_owner->control_binding_revision = ControlBindingRevision("foreign-binding");
      if (variant == 3) row.installed_runtime_identity = ContentDigest(std::string(kDigestOne));
      if (variant == 4) response.runtime_unit_id = RuntimeUnitId("foreign-source");
      auto expected = inventory;
      expected.include_component_lifecycles = true;
      EXPECT_EQ(request, expected);
      return Result<ManagerComponentProcessInventoryResultDTO>::Ok({response, {row}, std::nullopt});
    };
    ScriptedCellAdmissionPort admission;
    AlwaysIdleMaintenanceGate gate;
    ManagerPlannedMaintenanceCoordinator maintenance(plan, gate);
    ManagerNamedApplyCoordinator coordinator(journal, plan, *package.bundle_source, *package.artifact_source,
        publication, scene_owner, fence, admission, composition, runtime, runtime, maintenance,
        "linux",
        {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)},
        [] { return 1'000U; }, [] { return ApplyId(1U); });
    const auto prototype = ApplyIntent(*package.bundle);
    const ManagerNamedApplyRequestDTO request{prototype.request_context, package.bundle->value().deployment_revision,
        package.bundle->retained_bundle_id(), package.bundle->value().cell_graph.graph_revision,
        package.bundle->retained_bundle_id(), prototype.prepared_activation,
        admission.GetAuthoringAdmission().admission_generation, std::nullopt, ManagerSceneInitialization::kPreserve, ManagerApplyKind::kApply, core::RequestAttributionDTO{}};
    ASSERT_EQ(coordinator.AcceptOrReplay(request).state, ManagerNamedApplyResultState::kPending);
    const auto result = coordinator.RecoverIncompleteApply();
    ASSERT_TRUE(result && result->terminal_outcome && result->terminal_outcome->failure);
    // Before a fence attempt nothing changed: known pre-effect, claim released.
    EXPECT_EQ(result->state, ManagerNamedApplyResultState::kFailed);
    EXPECT_EQ(result->terminal_outcome->failure->error.code, "apply_fence_evidence_failed");
    EXPECT_EQ(result->terminal_outcome->failure->effect_disposition, ManagerApplyEffectDisposition::kKnown);
    EXPECT_EQ(admission.release_calls, 1);
    EXPECT_TRUE(admission.GetAuthoringAdmission().authoring_allowed);
    EXPECT_EQ(fence.acquire_calls, 0);
    EXPECT_EQ(runtime.ensure_calls, 0);
    EXPECT_EQ(composition.calls, 0);
    EXPECT_EQ(scene_owner.begin_calls, 0);
    EXPECT_EQ(publication.publish_calls, 0);
  }
}

TEST(ManagerNamedApplyCoordinator, ActiveChangedComponentRefusesBeforeFenceSceneOrRuntimeWithDirectOrAuthoringClaim) {
  ExerciseOriginalConfigurationScene(false, 1);
  ExerciseOriginalConfigurationScene(false, 2);
}

TEST(ManagerNamedApplyCoordinator, MissingChangedComponentLifecycleIsNotClaimedAsKnownActiveRefusal) {
  ExerciseOriginalConfigurationScene(false, 3);
}

TEST(ManagerNamedApplyCoordinator, DeadActiveChangedComponentIsReplacedWithoutDisable) {
  ExerciseOriginalConfigurationScene(false, 4);
}

TEST(ManagerNamedApplyCoordinator, FaultedChangedComponentIsReplacedWithoutDisable) {
  ExerciseOriginalConfigurationScene(false, 5);
}

// OD-188 P1/P2 and OD-145: an Apply that stays pending after its fence (the
// host's report never comes), on an injected clock, with a step hook.
struct PendingAfterFenceFixture final {
  explicit PendingAfterFenceFixture(const std::filesystem::path &root,
                                    const std::filesystem::path &state)
      : previous(MaterializeNoneInventoryPackage(root, "none", "pneumatic", false, false)),
        candidate(MaterializeNoneInventoryPackage(root, "none", "pneumatic", false, false)),
        row(NoneInventoryOccurrence(*previous.bundle)),
        inventory(NoneInventoryRequest(*previous.bundle)),
        predecessor(PredecessorPublication(ApplyIntent(*previous.bundle))),
        journal(state / "pending.sqlite3", previous.bundle->value().cell_graph.cell_id),
        reader(journal),
        publication(predecessor, &reader),
        plan(predecessor, BuildVerifiedRuntimeConvergencePlan(
            *previous.bundle, *previous.artifact_source, "linux",
            {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)})),
        runtime(reader), fence(reader, predecessor),
        scene_owner(predecessor.request.candidate_projection_revision),
        maintenance(plan, gate),
        coordinator(journal, plan, *candidate.bundle_source, *candidate.artifact_source,
            publication, scene_owner, fence, admission, composition, runtime, runtime,
            maintenance, "linux",
            {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)},
            [this] { return now; }, [this] { return ApplyId(++next_apply); },
            [this](const ManagerApplyIntentDTO &) { if (step_hook) step_hook(); }) {
    runtime.ReplaceProcess(inventory.runtime_epoch.value());
    runtime.report_available = false;  // Pending at host convergence, after the fence.
    fence.original_execution_host = ExecutionHostEpochDTO{inventory.runtime_unit_id, inventory.runtime_epoch,
        ContentDigest(std::string(kDigestOne)), predecessor.publication_generation};
    fence.allow_prepublication_status = true;
    const auto scope = deployment::derive_apply_configuration_fence_scope(*previous.bundle, *candidate.bundle);
    for (const auto &domain : scope.domains) {
      if (!domain.predecessor_control_domain_revision) continue;
      const auto &desired = previous.bundle->value().desired_control_configurations;
      const auto configured = std::find_if(desired.begin(), desired.end(), [&](const auto &value) {
        return value.control_domain_id == domain.control_domain_id &&
            value.control_domain_revision == *domain.predecessor_control_domain_revision;
      });
      if (configured == desired.end()) continue;
      fence.predecessor_configurations.push_back({configured->control_domain_id,
          ActiveControlConfigurationId("predecessor." + configured->control_domain_id.value()),
          ActiveControlConfigurationGeneration(1U)});
    }
    composition.installed_processes = [this](const auto &request) {
      auto expected = inventory;
      expected.include_component_lifecycles = true;
      if (request != expected) return Result<ManagerComponentProcessInventoryResultDTO>::Err(
          core::MakeError("fixture_foreign_inventory"));
      return Result<ManagerComponentProcessInventoryResultDTO>::Ok({request, {row}, std::nullopt,
          {{row.controllable_component_id, ComponentLifecycleGeneration(1U), ComponentLifecycleStateDTO::kDisabled}}});
    };
  }

  [[nodiscard]] ManagerNamedApplyRequestDTO Request(const std::string &key) {
    const auto prototype = ApplyIntent(*candidate.bundle);
    auto context = prototype.request_context;
    context.request_key = TestRequestKey(key);
    return {context,
        candidate.bundle->value().deployment_revision, previous.bundle->retained_bundle_id(),
        previous.bundle->value().cell_graph.graph_revision, candidate.bundle->retained_bundle_id(),
        prototype.prepared_activation, admission.GetAuthoringAdmission().admission_generation,
        std::nullopt, ManagerSceneInitialization::kPreserve, ManagerApplyKind::kApply, core::RequestAttributionDTO{}};
  }

  RuntimePackage previous;
  RuntimePackage candidate;
  ManagerComponentProcessOccurrenceDTO row;
  ManagerComponentProcessInventoryRequestDTO inventory;
  ActiveBundlePublicationReceiptDTO predecessor;
  SqliteManagerApplyJournal journal;
  SqliteManagerApplyJournal &reader;
  ScriptedPublicationStore publication;
  FixedActiveRuntimePlanSource plan;
  ScriptedRuntimePorts runtime;
  AggregateFencePort fence;
  MaintenanceSceneOwner scene_owner;
  ScriptedRuntimeCompositionPort composition;
  ScriptedCellAdmissionPort admission;
  AlwaysIdleMaintenanceGate gate;
  ManagerPlannedMaintenanceCoordinator maintenance;
  std::uint64_t now{1'000U};
  std::uint64_t next_apply{0U};
  std::function<void()> step_hook;
  ManagerNamedApplyCoordinator coordinator;
};

void ExpectNewReleasesAndALaterApplyIsAccepted(PendingAfterFenceFixture &fixture,
                                               const ManagerNamedApplyResult &failed) {
  const auto released = fixture.coordinator.ReleaseFailedApplyForNew(
      TestRequestKey("composer-new.after-failure"), "manyforge_composer");
  ASSERT_TRUE(released.has_value());
  EXPECT_EQ(*released, (NamedApplyPublicationTransactionDTO{failed.apply_id, failed.apply_generation}));
  EXPECT_TRUE(fixture.admission.GetAuthoringAdmission().authoring_allowed);
  const auto later = fixture.coordinator.AcceptOrReplay(fixture.Request("request.later"));
  EXPECT_EQ(later.state, ManagerNamedApplyResultState::kPending);
  EXPECT_FALSE(later.request_replayed);
  EXPECT_NE(later.apply_id, failed.apply_id);
}

// OD-270: an Apply has no overall time limit; a pending step ends only on
// its own events, however long it takes.
TEST(ManagerNamedApplyCoordinator, PendingApplyHasNoOverallTimeLimit) {
  ScopedPackageRoot root;
  ScopedPackageRoot state;
  PendingAfterFenceFixture fixture(root.path(), state.path());
  const auto accepted = fixture.coordinator.AcceptOrReplay(fixture.Request("request.long"));
  ASSERT_EQ(accepted.state, ManagerNamedApplyResultState::kPending);
  ASSERT_EQ(fixture.coordinator.RecoverIncompleteApply()->state, ManagerNamedApplyResultState::kPending);
  fixture.now += 24ULL * 3600ULL * 1'000'000'000ULL;
  const auto later = fixture.coordinator.RecoverIncompleteApply();
  ASSERT_TRUE(later.has_value());
  EXPECT_EQ(later->state, ManagerNamedApplyResultState::kPending);
  EXPECT_FALSE(fixture.journal.ReadTerminalOutcome(accepted.apply_id, accepted.apply_generation));
}

TEST(ManagerNamedApplyCoordinator, ThrowingStepEndsTheApplyTypedAndNewClearsIt) {
  ScopedPackageRoot root;
  ScopedPackageRoot state;
  PendingAfterFenceFixture fixture(root.path(), state.path());
  const auto accepted = fixture.coordinator.AcceptOrReplay(fixture.Request("request.throwing"));
  ASSERT_EQ(accepted.state, ManagerNamedApplyResultState::kPending);
  ASSERT_EQ(fixture.coordinator.RecoverIncompleteApply()->state, ManagerNamedApplyResultState::kPending);
  fixture.step_hook = [] { throw std::runtime_error("scripted unexpected step failure"); };
  // No exception reaches the lane: the Apply ends typed (OD-188 P1).
  const auto failed = fixture.coordinator.RecoverIncompleteApply();
  fixture.step_hook = {};
  ASSERT_TRUE(failed && failed->terminal_outcome && failed->terminal_outcome->failure);
  EXPECT_EQ(failed->state, ManagerNamedApplyResultState::kUnknownEffect);
  EXPECT_EQ(failed->terminal_outcome->failure->error.code, "apply_progression_failed");
  EXPECT_FALSE(fixture.coordinator.RecoverIncompleteApply().has_value());
  ExpectNewReleasesAndALaterApplyIsAccepted(fixture, *failed);
}

TEST(ManagerNamedApplyCoordinator, NewAndAcknowledgeDuringAStepAreBusyAtOnceWithNoEffect) {
  ScopedPackageRoot root;
  ScopedPackageRoot state;
  PendingAfterFenceFixture fixture(root.path(), state.path());
  const auto held_request = fixture.Request("request.held-step");
  const auto accepted = fixture.coordinator.AcceptOrReplay(held_request);
  ASSERT_EQ(accepted.state, ManagerNamedApplyResultState::kPending);
  std::promise<void> entered;
  std::promise<void> release;
  auto release_future = release.get_future().share();
  fixture.step_hook = [&] { entered.set_value(); release_future.wait(); };
  auto step = std::async(std::launch::async, [&] { return fixture.coordinator.RecoverIncompleteApply(); });
  if (entered.get_future().wait_for(std::chrono::seconds(10)) != std::future_status::ready) {
    release.set_value();
    step.wait();
    FAIL() << "the Apply step did not start";
  }
  const auto expect_busy = [](const std::function<void()> &command) {
    auto answered = std::async(std::launch::async, [command]() -> std::optional<ErrorDTO> {
      try {
        command();
      } catch (const core::TypedError &error) {
        return error.error();
      }
      return std::nullopt;
    });
    // It must not wait for the step: the step is still held open here.
    ASSERT_EQ(answered.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    const auto error = answered.get();
    ASSERT_TRUE(error.has_value());
    EXPECT_EQ(error->code, "apply_busy");
    const auto *busy = core::DetailsOf<link::ErrorDetailsApplyT>(*error);
    ASSERT_NE(busy, nullptr);
    EXPECT_EQ(busy->effect, "none");
  };
  expect_busy([&] {
    static_cast<void>(fixture.coordinator.ReleaseFailedApplyForNew(
        TestRequestKey("composer-new.during-step"), "manyforge_composer"));
  });
  expect_busy([&] {
    fixture.coordinator.AcknowledgeFailedApply(accepted.apply_id, accepted.apply_generation,
        TestRequestKey("acknowledge.during-step"), "manyforge_composer");
  });
  // OD-270: a new Apply request does not wait for the step either.
  const auto new_request = fixture.Request("request.during-step");
  expect_busy([&] {
    static_cast<void>(fixture.coordinator.AcceptOrReplay(new_request));
  });
  // The replay of the running Apply is answered from the journal at once.
  auto replayed = std::async(std::launch::async, [&] {
    return fixture.coordinator.AcceptOrReplay(held_request);
  });
  ASSERT_EQ(replayed.wait_for(std::chrono::seconds(10)), std::future_status::ready);
  const auto replay = replayed.get();
  EXPECT_EQ(replay.apply_id, accepted.apply_id);
  EXPECT_EQ(replay.state, ManagerNamedApplyResultState::kPending);
  EXPECT_TRUE(replay.request_replayed);
  fixture.step_hook = {};
  release.set_value();
  ASSERT_TRUE(step.get().has_value());
  // No step in progress: as before, New's release finds no failed Apply.
  EXPECT_FALSE(fixture.coordinator.ReleaseFailedApplyForNew(
      TestRequestKey("composer-new.after-step"), "manyforge_composer").has_value());
}

TEST(ManagerNamedApplyCoordinator, BeforeEffectReleaseThatFailsIsRetriedOnTheHeartbeat) {
  ScopedPackageRoot root;
  ScopedPackageRoot state;
  PendingAfterFenceFixture fixture(root.path(), state.path());
  // The installed inventory names a foreign host: a known before-effect
  // failure, whose claim release is refused once (OD-188 P1).
  fixture.composition.installed_processes = [&](const auto &request) {
    auto response = fixture.inventory;
    response.include_component_lifecycles = request.include_component_lifecycles;
    response.runtime_epoch = RuntimeEpoch("foreign-host");
    return Result<ManagerComponentProcessInventoryResultDTO>::Ok({response, {fixture.row}, std::nullopt});
  };
  fixture.admission.refuse_release = true;
  const auto accepted = fixture.coordinator.AcceptOrReplay(fixture.Request("request.refused-release"));
  ASSERT_EQ(accepted.state, ManagerNamedApplyResultState::kPending);
  const auto failed = fixture.coordinator.RecoverIncompleteApply();
  ASSERT_TRUE(failed && failed->terminal_outcome && failed->terminal_outcome->failure);
  EXPECT_EQ(failed->state, ManagerNamedApplyResultState::kFailed);
  EXPECT_EQ(failed->terminal_outcome->failure->error.code, "apply_fence_evidence_failed");
  EXPECT_EQ(fixture.admission.release_calls, 1);
  const auto pending = fixture.coordinator.PendingSettlementForHeartbeat();
  ASSERT_TRUE(pending.has_value());
  EXPECT_EQ(*pending, (NamedApplyPublicationTransactionDTO{accepted.apply_id, accepted.apply_generation}));
  // A new Apply waits for the release (typed busy, nothing recorded).
  EXPECT_THROW(static_cast<void>(fixture.coordinator.AcceptOrReplay(fixture.Request("request.next"))),
               ManagerNamedApplyBusyError);
  // Still refused: still pending, nothing thrown into the lane.
  const auto again = fixture.coordinator.RetryPendingSettlementOnHeartbeat(*pending);
  ASSERT_TRUE(again.has_value());
  EXPECT_TRUE(again->settlement_pending);
  EXPECT_EQ(fixture.admission.release_calls, 2);
  fixture.admission.refuse_release = false;
  const auto settled = fixture.coordinator.RetryPendingSettlementOnHeartbeat(*pending);
  ASSERT_TRUE(settled.has_value());
  EXPECT_EQ(settled->state, ManagerNamedApplyResultState::kFailed);
  EXPECT_FALSE(settled->settlement_pending);
  EXPECT_EQ(fixture.admission.release_calls, 3);
  EXPECT_FALSE(fixture.coordinator.PendingSettlementForHeartbeat().has_value());
  EXPECT_TRUE(fixture.admission.GetAuthoringAdmission().authoring_allowed);
  EXPECT_EQ(fixture.coordinator.AcceptOrReplay(fixture.Request("request.next")).state,
            ManagerNamedApplyResultState::kPending);
}

TEST(ManagerNamedApplyCoordinator, ThrowBeforeTheFenceIsAKnownFailureThatReleasesItsClaim) {
  ScopedPackageRoot root;
  ScopedPackageRoot state;
  PendingAfterFenceFixture fixture(root.path(), state.path());
  const auto accepted = fixture.coordinator.AcceptOrReplay(fixture.Request("request.preflight-throws"));
  ASSERT_EQ(accepted.state, ManagerNamedApplyResultState::kPending);
  fixture.gate.on_read = [] { throw std::runtime_error("scripted preflight failure"); };
  const auto failed = fixture.coordinator.RecoverIncompleteApply();
  fixture.gate.on_read = {};
  ASSERT_TRUE(failed && failed->terminal_outcome && failed->terminal_outcome->failure);
  // Nothing outside the Manager's records changed before the fence attempt.
  EXPECT_FALSE(fixture.journal.ReadFenceAttempt(accepted.apply_id, accepted.apply_generation));
  EXPECT_EQ(failed->state, ManagerNamedApplyResultState::kFailed);
  EXPECT_EQ(failed->terminal_outcome->failure->error.code, "apply_progression_failed");
  EXPECT_EQ(failed->terminal_outcome->failure->effect_disposition, ManagerApplyEffectDisposition::kKnown);
  EXPECT_EQ(failed->terminal_outcome->failure->effect_boundary, ManagerApplyEffectBoundary::kBeforeEffect);
  // The Manager released the claim itself; New needs no release.
  EXPECT_EQ(fixture.admission.release_calls, 1);
  EXPECT_TRUE(fixture.admission.GetAuthoringAdmission().authoring_allowed);
  EXPECT_FALSE(fixture.coordinator.PendingSettlementForHeartbeat().has_value());
  EXPECT_FALSE(fixture.coordinator.ReleaseFailedApplyForNew(
      TestRequestKey("composer-new.after-preflight"), "manyforge_composer").has_value());
  EXPECT_EQ(fixture.coordinator.AcceptOrReplay(fixture.Request("request.new")).state,
            ManagerNamedApplyResultState::kPending);
  EXPECT_EQ(fixture.fence.acquire_calls, 0);
}

TEST(ManagerNamedApplyCoordinator, LateHostRefusalAtAcceptanceIsAKnownBeforeEffectFailure) {
  for (const bool refused_before_sending : {true, false}) {
    SCOPED_TRACE(refused_before_sending);
    ScopedPackageRoot root;
    ScopedPackageRoot state;
    PendingAfterFenceFixture fixture(root.path(), state.path());
    // The late host's refusal: the peer_transport arm, `effect: none` when the
    // call met an outstanding exchange and was refused before sending.
    link::ErrorDetailsPeerTransportT late_details;
    late_details.operation = "kernel";
    if (refused_before_sending)
      late_details.effect = link::ErrorDetailsControllerCallEffect::none;
    fixture.admission.refuse_lookup =
        core::MakeError(core::error_codes::kExecutionHostLate,
                        std::move(late_details));
    const auto ended = fixture.coordinator.AcceptOrReplay(fixture.Request("request.late-host"));
    ASSERT_TRUE(ended.terminal_outcome && ended.terminal_outcome->failure);
    EXPECT_EQ(ended.terminal_outcome->failure->error.code, "apply_admission_failed");
    ASSERT_TRUE(ended.terminal_outcome->failure->error.cause);
    EXPECT_EQ(ended.terminal_outcome->failure->error.cause->code,
              "execution_host_late");
    EXPECT_EQ(fixture.admission.acquire_calls, 0);
    EXPECT_EQ(fixture.admission.release_calls, 0);
    if (refused_before_sending) {
      EXPECT_EQ(ended.state, ManagerNamedApplyResultState::kFailed);
      EXPECT_EQ(ended.terminal_outcome->failure->effect_boundary,
                ManagerApplyEffectBoundary::kBeforeEffect);
      // No claim held: the next Apply is admitted once the host answers.
      fixture.admission.refuse_lookup.reset();
      EXPECT_EQ(fixture.coordinator.AcceptOrReplay(fixture.Request("request.after-late")).state,
                ManagerNamedApplyResultState::kPending);
    } else {
      EXPECT_EQ(ended.state, ManagerNamedApplyResultState::kUnknownEffect);
    }
  }
}

// New's release, one test per class of ended Apply: it asks the Kernel what
// each one still holds and releases exactly that, never acquiring a fence.

std::optional<ErrorDTO> TypedFailure(const std::function<void()> &command) {
  try {
    command();
  } catch (const core::TypedError &error) {
    return error.error();
  }
  return std::nullopt;
}

// Ends one Apply after its fence was accepted: unknown effect (class 4).
ManagerNamedApplyResult EndAfterTheFence(PendingAfterFenceFixture &fixture, const std::string &key) {
  const auto accepted = fixture.coordinator.AcceptOrReplay(fixture.Request(key));
  EXPECT_EQ(accepted.state, ManagerNamedApplyResultState::kPending);
  EXPECT_EQ(fixture.coordinator.RecoverIncompleteApply()->state, ManagerNamedApplyResultState::kPending);
  fixture.step_hook = [] { throw std::runtime_error("scripted unexpected step failure"); };
  const auto failed = fixture.coordinator.RecoverIncompleteApply();
  fixture.step_hook = {};
  EXPECT_TRUE(failed && failed->terminal_outcome && failed->terminal_outcome->failure);
  EXPECT_EQ(failed->state, ManagerNamedApplyResultState::kUnknownEffect);
  return *failed;
}

void ExpectAcknowledgementStillRefused(PendingAfterFenceFixture &fixture,
                                       const ManagerNamedApplyResult &failed) {
  const auto refused = TypedFailure([&] {
    fixture.coordinator.AcknowledgeFailedApply(failed.apply_id, failed.apply_generation,
        TestRequestKey("acknowledge.unknown-effect"), "manyforge_composer");
  });
  ASSERT_TRUE(refused.has_value());
  EXPECT_EQ(refused->code, "manager_command_rejected");
  const auto *refused_details =
      core::DetailsOf<link::ErrorDetailsComponentActionT>(*refused);
  ASSERT_NE(refused_details, nullptr);
  EXPECT_EQ(refused_details->effect, "none");
}

TEST(ManagerNamedApplyCoordinator, NewReleasesTheDeferredClaimOfAKnownFailureAndClearsItsSettlement) {
  ScopedPackageRoot root;
  ScopedPackageRoot state;
  PendingAfterFenceFixture fixture(root.path(), state.path());
  fixture.composition.installed_processes = [&](const auto &request) {
    auto response = fixture.inventory;
    response.include_component_lifecycles = request.include_component_lifecycles;
    response.runtime_epoch = RuntimeEpoch("foreign-host");
    return Result<ManagerComponentProcessInventoryResultDTO>::Ok({response, {fixture.row}, std::nullopt});
  };
  fixture.admission.refuse_release = true;
  const auto accepted = fixture.coordinator.AcceptOrReplay(fixture.Request("request.deferred"));
  const auto failed = fixture.coordinator.RecoverIncompleteApply();
  ASSERT_TRUE(failed && failed->state == ManagerNamedApplyResultState::kFailed);
  ASSERT_EQ(fixture.coordinator.PendingSettlementForHeartbeat(),
            (NamedApplyPublicationTransactionDTO{accepted.apply_id, accepted.apply_generation}));
  fixture.admission.refuse_release = false;
  std::vector<std::string> requests;
  fixture.fence.requests = &requests;
  fixture.admission.requests = &requests;
  const auto released = fixture.coordinator.ReleaseFailedApplyForNew(
      TestRequestKey("composer-new.deferred"), "manyforge_composer");
  ASSERT_TRUE(released.has_value());
  EXPECT_EQ(released->apply_id, accepted.apply_id);
  // No fence attempt: the claim only.
  EXPECT_EQ(requests, (std::vector<std::string>{"claim.receipt", "claim.receipt", "claim.release"}));
  EXPECT_FALSE(fixture.coordinator.PendingSettlementForHeartbeat().has_value());
  EXPECT_TRUE(fixture.admission.GetAuthoringAdmission().authoring_allowed);
  const auto row = fixture.journal.ReadFailedApplyRelease(accepted.apply_id, accepted.apply_generation);
  ASSERT_TRUE(row && row->acknowledged);
  EXPECT_FALSE(row->request.has_value());
  EXPECT_FALSE(row->fence_acceptance_digest.has_value());
  // The settlement no longer answers every later Apply with busy.
  EXPECT_EQ(fixture.coordinator.AcceptOrReplay(fixture.Request("request.after-new")).state,
            ManagerNamedApplyResultState::kPending);
}

TEST(ManagerNamedApplyCoordinator, NewReleasesTheAcceptedFenceAndClaimOfAnUnknownEffect) {
  ScopedPackageRoot root;
  ScopedPackageRoot state;
  PendingAfterFenceFixture fixture(root.path(), state.path());
  const auto failed = EndAfterTheFence(fixture, "request.unknown-effect");
  ExpectAcknowledgementStillRefused(fixture, failed);
  std::vector<std::string> requests;
  fixture.fence.requests = &requests;
  fixture.admission.requests = &requests;
  const auto released = fixture.coordinator.ReleaseFailedApplyForNew(
      TestRequestKey("composer-new.unknown-effect"), "manyforge_composer");
  ASSERT_TRUE(released.has_value());
  EXPECT_EQ(requests, (std::vector<std::string>{"claim.receipt", "fence.reconcile", "fence.status",
                                                "fence.release", "claim.receipt", "claim.release"}));
  EXPECT_EQ(fixture.fence.acquire_calls, 1);
  EXPECT_TRUE(fixture.admission.GetAuthoringAdmission().authoring_allowed);
  // Released: the next New asks nothing.
  requests.clear();
  EXPECT_FALSE(fixture.coordinator.ReleaseFailedApplyForNew(
      TestRequestKey("composer-new.again"), "manyforge_composer").has_value());
  EXPECT_TRUE(requests.empty());
}

TEST(ManagerNamedApplyCoordinator, NewReleasesTheClaimWhenTheFenceAttemptWasNeverCommitted) {
  ScopedPackageRoot root;
  ScopedPackageRoot state;
  PendingAfterFenceFixture fixture(root.path(), state.path());
  fixture.fence.refuse_acquire = true;
  const auto accepted = fixture.coordinator.AcceptOrReplay(fixture.Request("request.not-committed"));
  const auto failed = fixture.coordinator.RecoverIncompleteApply();
  ASSERT_TRUE(failed && failed->terminal_outcome && failed->terminal_outcome->failure);
  EXPECT_EQ(failed->terminal_outcome->failure->error.code, "apply_fence_effect_unknown");
  ASSERT_TRUE(fixture.journal.ReadFenceAttempt(accepted.apply_id, accepted.apply_generation));
  ASSERT_FALSE(fixture.journal.ReadFenceAcceptance(accepted.apply_id, accepted.apply_generation));
  ExpectAcknowledgementStillRefused(fixture, *failed);
  std::vector<std::string> requests;
  fixture.fence.requests = &requests;
  fixture.admission.requests = &requests;
  ASSERT_TRUE(fixture.coordinator.ReleaseFailedApplyForNew(
      TestRequestKey("composer-new.not-committed"), "manyforge_composer").has_value());
  // Not seen: no fence; the claim is released.
  EXPECT_EQ(requests, (std::vector<std::string>{"claim.receipt", "fence.reconcile", "claim.receipt",
                                                "claim.release"}));
  EXPECT_TRUE(fixture.admission.GetAuthoringAdmission().authoring_allowed);
  const auto row = fixture.journal.ReadFailedApplyRelease(accepted.apply_id, accepted.apply_generation);
  ASSERT_TRUE(row && row->acknowledged);
  EXPECT_FALSE(row->request.has_value());
}

TEST(ManagerNamedApplyCoordinator, NewReleasesAFenceWhoseAcceptanceWasNeverRecorded) {
  ScopedPackageRoot root;
  ScopedPackageRoot state;
  PendingAfterFenceFixture fixture(root.path(), state.path());
  // The Kernel holds the fence; its reply was lost (as when the acceptance
  // could not be recorded): the journal has the attempt only.
  fixture.fence.lose_acquire_reply = true;
  const auto accepted = fixture.coordinator.AcceptOrReplay(fixture.Request("request.lost-acceptance"));
  const auto failed = fixture.coordinator.RecoverIncompleteApply();
  fixture.fence.lose_acquire_reply = false;
  ASSERT_TRUE(failed && failed->terminal_outcome && failed->terminal_outcome->failure);
  EXPECT_EQ(failed->terminal_outcome->failure->error.code, "apply_fence_effect_unknown");
  ASSERT_FALSE(fixture.journal.ReadFenceAcceptance(accepted.apply_id, accepted.apply_generation));
  ExpectAcknowledgementStillRefused(fixture, *failed);
  std::vector<std::string> requests;
  fixture.fence.requests = &requests;
  fixture.admission.requests = &requests;
  ASSERT_TRUE(fixture.coordinator.ReleaseFailedApplyForNew(
      TestRequestKey("composer-new.lost-acceptance"), "manyforge_composer").has_value());
  EXPECT_EQ(requests, (std::vector<std::string>{"claim.receipt", "fence.reconcile", "fence.status",
                                                "fence.release", "claim.receipt", "claim.release"}));
  EXPECT_EQ(fixture.fence.acquire_calls, 1);
  EXPECT_TRUE(fixture.admission.GetAuthoringAdmission().authoring_allowed);
  const auto row = fixture.journal.ReadFailedApplyRelease(accepted.apply_id, accepted.apply_generation);
  ASSERT_TRUE(row && row->acknowledged && row->request && row->released);
  EXPECT_FALSE(row->fence_acceptance_digest.has_value());
  static_cast<void>(fixture.reader.VerifyIntegrity());
}

TEST(ManagerNamedApplyCoordinator, NewAsksTheKernelAgainAfterAnUncertainRelease) {
  // 0: the fence was released, its reply lost; 1: the fence is still held;
  // 2: the fence was released, the claim release refused.
  for (const int scenario : {0, 1, 2}) {
    SCOPED_TRACE(scenario);
    ScopedPackageRoot root;
    ScopedPackageRoot state;
    PendingAfterFenceFixture fixture(root.path(), state.path());
    const auto failed = EndAfterTheFence(fixture, "request.uncertain");
    fixture.fence.lose_release_reply = scenario == 0;
    fixture.fence.refuse_release = scenario == 1;
    fixture.admission.refuse_release = scenario == 2;
    const auto uncertain = TypedFailure([&] {
      static_cast<void>(fixture.coordinator.ReleaseFailedApplyForNew(
          TestRequestKey("composer-new.first"), "manyforge_composer"));
    });
    ASSERT_TRUE(uncertain.has_value());
    EXPECT_EQ(uncertain->code, "apply_acknowledgement_outcome_unknown");
    const auto *uncertain_details =
        core::DetailsOf<link::ErrorDetailsApplyT>(*uncertain);
    ASSERT_NE(uncertain_details, nullptr);
    EXPECT_EQ(uncertain_details->stage,
              scenario == 2 ? "claim_release" : "fence_release");
    const auto incomplete = fixture.journal.ReadFailedApplyRelease(failed.apply_id, failed.apply_generation);
    ASSERT_TRUE(incomplete);
    EXPECT_FALSE(incomplete->acknowledged);
    EXPECT_EQ(incomplete->released.has_value(), scenario == 2);
    EXPECT_FALSE(fixture.admission.GetAuthoringAdmission().authoring_allowed);
    ExpectAcknowledgementStillRefused(fixture, failed);

    fixture.fence.lose_release_reply = false;
    fixture.fence.refuse_release = false;
    fixture.admission.refuse_release = false;
    std::vector<std::string> requests;
    fixture.fence.requests = &requests;
    fixture.admission.requests = &requests;
    const auto released = fixture.coordinator.ReleaseFailedApplyForNew(
        TestRequestKey("composer-new.second"), "manyforge_composer");
    ASSERT_TRUE(released.has_value());
    const std::vector<std::vector<std::string>> expected{
        {"claim.receipt", "fence.reconcile", "claim.receipt", "claim.release"},
        {"claim.receipt", "fence.reconcile", "fence.status", "fence.release", "claim.receipt",
         "claim.release"},
        {"claim.receipt", "claim.receipt", "claim.release"}};
    EXPECT_EQ(requests, expected[scenario]);
    EXPECT_TRUE(fixture.admission.GetAuthoringAdmission().authoring_allowed);
    const auto row = fixture.journal.ReadFailedApplyRelease(failed.apply_id, failed.apply_generation);
    ASSERT_TRUE(row && row->acknowledged);
    // The record names the attempt that settled it.
    EXPECT_EQ(row->acknowledgement_request_key,
              TestRequestKey(scenario == 2 ? "composer-new.first" : "composer-new.second"));
    EXPECT_EQ(row->request.has_value(), scenario != 0);
    static_cast<void>(fixture.reader.VerifyIntegrity());
  }
}

TEST(ManagerNamedApplyCoordinator, NewReleasesTheClaimOfAnUncertainAdmissionFailure) {
  ScopedPackageRoot root;
  ScopedPackageRoot state;
  PendingAfterFenceFixture fixture(root.path(), state.path());
  // The Kernel recorded the claim and its reply was lost.
  fixture.admission.lose_acquire_reply_after_record = true;
  const auto ended = fixture.coordinator.AcceptOrReplay(fixture.Request("request.lost-claim"));
  fixture.admission.lose_acquire_reply_after_record = false;
  ASSERT_TRUE(ended.terminal_outcome && ended.terminal_outcome->failure);
  EXPECT_EQ(ended.state, ManagerNamedApplyResultState::kUnknownEffect);
  EXPECT_EQ(ended.terminal_outcome->failure->error.code, "apply_admission_failed");
  ASSERT_FALSE(fixture.admission.GetAuthoringAdmission().authoring_allowed);
  std::vector<std::string> requests;
  fixture.fence.requests = &requests;
  fixture.admission.requests = &requests;
  ASSERT_TRUE(fixture.coordinator.ReleaseFailedApplyForNew(
      TestRequestKey("composer-new.lost-claim"), "manyforge_composer").has_value());
  EXPECT_EQ(requests, (std::vector<std::string>{"claim.receipt", "claim.receipt", "claim.release"}));
  EXPECT_TRUE(fixture.admission.GetAuthoringAdmission().authoring_allowed);
  EXPECT_EQ(fixture.fence.acquire_calls, 0);
}

TEST(ManagerNamedApplyCoordinator, OneNewReleasesEveryEndedApplyThatStillHoldsTheCell) {
  ScopedPackageRoot root;
  ScopedPackageRoot state;
  PendingAfterFenceFixture fixture(root.path(), state.path());
  fixture.admission.concurrent_claims = true;
  fixture.admission.lose_acquire_reply_after_record = true;
  const auto claim_only = fixture.coordinator.AcceptOrReplay(fixture.Request("request.claim-only"));
  fixture.admission.lose_acquire_reply_after_record = false;
  ASSERT_EQ(claim_only.state, ManagerNamedApplyResultState::kUnknownEffect);
  const auto fenced = EndAfterTheFence(fixture, "request.fenced");
  ASSERT_NE(fenced.apply_id, claim_only.apply_id);
  ASSERT_FALSE(fixture.admission.GetAuthoringAdmission().authoring_allowed);
  const auto released = fixture.coordinator.ReleaseFailedApplyForNew(
      TestRequestKey("composer-new.both"), "manyforge_composer");
  ASSERT_TRUE(released.has_value());
  EXPECT_EQ(fixture.admission.release_calls, 2);
  EXPECT_EQ(fixture.fence.release_calls, 1);
  EXPECT_EQ(fixture.fence.acquire_calls, 1);
  EXPECT_TRUE(fixture.admission.GetAuthoringAdmission().authoring_allowed);
  for (const auto &apply : {claim_only.apply_id, fenced.apply_id}) {
    const auto row = fixture.journal.ReadFailedApplyRelease(apply, ApplyGeneration(1U));
    ASSERT_TRUE(row);
    EXPECT_TRUE(row->acknowledged);
  }
  EXPECT_EQ(fixture.coordinator.AcceptOrReplay(fixture.Request("request.after-both")).state,
            ManagerNamedApplyResultState::kPending);
}

TEST(ManagerNamedApplyCoordinator, NewReleasesAFailureAfterThePublicationReceipt) {
  ScopedPackageRoot package_root;
  ScopedPackageRoot state_root;
  auto package = MaterializeRosRuntimePackage(
      package_root.path(), true, deployment::test::kLite6ArmTargetId, {},
      true);
  const auto intent_template = ApplyIntent(*package.bundle);
  const auto database = state_root.path() / "published-failure.sqlite3";
  SqliteManagerApplyJournal journal(database, package.bundle->value().cell_graph.cell_id);
  auto &independent_reader = journal;
  ScriptedPublicationStore publication_store(PredecessorPublication(intent_template), &independent_reader);
  ScriptedCellAdmissionPort cell_admission;
  RuntimeConfigurationSceneFixture actual_scene(
      package_root.path(), package, publication_store, cell_admission);
  const auto &predecessor = actual_scene.predecessor;
  FixedActiveRuntimePlanSource active_plan_source(
      predecessor, BuildVerifiedRuntimeConvergencePlan(
          *actual_scene.empty.bundle, *actual_scene.empty.artifact_source, "linux",
          {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)}));
  ScriptedRuntimePorts runtime_ports(independent_reader);
  AggregateFencePort kernel_fence(independent_reader, predecessor);
  OriginalSceneAdapter scene_owner(actual_scene.owner, kernel_fence);
  const auto runtime_plan = BuildVerifiedRuntimeConvergencePlan(
      *package.bundle, *package.artifact_source, "linux",
      {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)});
  ASSERT_EQ(runtime_plan.size(), 1U);
  kernel_fence.original_execution_host = ExecutionHostEpochDTO{
      runtime_plan.front().runtime_unit_id, RuntimeEpoch("process-epoch-1"),
      ContentDigest(std::string(kDigestOne)), predecessor.publication_generation};
  kernel_fence.allow_prepublication_status = true;
  ScriptedRuntimeCompositionPort runtime_composition;
  const ManagerComponentProcessInventoryRequestDTO installed_scope{
      predecessor.request.candidate_projection_revision, predecessor.publication_generation,
      predecessor.durable_public_pointer_content_digest,
      kernel_fence.original_execution_host->runtime_unit_id,
      kernel_fence.original_execution_host->runtime_epoch, true};
  runtime_composition.installed_processes = [installed_scope](const auto &request) {
    if (request != installed_scope)
      return Result<ManagerComponentProcessInventoryResultDTO>::Err(
          core::MakeError("fixture_installed_inventory_foreign"));
    return Result<ManagerComponentProcessInventoryResultDTO>::Ok({request, {}, std::nullopt});
  };
  AlwaysIdleMaintenanceGate maintenance_gate;
  ManagerPlannedMaintenanceCoordinator planned_maintenance(active_plan_source, maintenance_gate);
  ManagerNamedApplyCoordinator coordinator(
      journal, active_plan_source, *package.bundle_source, *package.artifact_source,
      publication_store, scene_owner, kernel_fence, cell_admission, runtime_composition,
      runtime_ports, runtime_ports, planned_maintenance, "linux",
      {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)},
      [] { return 1'000U; }, [] { return ApplyId(1U); });
  const ManagerNamedApplyRequestDTO request{
      intent_template.request_context,
      package.bundle->value().deployment_revision, predecessor.request.candidate_retained_bundle_id,
      predecessor.request.candidate_graph_revision, package.bundle->retained_bundle_id(),
      intent_template.prepared_activation, cell_admission.GetAuthoringAdmission().admission_generation,
      std::nullopt, ManagerSceneInitialization::kPreserve, ManagerApplyKind::kApply,
      core::RequestAttributionDTO{}};
  // G slice 2: the Manager's Apply record is written from the terminal
  // observer, once, after the terminal committed.
  std::mutex observed_mutex;
  std::vector<PersistedManagerApplyStatus> observed;
  const auto observe = [&](const PersistedManagerApplyStatus &status) {
    std::lock_guard lock(observed_mutex);
    observed.push_back(status);
  };
  journal.SetTerminalObserver(observe);
  // The candidate is published; Scene Complete then fails.
  scene_owner.configuration_event = [](const std::string &event) {
    if (event == "Complete") throw std::runtime_error("scripted Scene Complete failure");
  };
  ASSERT_EQ(coordinator.AcceptOrReplay(request).state, ManagerNamedApplyResultState::kPending);
  const auto failed = coordinator.RecoverIncompleteApply();
  ASSERT_TRUE(failed && failed->terminal_outcome && failed->terminal_outcome->failure);
  EXPECT_EQ(failed->state, ManagerNamedApplyResultState::kUnknownEffect);
  EXPECT_EQ(failed->terminal_outcome->failure->error.code, "configuration_settlement_failed");
  ASSERT_TRUE(journal.ReadPublicationReceipt(failed->apply_id, failed->apply_generation));
  // OD-202: the failed Apply ended its Scene adoption with its publication;
  // the Scene reads work at once and name the published candidate.
  EXPECT_EQ(scene_owner.end_calls, 1);
  const auto ended = actual_scene.owner.ReadMaintenanceInitialization(
      {failed->apply_id, failed->apply_generation});
  ASSERT_TRUE(ended);
  EXPECT_EQ(ended->state, ProjectionMaintenanceInitializationState::kCompleted);
  EXPECT_TRUE(actual_scene.owner.ReadAccessStatus().scene_writes_open);
  EXPECT_TRUE(SameProjectionIdentity(
      actual_scene.owner.CurrentProjectionRevision(),
      journal.ReadPublicationReceipt(failed->apply_id, failed->apply_generation)
          ->publication.publication_receipt.request.candidate_projection_revision));
  EXPECT_NE(actual_scene.owner.LogicalSnapshot(), nullptr);
  ASSERT_FALSE(cell_admission.GetAuthoringAdmission().authoring_allowed);
  std::vector<std::string> requests;
  kernel_fence.requests = &requests;
  cell_admission.requests = &requests;
  const auto released = coordinator.ReleaseFailedApplyForNew(
      TestRequestKey("composer-new.published"), "manyforge_composer");
  ASSERT_TRUE(released.has_value());
  EXPECT_EQ(requests, (std::vector<std::string>{"claim.receipt", "fence.reconcile", "fence.status",
                                                "fence.release", "claim.receipt", "claim.release"}));
  EXPECT_EQ(kernel_fence.acquire_calls, 1);
  EXPECT_TRUE(cell_admission.GetAuthoringAdmission().authoring_allowed);
  const auto row = journal.ReadFailedApplyRelease(failed->apply_id, failed->apply_generation);
  ASSERT_TRUE(row && row->acknowledged && row->request);
  // The release evidence names the published candidate.
  EXPECT_EQ(row->request->reconciliation_evidence.active_projection_revision.retained_bundle_id,
            package.bundle->retained_bundle_id());
  static_cast<void>(independent_reader.VerifyIntegrity());
  // The unknown_effect terminal was observed once; after a reopen the same
  // terminal is a replay and is observed never.
  journal.Close();
  {
    std::lock_guard lock(observed_mutex);
    ASSERT_EQ(observed.size(), 1U);
    ASSERT_TRUE(observed.front().terminal_outcome.has_value());
    EXPECT_EQ(observed.front().terminal_outcome->terminal_outcome.state,
              ManagerApplyTerminalOutcomeState::kUnknownEffect);
    EXPECT_EQ(observed.front().intent.intent.apply_kind, ManagerApplyKind::kApply);
  }
  SqliteManagerApplyJournal reopened(database, package.bundle->value().cell_graph.cell_id);
  reopened.SetTerminalObserver(observe);
  EXPECT_FALSE(reopened.EnsureTerminalOutcome(*failed->terminal_outcome).inserted);
  reopened.Close();
  std::lock_guard lock(observed_mutex);
  EXPECT_EQ(observed.size(), 1U);
}

// OD-202, state B: the Scene completion commits, then its own last check of
// the held parent meets a late host. The failed Apply ends its adoption, so
// the Scene keeps no capture and New's release runs.
TEST(ManagerNamedApplyCoordinator, FailureAfterTheSceneCompletionCommitEndsItsAdoption) {
  ScopedPackageRoot package_root;
  ScopedPackageRoot state_root;
  auto package = MaterializeRosRuntimePackage(
      package_root.path(), true, deployment::test::kLite6ArmTargetId, {},
      true);
  const auto intent_template = ApplyIntent(*package.bundle);
  const auto database = state_root.path() / "completed-failure.sqlite3";
  SqliteManagerApplyJournal journal(database, package.bundle->value().cell_graph.cell_id);
  auto &independent_reader = journal;
  ScriptedPublicationStore publication_store(PredecessorPublication(intent_template), &independent_reader);
  ScriptedCellAdmissionPort cell_admission;
  RuntimeConfigurationSceneFixture actual_scene(
      package_root.path(), package, publication_store, cell_admission);
  const auto &predecessor = actual_scene.predecessor;
  FixedActiveRuntimePlanSource active_plan_source(
      predecessor, BuildVerifiedRuntimeConvergencePlan(
          *actual_scene.empty.bundle, *actual_scene.empty.artifact_source, "linux",
          {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)}));
  ScriptedRuntimePorts runtime_ports(independent_reader);
  AggregateFencePort kernel_fence(independent_reader, predecessor);
  OriginalSceneAdapter scene_owner(actual_scene.owner, kernel_fence);
  const auto runtime_plan = BuildVerifiedRuntimeConvergencePlan(
      *package.bundle, *package.artifact_source, "linux",
      {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)});
  ASSERT_EQ(runtime_plan.size(), 1U);
  kernel_fence.original_execution_host = ExecutionHostEpochDTO{
      runtime_plan.front().runtime_unit_id, RuntimeEpoch("process-epoch-1"),
      ContentDigest(std::string(kDigestOne)), predecessor.publication_generation};
  kernel_fence.allow_prepublication_status = true;
  ScriptedRuntimeCompositionPort runtime_composition;
  const ManagerComponentProcessInventoryRequestDTO installed_scope{
      predecessor.request.candidate_projection_revision, predecessor.publication_generation,
      predecessor.durable_public_pointer_content_digest,
      kernel_fence.original_execution_host->runtime_unit_id,
      kernel_fence.original_execution_host->runtime_epoch, true};
  runtime_composition.installed_processes = [installed_scope](const auto &request) {
    if (request != installed_scope)
      return Result<ManagerComponentProcessInventoryResultDTO>::Err(
          core::MakeError("fixture_installed_inventory_foreign"));
    return Result<ManagerComponentProcessInventoryResultDTO>::Ok({request, {}, std::nullopt});
  };
  AlwaysIdleMaintenanceGate maintenance_gate;
  ManagerPlannedMaintenanceCoordinator planned_maintenance(active_plan_source, maintenance_gate);
  ManagerNamedApplyCoordinator coordinator(
      journal, active_plan_source, *package.bundle_source, *package.artifact_source,
      publication_store, scene_owner, kernel_fence, cell_admission, runtime_composition,
      runtime_ports, runtime_ports, planned_maintenance, "linux",
      {std::string(deployment::ros2_control_execution_runtime_contract::kLaunchEnvironmentContract)},
      [] { return 1'000U; }, [] { return ApplyId(1U); });
  const ManagerNamedApplyRequestDTO request{
      intent_template.request_context,
      package.bundle->value().deployment_revision, predecessor.request.candidate_retained_bundle_id,
      predecessor.request.candidate_graph_revision, package.bundle->retained_bundle_id(),
      intent_template.prepared_activation, cell_admission.GetAuthoringAdmission().admission_generation,
      std::nullopt, ManagerSceneInitialization::kPreserve, ManagerApplyKind::kApply,
      core::RequestAttributionDTO{}};
  // Inside Scene Complete the held parent is checked twice before the commit
  // and once after it; the third check meets the late host.
  scene_owner.configuration_event = [&](const std::string &event) {
    if (event == "Complete") kernel_fence.throw_status_after_calls = 2;
  };
  ASSERT_EQ(coordinator.AcceptOrReplay(request).state, ManagerNamedApplyResultState::kPending);
  const auto failed = coordinator.RecoverIncompleteApply();
  ASSERT_TRUE(failed && failed->terminal_outcome && failed->terminal_outcome->failure);
  EXPECT_EQ(failed->state, ManagerNamedApplyResultState::kUnknownEffect);
  EXPECT_EQ(failed->terminal_outcome->failure->error.code, "configuration_settlement_failed");
  const auto receipt = journal.ReadPublicationReceipt(failed->apply_id, failed->apply_generation);
  ASSERT_TRUE(receipt);
  EXPECT_EQ(scene_owner.complete_calls, 1);
  EXPECT_EQ(scene_owner.end_calls, 1);
  const auto ended = actual_scene.owner.ReadMaintenanceInitialization(
      {failed->apply_id, failed->apply_generation});
  ASSERT_TRUE(ended);
  EXPECT_EQ(ended->state, ProjectionMaintenanceInitializationState::kCompleted);
  EXPECT_TRUE(actual_scene.owner.ReadAccessStatus().scene_writes_open);
  EXPECT_TRUE(SameProjectionIdentity(
      actual_scene.owner.CurrentProjectionRevision(),
      receipt->publication.publication_receipt.request.candidate_projection_revision));
  EXPECT_NE(actual_scene.owner.LogicalSnapshot(), nullptr);
  const auto released = coordinator.ReleaseFailedApplyForNew(
      TestRequestKey("composer-new.completed"), "manyforge_composer");
  ASSERT_TRUE(released.has_value());
  EXPECT_TRUE(cell_admission.GetAuthoringAdmission().authoring_allowed);
}

} // namespace manyforge::component_manager
