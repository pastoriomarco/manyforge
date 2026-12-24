#include <gtest/gtest.h>

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <manyforge_core/active_tcp_blackboard_key.hpp>
#include <manyforge_deployment/artifact_codec.hpp>
#include <manyforge_deployment/io_signal_catalog.hpp>
#include <manyforge_deployment/prepared_catalog_source.hpp>
#include <manyforge_deployment/program_contract.hpp>
#include <manyforge_deployment/program_reference_diagnostics.hpp>
#include <manyforge_deployment/program_reference_validator.hpp>
#include <manyforge_deployment/verified_retained_bundle.hpp>

#include "content_identity_internal.hpp"
#include "prepared_activation_materialization_internal.hpp"
#include "problem_actual_test.hpp"
#include "program_root_fixture.hpp"
#include "lite6_retained_consumer_fixture.hpp"
#include "scoped_procfd_root.hpp"

using manyforge::deployment::test::ProgramOptions;
using manyforge::deployment::test::text_array;
using manyforge::deployment::test::make_program_root;
using manyforge::deployment::test::with_program_revision;

namespace {

using manyforge::core::CapabilityId;
using manyforge::core::FrameRoleId;
using manyforge::core::ProgramCapabilityDisposition;
using manyforge::core::ProgramRevision;
using manyforge::deployment::canonical_json;
using manyforge::deployment::CanonicalValue;
using manyforge::deployment::FilesystemProgramRepository;
using manyforge::deployment::FilesystemVerifiedProgramSource;
using manyforge::deployment::FilesystemVerifiedRetainedBundleSource;
using manyforge::deployment::parse_strict_json_model_yaml;
using manyforge::deployment::RetainedBundle;
using manyforge::deployment::verify_program_binding_contract;
using manyforge::deployment::detail::compute_content_identity;
using manyforge::deployment::detail::ContentIdentitySpec;
using manyforge::deployment::test::materialize_lite6_retained_consumer_fixture;

constexpr std::string_view kZeroDigest =
    "sha256:0000000000000000000000000000000000000000000000000000000000000000";


TEST(ProgramContractFormatTest, RejectsV3BeforeNormalizationWithTypedVersions) {
  const CanonicalValue v3(CanonicalValue::Object{
      {"api_version", CanonicalValue("manyforge.program.v3")}});
  try {
    static_cast<void>(manyforge::deployment::normalize_program_authoring(v3));
    FAIL() << "v3 format was accepted";
  } catch (const manyforge::core::TypedError &error) {
    EXPECT_EQ(error.code(), "program_format_unsupported");
    const auto *details =
        manyforge::core::DetailsOf<manyforge::link::ErrorDetailsLinkVersionT>(
            error.error());
    ASSERT_NE(details, nullptr);
    EXPECT_EQ(details->actual_api_version, "manyforge.program.v3");
    EXPECT_EQ(details->supported_api_version, "manyforge.program.v5");
  }
}

class ScopedTrustedRoot final {
public:
  ScopedTrustedRoot()
      : path_(std::filesystem::temp_directory_path() /
              ("manyforge-program-contract-" +
               std::to_string(static_cast<long long>(::getpid())) + "-" +
               std::to_string(sequence_.fetch_add(1U)))) {
    std::error_code error;
    (void)std::filesystem::remove_all(path_, error);
    if (!std::filesystem::create_directory(path_, error) || error) {
      throw std::logic_error("test could not create trusted root");
    }
  }

  ~ScopedTrustedRoot() {
    std::error_code error;
    (void)std::filesystem::remove_all(path_, error);
  }

  [[nodiscard]] const std::filesystem::path &path() const noexcept {
    return path_;
  }

private:
  inline static std::atomic<std::uint64_t> sequence_{0U};
  std::filesystem::path path_;
};

[[nodiscard]] std::shared_ptr<const RetainedBundle>
make_bundle(const std::filesystem::path &root) {
  const auto materialized = materialize_lite6_retained_consumer_fixture(root);
  const FilesystemVerifiedRetainedBundleSource source(root);
  auto bundle = source.get_verified(materialized.bundle->retained_bundle_id());
  if (bundle == nullptr) {
    throw std::logic_error("test could not reload retained bundle");
  }
  return bundle;
}

[[nodiscard]] CanonicalValue with_tree(const ProgramOptions &options, CanonicalValue tree);

[[nodiscard]] ProgramOptions valid_options(const RetainedBundle &bundle) {
  ProgramOptions options;
  options.catalog_content_version =
      bundle.value().catalogs.node_environment.content_version;
  return options;
}

[[nodiscard]] std::shared_ptr<const RetainedBundle> maintained_motion_bundle(
    const std::string &cell = "lite6_pick_place_cell") {
  const std::filesystem::path path(MANYFORGE_PROGRAM_CAPTURE_PACKAGE_ROOT);
  const manyforge::core::CellId cell_id(cell);
  const FilesystemVerifiedRetainedBundleSource source(path);
  std::shared_ptr<const RetainedBundle> selected;
  for (const auto &entry :
       std::filesystem::directory_iterator(path / "retained-bundles" / "sha256")) {
    if (!entry.is_regular_file() || entry.path().extension() != ".json") {
      continue;
    }
    const auto bundle = source.get_verified(manyforge::core::RetainedBundleId(
        "sha256:" + entry.path().stem().string()));
    if (bundle != nullptr && bundle->value().cell_graph.cell_id == cell_id &&
        !bundle->value().cell_graph.controllable_components.empty()) {
      if (selected != nullptr) {
        throw std::logic_error("maintained capture package has duplicate Lite6 motion bundles");
      }
      selected = bundle;
    }
  }
  if (selected == nullptr) {
    throw std::logic_error(
        "maintained capture package has no exact verified Lite6 motion bundle");
  }
  return selected;
}

// A durable Program is verified again against the retained bundle and catalogs
// under its own trusted root, so a private root must hold the maintained
// package those Programs were sealed against.
void stage_maintained_package(const std::filesystem::path &root) {
  std::filesystem::copy(std::filesystem::path(MANYFORGE_PROGRAM_CAPTURE_PACKAGE_ROOT), root,
                        std::filesystem::copy_options::recursive |
                            std::filesystem::copy_options::overwrite_existing);
}

// Use the same durable, exact candidate inputs as the production verifier.
[[nodiscard]] std::shared_ptr<const manyforge::deployment::ProgramBindingContract>
verify_fixture_program(std::string_view bytes, const RetainedBundle &bundle,
                       const std::filesystem::path &root) {
  const auto &products = bundle.value().compiled_products.symbol_role_maps;
  if (products.size() != 1U)
    throw std::logic_error("maintained Program fixture has no sole model map");
  const manyforge::deployment::FilesystemVerifiedRetainedModelMapSource maps(root);
  const auto map = maps.get_verified(manyforge::deployment::RetainedModelMapQuery{
      bundle.retained_bundle_id(), products.front().product_id});
  if (!map)
    throw std::logic_error("maintained Program fixture model map is unavailable");
  const manyforge::deployment::FilesystemCatalogArtifactStore catalog(root);
  return verify_program_binding_contract(bytes, bundle, map, catalog);
}

[[nodiscard]] std::shared_ptr<const manyforge::deployment::ProgramBindingContract>
verify_maintained_program(std::string_view bytes, const RetainedBundle &bundle) {
  return verify_fixture_program(bytes, bundle, MANYFORGE_PROGRAM_CAPTURE_PACKAGE_ROOT);
}

CanonicalValue direct_target(std::string component, std::string command) {
  return CanonicalValue(CanonicalValue::Object{{"component_id", CanonicalValue(std::move(component))},
                                                {"command_target_id", CanonicalValue(std::move(command))}});
}
CanonicalValue direct_frame(std::string component, std::string frame) {
  return CanonicalValue(CanonicalValue::Object{{"component_id", CanonicalValue(std::move(component))},
                                                {"frame_id", CanonicalValue(std::move(frame))}});
}
CanonicalValue arm_tcp_selector() {
  return CanonicalValue(CanonicalValue::Object{
      {"kind", CanonicalValue("entry")}, {"target", direct_target("lite6_robot", "arm")},
      {"frame", direct_frame("lite6_robot", "flange")}});
}

void erase_member(CanonicalValue::Object &object, std::string_view name) {
  const auto found =
      std::find_if(object.begin(), object.end(),
                   [name](const auto &member) { return member.first == name; });
  if (found == object.end()) {
    throw std::logic_error("test could not find requested object member");
  }
  object.erase(found);
}

void replace_member(CanonicalValue::Object &object, std::string_view name,
                    CanonicalValue value) {
  const auto found =
      std::find_if(object.begin(), object.end(),
                   [name](const auto &member) { return member.first == name; });
  if (found == object.end()) {
    throw std::logic_error("test could not find requested object member");
  }
  found->second = std::move(value);
}

template <typename Mutation>
void mutate_object_member(CanonicalValue::Object &object, std::string_view name,
                          Mutation mutation) {
  const auto found =
      std::find_if(object.begin(), object.end(),
                   [name](const auto &member) { return member.first == name; });
  if (found == object.end()) {
    throw std::logic_error("test could not find requested object member");
  }
  auto child = found->second.as_object();
  mutation(child);
  found->second = CanonicalValue(std::move(child));
}

template <typename Mutation>
[[nodiscard]] CanonicalValue make_policy_program(const RetainedBundle &bundle,
                                                 Mutation mutation) {
  ProgramOptions options;
  options.catalog_content_version =
      bundle.value().catalogs.node_environment.content_version;
  options.include_node_policy = true;
  auto root = make_program_root(options);
  auto members = root.as_object();
  for (auto &[name, value] : members) {
    if (name != "tree") {
      continue;
    }
    auto tree = value.as_object();
    mutation(tree);
    value = CanonicalValue(std::move(tree));
    break;
  }
  return with_program_revision(CanonicalValue(std::move(members)));
}

TEST(ProgramContractTest,
     SealsExactCanonicalProgramAndRetainedCatalogContract) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const CanonicalValue program =
      with_program_revision(make_program_root(valid_options(*bundle)));
  const std::string bytes = canonical_json(program);

  const auto contract = verify_fixture_program(bytes, *bundle, root.path());

  ASSERT_NE(contract, nullptr);
  EXPECT_EQ(contract->canonical_program_bytes(), bytes);
  EXPECT_EQ(contract->normalized_program_root(), program);
  EXPECT_EQ(contract->value().node_environment,
            bundle->value().catalogs.node_environment);
  EXPECT_TRUE(contract->value().target_requirements.empty());
  EXPECT_TRUE(contract->value().frame_requirements.empty());
  EXPECT_TRUE(contract->value().signal_requirements.empty());
}

TEST(ProgramContractTest, ContextFreeVerificationFailsClosedBeforeEffects) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const auto program = with_program_revision(make_program_root(valid_options(*bundle)));
  EXPECT_THROW(static_cast<void>(verify_program_binding_contract(canonical_json(program), *bundle)),
               manyforge::deployment::ProgramReferenceValidationIncomplete);
}

TEST(ProgramContractTest, SealsLogicOnlyProgramAndRefusesLegacyRoleMaps) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const auto logic = with_program_revision(make_program_root(valid_options(*bundle)));
  const auto contract = verify_fixture_program(canonical_json(logic), *bundle, root.path());
  ASSERT_NE(contract, nullptr);
  EXPECT_TRUE(contract->value().target_requirements.empty());
  EXPECT_EQ(contract->normalized_program_root(), logic);
  for (const auto *legacy : {"component_roles", "target_roles"}) {
    auto members = logic.as_object();
    members.emplace_back(legacy, CanonicalValue(CanonicalValue::Object{}));
    EXPECT_THROW(static_cast<void>(verify_fixture_program(
        canonical_json(with_program_revision(CanonicalValue(std::move(members)))), *bundle, root.path())),
        manyforge::core::ProblemError);
  }
}

TEST(ProgramContractTest,
     DurableRepositoryPublishesAndReopensOneExactProgramRevision) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const std::string bytes = canonical_json(
      with_program_revision(make_program_root(valid_options(*bundle))));
  const auto contract = verify_fixture_program(bytes, *bundle, root.path());

  {
    FilesystemProgramRepository repository(root.path());
    EXPECT_TRUE(repository.put_if_absent(contract, *bundle));
    EXPECT_FALSE(repository.put_if_absent(contract, *bundle));
    EXPECT_EQ(repository.size(), 1U);
    EXPECT_EQ(repository.retained_bytes(), bytes.size());
  }

  FilesystemProgramRepository reopened(root.path());
  const auto read =
      reopened.get_verified(contract->value().program_revision, *bundle);
  ASSERT_NE(read, nullptr);
  EXPECT_EQ(read->value(), contract->value());
  EXPECT_EQ(read->canonical_program_bytes(), bytes);
  EXPECT_EQ(reopened.get_verified(ProgramRevision(std::string(kZeroDigest)),
                                  *bundle),
            nullptr);
}

TEST(ProgramContractTest,
     VerifiedSourceReadsThroughProcfdAndLeavesMissingNamespaceAbsent) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const std::string bytes = canonical_json(
      with_program_revision(make_program_root(valid_options(*bundle))));
  const auto contract = verify_fixture_program(bytes, *bundle, root.path());
  {
    FilesystemProgramRepository writer(root.path());
    ASSERT_TRUE(writer.put_if_absent(contract, *bundle));
  }

  const auto entry_count_before = static_cast<std::size_t>(
      std::distance(std::filesystem::recursive_directory_iterator(root.path()),
                    std::filesystem::recursive_directory_iterator()));
  manyforge::deployment::test::ScopedProcfdRoot procfd(root.path());
  const FilesystemVerifiedProgramSource source(procfd.path());
  manyforge::deployment::test::ScopedPathReplacement replacement(root.path());
  const auto read =
      source.get_verified(contract->value().program_revision, *bundle);
  ASSERT_NE(read, nullptr);
  EXPECT_EQ(read->canonical_program_bytes(), bytes);
  EXPECT_EQ(source.get_verified(ProgramRevision(std::string(kZeroDigest)),
                                *bundle),
            nullptr);
  EXPECT_EQ(static_cast<std::size_t>(std::distance(
                std::filesystem::recursive_directory_iterator(root.path()),
                std::filesystem::recursive_directory_iterator())),
            0U);
  EXPECT_EQ(
      static_cast<std::size_t>(std::distance(
          std::filesystem::recursive_directory_iterator(replacement.backing()),
          std::filesystem::recursive_directory_iterator())),
      entry_count_before);

  ScopedTrustedRoot empty_root;
  manyforge::deployment::test::ScopedProcfdRoot empty_procfd(empty_root.path());
  const FilesystemVerifiedProgramSource empty_source(empty_procfd.path());
  EXPECT_EQ(empty_source.get_verified(contract->value().program_revision,
                                      *bundle),
            nullptr);
  EXPECT_FALSE(std::filesystem::exists(empty_root.path() / "programs"));

  ScopedTrustedRoot unsafe_root;
  std::ofstream(unsafe_root.path() / "programs") << "not-a-directory";
  manyforge::deployment::test::ScopedProcfdRoot unsafe_procfd(
      unsafe_root.path());
  const FilesystemVerifiedProgramSource unsafe_source(unsafe_procfd.path());
  EXPECT_THROW(static_cast<void>(unsafe_source.get_verified(contract->value().program_revision, *bundle)),
               manyforge::deployment::RetainedBundleError);
}

TEST(ProgramContractTest, ExtractsSparseCompleteNodePolicies) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  ProgramOptions options = valid_options(*bundle);
  options.include_node_policy = true;
  const auto contract = verify_fixture_program(
      canonical_json(with_program_revision(make_program_root(options))),
      *bundle, root.path());

  ASSERT_EQ(contract->value().node_policies.size(), 1U);
  const auto &policy = contract->value().node_policies.front();
  EXPECT_EQ(policy.instance_id.value(), "root");
  EXPECT_TRUE(policy.recovery_policy.allow_intervention);
  EXPECT_EQ(policy.recovery_policy.max_retries, 2U);
  EXPECT_EQ(policy.operator_stop_policy,
            manyforge::core::ProgramOperatorStopPolicy::kHold);
}

TEST(ProgramContractTest,
     ExplicitCompleteDefaultNodePoliciesNormalizeToOmission) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const auto omitted = verify_fixture_program(
      canonical_json(
          with_program_revision(make_program_root(valid_options(*bundle)))),
      *bundle, root.path());
  ProgramOptions defaults = valid_options(*bundle);
  defaults.explicit_default_node_policy = true;
  auto explicit_root = with_program_revision(make_program_root(defaults));
  auto explicit_members = explicit_root.as_object();
  for (auto &[name, value] : explicit_members) {
    if (name == "program_revision") {
      value = CanonicalValue(omitted->value().program_revision.value());
    }
  }
  const auto explicit_defaults = verify_fixture_program(
      canonical_json(CanonicalValue(std::move(explicit_members))), *bundle, root.path());

  EXPECT_EQ(explicit_defaults->canonical_program_bytes(),
            omitted->canonical_program_bytes());
  EXPECT_EQ(explicit_defaults->value().program_revision,
            omitted->value().program_revision);
  EXPECT_TRUE(explicit_defaults->value().node_policies.empty());
}

TEST(ProgramContractTest, ZeroRetryBudgetIsUnlimitedNotDefault) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const auto contract = verify_fixture_program(
      canonical_json(make_policy_program(*bundle, [](auto &tree) {
        mutate_object_member(tree, "recovery_policy", [](auto &policy) {
          replace_member(policy, "max_retries", CanonicalValue(0.0));
        });
      })),
      *bundle, root.path());

  ASSERT_EQ(contract->value().node_policies.size(), 1U);
  const auto &policy = contract->value().node_policies.front();
  EXPECT_TRUE(policy.recovery_policy.allow_intervention);
  EXPECT_EQ(policy.recovery_policy.max_retries, 0U);
}

TEST(ProgramContractTest, InterventionStopScopeDefaultsAndNormalizesAll) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const auto omitted = verify_fixture_program(
      canonical_json(make_policy_program(*bundle, [](auto &) {})), *bundle, root.path());
  auto explicit_members =
      make_policy_program(*bundle, [](auto &tree) {
        mutate_object_member(tree, "recovery_policy", [](auto &policy) {
          policy.emplace_back("intervention_stop_scope", CanonicalValue("all"));
        });
      }).as_object();
  replace_member(explicit_members, "program_revision",
                 CanonicalValue(omitted->value().program_revision.value()));
  const auto explicit_all = verify_fixture_program(
      canonical_json(CanonicalValue(std::move(explicit_members))), *bundle, root.path());
  EXPECT_EQ(omitted->value()
                .node_policies.front()
                .recovery_policy.intervention_stop_scope,
            manyforge::core::ProgramInterventionStopScope::kAll);
  EXPECT_EQ(omitted->canonical_program_bytes(),
            explicit_all->canonical_program_bytes());
  const auto own_groups = verify_fixture_program(
      canonical_json(make_policy_program(
          *bundle,
          [](auto &tree) {
            mutate_object_member(tree, "recovery_policy", [](auto &policy) {
              policy.emplace_back("intervention_stop_scope",
                                  CanonicalValue("own_groups"));
            });
          })),
      *bundle, root.path());
  EXPECT_EQ(own_groups->value()
                .node_policies.front()
                .recovery_policy.intervention_stop_scope,
            manyforge::core::ProgramInterventionStopScope::kOwnGroups);
  EXPECT_NE(own_groups->value().program_revision,
            omitted->value().program_revision);
  for (const auto &invalid : {CanonicalValue("own_group"), CanonicalValue(true),
                              CanonicalValue(nullptr)}) {
    EXPECT_THROW(static_cast<void>(verify_fixture_program(
                     canonical_json(make_policy_program(
                         *bundle,
                         [&](auto &tree) {
                           mutate_object_member(
                               tree, "recovery_policy", [&](auto &policy) {
                                 policy.emplace_back("intervention_stop_scope",
                                                     invalid);
                               });
                         })),
                     *bundle, root.path())),
                 manyforge::core::ProblemError);
  }
}

TEST(ProgramContractTest,
     RawNodePolicyEnvelopeRejectsMalformedAndUnqualifiedRows) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const auto expect_rejected = [&](auto mutation) {
    EXPECT_THROW(
        static_cast<void>(verify_fixture_program(
            canonical_json(make_policy_program(*bundle, mutation)), *bundle, root.path())),
        manyforge::core::ProblemError);
  };

  expect_rejected([](auto &tree) { erase_member(tree, "instance_id"); });
  expect_rejected([](auto &tree) {
    replace_member(tree, "recovery_policy", CanonicalValue(nullptr));
  });
  expect_rejected([](auto &tree) {
    mutate_object_member(tree, "recovery_policy", [](auto &policy) {
      erase_member(policy, "max_retries");
    });
  });
  expect_rejected([](auto &tree) {
    mutate_object_member(tree, "recovery_policy", [](auto &policy) {
      erase_member(policy, "allow_intervention");
    });
  });
  expect_rejected([](auto &tree) {
    mutate_object_member(tree, "recovery_policy", [](auto &policy) {
      policy.emplace_back("unexpected", CanonicalValue(true));
    });
  });
  expect_rejected([](auto &tree) {
    mutate_object_member(tree, "recovery_policy", [](auto &policy) {
      replace_member(policy, "allow_intervention", CanonicalValue(0.0));
    });
  });
  expect_rejected([](auto &tree) {
    mutate_object_member(tree, "recovery_policy", [](auto &policy) {
      replace_member(policy, "max_retries", CanonicalValue(true));
    });
  });
  expect_rejected([](auto &tree) {
    mutate_object_member(tree, "recovery_policy", [](auto &policy) {
      replace_member(policy, "max_retries", CanonicalValue(256.0));
    });
  });
  expect_rejected([](auto &tree) {
    mutate_object_member(tree, "recovery_policy", [](auto &policy) {
      replace_member(policy, "max_retries", CanonicalValue(-1.0));
    });
  });
  expect_rejected([](auto &tree) {
    mutate_object_member(tree, "recovery_policy", [](auto &policy) {
      replace_member(policy, "max_retries", CanonicalValue(1.5));
    });
  });
  expect_rejected([](auto &tree) {
    replace_member(tree, "operator_stop_policy", CanonicalValue("pause"));
  });
  expect_rejected([](auto &tree) {
    replace_member(tree, "instance_id", CanonicalValue("Root"));
  });
  expect_rejected([](auto &tree) {
    replace_member(tree, "instance_id", CanonicalValue(std::string(129, 'a')));
  });

  // Removed policy forms are refused, never reinterpreted.
  expect_rejected([](auto &tree) {
    tree.emplace_back(
        "modification_policy",
        CanonicalValue(CanonicalValue::Object{
            {"intervention_delegate", CanonicalValue("forbidden")},
            {"persistent_edit", CanonicalValue("forbidden")},
            {"runtime_override", CanonicalValue("forbidden")},
        }));
  });
  for (const char *removed : {"allowed_recovery_actions", "allowed_skills"}) {
    expect_rejected([removed](auto &tree) {
      mutate_object_member(tree, "recovery_policy", [removed](auto &policy) {
        policy.emplace_back(removed, CanonicalValue(CanonicalValue::Array{}));
      });
    });
  }
  expect_rejected([](auto &tree) {
    mutate_object_member(tree, "recovery_policy", [](auto &policy) {
      policy.emplace_back("persistence_ceiling", CanonicalValue("session_only"));
    });
  });
}

TEST(ProgramContractTest, RejectsLegacySingletonRobotSurface) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  ProgramOptions options = valid_options(*bundle);
  options.include_legacy_robot = true;
  const std::string bytes =
      canonical_json(with_program_revision(make_program_root(options)));

  EXPECT_THROW(
      static_cast<void>(verify_fixture_program(bytes, *bundle, root.path())),
      manyforge::core::ProblemError);
}

TEST(ProgramContractTest, RejectsStaleCompleteProgramRevision) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  CanonicalValue::Object members =
      with_program_revision(make_program_root(valid_options(*bundle)))
          .as_object();
  for (auto &[name, value] : members) {
    if (name == "tree") {
      value = CanonicalValue(CanonicalValue::Object{
          {"node_id", CanonicalValue("sequence")},
          {"instance_id", CanonicalValue("changed_without_new_revision")},
          {"parameters", CanonicalValue(CanonicalValue::Object{})},
          {"children", CanonicalValue(CanonicalValue::Array{})},
      });
    }
  }

  EXPECT_THROW(
      static_cast<void>(verify_fixture_program(
          canonical_json(CanonicalValue(std::move(members))), *bundle, root.path())),
      manyforge::core::ProblemError);
}

TEST(ProgramContractTest, RejectsLegacyRoleRequirementsAndWrongNodeCatalog) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  auto legacy = make_program_root(valid_options(*bundle)).as_object();
  legacy.emplace_back("target_roles", CanonicalValue(CanonicalValue::Object{
      {"arm", CanonicalValue(CanonicalValue::Object{{"required_resource_roles", text_array({"joints", "joints"})}})}}));
  EXPECT_THROW(static_cast<void>(verify_fixture_program(
      canonical_json(with_program_revision(CanonicalValue(std::move(legacy)))), *bundle, root.path())), manyforge::core::ProblemError);
  auto wrong_catalog = valid_options(*bundle);
  wrong_catalog.catalog_content_version += "-different";
  EXPECT_THROW(static_cast<void>(verify_fixture_program(
      canonical_json(with_program_revision(make_program_root(wrong_catalog))), *bundle, root.path())), manyforge::core::ProblemError);
}

TEST(ProgramContractTest, RejectsDuplicateTreeInstanceIdentity) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  ProgramOptions options = valid_options(*bundle);
  options.duplicate_tree_instance = true;

  EXPECT_THROW(
      static_cast<void>(verify_fixture_program(
          canonical_json(with_program_revision(make_program_root(options))),
          *bundle, root.path())),
      manyforge::core::ProblemError);
}

TEST(ProgramContractTest, SealsClosedProgramValueSourceForms) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  for (const std::string kind :
       {"program_parameter", "blackboard_key", "blackboard_field"}) {
    ProgramOptions options = valid_options(*bundle);
    options.value_source_kind = kind;
    EXPECT_NO_THROW(static_cast<void>(verify_fixture_program(
        canonical_json(with_program_revision(make_program_root(options))),
        *bundle, root.path())));
  }
}

TEST(ProgramContractTest, RejectsRemovedParameterRuntimeMutability) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  ProgramOptions options = valid_options(*bundle);
  options.value_source_kind = "program_parameter";
  auto members = make_program_root(options).as_object();
  for (auto &[name, value] : members) {
    if (name != "parameters") continue;
    auto rows = value.as_array();
    auto row = rows.front().as_object();
    row.emplace_back("runtime_mutability", CanonicalValue("before_run"));
    rows.front() = CanonicalValue(std::move(row));
    value = CanonicalValue(std::move(rows));
  }
  try {
    static_cast<void>(verify_fixture_program(
        canonical_json(with_program_revision(CanonicalValue(std::move(members)))),
        *bundle, root.path()));
    FAIL() << "a removed runtime_mutability field was accepted";
  } catch (const manyforge::core::ProblemError &error) {
    EXPECT_EQ(error.problem().path,
              "program.parameters[].runtime_mutability");
    EXPECT_EQ(error.problem().problem, manyforge::core::ProblemKind::unknown_member);
  }
}

TEST(ProgramContractTest, RejectsMalformedValueSourceAndKeepsLiterals) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());

  ProgramOptions unknown = valid_options(*bundle);
  unknown.value_source_kind = "environment_variable";
  EXPECT_THROW(
      static_cast<void>(verify_fixture_program(
          canonical_json(with_program_revision(make_program_root(unknown))),
          *bundle, root.path())),
      manyforge::core::ProblemError);

  // A literal stays beside its whole-value source: it is what "Type values"
  // restores when the source is removed.
  ProgramOptions kept_literal = valid_options(*bundle);
  kept_literal.value_source_kind = "program_parameter";
  kept_literal.duplicate_value_source_parameter = true;
  EXPECT_NO_THROW(static_cast<void>(verify_fixture_program(
      canonical_json(with_program_revision(make_program_root(kept_literal))),
      *bundle, root.path())));
}

// A cell with an AI model component: the Apply checks of an
// `assistant.query_model` node run against its retained assistant projection.
[[nodiscard]] auto materialize_assistant_cell() {
  namespace detail = manyforge::deployment::detail;
  const std::filesystem::path workspace(MANYFORGE_WORKSPACE_ROOT);
  const auto authored = parse_strict_json_model_yaml(R"({
    "api_version":"manyforge.deployment_intent.v4",
    "assistant_profile_id":"semantic_shape_selection",
    "collision_rules":[{"clearance_m":0.001,"rule_id":"everything"}],
    "attachments":[],
    "components":[{
      "component_id":"selection_model",
      "component_profile_id":"ai_model_v0",
      "target_settings":{},
      "configuration":{
        "runtime_kind":"ai_model",
        "runtime_configuration":{
          "base_url":"http://127.0.0.1:8000/v1","model":"test-model","api_key_env":null
        }
      }
    }],
    "policies":{}
  })");
  const auto intent = detail::parse_activation_deployment_intent(authored.root(), {});
  const auto profiles = detail::resolve_activation_component_profiles(workspace, intent);
  const auto materialized = detail::materialize_prepared_activation(
      workspace, {}, intent, manyforge::core::CellId("query_test_cell"), profiles);
  return materialized;
}

// C23 (OD-470 (ai), OD-492): an `assistant.query_model` node's template
// variables are checked at Apply against its retained prompt template (was
// the run start's `_validate_template_variable_types`): names exactly the
// template's, each literal or source of the template's type.
TEST(ProgramContractTest, QueryModelTemplateVariablesAreCheckedAtApply_C23) {
  namespace detail = manyforge::deployment::detail;
  const auto materialized = materialize_assistant_cell();
  ASSERT_NE(materialized.bundle, nullptr);
  ASSERT_TRUE(materialized.model_map.has_value());
  const detail::PreparedCatalogSource catalog(materialized.catalog_artifacts);
  const auto program = [&](CanonicalValue::Object variables, CanonicalValue::Object sources,
                           std::string alias = "selection_model",
                           std::string output = "answer",
                           std::string answer_fields =
                               R"([{"field":"confidence","type":"float64"},{"field":"label","type":"string"}])",
                           std::string answer_type = "model_response",
                           CanonicalValue::Object extra = {}) {
    // The scene_context variable has no literal form: a string source fills
    // it unless the case names it itself.
    const auto names = [](const CanonicalValue::Object &members, std::string_view name) {
      return std::any_of(members.begin(), members.end(),
                         [&](const auto &member) { return member.first == name; });
    };
    if (!names(variables, "scene_context") &&
        !names(sources, "template_variables.scene_context")) {
      sources.emplace_back(
          "template_variables.scene_context",
          CanonicalValue(CanonicalValue::Object{{"kind", CanonicalValue("blackboard_key")},
                                                {"reference", CanonicalValue("request")}}));
    }
    variables.emplace_back("candidate_object_ids", text_array({"part"}));
    CanonicalValue::Object parameters{
        {"model_endpoint_alias", CanonicalValue(std::move(alias))},
        {"output_key", CanonicalValue(std::move(output))},
        {"prompt_template_id", CanonicalValue("select_scene_object_v1")},
        {"template_variables", CanonicalValue(std::move(variables))},
    };
    for (auto &member : extra)
      parameters.push_back(std::move(member));
    CanonicalValue::Object node{
        {"node_id", CanonicalValue("assistant.query_model")},
        {"instance_id", CanonicalValue("ask")},
        {"parameters", CanonicalValue(std::move(parameters))},
        {"children", CanonicalValue(CanonicalValue::Array{})},
    };
    if (!sources.empty())
      node.emplace_back("value_sources", CanonicalValue(std::move(sources)));
    auto members = with_tree(valid_options(*materialized.bundle), CanonicalValue(std::move(node))).as_object();
    members.emplace_back(
        "blackboard",
        parse_strict_json_model_yaml(
            R"({"namespaces":[],"keys":[
            {"key":"answer","type":")" + answer_type + R"(","access":"read_write","persistence":"run",
             "fields":)" + answer_fields + R"(},
            {"key":"request","type":"string","access":"read_write","persistence":"run"},
            {"key":"count","type":"int64","access":"read_write","persistence":"run"}]})").root());
    return canonical_json(with_program_revision(CanonicalValue(std::move(members))));
  };
  const auto key = [](std::string reference) {
    return CanonicalValue(CanonicalValue::Object{{"kind", CanonicalValue("blackboard_key")},
                                                 {"reference", CanonicalValue(std::move(reference))}});
  };
  const auto verify = [&](std::string_view bytes) {
    static_cast<void>(verify_program_binding_contract(
        bytes, *materialized.bundle, materialized.model_map, catalog));
  };
  EXPECT_NO_THROW(verify(program({{"selection_request_text", CanonicalValue("Pick the part")}}, {})));
  EXPECT_NO_THROW(verify(program({}, {{"template_variables.selection_request_text", key("request")}})));
  // Another name, a literal of another type, a source of another type.
  using manyforge::core::ProblemKind;
  using manyforge::deployment::problem_actual::CaughtProblem;
  static_cast<void>(CaughtProblem(
      [&] { verify(program({{"unknown_variable", CanonicalValue("Pick the part")}}, {})); },
      "program.tree.ask.parameters.template_variables", ProblemKind::mismatch));
  static_cast<void>(CaughtProblem(
      [&] { verify(program({{"selection_request_text", CanonicalValue(3.0)}}, {})); },
      "program.tree.ask.parameters.template_variables.selection_request_text", ProblemKind::wrong_type));
  static_cast<void>(CaughtProblem(
      [&] {
        verify(program({}, {{"template_variables.selection_request_text", key("count")}}));
      },
      "program.tree.ask.parameters.template_variables.selection_request_text", ProblemKind::wrong_type));
  // A scene_context variable is a scene-selection context's id: a string
  // source fills it; a literal or a source of another type is refused.
  static_cast<void>(CaughtProblem(
      [&] {
        verify(program({{"selection_request_text", CanonicalValue("Pick the part")},
                        {"scene_context", CanonicalValue("scene-selection-1")}},
                       {}));
      },
      "program.tree.ask.parameters.template_variables.scene_context", ProblemKind::wrong_type));
  static_cast<void>(CaughtProblem(
      [&] {
        verify(program({{"selection_request_text", CanonicalValue("Pick the part")}},
                       {{"template_variables.scene_context", key("count")}}));
      },
      "program.tree.ask.parameters.template_variables.scene_context", ProblemKind::wrong_type));
  // OD-592: the other query checks are Apply's, refused as the run admission
  // refused them (`program_run_admission_failed`, reason `query_model_invalid`).
  const auto refused_query = [&](std::string_view bytes, std::string_view path, ProblemKind kind) {
    try {
      verify(bytes);
      ADD_FAILURE() << "accepted; expected problem at " << path;
    } catch (const manyforge::core::TypedError &error) {
      EXPECT_EQ(error.code(), "program_run_admission_failed");
      ASSERT_TRUE(error.error().reason.has_value());
      EXPECT_EQ(*error.error().reason, manyforge::core::ErrorReason::query_model_invalid);
      const auto *details =
          manyforge::core::DetailsOf<manyforge::link::ErrorDetailsProgramRunT>(error.error());
      ASSERT_NE(details, nullptr);
      ASSERT_NE(details->problem, nullptr);
      EXPECT_EQ(details->problem->path, std::string(path));
      EXPECT_EQ(details->problem->problem, kind);
    }
  };
  const CanonicalValue::Object good{{"selection_request_text", CanonicalValue("Pick the part")}};
  refused_query(program(good, {}, "unknown_alias"),
                "program.tree.ask.parameters.model_endpoint_alias", ProblemKind::unknown_reference);
  refused_query(program(good, {}, "selection_model", "answer",
                        R"([{"field":"confidence","type":"float64"}])", "string"),
                "program.tree.ask.parameters.output_key", ProblemKind::unknown_reference);
  refused_query(program(good, {}, "selection_model", "missing_key"),
                "program.tree.ask.parameters.output_key", ProblemKind::unknown_reference);
  refused_query(program(good, {}, "selection_model", "answer", "[]"),
                "program.tree.ask.parameters.output_key", ProblemKind::missing);
  refused_query(program(good, {}, "selection_model", "answer",
                        R"([{"field":"confidence","type":"string"}])", "model_response",
                        {{"min_confidence", CanonicalValue(0.5)}}),
                "program.tree.ask.parameters.min_confidence", ProblemKind::invalid_value);
  EXPECT_NO_THROW(verify(program(good, {}, "selection_model", "answer",
                                 R"([{"field":"label","type":"string"}])")));
}

// OD-643: a Program with an `assistant.*` node needs a cell with an
// assistant, derived from its nodes (never declared): refused, typed, in a
// cell without one, naming the first such node. A Program without assistant
// nodes loads in that cell.
TEST(ProgramContractTest, AssistantNodesNeedACellWithAnAssistant_OD643) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  ASSERT_FALSE(bundle->value().assistant.has_value());
  const auto logic = with_program_revision(make_program_root(valid_options(*bundle)));
  EXPECT_FALSE(manyforge::deployment::program_uses_assistant(logic));
  EXPECT_NO_THROW(static_cast<void>(
      verify_fixture_program(canonical_json(logic), *bundle, root.path())));

  const CanonicalValue ask(CanonicalValue::Object{
      {"node_id", CanonicalValue("assistant.query_model")},
      {"instance_id", CanonicalValue("ask")},
      {"parameters",
       CanonicalValue(CanonicalValue::Object{
           {"model_endpoint_alias", CanonicalValue("selection_model")},
           {"output_key", CanonicalValue("answer")},
           {"prompt_template_id", CanonicalValue("select_scene_object_v1")},
       })},
      {"children", CanonicalValue(CanonicalValue::Array{})},
  });
  const auto asking = with_tree(
      valid_options(*bundle),
      CanonicalValue(CanonicalValue::Object{
          {"node_id", CanonicalValue("sequence")},
          {"instance_id", CanonicalValue("main")},
          {"parameters", CanonicalValue(CanonicalValue::Object{})},
          {"children", CanonicalValue(CanonicalValue::Array{ask})},
      }));
  EXPECT_TRUE(manyforge::deployment::program_uses_assistant(asking));
  try {
    static_cast<void>(
        verify_fixture_program(canonical_json(asking), *bundle, root.path()));
    ADD_FAILURE() << "a Program with assistant nodes loaded in a cell without an assistant";
  } catch (const manyforge::core::TypedError &error) {
    EXPECT_EQ(error.code(), "program_assistant_unavailable");
    const auto *details =
        manyforge::core::DetailsOf<manyforge::link::ErrorDetailsValidationProblemT>(
            error.error());
    ASSERT_NE(details, nullptr);
    ASSERT_NE(details->problem, nullptr);
    EXPECT_EQ(details->problem->path, "program.tree.ask");
    EXPECT_EQ(details->problem->problem, manyforge::core::ProblemKind::unavailable);
  }
}

// OD-643: the Program's compatibility labels are no longer part of a
// Program; one that still carries them is refused at its path.
TEST(ProgramContractTest, RefusesTheRemovedCompatibilityMember_OD643) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  auto members = make_program_root(valid_options(*bundle)).as_object();
  members.emplace_back(
      "compatibility",
      CanonicalValue(CanonicalValue::Object{{"assistant", CanonicalValue("optional")}}));
  using manyforge::deployment::problem_actual::CaughtProblem;
  static_cast<void>(CaughtProblem(
      [&] {
        static_cast<void>(verify_fixture_program(
            canonical_json(with_program_revision(CanonicalValue(std::move(members)))),
            *bundle, root.path()));
      },
      "program.compatibility", manyforge::core::ProblemKind::unknown_member));
}

[[nodiscard]] CanonicalValue
selection_node(std::string instance, CanonicalValue groups,
               CanonicalValue::Array children = {}) {
  CanonicalValue::Object result{
      {"node_id", CanonicalValue(children.empty() ? "timer" : "sequence")},
      {"instance_id", CanonicalValue(std::move(instance))},
      {"parameters",
       CanonicalValue(
           children.empty()
               ? CanonicalValue::Object{{"duration_s", CanonicalValue(0.1)}}
               : CanonicalValue::Object{})},
      {"children", CanonicalValue(std::move(children))},
  };
  if (!groups.is_string() || groups.as_string() != "inherit") {
    result.emplace_back("execution_groups", std::move(groups));
  }
  return CanonicalValue(std::move(result));
}

[[nodiscard]] CanonicalValue with_tree(const ProgramOptions &options,
                                       CanonicalValue tree) {
  auto members = make_program_root(options).as_object();
  replace_member(members, "tree", std::move(tree));
  return with_program_revision(CanonicalValue(std::move(members)));
}

[[nodiscard]] CanonicalValue
execution_group_definitions(std::initializer_list<std::string> names) {
  CanonicalValue::Object result;
  for (const auto &name : names)
    result.emplace_back(name, CanonicalValue(CanonicalValue::Object{}));
  return CanonicalValue(std::move(result));
}

[[nodiscard]] CanonicalValue
automatic_retry_program(const RetainedBundle &bundle,
                        const std::string &node_id,
                        CanonicalValue::Object extra_parameters = {},
                        CanonicalValue::Object value_sources = {}) {
  auto options = valid_options(bundle);
  CanonicalValue::Object parameters{
      {"target", direct_target("lite6_robot", "arm")},
      {"base_frame", direct_frame("lite6_robot", "base")},
      {"tcp_endpoint", arm_tcp_selector()},
  };
  if (node_id == "motion.move_to_joint_target") {
    parameters.emplace_back(
        "goal",
        CanonicalValue(CanonicalValue::Array{CanonicalValue(
            CanonicalValue::Object{{"joint_name", CanonicalValue("joint1")},
                                   {"position_rad", CanonicalValue(0.0)}})}));
  } else {
    CanonicalValue pose(CanonicalValue::Object{
        {"position_m",
         CanonicalValue(CanonicalValue::Array{
             CanonicalValue(0.0), CanonicalValue(0.0), CanonicalValue(0.0)})},
        {"orientation",
         CanonicalValue(CanonicalValue::Object{
             {"xyzw", CanonicalValue(CanonicalValue::Array{
                          CanonicalValue(0.0), CanonicalValue(0.0),
                          CanonicalValue(0.0), CanonicalValue(1.0)})}})},
    });
    parameters.emplace_back(node_id == "motion.move_to_pose" ? "goal" : "path",
                            node_id == "motion.move_to_pose"
                                ? pose
                                : CanonicalValue(CanonicalValue::Array{pose, pose}));
  }
  parameters.insert(parameters.end(), extra_parameters.begin(),
                    extra_parameters.end());
  CanonicalValue::Object node{
      {"node_id", CanonicalValue(node_id)},
      {"instance_id", CanonicalValue("move")},
      {"parameters", CanonicalValue(std::move(parameters))},
      {"children", CanonicalValue(CanonicalValue::Array{})},
  };
  if (!value_sources.empty())
    node.emplace_back("value_sources",
                      CanonicalValue(std::move(value_sources)));
  return with_tree(options, CanonicalValue(std::move(node)));
}

// A move with collision rules; `selected_object` is a declared scene_resource
// key and `plan` a declared structured key.
[[nodiscard]] std::string collision_rule_program(const RetainedBundle &bundle,
                                                 const std::string &node_id,
                                                 std::string_view rules_json,
                                                 CanonicalValue::Object value_sources = {}) {
  auto members = automatic_retry_program(
                     bundle, node_id,
                     {{"collision_rules", parse_strict_json_model_yaml(rules_json).root()}},
                     std::move(value_sources))
                     .as_object();
  members.emplace_back(
      "blackboard",
      parse_strict_json_model_yaml(R"({"namespaces":[],"keys":[
          {"key":"plan","type":"pick_planning_result","access":"read_write","persistence":"run",
           "fields":[{"field":"selected_object_id","type":"string"}]},
          {"key":"selected_object","type":"scene_resource","access":"read_write",
           "persistence":"run"}]})").root());
  return canonical_json(with_program_revision(CanonicalValue(std::move(members))));
}

TEST(ProgramContractTest, NodeCollisionRulesGiveTheirCollisionBodies) {
  const auto bundle = maintained_motion_bundle();
  const auto contract = verify_maintained_program(
      collision_rule_program(*bundle, "motion.move_to_pose", R"([
          {"rule_id":"everything_else","clearance_m":0.002},
          {"rule_id":"arm_on_object",
           "a":[{"kind":"collision_body","component_id":"lite6_robot",
                 "collision_body_id":"arm_collision"}],
           "b":[{"kind":"scene_object","blackboard_key":"selected_object"}],
           "contact":{"max_penetration_m":0.002,"end_from_fraction":0.8}},
          {"rule_id":"tip_off_planned_object",
           "a":[{"kind":"active_tcp_contact_bodies"}],
           "b":[{"kind":"scene_object","blackboard_key":"plan","field":"selected_object_id"}],
           "release":{"release_evidence_mode":"binary_contact"}},
          {"rule_id":"arm_near_everything",
           "a":[{"kind":"component","component_id":"lite6_robot"},
                {"kind":"attached_object","component_id":"lite6_robot"}],
           "b":[{"kind":"scene_objects"},
                {"kind":"link","component_id":"lite6_robot","link":"link5"}],
           "clearance_m":0.01}])"),
      *bundle);
  const manyforge::core::ProgramCollisionBodyReferenceDTO arm_collision{
      manyforge::core::ControllableComponentId("lite6_robot"),
      manyforge::core::CollisionBodyRoleId("arm_collision")};
  EXPECT_EQ(contract->value().collision_rule_bodies,
            std::vector<manyforge::core::ProgramCollisionBodyReferenceDTO>{arm_collision});
  const auto &required = contract->value().collision_body_requirements;
  EXPECT_NE(std::find(required.begin(), required.end(), arm_collision), required.end());

  // A Program without rules names no rule body.
  const auto plain = verify_maintained_program(
      canonical_json(automatic_retry_program(*bundle, "motion.move_to_pose")), *bundle);
  EXPECT_TRUE(plain->value().collision_rule_bodies.empty());
}

// OD-371: the body role of an attached_object is a rule body; a
// spring_slider row names a generated tool's slider, else Apply refuses it.
TEST(ProgramContractTest, NodeCollisionRulesGiveCarryingBodiesAndCheckSpringSliders) {
  const auto bundle = maintained_motion_bundle();
  const auto contract = verify_maintained_program(
      collision_rule_program(*bundle, "motion.move_to_pose", R"([
          {"rule_id":"carried_apart",
           "a":[{"kind":"attached_object","component_id":"lite6_robot",
                 "collision_body_role_id":"arm_collision"}],
           "b":[{"kind":"scene_objects"}],"clearance_m":0.002}])"),
      *bundle);
  const manyforge::core::ProgramCollisionBodyReferenceDTO arm_collision{
      manyforge::core::ControllableComponentId("lite6_robot"),
      manyforge::core::CollisionBodyRoleId("arm_collision")};
  EXPECT_EQ(contract->value().collision_rule_bodies,
            std::vector<manyforge::core::ProgramCollisionBodyReferenceDTO>{arm_collision});
  EXPECT_TRUE(contract->value().collision_rule_spring_sliders.empty());

  // The robot is no generated tool: it has no spring slider.
  try {
    static_cast<void>(verify_maintained_program(
        collision_rule_program(*bundle, "motion.move_to_pose", R"([
            {"rule_id":"press",
             "spring_slider":{"component_id":"lite6_robot","element_id":"arm_collision"},
             "b":[{"kind":"scene_objects"}],"contact":{"end_from_fraction":0}}])"),
        *bundle));
    FAIL() << "a spring slider of no generated tool was accepted";
  } catch (const manyforge::deployment::ProgramReferenceValidationRefusal &error) {
    ASSERT_EQ(error.diagnostics().size(), 1U);
    const auto &row = error.diagnostics().front();
    EXPECT_EQ(row.code, "collision_rule_spring_slider_unresolved");
    EXPECT_EQ(row.location.path, "/tree/parameters/collision_rules/0/spring_slider");
    EXPECT_EQ(canonical_json(row.payload),
              R"({"component_id":"lite6_robot","element_id":"arm_collision"})");
  }
}

TEST(ProgramContractTest, RefusesMisshapenNodeCollisionRules) {
  const auto bundle = maintained_motion_bundle();
  // The collision codec's refusals keep its own code (OD-530); the Program's
  // blackboard check is the Program contract's typed problem.
  const auto refusal = [&](std::string_view rules_json) -> std::string {
    try {
      static_cast<void>(verify_maintained_program(
          collision_rule_program(*bundle, "motion.move_to_pose", rules_json),
          *bundle));
    } catch (const manyforge::core::TypedError &error) {
      const auto *details =
          manyforge::core::DetailsOf<manyforge::link::ErrorDetailsCollisionT>(
              error.error());
      EXPECT_NE(details, nullptr) << error.what();
      return error.code();
    } catch (const manyforge::core::ProblemError &error) {
      return "problem:" + error.problem().path;
    }
    return "accepted";
  };
  const auto refused = [&](std::string_view rules_json, std::string_view code) {
    EXPECT_EQ(refusal(rules_json), code) << rules_json;
  };
  constexpr std::string_view value = "collision_rule_value_invalid";
  constexpr std::string_view selection = "collision_rule_selection_invalid";
  constexpr std::string_view body =
      R"({"kind":"collision_body","component_id":"lite6_robot","collision_body_id":"arm_collision"})";
  const auto row = [&](std::string_view rest) {
    return std::string(R"([{"rule_id":"r","a":[)") + std::string(body) +
           R"(],"b":[{"kind":"scene_objects"}],)" + std::string(rest) + "}]";
  };
  // Two values, no value, a value out of range.
  refused(row(R"("clearance_m":0.001,"contact":{})"), value);
  refused(R"([{"rule_id":"r","a":[{"kind":"scene_objects"}],"b":[{"kind":"scene_objects"}]}])",
          value);
  refused(row(R"("clearance_m":0.06)"), value);
  refused(row(R"("contact":{"end_from_fraction":1.5})"), value);
  refused(row(R"("contact":{"max_penetration_m":-0.001})"), value);
  // Binary release evidence carries no signed limit.
  refused(row(R"("release":{"release_evidence_mode":"binary_contact","max_start_penetration_m":0.01})"),
          value);
  // One side only, a row without selections that is no clearance, two such rows.
  refused(R"([{"rule_id":"r","a":[{"kind":"scene_objects"}],"clearance_m":0.001}])", selection);
  refused(R"([{"rule_id":"r","contact":{}}])", value);
  refused(R"([{"rule_id":"r","clearance_m":0.001},{"rule_id":"s","clearance_m":0.002}])",
          selection);
  // Duplicate ids, an unknown selection, a leg on a motion node.
  refused(R"([{"rule_id":"r","clearance_m":0.001},{"rule_id":"r","a":[{"kind":"scene_objects"}],
              "b":[{"kind":"scene_objects"}],"contact":{}}])",
          "collision_rule_id_duplicate");
  refused(R"([{"rule_id":"r","a":[{"kind":"model_group","component_id":"lite6_robot","group":"arm"}],
              "b":[{"kind":"scene_objects"}],"contact":{}}])",
          selection);
  refused(row(R"("leg":"descend","contact":{})"), value);
  // A blackboard key that is not a declared scene_resource key, both spellings.
  refused(R"([{"rule_id":"r","a":[{"kind":"active_tcp_contact_bodies"}],
              "b":[{"kind":"scene_object","blackboard_key":"missing"}],"contact":{}}])",
          "problem:program.tree.move.parameters.collision_rules.blackboard_key[missing]");
  refused(R"([{"rule_id":"r","a":[{"kind":"active_tcp_contact_bodies"}],
              "b":[{"kind":"scene_object","blackboard_key":"selected_object",
                    "scene_resource_id":"table"}],"contact":{}}])",
          selection);
  // A collision body the component does not have.
  EXPECT_ANY_THROW(static_cast<void>(verify_maintained_program(
      collision_rule_program(*bundle, "motion.move_to_pose", R"([
          {"rule_id":"r","a":[{"kind":"collision_body","component_id":"lite6_robot",
                               "collision_body_id":"no_such_body"}],
           "b":[{"kind":"scene_objects"}],"contact":{}}])"),
      *bundle)));
  // Rules never come from a value source.
  EXPECT_THROW(static_cast<void>(verify_maintained_program(
                   collision_rule_program(
                       *bundle, "motion.move_to_pose", R"([{"rule_id":"r","clearance_m":0.001}])",
                       {{"collision_rules[0].clearance_m",
                         CanonicalValue(CanonicalValue::Object{
                             {"kind", CanonicalValue("blackboard_key")},
                             {"reference", CanonicalValue("selected_object")}})}}),
                   *bundle)),
               manyforge::core::ProblemError);
}

TEST(ProgramContractTest,
     AcceptsLiteralAutomaticRetryPolicyWithoutKernelBudgetCapture) {
  const auto bundle = maintained_motion_bundle();
  for (const std::string node_id :
       {"motion.move_to_joint_target", "motion.move_to_pose",
        "motion.follow_cartesian_path"}) {
    SCOPED_TRACE(node_id);
    const auto defaults = verify_maintained_program(
        canonical_json(automatic_retry_program(*bundle, node_id)), *bundle);
    ASSERT_EQ(defaults->execution_table().nodes.size(), 1U);
    for (const double count : {0.0, 4.0, 10.0}) {
      for (const auto *mode : {"absolute", "relative"}) {
        const auto authored = verify_maintained_program(
            canonical_json(automatic_retry_program(
                *bundle, node_id,
                {{"automatic_retries", CanonicalValue(count)},
                 {"target_mode", CanonicalValue(mode)}})),
            *bundle);
        // Retry policy remains in the Program revision, not Kernel capture.
        EXPECT_EQ(authored->execution_table(), defaults->execution_table());
      }
    }
  }
  const auto timer = verify_maintained_program(
      canonical_json(with_tree(valid_options(*bundle),
                               selection_node("timer", CanonicalValue("all")))),
      *bundle);
  ASSERT_EQ(timer->execution_table().nodes.size(), 1U);
}

TEST(ProgramContractTest, ApplyBlendZoneDistinguishesLiteralStopsAndBoundKeys) {
  using Zone = manyforge::core::ProgramExecutionNodeDTO::BlendZone;
  ScopedTrustedRoot root;
  stage_maintained_package(root.path());
  const auto bundle = maintained_motion_bundle();
  for (const std::string node_id :
       {"motion.move_to_joint_target", "motion.move_to_pose", "motion.follow_cartesian_path"}) {
    SCOPED_TRACE(node_id);
    const auto zone = [&](const CanonicalValue &program) {
      const auto verified = verify_maintained_program(canonical_json(program), *bundle);
      return verified->execution_table().nodes.front().blend_zone;
    };
    EXPECT_EQ(zone(automatic_retry_program(*bundle, node_id)), Zone::kExact);
    EXPECT_EQ(zone(automatic_retry_program(
                  *bundle, node_id, {{"blend_zone_m", CanonicalValue(0.0)}})), Zone::kExact);
    EXPECT_EQ(zone(automatic_retry_program(
                  *bundle, node_id, {{"blend_zone_m", CanonicalValue(0.02)}})), Zone::kPositive);
    auto members = automatic_retry_program(
        *bundle, node_id, {},
        {{"blend_zone_m", CanonicalValue(CanonicalValue::Object{
            {"kind", CanonicalValue("blackboard_key")}, {"reference", CanonicalValue("zone")}})}})
                       .as_object();
    members.emplace_back("blackboard", parse_strict_json_model_yaml(
        R"({"namespaces":[],"keys":[{"key":"zone","type":"float64","access":"read_write","persistence":"run"}]})")
                                           .root());
    EXPECT_EQ(zone(with_program_revision(CanonicalValue(std::move(members)))), Zone::kKeyBound);
  }
}

TEST(ProgramContractTest, SealsLiteralMotionPriorityFromQualifiedCatalog) {
  ScopedTrustedRoot root;
  stage_maintained_package(root.path());
  const auto bundle = maintained_motion_bundle();
  for (const std::string node_id :
       {"motion.move_to_joint_target", "motion.move_to_pose",
        "motion.follow_cartesian_path"}) {
    SCOPED_TRACE(node_id);
    const auto omitted = verify_maintained_program(
        canonical_json(automatic_retry_program(*bundle, node_id)), *bundle);
    EXPECT_EQ(omitted->execution_table().nodes.front().preemption_priority, 0U);
    for (const double priority : {0.0, 1.0, 100.0}) {
      const auto authored = verify_maintained_program(
          canonical_json(automatic_retry_program(
              *bundle, node_id,
              {{"preemption_priority", CanonicalValue(priority)}})),
          *bundle);
      EXPECT_EQ(authored->execution_table().nodes.front().preemption_priority,
                static_cast<std::uint8_t>(priority));
    }
    for (const auto &invalid :
         {CanonicalValue(-1.0), CanonicalValue(100.5), CanonicalValue(101.0),
          CanonicalValue(256.0), CanonicalValue(true), CanonicalValue("1")}) {
      EXPECT_THROW(
          static_cast<void>(verify_maintained_program(
              canonical_json(automatic_retry_program(
                  *bundle, node_id, {{"preemption_priority", invalid}})),
              *bundle)),
          manyforge::core::ProblemError);
    }
    EXPECT_THROW(static_cast<void>(verify_maintained_program(
                     canonical_json(automatic_retry_program(
                         *bundle, node_id, {},
                         {{"preemption_priority",
                           CanonicalValue(CanonicalValue::Object{
                               {"kind", CanonicalValue("expression")},
                               {"expression", CanonicalValue("1")}})}})),
                     *bundle)),
                 manyforge::core::ProblemError);
  }
  const auto captured = verify_maintained_program(
      canonical_json(automatic_retry_program(
          *bundle, "motion.move_to_joint_target",
          {{"preemption_priority", CanonicalValue(100.0)}})),
      *bundle);
  FilesystemProgramRepository repository(root.path());
  ASSERT_TRUE(repository.put_if_absent(captured, *bundle));
  const auto reopened =
      repository.get_verified(captured->value().program_revision, *bundle);
  ASSERT_NE(reopened, nullptr);
  EXPECT_EQ(reopened->execution_table(), captured->execution_table());
}

TEST(ProgramContractTest, RejectsMalformedAutomaticRetryCountBeforeNarrowing) {
  const auto bundle = maintained_motion_bundle();
  const std::vector<CanonicalValue> malformed{
      CanonicalValue(-1.0),  CanonicalValue(0.5),         CanonicalValue(11.0),
      CanonicalValue(256.0), CanonicalValue(1'000'000.0), CanonicalValue(true),
      CanonicalValue("3")};
  for (const std::string node_id :
       {"motion.move_to_joint_target", "motion.move_to_pose",
        "motion.follow_cartesian_path"}) {
    for (const auto &count : malformed) {
      SCOPED_TRACE(node_id + ": " + canonical_json(count));
      EXPECT_THROW(static_cast<void>(verify_maintained_program(
                       canonical_json(automatic_retry_program(
                           *bundle, node_id, {{"automatic_retries", count}})),
                       *bundle)),
                   manyforge::core::ProblemError);
    }
  }
}

TEST(ProgramContractTest, AutomaticRetryPolicyRejectsValueSources) {
  const auto bundle = maintained_motion_bundle();
  for (const auto *parameter :
       {"automatic_retries", "automatic_retry_delay_s"}) {
    try {
      static_cast<void>(verify_maintained_program(
          canonical_json(automatic_retry_program(
              *bundle, "motion.move_to_joint_target", {},
              {{parameter, CanonicalValue(CanonicalValue::Object{
                               {"kind", CanonicalValue("expression")},
                               {"expression", CanonicalValue("3")}})}})),
          *bundle));
      FAIL() << "automatic retry policy accepted a dynamic source";
    } catch (const manyforge::core::ProblemError &error) {
      EXPECT_EQ(error.problem().path,
                "program.tree.move.value_sources." + std::string(parameter));
      EXPECT_EQ(error.problem().problem,
                manyforge::core::ProblemKind::not_allowed);
    }
  }
}

TEST(ProgramContractTest, AutomaticRetryPolicyPreservesDynamicTargetMode) {
  const auto bundle = maintained_motion_bundle();
  auto program =
      automatic_retry_program(
          *bundle, "motion.move_to_joint_target",
          {{"automatic_retries", CanonicalValue(4.0)}},
          {{"target_mode", CanonicalValue(CanonicalValue::Object{
                               {"kind", CanonicalValue("program_parameter")},
                               {"reference", CanonicalValue("mode")}})}})
          .as_object();
  program.emplace_back(
      "parameters",
      CanonicalValue(CanonicalValue::Array{CanonicalValue(
          CanonicalValue::Object{{"parameter_id", CanonicalValue("mode")},
                                 {"type", CanonicalValue("string")},
                                 {"default", CanonicalValue("relative")}})}));
  const auto contract = verify_maintained_program(
      canonical_json(with_program_revision(CanonicalValue(std::move(program)))),
      *bundle);
  ASSERT_EQ(contract->execution_table().nodes.size(), 1U);
}

TEST(ProgramContractTest,
     AutomaticRetryPolicyRemainsInProgramRevisionAcrossRepositoryReopen) {
  ScopedTrustedRoot root;
  stage_maintained_package(root.path());
  const auto bundle = maintained_motion_bundle();
  const auto contract = verify_maintained_program(
      canonical_json(automatic_retry_program(
          *bundle, "motion.move_to_joint_target",
          {{"automatic_retries", CanonicalValue(4.0)}})),
      *bundle);
  const auto changed = verify_maintained_program(
      canonical_json(automatic_retry_program(
          *bundle, "motion.move_to_joint_target",
          {{"automatic_retries", CanonicalValue(6.0)}})),
      *bundle);
  EXPECT_NE(contract->value().program_revision,
            changed->value().program_revision);
  EXPECT_EQ(contract->execution_table(), changed->execution_table());
  EXPECT_NE(contract->canonical_program_bytes(), changed->canonical_program_bytes());
  {
    FilesystemProgramRepository repository(root.path());
    ASSERT_TRUE(repository.put_if_absent(contract, *bundle));
  }
  FilesystemProgramRepository reopened(root.path());
  const auto read =
      reopened.get_verified(contract->value().program_revision, *bundle);
  ASSERT_NE(read, nullptr);
  EXPECT_EQ(read->execution_table(), contract->execution_table());
  EXPECT_EQ(read->canonical_program_bytes(),
            contract->canonical_program_bytes());
}

[[nodiscard]] CanonicalValue
stop_policy_node(std::string instance, std::string node_id,
                 std::string policy = "inherit",
                 CanonicalValue::Array children = {}) {
  CanonicalValue::Object result{
      {"node_id", CanonicalValue(node_id)},
      {"instance_id", CanonicalValue(std::move(instance))},
      {"parameters",
       CanonicalValue(
           node_id == "timer"
               ? CanonicalValue::Object{{"duration_s", CanonicalValue(0.1)}}
               : CanonicalValue::Object{})},
      {"children", CanonicalValue(std::move(children))},
  };
  if (policy != "inherit")
    result.emplace_back("operator_stop_policy",
                        CanonicalValue(std::move(policy)));
  return CanonicalValue(std::move(result));
}

[[nodiscard]] CanonicalValue
gripper_stop_policy_node(std::string instance, std::string policy = "continue",
                         const std::vector<std::string> &groups = {}) {
  auto node = stop_policy_node(std::move(instance), "gripper.command_position",
                               std::move(policy))
                  .as_object();
  replace_member(node, "parameters",
                 CanonicalValue(CanonicalValue::Object{
                     {"target", direct_target("lite_gripper", "gripper")},
                     {"position", CanonicalValue(CanonicalValue::Object{
                                      {"kind", CanonicalValue("linear_m")},
                                      {"value_m", CanonicalValue(0.01)}})},
                 }));
  if (!groups.empty())
    node.emplace_back("execution_groups", text_array(groups));
  return CanonicalValue(std::move(node));
}

[[nodiscard]] CanonicalValue gripper_stop_policy_program(
    const ProgramOptions &options, CanonicalValue tree,
    CanonicalValue groups = CanonicalValue(CanonicalValue::Object{})) {
  auto program = with_tree(options, std::move(tree)).as_object();
  if (!groups.as_object().empty())
    program.emplace_back("execution_groups", std::move(groups));
  return with_program_revision(CanonicalValue(std::move(program)));
}

[[nodiscard]] CanonicalValue
grouped_stop_policy_node(std::string instance, std::string node_id,
                         std::string policy, CanonicalValue::Array children,
                         const std::vector<std::string> &groups) {
  auto node = stop_policy_node(std::move(instance), std::move(node_id),
                               std::move(policy), std::move(children))
                  .as_object();
  node.emplace_back("execution_groups", text_array(groups));
  return CanonicalValue(std::move(node));
}

void expect_catalog_gripper_effects(
    const manyforge::core::ProgramExecutionNodeDTO &node) {
  EXPECT_EQ(node.owner_api, "kernel.command_target");
  ASSERT_EQ(node.target_effects.size(), 2U);
  EXPECT_EQ(node.target_effects[0].target, (manyforge::core::ProgramTargetReferenceDTO{manyforge::core::ControllableComponentId("lite_gripper"), manyforge::core::CommandTargetId("gripper")}));
  EXPECT_EQ(node.target_effects[0].capability_id,
            CapabilityId("tool.gripper.command"));
  EXPECT_TRUE(node.target_effects[0].effectful);
  EXPECT_EQ(node.target_effects[1].target, (manyforge::core::ProgramTargetReferenceDTO{manyforge::core::ControllableComponentId("lite_gripper"), manyforge::core::CommandTargetId("gripper")}));
  EXPECT_EQ(node.target_effects[1].capability_id,
            CapabilityId("tool.gripper.feedback"));
  EXPECT_FALSE(node.target_effects[1].effectful);
}

TEST(ProgramContractTest, CapturesBehaviorStopPolicyDefaultsAndCatalogKinds) {
  using Policy = manyforge::core::ProgramOperatorStopPolicy;
  const auto bundle = maintained_motion_bundle();
  const auto options = valid_options(*bundle);
  const auto contract = verify_maintained_program(
      canonical_json(gripper_stop_policy_program(
          options,
          grouped_stop_policy_node(
              "a_root", "sequence", "inherit",
              {grouped_stop_policy_node(
                  "b_composite", "sequence", "inherit",
                  {grouped_stop_policy_node(
                      "c_decorator", "inverter", "inherit",
                      {gripper_stop_policy_node(
                          "d_leaf", "inherit",
                          {"leaf_only", "mixed", "whole"})},
                      {"whole"})},
                  {"mixed", "whole"})},
              {"whole"}),
          execution_group_definitions({"leaf_only",
                                       "mixed",
                                       "whole"}))),
      *bundle);
  const auto &table = contract->execution_table();
  const auto &nodes = table.nodes;
  ASSERT_EQ(nodes.size(), 4U);
  EXPECT_TRUE(contract->value().node_policies.empty());
  for (std::size_t index = 0U; index < nodes.size(); ++index) {
    EXPECT_EQ(nodes[index].effective_operator_stop_policy,
              index == 3U ? Policy::kHold : Policy::kContinue);
    if (index == 0U)
      EXPECT_FALSE(nodes[index].parent_node_index.has_value());
    else
      EXPECT_EQ(nodes[index].parent_node_index, index - 1U);
  }
  expect_catalog_gripper_effects(nodes[3]);
  ASSERT_EQ(table.named_selections.size(), 3U);
  EXPECT_EQ(table.named_selections[0].node_indices,
            (std::vector<std::uint32_t>{3U}));
  EXPECT_EQ(table.named_selections[1].node_indices,
            (std::vector<std::uint32_t>{1U, 3U}));
  EXPECT_EQ(table.named_selections[2].node_indices,
            (std::vector<std::uint32_t>{0U, 1U, 2U, 3U}));
  // Root inheritance takes precedence for an actual catalog gripper leaf.
  const auto leaf_root = verify_maintained_program(
      canonical_json(gripper_stop_policy_program(
          options, gripper_stop_policy_node("root", "inherit"))),
      *bundle);
  ASSERT_EQ(leaf_root->execution_table().nodes.size(), 1U);
  const auto &root_node = leaf_root->execution_table().nodes.front();
  EXPECT_EQ(root_node.effective_operator_stop_policy, Policy::kContinue);
  EXPECT_FALSE(root_node.parent_node_index.has_value());
  expect_catalog_gripper_effects(root_node);
}

TEST(ProgramContractTest,
     CapturesLocalExplicitOverridesWithoutFoldingHoldAncestors) {
  using Policy = manyforge::core::ProgramOperatorStopPolicy;
  const auto bundle = maintained_motion_bundle();
  const auto contract = verify_maintained_program(
      canonical_json(gripper_stop_policy_program(
          valid_options(*bundle),
          grouped_stop_policy_node(
              "z_root", "sequence", "hold",
              {grouped_stop_policy_node(
                   "a_inherited_hold", "sequence", "inherit",
                   {gripper_stop_policy_node(
                       "b_explicit_continue", "continue",
                       {"branch_whole", "child_only", "mixed", "whole"})},
                   {"branch_whole", "whole"}),
               grouped_stop_policy_node(
                   "c_explicit_continue", "sequence", "continue",
                   {grouped_stop_policy_node(
                        "d_inherited_continue", "inverter", "inherit",
                        {gripper_stop_policy_node("e_default_leaf", "inherit",
                                                  {"whole"})},
                        {"whole"}),
                    gripper_stop_policy_node("f_explicit_hold", "hold",
                                             {"whole"})},
                   {"whole"})},
              {"mixed", "whole"}),
          execution_group_definitions({"branch_whole",
                                       "child_only",
                                       "mixed",
                                       "whole"}))),
      *bundle);
  const auto &table = contract->execution_table();
  const auto &nodes = table.nodes;
  ASSERT_EQ(nodes.size(), 7U);
  const std::vector<Policy> policies{
      Policy::kHold, Policy::kContinue, Policy::kContinue, Policy::kContinue,
      Policy::kHold, Policy::kHold,     Policy::kHold};
  const std::vector<std::uint32_t> parents{6U, 0U, 6U, 2U, 3U, 2U};
  for (std::size_t index = 0U; index < nodes.size(); ++index) {
    EXPECT_EQ(nodes[index].effective_operator_stop_policy, policies[index]);
    if (index < parents.size())
      EXPECT_EQ(nodes[index].parent_node_index, parents[index]);
    else
      EXPECT_FALSE(nodes[index].parent_node_index.has_value());
  }
  for (const auto index : {1U, 4U, 5U})
    expect_catalog_gripper_effects(nodes[index]);
  ASSERT_EQ(table.named_selections.size(), 4U);
  EXPECT_EQ(table.named_selections[0].node_indices,
            (std::vector<std::uint32_t>{0U, 1U}));
  EXPECT_EQ(table.named_selections[1].node_indices,
            (std::vector<std::uint32_t>{1U}));
  EXPECT_EQ(table.named_selections[2].node_indices,
            (std::vector<std::uint32_t>{1U, 6U}));
  EXPECT_EQ(table.named_selections[3].node_indices,
            (std::vector<std::uint32_t>{0U, 1U, 2U, 3U, 4U, 5U, 6U}));
  const manyforge::core::ProgramExecutionNodeDTO legacy_node{
      manyforge::core::ProgramNodeInstanceId("legacy"), "kernel.operation", {}};
  EXPECT_EQ(legacy_node.effective_operator_stop_policy, Policy::kHold);
  EXPECT_FALSE(legacy_node.parent_node_index.has_value());
}

TEST(ProgramContractTest,
     CapturesLocalPoliciesAndTopologyForPartialHeldSubtrees) {
  using Policy = manyforge::core::ProgramOperatorStopPolicy;
  const auto bundle = maintained_motion_bundle();
  auto child = gripper_stop_policy_node("a_child").as_object();
  child.emplace_back("execution_groups",
                     text_array({"child_only", "mixed", "whole"}));
  auto sibling = gripper_stop_policy_node("b_sibling").as_object();
  sibling.emplace_back("execution_groups", text_array({"whole"}));
  auto branch = stop_policy_node("c_branch", "sequence", "hold",
                                 {CanonicalValue(std::move(child)),
                                  CanonicalValue(std::move(sibling))})
                    .as_object();
  branch.emplace_back("execution_groups", text_array({"mixed", "whole"}));
  auto program =
      with_tree(valid_options(*bundle),
                stop_policy_node("z_root", "sequence", "inherit",
                                 {CanonicalValue(std::move(branch))}))
          .as_object();
  program.emplace_back("execution_groups", execution_group_definitions(
                                               {"child_only",
                                                "mixed",
                                                "whole"}));
  const auto contract = verify_maintained_program(
      canonical_json(with_program_revision(CanonicalValue(std::move(program)))),
      *bundle);
  const auto &table = contract->execution_table();
  ASSERT_EQ(table.nodes.size(), 4U);
  EXPECT_EQ(table.nodes[0].effective_operator_stop_policy, Policy::kContinue);
  EXPECT_EQ(table.nodes[1].effective_operator_stop_policy, Policy::kContinue);
  EXPECT_EQ(table.nodes[2].effective_operator_stop_policy, Policy::kHold);
  EXPECT_EQ(table.nodes[3].effective_operator_stop_policy, Policy::kContinue);
  for (const auto index : {0U, 1U}) {
    const auto &node = table.nodes[index];
    EXPECT_EQ(node.owner_api, "kernel.command_target");
    ASSERT_EQ(node.target_effects.size(), 2U);
    EXPECT_EQ(node.target_effects[0].target, (manyforge::core::ProgramTargetReferenceDTO{manyforge::core::ControllableComponentId("lite_gripper"), manyforge::core::CommandTargetId("gripper")}));
    EXPECT_EQ(node.target_effects[0].capability_id,
              CapabilityId("tool.gripper.command"));
    EXPECT_TRUE(node.target_effects[0].effectful);
    EXPECT_EQ(node.target_effects[1].target, (manyforge::core::ProgramTargetReferenceDTO{manyforge::core::ControllableComponentId("lite_gripper"), manyforge::core::CommandTargetId("gripper")}));
    EXPECT_EQ(node.target_effects[1].capability_id,
              CapabilityId("tool.gripper.feedback"));
    EXPECT_FALSE(node.target_effects[1].effectful);
  }
  EXPECT_EQ(table.nodes[0].parent_node_index, 2U);
  EXPECT_EQ(table.nodes[1].parent_node_index, 2U);
  EXPECT_EQ(table.nodes[2].parent_node_index, 3U);
  EXPECT_FALSE(table.nodes[3].parent_node_index.has_value());
  ASSERT_EQ(table.named_selections.size(), 3U);
  EXPECT_EQ(table.named_selections[0].group_id, "child_only");
  EXPECT_EQ(table.named_selections[0].node_indices,
            (std::vector<std::uint32_t>{0U}));
  EXPECT_EQ(table.named_selections[1].group_id, "mixed");
  EXPECT_EQ(table.named_selections[1].node_indices,
            (std::vector<std::uint32_t>{0U, 2U}));
  EXPECT_EQ(table.named_selections[2].group_id, "whole");
  EXPECT_EQ(table.named_selections[2].node_indices,
            (std::vector<std::uint32_t>{0U, 1U, 2U}));
  // Admission must join these exact current selections with the parent edges:
  // only `whole` holds the branch's full subtree and blocks its Continue child.
}

TEST(ProgramContractTest,
     CapturesOverlappingInheritedAndNeverStartedNodeSelections) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  // Default `inherit` is canonically omitted before calculating the revision.
  auto tree = selection_node(
      "root", CanonicalValue("all"),
      {
          selection_node(
              "a", text_array({"robot_a"}),
              {
                  selection_node("arm_a", CanonicalValue("inherit")),
                  selection_node("gripper_a",
                                 text_array({"all_grippers", "robot_a"})),
              }),
          selection_node(
              "b", text_array({"robot_b"}),
              {
                  selection_node("arm_b", CanonicalValue("inherit")),
                  selection_node("gripper_b",
                                 text_array({"all_grippers", "robot_b"})),
                  selection_node("logical_all", CanonicalValue("all")),
              }),
      });
  auto program_root = with_tree(valid_options(*bundle), tree).as_object();
  program_root.emplace_back(
      "execution_groups",
      execution_group_definitions({"all_grippers",
                                   "robot_a",
                                   "robot_b"}));
  const auto program =
      with_program_revision(CanonicalValue(std::move(program_root)));
  const auto contract =
      verify_fixture_program(canonical_json(program), *bundle, root.path());
  const auto &table = contract->execution_table();
  ASSERT_EQ(table.nodes.size(), 8U);
  ASSERT_EQ(table.named_selections.size(), 3U);
  EXPECT_TRUE(contract->value().node_policies.empty());
  EXPECT_EQ(table.named_selections[0].group_id, "all_grippers");
  EXPECT_EQ(table.named_selections[0].node_indices,
            (std::vector<std::uint32_t>{4U, 5U}));
  EXPECT_EQ(table.named_selections[1].node_indices,
            (std::vector<std::uint32_t>{0U, 1U, 4U}));
  EXPECT_EQ(table.named_selections[2].node_indices,
            (std::vector<std::uint32_t>{2U, 3U, 5U}));
  for (const auto &node : table.nodes)
    EXPECT_TRUE(node.target_effects.empty());
}

TEST(ProgramContractTest,
     SelectionDefaultsAndSetOrderNormalizeBeforeIdentityCheck) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const auto options = valid_options(*bundle);
  auto program = with_program_revision(make_program_root(options));
  auto source = program.as_object();
  mutate_object_member(source, "tree", [](auto &tree) {
    tree.emplace_back("execution_groups", CanonicalValue("inherit"));
  });
  const auto contract = verify_fixture_program(
      canonical_json(CanonicalValue(source)), *bundle, root.path());
  EXPECT_EQ(contract->normalized_program_root(), program);
  EXPECT_EQ(contract->execution_table().nodes.size(), 1U);
  EXPECT_TRUE(contract->execution_table().named_selections.empty());
  auto grouped_program =
      with_tree(options, selection_node("root", text_array({"a", "z"})))
          .as_object();
  grouped_program.emplace_back(
      "execution_groups",
      execution_group_definitions(
          {"a", "z"}));
  program = with_program_revision(CanonicalValue(std::move(grouped_program)));
  source = program.as_object();
  mutate_object_member(source, "tree", [](auto &tree) {
    replace_member(tree, "execution_groups", text_array({"z", "a"}));
  });
  EXPECT_EQ(verify_fixture_program(
                canonical_json(CanonicalValue(source)), *bundle, root.path())
                ->normalized_program_root(),
            program);
}

TEST(ProgramContractTest,
     RejectsMalformedGroupSetsAndBoundedInheritanceExpansion) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const auto options = valid_options(*bundle);
  for (const auto &invalid : CanonicalValue::Array{
           CanonicalValue(nullptr), CanonicalValue(true),
           CanonicalValue("robot_a"), text_array({}), text_array({"all"}),
           text_array({"inherit"}), text_array({"a", "a"}),
           text_array({"UPPER"}), text_array({std::string(129U, 'a')})}) {
    EXPECT_THROW(
        static_cast<void>(verify_fixture_program(
            canonical_json(with_tree(options, selection_node("root", invalid))),
            *bundle, root.path())),
        manyforge::core::ProblemError);
  }
  std::vector<std::string> groups;
  for (std::size_t index = 0U;
       index < manyforge::core::kMaxProgramExecutionGroups; ++index) {
    groups.push_back(std::string("g").append(std::to_string(index)));
  }
  std::sort(groups.begin(), groups.end());
  CanonicalValue::Array children;
  for (std::size_t index = 0U; index < 25U; ++index) {
    children.push_back(selection_node("child" + std::to_string(index),
                                      CanonicalValue("inherit")));
  }
  const auto expanded = with_tree(
      options, selection_node("root", text_array(groups), std::move(children)));
  try {
    static_cast<void>(
        verify_fixture_program(canonical_json(expanded), *bundle, root.path()));
    FAIL() << "unbounded inherited membership accepted";
  } catch (const manyforge::core::ProblemError &error) {
    EXPECT_EQ(error.problem().path, "program.tree.child23");
    EXPECT_EQ(error.problem().problem, manyforge::core::ProblemKind::too_large);
  }
  const auto too_many_names = with_tree(
      options, selection_node("root", text_array(groups),
                              {selection_node("additional",
                                              text_array({"another_group"}))}));
  try {
    static_cast<void>(verify_fixture_program(
        canonical_json(too_many_names), *bundle, root.path()));
    FAIL() << "excess group names accepted";
  } catch (const manyforge::core::ProblemError &error) {
    EXPECT_EQ(error.problem().path, "program.tree.additional");
    EXPECT_EQ(error.problem().problem, manyforge::core::ProblemKind::too_large);
  }
}

TEST(ProgramContractTest, CapturesOnlyCatalogQualifiedNodeTargetAssociations) {
  const auto bundle = maintained_motion_bundle();
  auto options = valid_options(*bundle);
  auto tree = selection_node("stop_arm", text_array({"robot_a"})).as_object();
  replace_member(tree, "node_id", CanonicalValue("kernel.stop_operation"));
  replace_member(tree, "parameters",
                 CanonicalValue(CanonicalValue::Object{
                     {"target", direct_target("lite6_robot", "arm")}}));
  const auto program_with_robot_a_group =
      [&options](CanonicalValue grouped_tree) {
        auto grouped_program =
            with_tree(options, std::move(grouped_tree)).as_object();
        grouped_program.emplace_back(
            "execution_groups",
            execution_group_definitions({"robot_a"}));
        return with_program_revision(
            CanonicalValue(std::move(grouped_program)));
      };
  const auto verified = verify_maintained_program(
      canonical_json(program_with_robot_a_group(CanonicalValue(tree))),
      *bundle);
  const auto &node = verified->execution_table().nodes.front();
  EXPECT_EQ(node.owner_api, "kernel.stop");
  ASSERT_EQ(node.target_effects.size(), 1U);
  EXPECT_EQ(node.target_effects.front().target, (manyforge::core::ProgramTargetReferenceDTO{manyforge::core::ControllableComponentId("lite6_robot"), manyforge::core::CommandTargetId("arm")}));
  EXPECT_EQ(node.target_effects.front().capability_id,
            CapabilityId("execution.stop.soft"));
  EXPECT_TRUE(node.target_effects.front().effectful);
  ASSERT_EQ(verified->value().target_requirements.size(), 1U);
  const auto &requirement = verified->value().target_requirements.front();
  EXPECT_EQ(requirement.target, node.target_effects.front().target);
  ASSERT_EQ(requirement.required_capabilities.size(), 1U);
  EXPECT_EQ(requirement.required_capabilities.front().capability_id,
            CapabilityId("execution.stop.soft"));
  EXPECT_EQ(requirement.required_capabilities.front().disposition,
            ProgramCapabilityDisposition::kRequired);
  // An unrelated component is refused before effect capture.
  replace_member(tree, "parameters", CanonicalValue(CanonicalValue::Object{
      {"target", direct_target("unrelated", "arm")}}));
  try {
    (void)verify_maintained_program(
        canonical_json(program_with_robot_a_group(CanonicalValue(tree))), *bundle);
    FAIL() << "missing component must be refused before effect capture";
  } catch (const manyforge::deployment::ProgramReferenceValidationRefusal &error) {
    EXPECT_TRUE(std::any_of(error.diagnostics().begin(), error.diagnostics().end(),
                            [](const auto &row) {
                              return row.code == "component_reference_missing";
                            }));
  }
  replace_member(tree, "parameters", CanonicalValue(CanonicalValue::Object{
      {"target", CanonicalValue(CanonicalValue::Object{{"component_id", CanonicalValue("lite6_robot")}})}}));
  EXPECT_THROW(static_cast<void>(verify_maintained_program(
      canonical_json(program_with_robot_a_group(CanonicalValue(tree))), *bundle)), manyforge::core::ProblemError);
  replace_member(tree, "parameters", CanonicalValue(CanonicalValue::Object{
      {"target", direct_target("lite6_robot", "arm")}}));
  replace_member(tree, "node_id", CanonicalValue("not_in_catalog"));
  EXPECT_THROW(
      static_cast<void>(verify_maintained_program(
          canonical_json(program_with_robot_a_group(CanonicalValue(tree))),
          *bundle)),
      manyforge::core::ProblemError);
}

TEST(ProgramContractTest, CapturesMotionTargetEffectsWithoutDynamicScope) {
  const auto bundle = maintained_motion_bundle();
  auto options = valid_options(*bundle);
  auto tree = selection_node("move", CanonicalValue("all")).as_object();
  replace_member(tree, "node_id",
                 CanonicalValue("motion.move_to_joint_target"));
  replace_member(
      tree, "parameters",
      CanonicalValue(CanonicalValue::Object{
          {"target", direct_target("lite6_robot", "arm")},
          {"base_frame", direct_frame("lite6_robot", "base")},
          {"tcp_endpoint", arm_tcp_selector()},
          {"goal", CanonicalValue(CanonicalValue::Array{
                       CanonicalValue(CanonicalValue::Object{
                           {"joint_name", CanonicalValue("joint1")},
                           {"position_rad", CanonicalValue(0.0)}})})},
      }));
  const auto verify = [&] {
    return verify_maintained_program(
        canonical_json(with_tree(options, CanonicalValue(tree))), *bundle);
  };
  auto contract = verify();
  const auto has = [](const auto &table, const char *capability) {
    const auto &effects = table.nodes.front().target_effects;
    return std::any_of(effects.begin(), effects.end(), [&](const auto &effect) {
      return effect.capability_id == CapabilityId(capability);
    });
  };
  const auto effectful = [](const auto &table, const char *capability) {
    const auto &effects = table.nodes.front().target_effects;
    const auto found =
        std::find_if(effects.begin(), effects.end(), [&](const auto &effect) {
          return effect.capability_id == CapabilityId(capability);
        });
    return found != effects.end() && found->effectful;
  };
  EXPECT_TRUE(has(contract->execution_table(), "planning.motion.joint_goal"));
  EXPECT_TRUE(
      effectful(contract->execution_table(), "execution.trajectory.execute"));
  EXPECT_FALSE(
      effectful(contract->execution_table(), "state.observed.current"));
  // Narrow native capture proof, not a runnable Program: keep only literal
  // target/default-condition fields consumed at this boundary. Full motion
  // parameters would hit the independent YAML-node bound first. The effect
  // bound sits behind the node bound: 15 nodes per six-effect motion node hit
  // the 250,000 artifact node limit first, so the refusal names that limit.
  auto capture_only = tree;
  erase_member(capture_only, "execution_groups");
  replace_member(capture_only, "parameters",
                 CanonicalValue(CanonicalValue::Object{
                     {"target", direct_target("lite6_robot", "arm")}}));
  CanonicalValue::Array branches;
  for (std::size_t branch = 0U; branch < 2U; ++branch) {
    CanonicalValue::Array motions;
    for (std::size_t index = 0U; index < 8400U; ++index) {
      auto motion = capture_only;
      replace_member(motion, "instance_id",
                     CanonicalValue(std::string("n")
                                        .append(std::to_string(branch))
                                        .append("_")
                                        .append(std::to_string(index))));
      motions.emplace_back(std::move(motion));
    }
    branches.push_back(
        selection_node(std::string("branch").append(std::to_string(branch)),
                       CanonicalValue("inherit"), std::move(motions)));
  }
  const auto many_effects =
      with_tree(options, selection_node("root", CanonicalValue("all"),
                                        std::move(branches)));
  try {
    static_cast<void>(
        verify_maintained_program(canonical_json(many_effects), *bundle));
    FAIL() << "excess target associations accepted";
  } catch (const manyforge::core::ProblemError &error) {
    EXPECT_EQ(error.problem().path, "program");
    EXPECT_EQ(error.problem().problem, manyforge::core::ProblemKind::syntax);
    EXPECT_NE(error.external_text().find(
                  "artifact exceeds the v1 node-count limit"),
              std::string::npos);
  }
  mutate_object_member(tree, "parameters", [](auto &parameters) {
    erase_member(parameters, "target");
  });
  tree.emplace_back(
      "value_sources",
      CanonicalValue(CanonicalValue::Object{
          {"target", CanonicalValue(CanonicalValue::Object{
                              {"kind", CanonicalValue("program_parameter")},
                              {"reference", CanonicalValue("chosen_target")}})},
      }));
  try {
    static_cast<void>(verify());
    FAIL() << "dynamic target selected an execution scope";
  } catch (const manyforge::core::ProblemError &error) {
    EXPECT_EQ(error.problem().path,
              "program.tree.move.value_sources.target");
    EXPECT_EQ(error.problem().problem, manyforge::core::ProblemKind::not_allowed);
  }
}


[[nodiscard]] CanonicalValue
key_typed_program(const ProgramOptions &options, CanonicalValue tree,
                  CanonicalValue::Array extra_keys = {}) {
  const auto key = [](std::string name, std::string type) {
    return CanonicalValue(CanonicalValue::Object{
        {"key", CanonicalValue(std::move(name))},
        {"type", CanonicalValue(std::move(type))},
        {"access", CanonicalValue("read_write")},
        {"persistence", CanonicalValue("run")},
    });
  };
  const auto parameter = [](std::string name, std::string type,
                            CanonicalValue value) {
    return CanonicalValue(CanonicalValue::Object{
        {"parameter_id", CanonicalValue(std::move(name))},
        {"type", CanonicalValue(std::move(type))},
        {"default", std::move(value)},
    });
  };
  auto members = make_program_root(options).as_object();
  replace_member(members, "tree", std::move(tree));
  members.emplace_back(
      "blackboard",
      CanonicalValue(CanonicalValue::Object{
          {"namespaces", CanonicalValue(CanonicalValue::Array{})},
          {"keys", CanonicalValue([&] {
             CanonicalValue::Array keys{
                 key("count", "int64"), key("limit", "int64"),
                 key("place", "stored_pose"), key("ratio", "float64")};
             for (auto &extra : extra_keys) {
               keys.push_back(std::move(extra));
             }
             return keys;
           }())},
      }));
  members.emplace_back(
      "parameters",
      CanonicalValue(CanonicalValue::Array{
          parameter("start", "int64", CanonicalValue(1.0)),
          parameter("scale", "float64", CanonicalValue(0.5))}));
  return with_program_revision(CanonicalValue(std::move(members)));
}

[[nodiscard]] CanonicalValue::Object
key_typed_node(std::string node_id, CanonicalValue::Object parameters) {
  return CanonicalValue::Object{
      {"node_id", CanonicalValue(std::move(node_id))},
      {"instance_id", CanonicalValue("typed")},
      {"parameters", CanonicalValue(std::move(parameters))},
      {"children", CanonicalValue(CanonicalValue::Array{})},
  };
}

TEST(ProgramContractTest, SetTcpWholeValueSourceRequiresTcpEntryBlackboardKey) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const auto tcp_key = CanonicalValue(CanonicalValue::Object{
      {"key", CanonicalValue("selected_tcp")}, {"type", CanonicalValue("tcp_entry")},
      {"access", CanonicalValue("read")}, {"persistence", CanonicalValue("run")}});
  const auto make_program = [&](const char *kind, const char *reference,
                                const char *access = "read") {
    auto selected_key = tcp_key.as_object();
    replace_member(selected_key, "access", CanonicalValue(access));
    auto node = key_typed_node("motion.set_tcp",
                               {{"target", direct_target("lite6_arm", "arm")}});
    node.emplace_back("value_sources", CanonicalValue(CanonicalValue::Object{
        {"tcp", CanonicalValue(CanonicalValue::Object{
                    {"kind", CanonicalValue(kind)}, {"reference", CanonicalValue(reference)}})}}));
    auto program = key_typed_program(valid_options(*bundle), CanonicalValue(std::move(node)),
                                     {CanonicalValue(std::move(selected_key))}).as_object();
    for (auto &[name, value] : program) {
      if (name != "parameters") continue;
      auto parameters = value.as_array();
      parameters.emplace_back(CanonicalValue::Object{
          {"parameter_id", CanonicalValue("tcp_default")}, {"type", CanonicalValue("tcp_entry")},
          {"default", CanonicalValue(CanonicalValue::Object{
              {"target", direct_target("lite6_arm", "arm")},
              {"frame", direct_frame("lite6_arm", "flange")}})}});
      value = CanonicalValue(std::move(parameters));
    }
    return with_program_revision(CanonicalValue(std::move(program)));
  };
  // The context-free guard is deliberately still closed. Reaching it proves
  // the valid source passed the native structural prepass without sealing.
  EXPECT_THROW(static_cast<void>(verify_program_binding_contract(
                   canonical_json(make_program("blackboard_key", "selected_tcp")), *bundle)),
               manyforge::deployment::ProgramReferenceValidationIncomplete);
  for (const auto &[kind, reference] : {
           std::pair{"program_parameter", "tcp_default"},
           std::pair{"blackboard_key", "count"}}) {
    try {
      (void)verify_program_binding_contract(canonical_json(make_program(kind, reference)), *bundle);
      FAIL() << "invalid Set TCP value source was accepted";
    } catch (const manyforge::core::ProblemError &error) {
      EXPECT_EQ(error.problem().path,
                "program.tree.typed.value_sources.tcp");
      EXPECT_EQ(error.problem().problem,
                manyforge::core::ProblemKind::not_allowed);
    }
  }
  try {
    (void)verify_program_binding_contract(
        canonical_json(make_program("blackboard_key", "selected_tcp", "write")), *bundle);
    FAIL() << "write-only Set TCP source was accepted";
  } catch (const manyforge::core::ProblemError &error) {
    EXPECT_EQ(error.problem().path,
              "program.tree.typed.value_sources.tcp.reference");
    EXPECT_EQ(error.problem().problem, manyforge::core::ProblemKind::not_allowed);
  }
}

TEST(ProgramContractTest, KeyTypedStoredPoseCapturesItsExactDirectFrame) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const auto pose = parse_strict_json_model_yaml(R"({
    "frame_ref":{"kind":"target_frame","frame":{"component_id":"lite6_arm","frame_id":"base"}},
    "position_m":[0.1,0.2,0.3],"orientation":{"xyzw":[0,0,0,1]}})").root();
  const auto node = key_typed_node("logic.set_value", {{"key", CanonicalValue("place")}, {"value", pose}});
  const auto program = key_typed_program(valid_options(*bundle), CanonicalValue(node));
  const auto contract = verify_fixture_program(canonical_json(program), *bundle, root.path());
  ASSERT_NE(contract, nullptr);
  const manyforge::core::ProgramFrameReferenceDTO expected{
      manyforge::core::ControllableComponentId("lite6_arm"), FrameRoleId("base")};
  EXPECT_EQ(contract->value().frame_requirements,
            (std::vector<manyforge::core::ProgramFrameReferenceDTO>{expected}));
  EXPECT_TRUE(contract->value().target_requirements.empty());
}

TEST(ProgramContractTest, KeyTypedStoredPoseMissingFrameIsRefusedBeforeCapture) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const auto pose = parse_strict_json_model_yaml(R"({
    "frame_ref":{"kind":"target_frame","frame":{"component_id":"lite6_arm","frame_id":"missing_frame"}},
    "position_m":[0.1,0.2,0.3],"orientation":{"xyzw":[0,0,0,1]}})").root();
  const auto node = key_typed_node("logic.set_value", {{"key", CanonicalValue("place")}, {"value", pose}});
  const auto program = key_typed_program(valid_options(*bundle), CanonicalValue(node));
  try {
    (void)verify_fixture_program(canonical_json(program), *bundle, root.path());
    FAIL() << "missing frame must be refused before effect capture";
  } catch (const manyforge::deployment::ProgramReferenceValidationRefusal &error) {
    ASSERT_EQ(error.diagnostics().size(), 1U);
    EXPECT_EQ(error.diagnostics().front().code, "frame_missing");
    EXPECT_EQ(error.diagnostics().front().location.path,
              "/tree/parameters/value/frame_ref/frame");
    EXPECT_EQ(error.diagnostics().front().location.node_instance_id, "typed");
  }
}

TEST(ProgramContractTest, PersistentPoseInitialMissingFrameIsRefusedBeforeCapture) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const auto pose = parse_strict_json_model_yaml(R"({
    "frame_ref":{"kind":"target_frame","frame":{"component_id":"lite6_arm","frame_id":"missing_frame"}},
    "position_m":[0,0,0],"orientation":{"xyzw":[0,0,0,1]}})").root();
  const auto key = CanonicalValue(CanonicalValue::Object{
      {"key", CanonicalValue("saved_pose")}, {"type", CanonicalValue("stored_pose")},
      {"access", CanonicalValue("read_write")}, {"persistence", CanonicalValue("persistent")},
      {"initial", pose}});
  const auto node = key_typed_node("logic.set_value", {{"key", CanonicalValue("count")},
                                                       {"value", CanonicalValue(1.0)}});
  const auto program = key_typed_program(valid_options(*bundle), CanonicalValue(node), {key});
  try {
    (void)verify_fixture_program(canonical_json(program), *bundle, root.path());
    FAIL() << "missing persistent initial frame must be refused before effect capture";
  } catch (const manyforge::deployment::ProgramReferenceValidationRefusal &error) {
    ASSERT_EQ(error.diagnostics().size(), 1U);
    EXPECT_EQ(error.diagnostics().front().code, "frame_missing");
    EXPECT_EQ(error.diagnostics().front().location.path,
              "/blackboard/keys/4/initial/frame_ref/frame");
  }
}

TEST(ProgramContractTest, PersistentPoseInitialCapturesItsExactFrame) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const auto pose = parse_strict_json_model_yaml(R"({
    "frame_ref":{"kind":"target_frame","frame":{"component_id":"lite6_arm","frame_id":"base"}},
    "position_m":[0,0,0],"orientation":{"xyzw":[0,0,0,1]}})").root();
  const auto key = CanonicalValue(CanonicalValue::Object{
      {"key", CanonicalValue("saved_pose")}, {"type", CanonicalValue("stored_pose")},
      {"access", CanonicalValue("read_write")}, {"persistence", CanonicalValue("persistent")},
      {"initial", pose}});
  const auto node = key_typed_node("logic.set_value", {{"key", CanonicalValue("count")},
                                                       {"value", CanonicalValue(1.0)}});
  const auto program = key_typed_program(valid_options(*bundle), CanonicalValue(node), {key});
  const auto contract = verify_fixture_program(canonical_json(program), *bundle, root.path());
  ASSERT_NE(contract, nullptr);
  const manyforge::core::ProgramFrameReferenceDTO expected{
      manyforge::core::ControllableComponentId("lite6_arm"), FrameRoleId("base")};
  EXPECT_EQ(contract->value().frame_requirements,
            (std::vector<manyforge::core::ProgramFrameReferenceDTO>{expected}));
}

TEST(ProgramContractTest, StoredPoseAllowedFrameMissingIsRefusedBeforeCapture) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const auto missing = parse_strict_json_model_yaml(R"({
    "kind":"target_frame","frame":{"component_id":"lite6_arm","frame_id":"missing_frame"}})").root();
  const auto key = CanonicalValue(CanonicalValue::Object{
      {"key", CanonicalValue("saved_pose")}, {"type", CanonicalValue("stored_pose")},
      {"access", CanonicalValue("read_write")}, {"persistence", CanonicalValue("run")},
      {"allowed_frames", CanonicalValue(CanonicalValue::Array{missing})}});
  const auto node = key_typed_node("logic.set_value", {{"key", CanonicalValue("count")},
                                                       {"value", CanonicalValue(1.0)}});
  const auto program = key_typed_program(valid_options(*bundle), CanonicalValue(node), {key});
  try {
    (void)verify_fixture_program(canonical_json(program), *bundle, root.path());
    FAIL() << "missing allowed frame must be refused before effect capture";
  } catch (const manyforge::deployment::ProgramReferenceValidationRefusal &error) {
    ASSERT_EQ(error.diagnostics().size(), 1U);
    EXPECT_EQ(error.diagnostics().front().code, "frame_missing");
    EXPECT_EQ(error.diagnostics().front().location.path,
              "/blackboard/keys/4/allowed_frames/0/frame");
  }
}

TEST(ProgramContractTest, SceneCreationRequiresDeclaredResourceInSharedValidator) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const auto &products = bundle->value().compiled_products.symbol_role_maps;
  ASSERT_EQ(products.size(), 1U);
  const manyforge::deployment::FilesystemVerifiedRetainedModelMapSource maps(root.path());
  const auto map = maps.get_verified(manyforge::deployment::RetainedModelMapQuery{
      bundle->retained_bundle_id(), products.front().product_id});
  ASSERT_TRUE(map.has_value());
  const manyforge::deployment::FilesystemCatalogArtifactStore catalog(root.path());
  for (const auto *node_id : {"scene.add_object", "scene.upsert_object"}) {
    SCOPED_TRACE(node_id);
    auto members = make_program_root(valid_options(*bundle)).as_object();
    replace_member(members, "tree", CanonicalValue(CanonicalValue::Object{
        {"node_id", CanonicalValue(node_id)},
        {"instance_id", CanonicalValue("create")},
        {"parameters", parse_strict_json_model_yaml(R"({
          "scene_resource_id":"missing_object",
          "shape":{"type":"box","box_dimensions_m":[0.1,0.1,0.1]},
          "pose":{"frame_ref":{"kind":"cell_frame"},"position_m":[0,0,0],
                  "orientation":{"xyzw":[0,0,0,1]}}})").root()},
        {"children", CanonicalValue(CanonicalValue::Array{})}}));
    const auto program = with_program_revision(CanonicalValue(std::move(members)));
    const auto diagnostics = manyforge::deployment::validate_program_references(
        program, false, *bundle, map, catalog);
    EXPECT_TRUE(std::any_of(diagnostics.begin(), diagnostics.end(), [](const auto &row) {
      return row.code == "scene_resource_missing" &&
             row.location.path == "/tree/parameters/scene_resource_id";
    }));
  }
}

TEST(ProgramContractTest, TypesKeyValueParametersByTheirLiteralKey) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const auto options = valid_options(*bundle);
  const auto verify = [&](const CanonicalValue::Object &node) {
    return verify_fixture_program(
        canonical_json(key_typed_program(options, CanonicalValue(node))),
        *bundle, root.path());
  };
  std::size_t rejected_case = 0U;
  const auto rejects = [&](const CanonicalValue::Object &node,
                           std::string_view path,
                           const manyforge::core::ProblemKind kind,
                           std::string_view description) {
    SCOPED_TRACE(testing::Message() << "rejection case " << rejected_case++
                                    << ": " << description);
    try {
      static_cast<void>(verify(node));
      ADD_FAILURE() << "accepted: " << description;
    } catch (const manyforge::core::ProblemError &error) {
      EXPECT_EQ(error.problem().path, std::string(path));
      EXPECT_EQ(error.problem().problem, kind);
    }
  };

  auto set_count = key_typed_node(
      "logic.set_value", {{"key", CanonicalValue("count")},
                          {"value", CanonicalValue(3.0)}});
  EXPECT_NO_THROW(static_cast<void>(verify(set_count)));

  auto fractional = set_count;
  mutate_object_member(fractional, "parameters", [](auto &parameters) {
    replace_member(parameters, "value", CanonicalValue(2.5));
  });
  rejects(fractional, "program.tree.typed.parameters.value",
          manyforge::core::ProblemKind::mismatch,
          "literal does not match key type 'int64'");

  auto boolean = set_count;
  mutate_object_member(boolean, "parameters", [](auto &parameters) {
    replace_member(parameters, "value", CanonicalValue(true));
  });
  rejects(boolean, "program.tree.typed.parameters.value",
          manyforge::core::ProblemKind::mismatch,
          "literal does not match key type 'int64'");

  const auto sourced = [&](std::string kind, std::string reference) {
    auto node = set_count;
    mutate_object_member(node, "parameters", [](auto &parameters) {
      erase_member(parameters, "value");
    });
    node.emplace_back(
        "value_sources",
        CanonicalValue(CanonicalValue::Object{
            {"value", CanonicalValue(CanonicalValue::Object{
                          {"kind", CanonicalValue(std::move(kind))},
                          {"reference", CanonicalValue(std::move(reference))},
                      })}}));
    return node;
  };
  EXPECT_NO_THROW(static_cast<void>(verify(sourced("program_parameter", "start"))));
  EXPECT_NO_THROW(static_cast<void>(verify(sourced("blackboard_key", "limit"))));
  rejects(sourced("program_parameter", "scale"),
          "program.tree.typed.value_sources.value",
          manyforge::core::ProblemKind::mismatch,
          "source type 'float64' does not match the 'int64' type of key 'count'");
  rejects(sourced("blackboard_key", "ratio"),
          "program.tree.typed.value_sources.value",
          manyforge::core::ProblemKind::mismatch,
          "source type 'float64' does not match the 'int64' type of key 'count'");
  rejects(sourced("blackboard_key", "absent"),
          "program.tree.typed.value_sources.value.reference",
          manyforge::core::ProblemKind::unknown_reference,
          "names no blackboard key");

  auto dynamic_key = set_count;
  mutate_object_member(dynamic_key, "parameters", [](auto &parameters) {
    erase_member(parameters, "key");
  });
  dynamic_key.emplace_back(
      "value_sources",
      CanonicalValue(CanonicalValue::Object{
          {"key", CanonicalValue(CanonicalValue::Object{
                      {"kind", CanonicalValue("program_parameter")},
                      {"reference", CanonicalValue("start")},
                  })}}));
  rejects(dynamic_key, "program.tree.typed.parameters.key",
          manyforge::core::ProblemKind::not_allowed,
          "requires a literal key parameter: key");

  auto undeclared = set_count;
  mutate_object_member(undeclared, "parameters", [](auto &parameters) {
    replace_member(parameters, "key", CanonicalValue("missing"));
  });
  rejects(undeclared, "program.tree.typed.parameters.key",
          manyforge::core::ProblemKind::unknown_reference,
          "names no declared blackboard key: value");

  // A stored_pose key needs a pose literal: a scalar here would be refused by
  // the pose capture before the admitted-type check this case tests.
  const auto pose = parse_strict_json_model_yaml(R"({
    "frame_ref":{"kind":"target_frame","frame":{"component_id":"lite6_arm","frame_id":"base"}},
    "position_m":[0,0,0],"orientation":{"xyzw":[0,0,0,1]}})").root();
  rejects(key_typed_node("logic.check_value",
                         {{"key", CanonicalValue("place")},
                          {"value", pose}}),
          "program.tree.typed.parameters.value",
          manyforge::core::ProblemKind::invalid_value,
          "blackboard key type 'stored_pose' is not admitted by the node");
}

[[nodiscard]] CanonicalValue expression(std::string text) {
  return CanonicalValue(CanonicalValue::Object{
      {"kind", CanonicalValue("expression")},
      {"expression", CanonicalValue(std::move(text))},
  });
}

[[nodiscard]] CanonicalValue computed_key(std::string name, std::string text,
                                          CanonicalValue::Object extra = {}) {
  CanonicalValue::Object row{
      {"key", CanonicalValue(std::move(name))},
      {"type", CanonicalValue("int64")},
      {"access", CanonicalValue("read")},
      {"persistence", CanonicalValue("run")},
      {"expression", CanonicalValue(std::move(text))},
  };
  for (auto &[field, value] : extra) {
    bool replaced = false;
    for (auto &[existing, current] : row) {
      if (existing == field) {
        current = value;
        replaced = true;
      }
    }
    if (!replaced) {
      row.emplace_back(field, value);
    }
  }
  return CanonicalValue(std::move(row));
}

TEST(ProgramContractTest, ChecksPathKeyedValueSourcesAndFieldExpressions) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const auto options = valid_options(*bundle);
  const auto node = [](std::string key, CanonicalValue value,
                       CanonicalValue::Object sources) {
    auto result = key_typed_node(
        "logic.set_value",
        {{"key", CanonicalValue(std::move(key))}, {"value", std::move(value)}});
    result.emplace_back("value_sources", CanonicalValue(std::move(sources)));
    return result;
  };
  const auto verify = [&](const CanonicalValue::Object &tree) {
    return verify_fixture_program(
        canonical_json(key_typed_program(options, CanonicalValue(tree))),
        *bundle, root.path());
  };
  const auto rejects = [&](const CanonicalValue::Object &tree,
                           std::string_view path,
                           const manyforge::core::ProblemKind kind,
                           std::string_view description) {
    try {
      static_cast<void>(verify(tree));
      ADD_FAILURE() << "accepted: " << description;
    } catch (const manyforge::core::ProblemError &error) {
      EXPECT_EQ(error.problem().path, std::string(path));
      EXPECT_EQ(error.problem().problem, kind);
    }
  };
  const CanonicalValue pose(CanonicalValue::Object{
      {"frame_ref",
       CanonicalValue(CanonicalValue::Object{{"kind", CanonicalValue("cell_frame")}})},
      {"position_m", CanonicalValue(CanonicalValue::Array{
                         CanonicalValue(0.1), CanonicalValue(0.2),
                         CanonicalValue(0.3)})},
      {"orientation",
       CanonicalValue(CanonicalValue::Object{
           {"rpy_deg", CanonicalValue(CanonicalValue::Array{
                           CanonicalValue(0.0), CanonicalValue(0.0),
                           CanonicalValue(0.0)})}})},
  });

  EXPECT_NO_THROW(static_cast<void>(verify(node(
      "count", CanonicalValue(1.0), {{"value", expression("key.count + param.start")}}))));
  rejects(node("count", CanonicalValue(1.0), {{"value", expression("key.count / 2")}}),
          "program.tree.typed.value_sources.value.expression",
          manyforge::core::ProblemKind::invalid_value,
          "value_sources.value.expression: destination_type_mismatch");
  rejects(node("count", CanonicalValue(1.0), {{"value", expression("key.absent")}}),
          "program.tree.typed.value_sources.value.expression",
          manyforge::core::ProblemKind::invalid_value,
          "unknown_name at character 0: key.absent is not declared");
  EXPECT_NO_THROW(static_cast<void>(verify(node(
      "place", pose,
      {{"value.orientation.rpy_deg[2]", expression("param.scale * 90")},
       {"value.position_m[2]", expression("param.scale")}}))));
  // As in Python: a path names a value of the literal before its schema.
  rejects(node("place", pose,
               {{"value.orientation.xyzw[0]", expression("1.0")}}),
          "program.tree.typed.value_sources.value.orientation.xyzw[0]",
          manyforge::core::ProblemKind::unknown_reference,
          "names no value in the node's parameters");
  rejects(node("place", pose, {{"value.frame_ref.kind", expression("\"x\"")}}),
          "program.tree.typed.value_sources.value.frame_ref.kind",
          manyforge::core::ProblemKind::not_allowed,
          "nested text, choice and identifier fields stay literal");
  rejects(node("count", CanonicalValue(1.0), {{"value.x", expression("1")}}),
          "program.tree.typed.value_sources.value.x.reference[count]",
          manyforge::core::ProblemKind::not_allowed,
          "int64 values have no fields");
  rejects(node("count", CanonicalValue(1.0), {{"absent", expression("1")}}),
          "program.tree.typed.parameters.absent",
          manyforge::core::ProblemKind::unknown_member,
          "supplies unknown catalog parameter 'absent'");
  try {
    static_cast<void>(verify(node("count", CanonicalValue(1.0),
                                  {{"value[01]", expression("1")}})));
    ADD_FAILURE() << "malformed value path was accepted";
  } catch (const manyforge::core::TypedError &error) {
    EXPECT_EQ(error.code(), "path_index_invalid");
    const auto *details =
        manyforge::core::DetailsOf<manyforge::link::ErrorDetailsValuePathT>(
            error.error());
    ASSERT_NE(details, nullptr);
    EXPECT_EQ(details->path, "value[01]");
    ASSERT_TRUE(details->position.has_value());
    EXPECT_EQ(*details->position, 6U);
  }
  rejects(node("place", pose,
               {{"value", CanonicalValue(CanonicalValue::Object{
                              {"kind", CanonicalValue("blackboard_key")},
                              {"reference", CanonicalValue("place")}})},
                {"value.position_m[0]", expression("1.0")}}),
          "program.tree.value_sources.value.position_m[0]",
          manyforge::core::ProblemKind::duplicate,
          "overlaps the value_sources entry 'value'");
}

[[nodiscard]] CanonicalValue load_conformance(const char *path) {
  std::ifstream stream(path, std::ios::binary);
  const std::string text((std::istreambuf_iterator<char>(stream)),
                         std::istreambuf_iterator<char>());
  return parse_strict_json_model_yaml(text).root();
}

// The value-source refusals shared with the Python Program validator
// (manyforge_behavior/tests/test_program_expressions.py).
[[nodiscard]] const CanonicalValue::Object &value_source_conformance() {
  static const CanonicalValue root =
      load_conformance(MANYFORGE_VALUE_SOURCE_CONFORMANCE);
  return root.as_object();
}

[[nodiscard]] const CanonicalValue &
conformance_member(const CanonicalValue::Object &object, std::string_view name) {
  for (const auto &[key, value] : object) {
    if (key == name) {
      return value;
    }
  }
  throw std::logic_error("conformance entry lacks " + std::string(name));
}

[[nodiscard]] CanonicalValue
conformance_program(const ProgramOptions &options,
                    const CanonicalValue::Object &test_case) {
  const auto &file = value_source_conformance();
  auto node = conformance_member(
                  conformance_member(file, "nodes").as_object(),
                  conformance_member(test_case, "node").as_string())
                  .as_object();
  for (const auto &[key, value] : test_case) {
    if (key != "parameters") {
      continue;
    }
    mutate_object_member(node, "parameters", [&](auto &parameters) {
      for (const auto &[name, literal] : value.as_object()) {
        erase_member(parameters, name);
        parameters.emplace_back(name, literal);
      }
    });
  }
  node.emplace_back("value_sources",
                    conformance_member(test_case, "value_sources"));
  node.emplace_back("children", CanonicalValue(CanonicalValue::Array{}));
  auto members = make_program_root(options).as_object();
  replace_member(members, "tree", CanonicalValue(std::move(node)));
  members.emplace_back("parameters", conformance_member(file, "parameters"));
  members.emplace_back(
      "blackboard",
      CanonicalValue(CanonicalValue::Object{
          {"namespaces", CanonicalValue(CanonicalValue::Array{})},
          {"keys", conformance_member(file, "blackboard_keys")},
      }));
  return with_program_revision(CanonicalValue(std::move(members)));
}

// Each shared refusal case's typed finding. The YAML's `reason` prose is the
// Python validator's message; C++ carries the same finding as its path and
// closed kind.
struct RefusalFact final {
  std::string_view name;
  std::string_view path;
  manyforge::core::ProblemKind kind;
};

const RefusalFact kValueSourceRefusals[]{
    {"list index past the literal list",
     "program.tree.offset.value_sources.offset.position_m[3]",
     manyforge::core::ProblemKind::unknown_reference},
    {"list index past the literal list for a binding",
     "program.tree.offset.value_sources.pose.position_m[5]",
     manyforge::core::ProblemKind::unknown_reference},
    {"list index past a key-typed pose literal",
     "program.tree.set.value_sources.value.position_m[3]",
     manyforge::core::ProblemKind::unknown_reference},
    {"template variable of a type outside the template value types",
     "program.tree.query.value_sources.template_variables.pose",
     manyforge::core::ProblemKind::mismatch},
    {"template variable formula",
     "program.tree.query.value_sources.template_variables.label",
     manyforge::core::ProblemKind::invalid_value},
    {"field absent from the literal",
     "program.tree.offset.value_sources.offset.missing",
     manyforge::core::ProblemKind::unknown_reference},
    {"rpy component of an xyzw literal",
     "program.tree.offset.value_sources.pose.orientation.rpy_deg[0]",
     manyforge::core::ProblemKind::unknown_reference},
    {"quaternion component formula",
     "program.tree.offset.value_sources.pose.orientation.xyzw[3].orientation",
     manyforge::core::ProblemKind::not_allowed},
    {"quaternion component binding",
     "program.tree.offset.value_sources.pose.orientation.xyzw[3].orientation",
     manyforge::core::ProblemKind::not_allowed},
    {"nested choice from a binding",
     "program.tree.offset.value_sources.pose.frame_ref.kind",
     manyforge::core::ProblemKind::not_allowed},
    {"nested frame component selector",
     "program.tree.offset.value_sources.pose.frame_ref.frame.component_id",
     manyforge::core::ProblemKind::not_allowed},
    {"nested direct frame selector",
     "program.tree.offset.value_sources.pose.frame_ref.frame.frame_id",
     manyforge::core::ProblemKind::not_allowed},
    {"nested whole direct frame selector",
     "program.tree.offset.value_sources.pose.frame_ref.frame",
     manyforge::core::ProblemKind::not_allowed},
    {"blackboard key selector",
     "program.tree.offset.value_sources.output_key",
     manyforge::core::ProblemKind::not_allowed},
    {"effect target selector", "program.tree.move.value_sources.target",
     manyforge::core::ProblemKind::not_allowed},
    {"effect condition selector",
     "program.tree.check.value_sources.expected_state",
     manyforge::core::ProblemKind::not_allowed},
    {"collision rules selector",
     "program.tree.probe.value_sources.collision_rules",
     manyforge::core::ProblemKind::not_allowed},
    {"pose into a frame reference",
     "program.tree.offset.value_sources.pose.frame_ref",
     manyforge::core::ProblemKind::mismatch},
    {"pose into a coordinate",
     "program.tree.offset.value_sources.offset.position_m[0]",
     manyforge::core::ProblemKind::mismatch},
    {"int64 into a float coordinate",
     "program.tree.offset.value_sources.offset.position_m[0]",
     manyforge::core::ProblemKind::mismatch},
    {"write-only key",
     "program.tree.offset.value_sources.offset.position_m[0].reference",
     manyforge::core::ProblemKind::not_allowed},
    {"undeclared key",
     "program.tree.offset.value_sources.offset.position_m[0].reference",
     manyforge::core::ProblemKind::unknown_reference},
    {"undeclared parameter",
     "program.tree.offset.value_sources.offset.position_m[0].reference",
     manyforge::core::ProblemKind::unknown_reference},
    {"undeclared key field",
     "program.tree.offset.value_sources.offset.position_m[0].field",
     manyforge::core::ProblemKind::unknown_member},
    {"key-typed value from another type",
     "program.tree.set.value_sources.value",
     manyforge::core::ProblemKind::mismatch},
    {"fields of a scalar key-typed value",
     "program.tree.set.value_sources.value.x.reference[index]",
     manyforge::core::ProblemKind::not_allowed},
    {"whole value bound beside its own field",
     "program.tree.value_sources.pose.position_m[0]",
     manyforge::core::ProblemKind::duplicate},
    {"formula of the wrong type",
     "program.tree.offset.value_sources.offset.position_m[0].expression",
     manyforge::core::ProblemKind::invalid_value},
    {"formula for a whole value", "program.tree.offset.value_sources.pose",
     manyforge::core::ProblemKind::invalid_value},
    {"formula for a choice", "program.tree.offset.value_sources.offset_frame",
     manyforge::core::ProblemKind::invalid_value},
    {"unknown parameter", "program.tree.offset.parameters.absent",
     manyforge::core::ProblemKind::unknown_member},
};

TEST(ProgramContractTest, RefusesTheSharedValueSourceConformanceCases) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const auto options = valid_options(*bundle);
  const auto &file = value_source_conformance();
  const auto verify = [&](const CanonicalValue &test_case) {
    return verify_fixture_program(
        canonical_json(conformance_program(options, test_case.as_object())),
        *bundle, root.path());
  };
  // A model node is verified on a cell with an assistant projection (OD-592):
  // its alias and template are the cell's own, its template variables the
  // template's; the case keeps its string-typed value sources.
  const auto assistant = materialize_assistant_cell();
  ASSERT_NE(assistant.bundle, nullptr);
  ASSERT_TRUE(assistant.model_map.has_value());
  const manyforge::deployment::detail::PreparedCatalogSource assistant_catalog(assistant.catalog_artifacts);
  const auto assistant_options = valid_options(*assistant.bundle);
  const auto verify_query = [&](const CanonicalValue::Object &test_case) {
    CanonicalValue::Object adapted;
    for (const auto &[name, value] : test_case) {
      if (name == "parameters" || name == "value_sources") continue;
      adapted.emplace_back(name, value);
    }
    adapted.emplace_back(
        "parameters",
        CanonicalValue(CanonicalValue::Object{
            {"model_endpoint_alias", CanonicalValue("selection_model")},
            {"prompt_template_id", CanonicalValue("select_scene_object_v1")},
            {"template_variables",
             CanonicalValue(CanonicalValue::Object{{"candidate_object_ids", text_array({"part"})}})}}));
    CanonicalValue::Object sources;
    for (const auto &[name, source] : conformance_member(test_case, "value_sources").as_object()) {
      // The template's string variable and its scene_context variable (a
      // string source) take the case's string source.
      if (name == "template_variables.label") {
        sources.emplace_back("template_variables.selection_request_text", source);
        sources.emplace_back("template_variables.scene_context", source);
      }
    }
    adapted.emplace_back("value_sources", CanonicalValue(std::move(sources)));
    return verify_program_binding_contract(
        canonical_json(conformance_program(assistant_options, adapted)), *assistant.bundle,
        assistant.model_map, assistant_catalog);
  };
  for (const auto &test_case : conformance_member(file, "accepted").as_array()) {
    SCOPED_TRACE(conformance_member(test_case.as_object(), "name").as_string());
    if (conformance_member(test_case.as_object(), "node").as_string() == "query") {
      EXPECT_NO_THROW(static_cast<void>(verify_query(test_case.as_object())));
    } else {
      EXPECT_NO_THROW(static_cast<void>(verify(test_case)));
    }
  }
  std::size_t refused = 0U;
  for (const auto &test_case : conformance_member(file, "refused").as_array()) {
    const auto &name =
        conformance_member(test_case.as_object(), "name").as_string();
    const auto fact = std::find_if(
        std::begin(kValueSourceRefusals), std::end(kValueSourceRefusals),
        [&](const auto &row) { return row.name == name; });
    ASSERT_NE(fact, std::end(kValueSourceRefusals)) << name;
    SCOPED_TRACE(name);
    try {
      // A model node needs a cell with an assistant: in a
      // cell without one that refusal comes first. The case keeps its own
      // value sources, so the finding is the one the shared case names.
      if (conformance_member(test_case.as_object(), "node").as_string() == "query") {
        static_cast<void>(verify_program_binding_contract(
            canonical_json(conformance_program(assistant_options, test_case.as_object())),
            *assistant.bundle, assistant.model_map, assistant_catalog));
      } else {
        static_cast<void>(verify(test_case));
      }
      ADD_FAILURE() << "accepted: " << name;
    } catch (const manyforge::core::ProblemError &error) {
      ++refused;
      EXPECT_EQ(error.problem().path, std::string(fact->path));
      EXPECT_EQ(error.problem().problem, fact->kind);
    }
  }
  EXPECT_GT(refused, 0U);
}

// The pose-value refusals shared with the Python Program validator
// (manyforge_behavior/tests/test_program_expressions.py).
[[nodiscard]] CanonicalValue
pose_conformance_program(const ProgramOptions &options,
                         const CanonicalValue::Object &file,
                         const CanonicalValue::Object &test_case) {
  auto node = conformance_member(file, "node").as_object();
  CanonicalValue::Array keys =
      conformance_member(file, "blackboard_keys").as_array();
  for (const auto &[name, value] : test_case) {
    if (name == "value") {
      mutate_object_member(node, "parameters", [&](auto &parameters) {
        replace_member(parameters, "value", value);
      });
    } else if (name == "keys") {
      keys.insert(keys.end(), value.as_array().begin(), value.as_array().end());
    }
  }
  std::sort(keys.begin(), keys.end(), [](const auto &left, const auto &right) {
    return conformance_member(left.as_object(), "key").as_string() <
           conformance_member(right.as_object(), "key").as_string();
  });
  node.emplace_back("children", CanonicalValue(CanonicalValue::Array{}));
  auto members = make_program_root(options).as_object();
  replace_member(members, "tree",
                 CanonicalValue(CanonicalValue::Object{
                     {"node_id", CanonicalValue("sequence")},
                     {"instance_id", CanonicalValue("root")},
                     {"parameters", CanonicalValue(CanonicalValue::Object{})},
                     {"children", CanonicalValue(CanonicalValue::Array{
                                      CanonicalValue(std::move(node))})},
                 }));
  members.emplace_back("scene", conformance_member(file, "scene"));
  members.emplace_back(
      "blackboard",
      CanonicalValue(CanonicalValue::Object{
          {"namespaces", CanonicalValue(CanonicalValue::Array{})},
          {"keys", CanonicalValue(std::move(keys))},
      }));
  return with_program_revision(CanonicalValue(std::move(members)));
}

const RefusalFact kPoseRefusals[]{
    {"a pose with an extra member",
     "program.tree.set.parameters.value.speed",
     manyforge::core::ProblemKind::unknown_member},
    {"a pose without an orientation",
     "program.tree.set.parameters.value.orientation",
     manyforge::core::ProblemKind::missing},
    {"a pose with two coordinates",
     "program.tree.set.parameters.value.position_m",
     manyforge::core::ProblemKind::cardinality},
    {"a pose with a text coordinate",
     "program.tree.set.parameters.value.position_m[1]",
     manyforge::core::ProblemKind::not_finite},
    {"a pose with both orientation forms",
     "program.tree.set.parameters.value.orientation",
     manyforge::core::ProblemKind::invalid_value},
    {"a pose with a short rotation",
     "program.tree.set.parameters.value.orientation.rpy_deg",
     manyforge::core::ProblemKind::cardinality},
    {"a pose with a short quaternion",
     "program.tree.set.parameters.value.orientation.xyzw",
     manyforge::core::ProblemKind::cardinality},
    {"a pose with a non-unit quaternion",
     "program.tree.set.parameters.value.orientation.xyzw",
     manyforge::core::ProblemKind::invalid_value},
    {"a pose in an unknown frame kind",
     "program.tree.set.parameters.value.frame_ref.kind",
     manyforge::core::ProblemKind::invalid_value},
    {"a cell frame with a frame role",
     "program.tree.set.parameters.value.frame_ref.frame_role",
     manyforge::core::ProblemKind::unknown_member},
    {"a pose on an undeclared scene resource",
     "program.tree.set.parameters.value.frame_ref.scene_resource_id",
     manyforge::core::ProblemKind::unknown_reference},
    {"allowed frames on a key that is not a pose",
     "program.blackboard.keys[2].allowed_frames",
     manyforge::core::ProblemKind::not_allowed},
    {"empty allowed frames",
     "program.blackboard.keys[2].allowed_frames",
     manyforge::core::ProblemKind::empty},
    {"allowed frames that are not a list",
     "program.blackboard.keys[2].allowed_frames",
     manyforge::core::ProblemKind::wrong_type},
    {"allowed frames out of canonical order",
     "program.blackboard.keys[2].allowed_frames",
     manyforge::core::ProblemKind::not_canonical},
    {"a repeated allowed frame",
     "program.blackboard.keys[2].allowed_frames",
     manyforge::core::ProblemKind::not_canonical},
    {"an allowed frame on an undeclared scene resource",
     "program.blackboard.keys[2].allowed_frames[0].scene_resource_id",
     manyforge::core::ProblemKind::unknown_reference},
    {"an initial pose outside the allowed frames",
     "program.blackboard.keys[2].initial.frame_ref",
     manyforge::core::ProblemKind::out_of_range},
    {"an initial pose with a non-unit quaternion",
     "program.blackboard.keys[2].initial.orientation.xyzw",
     manyforge::core::ProblemKind::invalid_value},
    {"an initial quaternion just past the unit tolerance (squared norm off by 2e-6)",
     "program.blackboard.keys[2].initial.orientation.xyzw",
     manyforge::core::ProblemKind::invalid_value},
    {"an initial pose with an extra member",
     "program.blackboard.keys[2].initial.speed",
     manyforge::core::ProblemKind::unknown_member},
    {"an initial pose without an orientation",
     "program.blackboard.keys[2].initial.orientation",
     manyforge::core::ProblemKind::missing},
    {"an initial pose whose position is not a list",
     "program.blackboard.keys[2].initial.position_m",
     manyforge::core::ProblemKind::wrong_type},
    {"an initial pose whose quaternion is not a list",
     "program.blackboard.keys[2].initial.orientation.xyzw",
     manyforge::core::ProblemKind::wrong_type},
    {"an initial pose with two coordinates",
     "program.blackboard.keys[2].initial.position_m",
     manyforge::core::ProblemKind::cardinality},
    {"an initial pose with a text coordinate",
     "program.blackboard.keys[2].initial.position_m[1]",
     manyforge::core::ProblemKind::not_finite},
    {"an initial pose with both orientation forms",
     "program.blackboard.keys[2].initial.orientation",
     manyforge::core::ProblemKind::invalid_value},
    {"an initial pose with a short rotation",
     "program.blackboard.keys[2].initial.orientation.rpy_deg",
     manyforge::core::ProblemKind::cardinality},
    {"an initial pose with a short quaternion",
     "program.blackboard.keys[2].initial.orientation.xyzw",
     manyforge::core::ProblemKind::cardinality},
    {"an initial pose in an unknown frame kind",
     "program.blackboard.keys[2].initial.frame_ref.kind",
     manyforge::core::ProblemKind::invalid_value},
    {"an initial cell frame with a frame role",
     "program.blackboard.keys[2].initial.frame_ref.frame_role",
     manyforge::core::ProblemKind::unknown_member},
    {"an initial pose on an undeclared scene resource",
     "program.blackboard.keys[2].initial.frame_ref.scene_resource_id",
     manyforge::core::ProblemKind::unknown_reference},
};

TEST(ProgramContractTest, RefusesTheSharedPoseValueConformanceCases) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const auto options = valid_options(*bundle);
  static const CanonicalValue file =
      load_conformance(MANYFORGE_POSE_VALUE_CONFORMANCE);
  const auto verify = [&](const CanonicalValue &test_case) {
    return verify_fixture_program(
        canonical_json(pose_conformance_program(options, file.as_object(),
                                                test_case.as_object())),
        *bundle, root.path());
  };
  for (const auto &test_case :
       conformance_member(file.as_object(), "accepted").as_array()) {
    SCOPED_TRACE(conformance_member(test_case.as_object(), "name").as_string());
    // Pose-value shape is checked before reference validation, so a shape
    // refusal stays fatal here. The Lite6 bundle carries no `gantry` or
    // `camera` component and no `lite6_robot` (its arm is `lite6_arm`), so the
    // direct references of these accepted cases are refused by the shared
    // reference validator, which owns their resolution.
    try {
      static_cast<void>(verify(test_case));
    } catch (const manyforge::deployment::ProgramReferenceValidationRefusal &) {
    }
  }
  std::size_t refused = 0U;
  for (const auto &test_case :
       conformance_member(file.as_object(), "refused").as_array()) {
    const auto &name =
        conformance_member(test_case.as_object(), "name").as_string();
    const auto fact =
        std::find_if(std::begin(kPoseRefusals), std::end(kPoseRefusals),
                     [&](const auto &row) { return row.name == name; });
    ASSERT_NE(fact, std::end(kPoseRefusals)) << name;
    SCOPED_TRACE(name);
    try {
      static_cast<void>(verify(test_case));
      ADD_FAILURE() << "accepted: " << name;
    } catch (const manyforge::core::ProblemError &error) {
      ++refused;
      EXPECT_EQ(error.problem().path, std::string(fact->path));
      EXPECT_EQ(error.problem().problem, fact->kind);
    }
  }
  EXPECT_GT(refused, 0U);
}

TEST(ProgramContractTest, ChecksComputedKeysAndRefusesTheirCycles) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const auto options = valid_options(*bundle);
  const auto tree = CanonicalValue(key_typed_node(
      "logic.set_value",
      {{"key", CanonicalValue("count")}, {"value", CanonicalValue(1.0)}}));
  const auto verify = [&](CanonicalValue::Array keys) {
    return verify_fixture_program(
        canonical_json(key_typed_program(options, tree, std::move(keys))),
        *bundle, root.path());
  };
  const auto rejects = [&](CanonicalValue::Array keys, std::string_view path,
                           const manyforge::core::ProblemKind kind,
                           std::string_view description,
                           std::string_view actual = {}) {
    try {
      static_cast<void>(verify(std::move(keys)));
      ADD_FAILURE() << "accepted: " << description;
    } catch (const manyforge::core::ProblemError &error) {
      EXPECT_EQ(error.problem().path, std::string(path));
      EXPECT_EQ(error.problem().problem, kind);
      if (!actual.empty())
        manyforge::deployment::problem_actual::ExpectActualText(error, actual);
    }
  };

  EXPECT_NO_THROW(static_cast<void>(verify(
      {computed_key("z_next", "key.count + param.start"),
       computed_key("z_twice", "key.z_next * 2")})));
  rejects({computed_key("z_a", "key.z_b + 1"), computed_key("z_b", "key.z_a + 1")},
          "program.blackboard.keys[z_a].expression",
          manyforge::core::ProblemKind::graph_shape,
          "computed keys read each other in a cycle: z_a -> z_b -> z_a",
          // The key that reads z_a back closes the cycle.
          "z_b");
  rejects({computed_key("z_self", "key.z_self")},
          "program.blackboard.keys[z_self].expression",
          manyforge::core::ProblemKind::graph_shape,
          "cycle: z_self -> z_self", "z_self");
  rejects({computed_key("z_next", "1", {{"initial", CanonicalValue(1.0)}})},
          "program.blackboard.keys[z_next].initial",
          manyforge::core::ProblemKind::not_allowed,
          "a computed key has no initial value");
  rejects({computed_key("z_next", "1",
                        {{"persistence", CanonicalValue("persistent")}})},
          "program.blackboard.keys[z_next].persistence",
          manyforge::core::ProblemKind::not_allowed,
          "a computed key cannot be persistent");
  rejects({computed_key("z_next", "1", {{"access", CanonicalValue("read_write")}})},
          "program.blackboard.keys[z_next].access",
          manyforge::core::ProblemKind::not_allowed,
          "declare access read");
  rejects({computed_key("z_next", "1", {{"type", CanonicalValue("stored_pose")}})},
          "program.blackboard.keys[z_next].type",
          manyforge::core::ProblemKind::invalid_value,
          "a computed key must be bool, int64, float64 or string");
  rejects({computed_key("z_next", "param.unknown")},
          "program.blackboard.keys[z_next].expression",
          manyforge::core::ProblemKind::invalid_value,
          "expression: unknown_name at character 0");
}

TEST(ProgramContractTest,
     CapturesExactBlackboardDeclarationTypesWithoutSelectingSubscriptions) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const auto program = key_typed_program(
      valid_options(*bundle),
      CanonicalValue(
          key_typed_node("logic.set_value", {{"key", CanonicalValue("count")},
                                             {"value", CanonicalValue(1.0)}})),
      {computed_key("flag", "true", {{"type", CanonicalValue("bool")}}),
       computed_key("label", "\"ready\"",
                    {{"type", CanonicalValue("string")}})});
  const auto bytes = canonical_json(program);
  const auto verified = verify_fixture_program(bytes, *bundle, root.path());
  EXPECT_EQ(verified->blackboard_key_declarations(),
            (std::vector<manyforge::core::ProgramBlackboardKeyDeclarationDTO>{
                {"count", "int64"},
                {"flag", "bool"},
                {"label", "string"},
                {"limit", "int64"},
                // Every Program's `all` group state (OD-339).
                {"motion_group_state.all", "string"},
                {"place", "stored_pose"},
                {"ratio", "float64"}}));
  EXPECT_EQ(verified->normalized_program_root(), program);
  EXPECT_EQ(verified->canonical_program_bytes(), bytes);
}

TEST(ProgramContractTest,
     ImplicitMotionOutcomesAreReadableWithoutChangingAuthoredIdentity) {
  const auto bundle = maintained_motion_bundle();
  for (const std::string node_id :
       {"motion.move_to_joint_target", "motion.move_to_pose",
        "motion.follow_cartesian_path"}) {
    for (const auto &instance : {std::string("move"), std::string(128U, 'm')}) {
      const auto outcome = "node_outcome." + instance;
      auto members = automatic_retry_program(*bundle, node_id).as_object();
      auto motion = conformance_member(members, "tree").as_object();
      replace_member(motion, "instance_id", CanonicalValue(instance));
      auto reader = key_typed_node("logic.check_value",
                                   {{"key", CanonicalValue(outcome)},
                                    {"value", CanonicalValue("completed")}});
      replace_member(
          members, "tree",
          selection_node("root", CanonicalValue("inherit"),
                         {CanonicalValue(motion), CanonicalValue(reader)}));
      members.emplace_back(
          "blackboard",
          CanonicalValue(CanonicalValue::Object{
              {"namespaces", CanonicalValue(CanonicalValue::Array{})},
              {"keys", CanonicalValue(CanonicalValue::Array{computed_key(
                           "finished", "key." + outcome + " == \"completed\"",
                           {{"type", CanonicalValue("bool")}})})}}));
      auto program = with_program_revision(CanonicalValue(std::move(members)));
      const auto bytes = canonical_json(program);
      const auto contract = verify_maintained_program(bytes, *bundle);
      EXPECT_EQ(contract->canonical_program_bytes(), bytes);
      EXPECT_EQ(contract->normalized_program_root(), program);
      // A motion target also declares its implicit Active TCP key; the
      // declarations are sorted by key name.
      const auto active_tcp = *manyforge::core::ActiveTcpBlackboardKey(
          manyforge::core::ProgramTargetReferenceDTO{
              manyforge::core::ControllableComponentId("lite6_robot"),
              manyforge::core::CommandTargetId("arm")});
      EXPECT_EQ(
          contract->blackboard_key_declarations(),
          (std::vector<manyforge::core::ProgramBlackboardKeyDeclarationDTO>{
              {active_tcp, "tcp_entry"},
              {"finished", "bool"},
              {"motion_group_state.all", "string"},
              {outcome, "string"}}));
      // The computed read and literal key read use the same implicit
      // declaration.
      auto sourced = reader;
      mutate_object_member(sourced, "parameters", [](auto &parameters) {
        erase_member(parameters, "value");
      });
      sourced.emplace_back(
          "value_sources",
          CanonicalValue(CanonicalValue::Object{
              {"value", CanonicalValue(CanonicalValue::Object{
                            {"kind", CanonicalValue("blackboard_key")},
                            {"reference", CanonicalValue(outcome)}})}}));
      auto source_members = program.as_object();
      replace_member(source_members, "tree",
                     selection_node("root", CanonicalValue("inherit"),
                                    {CanonicalValue(motion),
                                     CanonicalValue(std::move(sourced))}));
      EXPECT_NO_THROW(static_cast<void>(verify_maintained_program(
          canonical_json(
              with_program_revision(CanonicalValue(std::move(source_members)))),
          *bundle)));
    }
  }
}

TEST(ProgramContractTest, RefusesAuthoredOutcomeDeclarationsAndCatalogWrites) {
  const auto bundle = maintained_motion_bundle();
  const auto base =
      automatic_retry_program(*bundle, "motion.move_to_joint_target");
  const auto rejects = [&](CanonicalValue::Object members, std::string_view path,
                           const manyforge::core::ProblemKind kind,
                           std::string_view description) {
    try {
      static_cast<void>(verify_maintained_program(
          canonical_json(
              with_program_revision(CanonicalValue(std::move(members)))),
          *bundle));
      ADD_FAILURE() << "accepted " << description;
    } catch (const manyforge::core::ProblemError &error) {
      EXPECT_EQ(error.problem().path, std::string(path));
      EXPECT_EQ(error.problem().problem, kind);
    }
  };
  auto namespaces = base.as_object();
  namespaces.emplace_back(
      "blackboard",
      CanonicalValue(CanonicalValue::Object{
          {"namespaces",
           CanonicalValue(
               CanonicalValue::Array{CanonicalValue(CanonicalValue::Object{
                   {"namespace_id", CanonicalValue("node_outcome")},
                   {"owner", CanonicalValue("program")}})})},
          {"keys", CanonicalValue(CanonicalValue::Array{})}}));
  rejects(std::move(namespaces), "program.blackboard.namespaces[node_outcome]",
          manyforge::core::ProblemKind::not_allowed, "reserved namespace");
  auto keys = base.as_object();
  keys.emplace_back(
      "blackboard",
      CanonicalValue(CanonicalValue::Object{
          {"namespaces", CanonicalValue(CanonicalValue::Array{})},
          {"keys", CanonicalValue(CanonicalValue::Array{
                       CanonicalValue(CanonicalValue::Object{
                           {"key", CanonicalValue("node_outcome.move")},
                           {"type", CanonicalValue("string")},
                           {"access", CanonicalValue("read")},
                           {"persistence", CanonicalValue("run")}})})}}));
  rejects(std::move(keys), "program.blackboard.keys[node_outcome.move]",
          manyforge::core::ProblemKind::not_allowed,
          "authored reserved key");
  auto writer = base.as_object();
  replace_member(
      writer, "tree",
      selection_node(
          "root", CanonicalValue("inherit"),
          {conformance_member(base.as_object(), "tree"),
           CanonicalValue(key_typed_node(
               "logic.set_value", {{"key", CanonicalValue("node_outcome.move")},
                                   {"value", CanonicalValue("failed")}}))}));
  rejects(std::move(writer), "program.tree.typed.key",
          manyforge::core::ProblemKind::not_allowed,
          "a catalog binding writing a reserved key");
  auto absent = base.as_object();
  replace_member(
      absent, "tree",
      selection_node("root", CanonicalValue("inherit"),
                     {conformance_member(base.as_object(), "tree"),
                      CanonicalValue(key_typed_node(
                          "logic.check_value",
                          {{"key", CanonicalValue("node_outcome.other")},
                           {"value", CanonicalValue("failed")}}))}));
  rejects(std::move(absent), "program.tree.typed.parameters.key",
          manyforge::core::ProblemKind::unknown_reference,
          "a read of an undeclared outcome key");
}

TEST(ProgramContractTest, MotionGroupStateKeysAreImplicitAndReadOnly) {
  const auto bundle = maintained_motion_bundle();
  const auto base =
      automatic_retry_program(*bundle, "motion.move_to_joint_target");
  const auto with_node = [&](std::string node_id, std::string key) {
    auto members = base.as_object();
    replace_member(
        members, "tree",
        selection_node("root", CanonicalValue("inherit"),
                       {conformance_member(base.as_object(), "tree"),
                        CanonicalValue(key_typed_node(
                            std::move(node_id),
                            {{"key", CanonicalValue(std::move(key))},
                             {"value", CanonicalValue("held")}}))}));
    return canonical_json(
        with_program_revision(CanonicalValue(std::move(members))));
  };
  const auto contract = verify_maintained_program(
      with_node("logic.check_value", "motion_group_state.all"), *bundle);
  const auto &keys = contract->blackboard_key_declarations();
  const auto all = std::find_if(keys.begin(), keys.end(), [](const auto &key) {
    return key.name == "motion_group_state.all";
  });
  ASSERT_NE(all, keys.end());
  EXPECT_EQ(all->declared_type, "string");
  EXPECT_FALSE(all->has_declared_initial);
  const auto rejects = [&](std::string bytes, std::string_view path,
                           const manyforge::core::ProblemKind kind,
                           std::string_view description) {
    try {
      static_cast<void>(verify_maintained_program(bytes, *bundle));
      ADD_FAILURE() << "accepted " << description;
    } catch (const manyforge::core::ProblemError &error) {
      EXPECT_EQ(error.problem().path, std::string(path));
      EXPECT_EQ(error.problem().problem, kind);
    }
  };
  rejects(with_node("logic.set_value", "motion_group_state.all"),
          "program.tree.typed.key", manyforge::core::ProblemKind::not_allowed,
          "a catalog binding writing the group state");
  rejects(with_node("logic.check_value", "motion_group_state.arm"),
          "program.tree.typed.parameters.key",
          manyforge::core::ProblemKind::unknown_reference,
          "a read of an undeclared group state");
}

TEST(ProgramContractTest, IoAnomalyKeysAreReadOnlyCountersOfRetainedIoDevices) {
  const auto bundle = maintained_motion_bundle("lite6_signal_moves_cell");
  const auto base = automatic_retry_program(*bundle, "motion.move_to_joint_target");
  const auto program_for = [&](const std::string &key, bool write = false,
                               bool computed = false) {
    auto members = base.as_object();
    replace_member(
        members, "tree",
        selection_node("root", CanonicalValue("inherit"),
                       {conformance_member(base.as_object(), "tree"),
                        CanonicalValue(key_typed_node(
                            write ? "logic.set_value" : "logic.check_value",
                            {{"key", CanonicalValue(computed ? "observed_count" : key)},
                             {"value", CanonicalValue(0.0)}}))}));
    if (computed)
      members.emplace_back(
          "blackboard",
          CanonicalValue(CanonicalValue::Object{
              {"namespaces", CanonicalValue(CanonicalValue::Array{})},
              {"keys", CanonicalValue(CanonicalValue::Array{
                           computed_key("observed_count", "key." + key)})}}));
    return with_program_revision(CanonicalValue(std::move(members)));
  };
  for (const std::string name : {"output_overwritten", "wrong_io_seq_number",
                                 "output_externally_set"}) {
    SCOPED_TRACE(name);
    const auto key = "io_anomaly.station_io." + name;
    // Exercise both a direct read and a reference found only in an expression.
    const auto authored = program_for(key, false, name == "wrong_io_seq_number");
    const auto bytes = canonical_json(authored);
    const auto verified = verify_maintained_program(bytes, *bundle);
    const auto &keys = verified->blackboard_key_declarations();
    const auto counter = std::find_if(keys.begin(), keys.end(), [&](const auto &row) {
      return row.name == key;
    });
    ASSERT_NE(counter, keys.end());
    EXPECT_EQ(counter->declared_type, "int64");
    EXPECT_FALSE(counter->has_declared_initial);
    EXPECT_EQ(verified->normalized_program_root(), authored);
    EXPECT_EQ(verified->canonical_program_bytes(), bytes);
  }
  const auto refuses = [&](const CanonicalValue &program, std::string_view path,
                           manyforge::core::ProblemKind reason) {
    try {
      static_cast<void>(verify_maintained_program(canonical_json(program), *bundle));
      ADD_FAILURE() << "accepted invalid I/O anomaly key use";
    } catch (const manyforge::core::ProblemError &error) {
      EXPECT_EQ(error.problem().path, std::string(path));
      EXPECT_EQ(error.problem().problem, reason);
    }
  };
  for (const std::string key : {"io_anomaly.absent.output_overwritten",
                                "io_anomaly.lite6.output_overwritten",
                                "io_anomaly.lite_gripper.output_overwritten",
                                "io_anomaly.station_io.last_output"}) {
    SCOPED_TRACE(key);
    refuses(program_for(key), "program.tree.typed.parameters.key",
            manyforge::core::ProblemKind::unknown_reference);
  }
  refuses(program_for("io_anomaly.station_io.output_overwritten", true),
          "program.tree.typed.key", manyforge::core::ProblemKind::not_allowed);
}

TEST(ProgramContractTest,
     SignalMotionOutcomesHaveImplicitReadOnlyDeclarations) {
  const auto bundle = maintained_motion_bundle();
  for (const std::string node_id :
       {"motion.move_until_signal", "motion.probe_search"}) {
    auto members =
        automatic_retry_program(*bundle, "motion.move_to_pose").as_object();
    auto signal = conformance_member(members, "tree").as_object();
    replace_member(signal, "node_id", CanonicalValue(node_id));
    mutate_object_member(signal, "parameters", [&](auto &parameters) {
      mutate_object_member(parameters, "goal", [](auto &goal) {
        goal.emplace_back("frame_ref",
                          CanonicalValue(CanonicalValue::Object{
                              {"kind", CanonicalValue("target_frame")},
                              {"frame", direct_frame("lite6_robot", "base")}}));
      });
      parameters.emplace_back("interrupt_condition", parse_strict_json_model_yaml(
          R"({"compare":{"operand":{"key":"node_outcome.move"},"op":"==","value":"none"}})").root());
      parameters.emplace_back("stop_mode", CanonicalValue("spring_back_hold"));
    });
    auto reader = key_typed_node("logic.check_value",
                                 {{"key", CanonicalValue("node_outcome.move")},
                                  {"value", CanonicalValue("signal_trip")}});
    replace_member(
        members, "tree",
        selection_node("root", CanonicalValue("inherit"),
                       {CanonicalValue(signal), CanonicalValue(reader)}));
    members.emplace_back(
        "blackboard",
        CanonicalValue(CanonicalValue::Object{
            {"namespaces", CanonicalValue(CanonicalValue::Array{})},
            {"keys",
             CanonicalValue(CanonicalValue::Array{computed_key(
                 "no_trip", "key.node_outcome.move == \"no_signal_trip\"",
                 {{"type", CanonicalValue("bool")}})})}}));
    const auto program = with_program_revision(CanonicalValue(members));
    const auto verified =
        verify_maintained_program(canonical_json(program), *bundle);
    EXPECT_EQ(verified->normalized_program_root(), program);
    // This verifier supplies readable types, not an outcome value or an
    // activated interrupt. Runtime availability keeps its existing owner.
    mutate_object_member(reader, "parameters", [](auto &parameters) {
      replace_member(parameters, "value", CanonicalValue("no_signal_trip"));
    });
    replace_member(reader, "node_id", CanonicalValue("logic.set_value"));
    replace_member(
        members, "tree",
        selection_node("root", CanonicalValue("inherit"),
                       {CanonicalValue(signal), CanonicalValue(reader)}));
    EXPECT_THROW(static_cast<void>(verify_maintained_program(
                     canonical_json(with_program_revision(
                         CanonicalValue(std::move(members)))),
                     *bundle)),
                 manyforge::core::ProblemError);
  }
}

TEST(ProgramContractTest,
     SystemNamespaceNamesAreRefusedForParametersKeysAndNamespaceDeclarations) {
  const auto bundle = maintained_motion_bundle();
  const auto base =
      automatic_retry_program(*bundle, "motion.move_to_joint_target");
  for (const auto *name : {"node_outcome", "node_outcome.move",
                           "interrupt_state", "interrupt_state.guard",
                           "motion_group_state", "motion_group_state.all"}) {
    for (const auto *kind : {"parameter", "key", "namespace"}) {
      SCOPED_TRACE(name);
      SCOPED_TRACE(kind);
      auto members = base.as_object();
      if (std::string_view(kind) == "parameter") {
        members.emplace_back(
            "parameters",
            CanonicalValue(CanonicalValue::Array{CanonicalValue(
                CanonicalValue::Object{{"parameter_id", CanonicalValue(name)},
                                       {"type", CanonicalValue("string")},
                                       {"default", CanonicalValue("none")}})}));
      } else {
        CanonicalValue::Array namespaces, keys;
        if (std::string_view(kind) == "namespace")
          namespaces.emplace_back(
              CanonicalValue::Object{{"namespace_id", CanonicalValue(name)},
                                     {"owner", CanonicalValue("program")}});
        else
          keys.emplace_back(
              CanonicalValue::Object{{"key", CanonicalValue(name)},
                                     {"type", CanonicalValue("string")},
                                     {"access", CanonicalValue("read_write")},
                                     {"persistence", CanonicalValue("run")},
                                     {"initial", CanonicalValue("none")}});
        members.emplace_back(
            "blackboard",
            CanonicalValue(CanonicalValue::Object{
                {"namespaces", CanonicalValue(std::move(namespaces))},
                {"keys", CanonicalValue(std::move(keys))}}));
      }
      try {
        (void)verify_maintained_program(
            canonical_json(
                with_program_revision(CanonicalValue(std::move(members)))),
            *bundle);
        ADD_FAILURE() << "authored system name was admitted";
      } catch (const manyforge::core::ProblemError &error) {
        const std::string expected =
            std::string_view(kind) == "parameter"
                ? "program.parameters[" + std::string(name) + "]"
            : std::string_view(kind) == "key"
                ? "program.blackboard.keys[" + std::string(name) + "]"
                : "program.blackboard.namespaces[" + std::string(name) + "]";
        EXPECT_EQ(error.problem().path, expected);
        EXPECT_EQ(error.problem().problem,
                  manyforge::core::ProblemKind::not_allowed);
      }
    }
  }
}

TEST(ProgramContractTest,
     NodeOutcomeNoneIsReadableAsLiteralAndExpressionWithoutAuthoredInitial) {
  const auto bundle = maintained_motion_bundle();
  auto members =
      automatic_retry_program(*bundle, "motion.move_to_pose").as_object();
  auto reader = key_typed_node("logic.check_value",
                               {{"key", CanonicalValue("node_outcome.move")},
                                {"value", CanonicalValue("none")}});
  replace_member(members, "tree",
                 selection_node("root", CanonicalValue("inherit"),
                                {conformance_member(members, "tree"),
                                 CanonicalValue(reader)}));
  members.emplace_back(
      "blackboard",
      CanonicalValue(CanonicalValue::Object{
          {"namespaces", CanonicalValue(CanonicalValue::Array{})},
          {"keys", CanonicalValue(CanonicalValue::Array{computed_key(
                       "started", "key.node_outcome.move != \"none\"",
                       {{"type", CanonicalValue("bool")}})})}}));
  const auto program =
      with_program_revision(CanonicalValue(std::move(members)));
  const auto verified =
      verify_maintained_program(canonical_json(program), *bundle);
  EXPECT_EQ(verified->normalized_program_root(), program);
  const auto &keys = verified->blackboard_key_declarations();
  const auto system =
      std::find_if(keys.begin(), keys.end(), [](const auto &key) {
        return key.name == "node_outcome.move";
      });
  ASSERT_NE(system, keys.end());
  EXPECT_EQ(system->declared_type, "string");
  EXPECT_FALSE(system->has_declared_initial);
}


TEST(ProgramContractTest, NodeMockSimulationAcceptsCatalogLiteralsAndRefusesDynamicSources) {
  const auto bundle = maintained_motion_bundle();
  auto options = valid_options(*bundle);
  const auto catalog = manyforge::deployment::ResolveCompiledIoSignalCatalog(bundle->value().cell_graph);
  ASSERT_TRUE(catalog.ok()) << manyforge::core::ErrorJson(catalog.error());
  const auto input = std::find_if(catalog.value().begin(), catalog.value().end(), [](const auto &row) {
    return row.descriptor.direction == manyforge::core::IoSignalDirection::kInput &&
           row.descriptor.value_type == manyforge::core::IoSignalValueType::kBoolean;
  });
  ASSERT_NE(input, catalog.value().end());
  const CanonicalValue reference(CanonicalValue::Object{
      {"component_id", CanonicalValue(input->descriptor.signal_id.controllable_component_id.value())},
      {"signal_name", CanonicalValue(input->descriptor.signal_id.name)}});
  const CanonicalValue rows(CanonicalValue::Array{CanonicalValue(CanonicalValue::Object{
      {"signal", reference},
      {"start_value", CanonicalValue(false)},
      {"change", CanonicalValue(CanonicalValue::Object{
          {"after_ms", CanonicalValue(0.0)}, {"value", CanonicalValue(true)}})}})});
  const CanonicalValue::Object literal_node{
      {"node_id", CanonicalValue("io.check_input")},
      {"instance_id", CanonicalValue("reader")},
      {"parameters", CanonicalValue(CanonicalValue::Object{
          {"signal", reference},
          {"expected_value", CanonicalValue(true)},
          {"mock_simulation", rows}})},
      {"children", CanonicalValue(CanonicalValue::Array{})}};
  // This control must succeed with the actual embedded catalog. An unknown
  // parameter refusal from an older catalog cannot qualify the negatives.
  const auto literal = with_tree(options, CanonicalValue(literal_node));
  const auto verified = verify_maintained_program(canonical_json(literal), *bundle);
  ASSERT_NE(verified, nullptr);
  EXPECT_EQ(verified->normalized_program_root(), literal);
  const manyforge::core::ProgramSignalReferenceDTO expected_signal{
      input->descriptor.signal_id.controllable_component_id,
      input->descriptor.signal_id.name};
  EXPECT_EQ(verified->value().signal_requirements,
            (std::vector<manyforge::core::ProgramSignalReferenceDTO>{expected_signal}));
  ASSERT_EQ(verified->execution_table().nodes.size(), 1U);
  EXPECT_EQ(verified->execution_table().nodes.front().signal_references,
            (std::vector<manyforge::core::ProgramSignalReferenceDTO>{expected_signal}));
  auto invalid_node = literal_node;
  mutate_object_member(invalid_node, "parameters", [&](auto &parameters) {
    const auto bad_reference = CanonicalValue(CanonicalValue::Object{
        {"component_id", CanonicalValue(input->descriptor.signal_id.controllable_component_id.value())},
        {"signal_name", CanonicalValue("missing_fixture_signal")}});
    replace_member(parameters, "mock_simulation", CanonicalValue(CanonicalValue::Array{
        CanonicalValue(CanonicalValue::Object{{"signal", bad_reference},
                                               {"start_value", CanonicalValue(false)}})}));
  });
  try {
    (void)verify_maintained_program(
        canonical_json(with_tree(options, CanonicalValue(std::move(invalid_node)))), *bundle);
    FAIL() << "missing nested signal must be refused before effect capture";
  } catch (const manyforge::deployment::ProgramReferenceValidationRefusal &error) {
    EXPECT_TRUE(std::any_of(error.diagnostics().begin(), error.diagnostics().end(),
                            [](const auto &row) {
      return row.code == "signal_missing" &&
             row.location.path == "/tree/parameters/mock_simulation/0/signal";
    }));
  }
  for (const std::string path : {"mock_simulation", "mock_simulation[0].start_value",
                                  "mock_simulation[0].change.value"}) {
    SCOPED_TRACE(path);
    auto node = literal_node;
    node.emplace_back("value_sources", CanonicalValue(CanonicalValue::Object{
        {path, CanonicalValue(CanonicalValue::Object{
            {"kind", CanonicalValue("expression")},
            {"expression", CanonicalValue("false")}})}}));
    try {
      (void)verify_maintained_program(
          canonical_json(with_tree(options, CanonicalValue(std::move(node)))), *bundle);
      ADD_FAILURE() << "node Mock simulation admitted a dynamic source at " << path;
    } catch (const manyforge::core::ProblemError& error) {
      EXPECT_EQ(error.problem().path,
                "program.tree.reader.value_sources." + path);
      EXPECT_EQ(error.problem().problem,
                manyforge::core::ProblemKind::not_allowed);
    }
  }
}

// Spec 420 §9.2: a node `timing` is one its kind accepts, and the verified
// (normalized) Program omits a timing equal to the kind's default, except on
// a value write (its default depends on the Deployment, spec 440 §4.6).
TEST(ProgramContractTest, NodeTimingIsOneTheKindAcceptsAndNeverItsDefault) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const auto options = valid_options(*bundle);
  const auto with_timing = [](CanonicalValue::Object node, const char *timing) {
    node.emplace_back("timing", CanonicalValue(timing));
    return node;
  };
  const auto set_count = key_typed_node(
      "logic.set_value", {{"key", CanonicalValue("count")},
                          {"value", CanonicalValue(3.0)}});
  const auto verify = [&](const CanonicalValue &tree) {
    const auto program = key_typed_program(options, tree);
    const auto verified =
        verify_fixture_program(canonical_json(program), *bundle, root.path());
    EXPECT_EQ(verified->normalized_program_root(), program);
  };
  const auto refuses = [&](const CanonicalValue &tree,
                           std::string_view node_id,
                           std::string_view instance,
                           std::string_view authored,
                           std::vector<std::string> accepted) {
    try {
      verify(tree);
      ADD_FAILURE() << "timing was accepted";
    } catch (const manyforge::core::TypedError &error) {
      EXPECT_EQ(error.code(), "node_timing_unsupported");
      const auto *details =
          manyforge::core::DetailsOf<manyforge::link::ErrorDetailsProgramNodeT>(
              error.error());
      ASSERT_NE(details, nullptr);
      EXPECT_EQ(details->node_id, std::string(node_id));
      EXPECT_EQ(details->instance_id, std::string(instance));
      EXPECT_EQ(details->timing, std::string(authored));
      EXPECT_EQ(details->accepted, accepted);
    }
  };
  const auto refuses_default = [&](const CanonicalValue &tree) {
    try {
      verify(tree);
      ADD_FAILURE() << "the kind's default timing was accepted";
    } catch (const manyforge::core::ProblemError &error) {
      EXPECT_EQ(error.problem().path, "program.tree.typed.timing");
      EXPECT_EQ(error.problem().problem,
                manyforge::core::ProblemKind::not_canonical);
    }
  };

  // Set value accepts blocking and in_flow; its catalog default in_flow is
  // kept when authored.
  verify(CanonicalValue(with_timing(set_count, "blocking")));
  verify(CanonicalValue(with_timing(set_count, "in_flow")));
  refuses(CanonicalValue(with_timing(set_count, "stop_here")),
          "logic.set_value", "typed", "stop_here", {"blocking", "in_flow"});
  // An effect kind's default (Set output: blocking) is not the normalized
  // form. The refusal precedes reference validation of its signal.
  const auto set_output = key_typed_node(
      "io.set_output",
      {{"signal", CanonicalValue(CanonicalValue::Object{
                      {"component_id", CanonicalValue("lite6_robot")},
                      {"signal_name", CanonicalValue("do0")}})},
       {"value", CanonicalValue(true)}});
  refuses_default(CanonicalValue(with_timing(set_output, "blocking")));
  // A composite declares no timing, so it accepts none.
  refuses(CanonicalValue(with_timing(
              selection_node("root", CanonicalValue("inherit"),
                             {CanonicalValue(set_count)})
                  .as_object(),
              "blocking")),
          "sequence", "root", "blocking", {});
}

// Spec 420 §9.2: the optional Program settings, typed and bounded.
TEST(ProgramContractTest, ProgramSettingsAreTypedAndBounded) {
  ScopedTrustedRoot root;
  const auto bundle = make_bundle(root.path());
  const auto base = make_program_root(valid_options(*bundle));
  const auto with_setting = [&](const char *name, CanonicalValue value) {
    auto members = base.as_object();
    members.emplace_back(name, std::move(value));
    return with_program_revision(CanonicalValue(std::move(members)));
  };
  for (const double count : {0.0, 2.0, 5.0}) {
    const auto program = with_setting("look_ahead_motions", CanonicalValue(count));
    EXPECT_EQ(verify_fixture_program(canonical_json(program), *bundle, root.path())
                  ->normalized_program_root(),
              program);
  }
  for (const double cycle : {0.001, 0.01, 1.0}) {
    const auto program =
        with_setting("min_background_cycle_s", CanonicalValue(cycle));
    EXPECT_EQ(verify_fixture_program(canonical_json(program), *bundle, root.path())
                  ->normalized_program_root(),
              program);
  }
  const auto refuses = [&](const char *name, CanonicalValue value) {
    SCOPED_TRACE(std::string(name) + " = " + canonical_json(value));
    try {
      static_cast<void>(verify_fixture_program(
          canonical_json(with_setting(name, std::move(value))), *bundle,
          root.path()));
      ADD_FAILURE() << "setting was accepted";
    } catch (const manyforge::core::ProblemError &error) {
      EXPECT_EQ(error.problem().path, std::string("program.") + name);
      EXPECT_EQ(error.problem().problem,
                manyforge::core::ProblemKind::out_of_range);
    }
  };
  refuses("look_ahead_motions", CanonicalValue(6.0));
  refuses("look_ahead_motions", CanonicalValue(-1.0));
  refuses("look_ahead_motions", CanonicalValue(2.5));
  refuses("look_ahead_motions", CanonicalValue(true));
  refuses("look_ahead_motions", CanonicalValue("2"));
  refuses("min_background_cycle_s", CanonicalValue(0.0005));
  refuses("min_background_cycle_s", CanonicalValue(1.5));
  refuses("min_background_cycle_s", CanonicalValue(true));
  refuses("min_background_cycle_s", CanonicalValue("0.01"));
}

// Spec 420 §9.2: Move until signal and Probe search measure each trigger point
// from their start; a trigger sets an output of its component.
TEST(ProgramContractTest, MotionTriggersOnSignalMotionsAreFromStartOnOutputs) {
  // The pick-and-place cell has no active output (its Lite6 I/O members are
  // inactive): the signal-moves cell's I/O devices have them.
  const auto bundle = maintained_motion_bundle("lite6_signal_moves_cell");
  const auto catalog =
      manyforge::deployment::ResolveCompiledIoSignalCatalog(bundle->value().cell_graph);
  ASSERT_TRUE(catalog.ok()) << manyforge::core::ErrorJson(catalog.error());
  const auto boolean_signal = [&](manyforge::core::IoSignalDirection direction) {
    const auto found = std::find_if(
        catalog.value().begin(), catalog.value().end(), [&](const auto &row) {
          return row.descriptor.direction == direction &&
                 row.descriptor.value_type ==
                     manyforge::core::IoSignalValueType::kBoolean;
        });
    if (found == catalog.value().end())
      throw std::logic_error("maintained bundle lacks a boolean signal");
    return found->descriptor.signal_id;
  };
  const auto output = boolean_signal(manyforge::core::IoSignalDirection::kOutput);
  const auto input = boolean_signal(manyforge::core::IoSignalDirection::kInput);
  const auto reference = [](const auto &signal) {
    return CanonicalValue(CanonicalValue::Object{
        {"component_id",
         CanonicalValue(signal.controllable_component_id.value())},
        {"signal_name", CanonicalValue(signal.name)}});
  };
  const auto point = [](const char *from) {
    return CanonicalValue(CanonicalValue::Object{
        {"from", CanonicalValue(from)}, {"distance_m", CanonicalValue(0.01)}});
  };
  const auto trigger = [&](const CanonicalValue &signal, const char *field,
                           const char *from) {
    CanonicalValue::Object row{{"signal", signal},
                               {"value", CanonicalValue(true)},
                               {"point", point("start")}};
    if (std::string_view(field) == "point")
      replace_member(row, "point", point(from));
    else
      row.emplace_back(field, point(from));
    return CanonicalValue(CanonicalValue::Array{CanonicalValue(std::move(row))});
  };
  const auto program = [&](const std::string &node_id, CanonicalValue triggers) {
    auto members =
        automatic_retry_program(*bundle, "motion.move_to_pose").as_object();
    auto move = conformance_member(members, "tree").as_object();
    replace_member(move, "node_id", CanonicalValue(node_id));
    mutate_object_member(move, "parameters", [&](auto &parameters) {
      if (node_id != "motion.move_to_pose") {
        mutate_object_member(parameters, "goal", [](auto &goal) {
          goal.emplace_back("frame_ref",
                            CanonicalValue(CanonicalValue::Object{
                                {"kind", CanonicalValue("target_frame")},
                                {"frame", direct_frame("lite6_robot", "base")}}));
        });
        parameters.emplace_back("interrupt_condition", parse_strict_json_model_yaml(
            R"({"compare":{"operand":{"key":"node_outcome.move"},"op":"==","value":"none"}})").root());
        parameters.emplace_back("stop_mode", CanonicalValue("spring_back_hold"));
      }
      parameters.emplace_back("triggers", std::move(triggers));
    });
    replace_member(members, "tree", CanonicalValue(std::move(move)));
    return with_program_revision(CanonicalValue(std::move(members)));
  };
  const auto accepted = [&](const CanonicalValue &root) {
    const auto verified = verify_maintained_program(canonical_json(root), *bundle);
    EXPECT_EQ(verified->normalized_program_root(), root);
    const manyforge::core::ProgramSignalReferenceDTO expected{
        output.controllable_component_id, output.name};
    const auto &signals = verified->value().signal_requirements;
    EXPECT_NE(std::find(signals.begin(), signals.end(), expected), signals.end());
  };

  for (const std::string node_id :
       {"motion.move_until_signal", "motion.probe_search"}) {
    SCOPED_TRACE(node_id);
    accepted(program(node_id, trigger(reference(output), "point", "start")));
    for (const char *field :
         {"point", "point_if_not_blended_in", "point_if_blending_out"}) {
      SCOPED_TRACE(field);
      try {
        static_cast<void>(verify_maintained_program(
            canonical_json(program(node_id, trigger(reference(output), field, "end"))),
            *bundle));
        ADD_FAILURE() << "a from-end trigger point was accepted";
      } catch (const manyforge::core::ProblemError &error) {
        EXPECT_EQ(error.problem().path,
                  std::string("program.tree.move.parameters.triggers[0].") +
                      field + ".from");
        EXPECT_EQ(error.problem().problem,
                  manyforge::core::ProblemKind::invalid_value);
      }
    }
  }
  // An ordinary move may measure from its end.
  accepted(program("motion.move_to_pose", trigger(reference(output), "point", "end")));
  try {
    static_cast<void>(verify_maintained_program(
        canonical_json(program("motion.probe_search",
                               trigger(reference(input), "point", "start"))),
        *bundle));
    FAIL() << "a trigger on an input signal was accepted";
  } catch (const manyforge::deployment::ProgramReferenceValidationRefusal &error) {
    EXPECT_TRUE(std::any_of(
        error.diagnostics().begin(), error.diagnostics().end(), [](const auto &row) {
          return row.code == "signal_direction_mismatch" &&
                 row.location.path == "/tree/parameters/triggers/0/signal";
        }));
  }
}

// OD-549 (3) as amended: over the bound, the first diagnostic of each
// distinct (code, component) pair is kept first, then the rest fill in order;
// the kept ones come in order and the total names all of them.
TEST(ProgramReferenceRefusal, OverTheBoundKeepsOneOfEachCodeAndComponentInTreeOrder) {
  using V = manyforge::deployment::CanonicalValue;
  using manyforge::deployment::ProgramReferenceDiagnostic;
  const auto row = [](std::string code, std::string component, std::string path) {
    return ProgramReferenceDiagnostic{
        std::move(code), {std::move(path), std::nullopt, std::nullopt},
        V(V::Object{{"component_id", V(std::move(component))}}), std::nullopt};
  };
  // Ten of one repeated problem first, then two different ones.
  std::vector<ProgramReferenceDiagnostic> rows;
  for (int i = 0; i < 10; ++i)
    rows.push_back(row("signal_missing", "plc", "/tree/children/" + std::to_string(i)));
  rows.push_back(row("signal_missing", "gripper", "/tree/children/10"));
  rows.push_back(row("frame_missing", "plc", "/tree/children/11"));

  const auto kept = manyforge::deployment::recorded_program_reference_diagnostics(rows, 4U);
  // The three distinct pairs first (rows 0, 10, 11), then row 1, in order.
  EXPECT_EQ(kept, (std::vector<std::size_t>{0U, 1U, 10U, 11U}));
  // More distinct pairs than the bound: the first ones, in order.
  EXPECT_EQ(manyforge::deployment::recorded_program_reference_diagnostics(rows, 2U),
            (std::vector<std::size_t>{0U, 10U}));
  // Within the bound: all of them.
  EXPECT_EQ(manyforge::deployment::recorded_program_reference_diagnostics(rows, 12U).size(), 12U);

  const auto error =
      manyforge::deployment::program_reference_refusal_error(rows, 4U, "component_manager");
  EXPECT_EQ(error.code, "program_reference_validation_failed");
  EXPECT_EQ(error.producer, "component_manager");
  const auto *arm = error.details.Asprogram_artifact();
  ASSERT_NE(arm, nullptr);
  ASSERT_EQ(arm->diagnostics.size(), 4U);
  EXPECT_EQ(arm->diagnostics[2]->location->path, "/tree/children/10");
  EXPECT_EQ(arm->diagnostics[3]->code, "frame_missing");
  ASSERT_TRUE(arm->diagnostics_total.has_value());
  EXPECT_EQ(*arm->diagnostics_total, 12U);
}

// OD-547 (2), OD-549 (5): the preparer's refusal names the total as
// `diagnostics_total`; OD-532's `total_count` and `truncated` are gone.
TEST(ProgramReferenceRefusal, TheBoundedRefusalNamesItsTotal) {
  using V = manyforge::deployment::CanonicalValue;
  const manyforge::deployment::ProgramReferenceDiagnostic row{
      "signal_missing", {"/tree", std::nullopt, std::nullopt},
      V(V::Object{{"component_id", V("plc")}}), std::nullopt};
  const auto value = manyforge::deployment::parse_strict_json_model_yaml(
                         manyforge::deployment::bounded_program_reference_refusal(
                             {row, row, row}, 300U))
                         .root();
  EXPECT_EQ(value.find_object_member("diagnostics_total")->as_number(), 3.0);
  EXPECT_EQ(value.find_object_member("diagnostics")->as_array().size(), 1U);
  EXPECT_EQ(value.find_object_member("total_count"), nullptr);
  EXPECT_EQ(value.find_object_member("truncated"), nullptr);
}

TEST(ProgramReferenceCheck, KeepsDiagnosticPrefixBeforeNotices) {
  using V = manyforge::deployment::CanonicalValue;
  using manyforge::deployment::bounded_program_reference_check;
  const manyforge::deployment::ProgramReferenceDiagnostic diagnostic{
      "signal_missing", {"/tree/children/0", "read", "signal"},
      V(V::Object{{"component_id", V("plc")}}), std::nullopt};
  const manyforge::deployment::ProgramReferenceNotice notice{
      manyforge::core::event_codes::kLoopWithoutWait,
      {"/tree/children/1", "poll", std::nullopt}};
  const auto full = bounded_program_reference_check({diagnostic}, {notice}, 4096U);
  const auto bound = bounded_program_reference_check({diagnostic}, {}, 4096U).size() + 1U;
  const auto prefix = bounded_program_reference_check({diagnostic, diagnostic}, {notice}, bound);
  ASSERT_GT(full.size(), prefix.size());
  const auto value = manyforge::deployment::parse_strict_json_model_yaml(prefix).root();
  EXPECT_EQ(value.find_object_member("diagnostics_total")->as_number(), 2.0);
  EXPECT_EQ(value.find_object_member("diagnostics")->as_array().size(), 1U);
  EXPECT_EQ(value.find_object_member("notices_total")->as_number(), 1.0);
  EXPECT_TRUE(value.find_object_member("notices")->as_array().empty());
}

} // namespace
