#include <gtest/gtest.h>
#include <manyforge_deployment/io_signal_catalog.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <algorithm>
#include <array>
#include <manyforge_deployment/artifact_codec.hpp>
#include <manyforge_deployment/canonical_value.hpp>
#include <manyforge_deployment/content_identity.hpp>
#include <manyforge_deployment/deployment_artifact_codec.hpp>
#include <manyforge_deployment/deployment_authoring.hpp>
#include <optional>
#include <limits>

#include "gripper_only_retention_fixture.hpp"
#include "lite6_controllable_retention_fixture.hpp"
#include "execution_host_unit_internal.hpp"
#include "ros2_control_execution_runtime_unit_internal.hpp"
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::deployment {
namespace {

constexpr std::string_view kZeroDigest =
    "sha256:0000000000000000000000000000000000000000000000000000000000000000";
constexpr std::string_view kOneDigest =
    "sha256:1111111111111111111111111111111111111111111111111111111111111111";

static_assert(!std::is_aggregate_v<RevisionVerifiedDeploymentArtifact>);
static_assert(
    !std::is_default_constructible_v<RevisionVerifiedDeploymentArtifact>);
static_assert(
    !std::is_constructible_v<
        RevisionVerifiedDeploymentArtifact, core::DeploymentRevision,
        core::CellId, std::vector<core::CatalogRecordRefDTO>,
        GraphRevisionVerifiedCellGraph,
        RevisionVerifiedDeploymentApplicabilityInputs, bool, CanonicalValue>);

[[nodiscard]] std::string empty_graph() {
  return "{\"runtime_units\":[],\"model_instances\":[],"
         "\"controllable_components\":[],\"control_domains\":[],"
         "\"control_bindings\":[],\"component_attachments\":[]}";
}

[[nodiscard]] std::string
control_domain_graph(std::string_view domain_id = "arm_domain") {
  return "{\"runtime_units\":[],\"model_instances\":[],"
         "\"controllable_components\":[],\"control_domains\":[{"
         "\"control_domain_id\":\"" +
         std::string(domain_id) + "\",\"control_domain_revision\":\"" +
         std::string(kZeroDigest) +
         "\",\"runtime_unit_ids\":[],"
         "\"control_coordinator_endpoint_role\":\"coordinator\","
         "\"controller_topology_id\":\"topology\","
         "\"topology_revision\":\"" +
         std::string(kOneDigest) +
         "\",\"containment_granularity\":\"control_domain\"}],"
         "\"control_bindings\":[],\"component_attachments\":[]}";
}

[[nodiscard]] std::string provider_binding() {
  return "{\"capability_provider_binding_id\":\"provider_binding\","
         "\"capability_provider_binding_revision\":\"" +
         std::string(kZeroDigest) +
         "\",\"capability_id\":\"planning.motion\","
         "\"capability_definition_revision\":\"" +
         std::string(kOneDigest) +
         "\",\"scope\":\"cell_global\","
         "\"target\":{\"cell_id\":\"cell_a\"},"
         "\"provider_instance_id\":\"provider\","
         "\"provider_manifest_id\":\"provider_manifest\","
         "\"provider_manifest_revision\":\"" +
         std::string(kOneDigest) + "\",\"endpoint_bindings\":[]}";
}

[[nodiscard]] std::string
document(std::string graph = empty_graph(), std::string providers = "[]",
         std::string catalogs = "{\"records\":[]}",
         std::string optional_members = "",
         std::string_view cell_id = "cell_a") {
  return "{\"api_version\":\"manyforge.deployment.v1\","
         "\"deployment_revision\":\"" +
         std::string(kZeroDigest) + "\",\"cell_id\":\"" + std::string(cell_id) +
         "\",\"catalogs\":" + std::move(catalogs) +
         ",\"graph\":" + std::move(graph) +
         ",\"desired_control_configurations\":[],"
         "\"capability_provider_bindings\":" +
         std::move(providers) + std::move(optional_members) + "}";
}

[[nodiscard]] std::string aggregate_expanding_yaml_document() {
  // The catalogs (about 54 KB under the normalized budget) and the graph
  // (about 89 KB of passive model instances) each stay within the budget;
  // only together do they exceed it. The envelope has no free text since
  // OD-369, so the graph supplies the remainder.
  constexpr std::size_t kCatalogRecordCount = 8U;
  constexpr std::size_t kStoreKeyBytes = 1045000U;
  constexpr std::size_t kModelInstanceCount = 200U;

  std::string authored;
  authored.reserve(kCatalogRecordCount * kStoreKeyBytes +
                   kModelInstanceCount * 512U + 8192U);
  authored += "api_version: manyforge.deployment.v1\n"
              "deployment_revision: ";
  authored += kZeroDigest;
  authored += "\ncell_id: cell_a\n"
              "catalogs:\n"
              "  records:\n";

  for (std::size_t index = 0U; index < kCatalogRecordCount; ++index) {
    authored += "    - record_kind: model_asset\n"
                "      record_id: model_";
    authored += std::to_string(index);
    authored += "\n"
                "      record_revision: ";
    authored += kZeroDigest;
    authored += "\n"
                "      schema_id: manyforge.model_asset.v1\n"
                "      schema_revision: ";
    authored += kZeroDigest;
    authored += "\n"
                "      content_digest: ";
    authored += kZeroDigest;
    authored += "\n"
                "      content_addressed_store_key: '";
    authored.append(kStoreKeyBytes, '\\');
    authored += "'\n";
  }

  authored += "graph:\n"
              "  runtime_units: []\n"
              "  model_instances:\n";
  for (std::size_t index = 0U; index < kModelInstanceCount; ++index) {
    std::string id = std::to_string(index);
    id.insert(0U, 4U - id.size(), '0');
    authored += "    - model_instance_id: m";
    authored += id;
    authored.append(123U, 'x');
    authored += "\n"
                "      model_asset_id: a";
    authored.append(127U, 'y');
    authored += "\n"
                "      model_revision: ";
    authored += kZeroDigest;
    authored += "\n"
                "      root_pose_in_cell:\n"
                "        position_m: [0, 0, 0]\n"
                "        orientation_xyzw: [0, 0, 0, 1]\n";
  }
  authored += "  controllable_components: []\n"
              "  control_domains: []\n"
              "  control_bindings: []\n"
              "  component_attachments: []\n"
              "desired_control_configurations: []\n"
              "capability_provider_bindings: []\n";
  return authored;
}

[[nodiscard]] RevisionVerifiedDeploymentArtifact
produce(std::string_view authored) {
  return compute_deployment_artifact_revision(
      parse_strict_json_model_yaml(authored),
      std::span<const QualifiedRuntimeProfile>{});
}

[[nodiscard]] RevisionVerifiedDeploymentArtifact
verify(const CanonicalValue &authored) {
  return verify_deployment_artifact_revision(
      parse_strict_json_model_yaml(canonical_json(authored)),
      std::span<const QualifiedRuntimeProfile>{});
}

[[nodiscard]] CanonicalValue replace_member(const CanonicalValue &object_value,
                                            std::string_view member_name,
                                            CanonicalValue replacement) {
  CanonicalValue::Object object = object_value.as_object();
  const auto iterator = std::find_if(object.begin(), object.end(),
                                     [member_name](const auto &member) {
                                       return member.first == member_name;
                                     });
  EXPECT_NE(iterator, object.end());
  if (iterator != object.end()) {
    iterator->second = std::move(replacement);
  }
  return CanonicalValue(std::move(object));
}

[[nodiscard]] CanonicalValue remove_member(const CanonicalValue &object_value,
                                           std::string_view member_name) {
  CanonicalValue::Object object = object_value.as_object();
  const auto iterator = std::find_if(object.begin(), object.end(),
                                     [member_name](const auto &member) {
                                       return member.first == member_name;
                                     });
  EXPECT_NE(iterator, object.end());
  if (iterator != object.end()) {
    object.erase(iterator);
  }
  return CanonicalValue(std::move(object));
}

[[nodiscard]] CanonicalValue mutate_first_array_record(
    const CanonicalValue &root, std::string_view table_name,
    std::string_view revision_name, std::string replacement) {
  const CanonicalValue *table = root.find_object_member(table_name);
  EXPECT_NE(table, nullptr);
  CanonicalValue::Array rows =
      std::get<CanonicalValue::Array>(table->storage());
  EXPECT_FALSE(rows.empty());
  if (!rows.empty()) {
    rows.front() = replace_member(rows.front(), revision_name,
                                  CanonicalValue(std::move(replacement)));
  }
  return replace_member(root, table_name, CanonicalValue(std::move(rows)));
}

[[nodiscard]] std::string
independent_deployment_identity(const CanonicalValue &normalized_root) {
  CanonicalValue::Object payload;
  bool found_own_field = false;
  for (const auto &[name, value] : normalized_root.as_object()) {
    if (name == "deployment_revision") {
      found_own_field = true;
      continue;
    }
    payload.emplace_back(name, value);
  }
  EXPECT_TRUE(found_own_field);

  std::string preimage{"manyforge.content-identity.v1"};
  preimage.push_back('\0');
  preimage.append("deployment-revision");
  preimage.push_back('\0');
  preimage.append("manyforge.deployment.v1");
  preimage.push_back('\0');
  preimage.append(canonical_json(CanonicalValue(std::move(payload))));
  return sha256_digest(preimage);
}

struct CatalogFixture final {
  std::string_view kind;
  std::string_view id;
  std::string_view family;
};

constexpr std::array<CatalogFixture, 9> kAllCatalogKinds{{
    {"model_asset", "model", "manyforge.model_asset.v1"},
    {"runtime_profile", "runtime", "manyforge.runtime_profile.v1"},
    {"component_type", "component", "manyforge.component_type.v1"},
    {"control_interface_contract", "contract",
     "manyforge.control_interface_contract.v1"},
    {"controller_topology", "topology", "manyforge.controller_topology.v1"},
    {"provider_manifest", "provider", "manyforge.provider_manifest.v1"},
    {"command_schema", "command", "manyforge.command_schema.v1"},
    {"capability_definition", "capability",
     "manyforge.capability_definition.v1"},
    {"stop_evidence_policy", "stop", "manyforge.stop_evidence_policy.v2"},
}};

void expect_compute_error(std::string authored,
                          std::string_view expected_fragment) {
  try {
    (void)produce(authored);
    FAIL() << "expected DeploymentArtifactCodecError";
  } catch (const DeploymentArtifactCodecError &error) {
    EXPECT_NE(std::string_view(error.what()).find(expected_fragment),
              std::string_view::npos)
        << error.what();
  }
}

void expect_verify_error(const CanonicalValue &authored,
                         std::string_view expected_fragment) {
  try {
    (void)verify(authored);
    FAIL() << "expected DeploymentArtifactCodecError";
  } catch (const DeploymentArtifactCodecError &error) {
    EXPECT_NE(std::string_view(error.what()).find(expected_fragment),
              std::string_view::npos)
        << error.what();
  }
}

/// Run `call` and assert it refuses with one typed error of `code`.
template <typename Call>
void ExpectTypedError(Call call, std::string_view code) {
  try {
    call();
    ADD_FAILURE() << "accepted; expected a refusal with " << code;
  } catch (const manyforge::core::TypedError &error) {
    EXPECT_EQ(error.code(), std::string(code));
  }
}

/// Run `call` and assert it refuses with one typed problem at `path` of `kind`.
template <typename Call>
void ExpectProblem(Call call, std::string_view path, const core::ProblemKind kind) {
  try {
    call();
    ADD_FAILURE() << "accepted; expected a problem at " << path;
  } catch (const manyforge::core::ProblemError &error) {
    EXPECT_EQ(error.problem().path, std::string(path));
    EXPECT_EQ(error.problem().problem, kind) << error.what();
  }
}

TEST(DeploymentArtifactCodec,
     CanonicalEmptyProducerAndVerifierPreserveOneExactIdentityRoot) {
  const auto produced = produce(document());
  EXPECT_EQ(produced.cell_id().value(), "cell_a");
  EXPECT_TRUE(produced.catalog_records().empty());
  EXPECT_FALSE(produced.assistant_was_present());
  EXPECT_EQ(produced.graph().graph().cell_id.value(), "cell_a");
  EXPECT_TRUE(produced.graph().graph().runtime_units.empty());
  EXPECT_EQ(
      produced.deployment_revision().value(),
      independent_deployment_identity(produced.normalized_authored_root()));

  const auto verified = verify(produced.normalized_authored_root());
  EXPECT_EQ(verified.deployment_revision(), produced.deployment_revision());
  EXPECT_EQ(verified.graph().graph().graph_revision,
            produced.graph().graph().graph_revision);
  EXPECT_EQ(verified.normalized_authored_root(),
            produced.normalized_authored_root());
  EXPECT_EQ(verified.normalized_authored_graph(),
            produced.normalized_authored_graph());

  const auto source_copy = produced;
  const auto destination = source_copy;
  EXPECT_EQ(&source_copy.normalized_authored_root(),
            &destination.normalized_authored_root());
  EXPECT_EQ(&source_copy.graph(), &destination.graph());
  EXPECT_EQ(&source_copy.applicability_inputs(),
            &destination.applicability_inputs());
  EXPECT_EQ(&source_copy.catalog_records(), &destination.catalog_records());
  EXPECT_EQ(source_copy.normalized_authored_root(),
            destination.normalized_authored_root());
  EXPECT_EQ(
      verify(source_copy.normalized_authored_root()).deployment_revision(),
      source_copy.deployment_revision());
}

TEST(DeploymentArtifactCodec,
     AuthoringEntrypointComputesAndThenVerifiesOneCanonicalDraft) {
  const auto compiled = compile_deployment_draft(document());
  EXPECT_TRUE(is_sha256_digest(compiled.deployment_revision));
  EXPECT_TRUE(is_sha256_digest(compiled.graph_revision));

  const auto verified = verify_deployment_draft(compiled.canonical_json);
  EXPECT_EQ(verified.canonical_json, compiled.canonical_json);
  EXPECT_EQ(verified.deployment_revision, compiled.deployment_revision);
  EXPECT_EQ(verified.graph_revision, compiled.graph_revision);

  EXPECT_THROW((void)verify_deployment_draft(document()),
               DeploymentArtifactCodecError);
}

TEST(DeploymentArtifactCodec,
     IdentityUsesTheDomainSeparatedExactDeploymentPreimage) {
  const auto produced =
      produce(document(empty_graph(), "[]", "{\"records\":[]}",
                       ",\"assistant\":{}"));
  EXPECT_EQ(
      produced.deployment_revision().value(),
      independent_deployment_identity(produced.normalized_authored_root()));
  EXPECT_EQ(produced.deployment_revision().value(),
            "sha256:"
            "4f3026507d38a4a90fa356fa932b027afb1ba68457e41c67ebd29884358e1868");
}

TEST(DeploymentArtifactCodec,
     DetachedProofOwnsTheCompleteParsedDeploymentAndNestedProofs) {
  const auto detached = [] {
    std::string authored =
        document(empty_graph(), "[]", "{\"records\":[]}",
                 ",\"external_resources\":[],\"assistant\":{}");
    const auto parsed = parse_strict_json_model_yaml(authored);
    return compute_deployment_artifact_revision(
        parsed, std::span<const QualifiedRuntimeProfile>{});
  }();
  const auto copied = detached;

  EXPECT_TRUE(detached.assistant_was_present());
  EXPECT_TRUE(detached.applicability_inputs().external_resources_was_present());
  EXPECT_EQ(&detached.normalized_authored_root(),
            &copied.normalized_authored_root());
  EXPECT_EQ(&detached.graph(), &copied.graph());
  EXPECT_EQ(verify(detached.normalized_authored_root()).deployment_revision(),
            detached.deployment_revision());
}

TEST(DeploymentArtifactCodec, PreservesEveryQualifiedOptionalPresenceState) {
  const std::array<std::string, 7> optional_members{{
      "",
      ",\"site_overlay_ref\":null",
      ",\"site_overlay_ref\":{\"site_overlay_id\":\"plant\","
      "\"site_overlay_revision\":\"" +
          std::string(kZeroDigest) + "\",\"non_secret_digest\":\"" +
          std::string(kOneDigest) + "\"}",
      ",\"external_resources\":[]",
      ",\"assistant\":{}",
      ",\"site_overlay_ref\":null,\"external_resources\":[],"
      "\"assistant\":{}",
      ",\"site_overlay_ref\":{\"site_overlay_id\":\"plant\","
      "\"site_overlay_revision\":\"" +
          std::string(kZeroDigest) + "\",\"non_secret_digest\":\"" +
          std::string(kOneDigest) +
          "\"},\"external_resources\":[{"
          "\"external_resource_alias\":\"endpoint\","
          "\"resource_kind\":\"service_endpoint\","
          "\"provider_instance_id\":\"provider\","
          "\"provider_manifest_id\":\"provider_manifest\","
          "\"provider_manifest_revision\":\"" +
          std::string(kOneDigest) +
          "\",\"endpoint_role_id\":\"service\","
          "\"site_overlay_value_ref\":\"resources.endpoint\"}]",
  }};

  std::set<std::string> revisions;
  std::optional<core::DeploymentRevision> baseline_revision;
  for (const auto &optional : optional_members) {
    SCOPED_TRACE(optional);
    const auto authored_document =
        document(empty_graph(), "[]", "{\"records\":[]}", optional);
    const auto authored = parse_strict_json_model_yaml(authored_document);
    const auto produced = produce(authored_document);
    const auto verified = verify(produced.normalized_authored_root());
    EXPECT_EQ(verified.normalized_authored_root(),
              produced.normalized_authored_root());
    EXPECT_EQ(verified.assistant_was_present(),
              optional.find("\"assistant\"") != std::string::npos);
    EXPECT_EQ(verified.applicability_inputs().external_resources_was_present(),
              optional.find("\"external_resources\"") != std::string::npos);

    for (const std::string_view member :
         {"site_overlay_ref", "external_resources", "assistant"}) {
      const CanonicalValue *expected =
          authored.root().find_object_member(member);
      const CanonicalValue *actual =
          produced.normalized_authored_root().find_object_member(member);
      ASSERT_EQ(actual == nullptr, expected == nullptr) << member;
      if (expected != nullptr) {
        EXPECT_EQ(*actual, *expected) << member;
      }
    }

    EXPECT_TRUE(
        revisions.insert(produced.deployment_revision().value()).second);
    if (!baseline_revision.has_value()) {
      baseline_revision = produced.deployment_revision();
    } else {
      CanonicalValue stale = replace_member(
          produced.normalized_authored_root(), "deployment_revision",
          CanonicalValue(baseline_revision->value()));
      expect_verify_error(stale, "deployment_revision does not match");
    }
  }
  EXPECT_EQ(revisions.size(), optional_members.size());
}

TEST(DeploymentArtifactCodec,
     ClosesTopLevelGraphAndOptionalBlockShapesBeforeIdentity) {
  const CanonicalValue missing_cell =
      remove_member(parse_strict_json_model_yaml(document()).root(), "cell_id");
  expect_compute_error(canonical_json(missing_cell),
                       "missing required field 'cell_id'");
  expect_compute_error(
      document(empty_graph(), "[]", "{\"records\":[]}", ",\"unknown\":{}"),
      "unknown field 'unknown'");
  expect_compute_error(
      document("{\"runtime_units\":[],\"model_instances\":[],"
               "\"controllable_components\":[],\"control_domains\":[],"
               "\"control_bindings\":[]}"),
      "missing required field 'component_attachments'");
  expect_compute_error(
      document("{\"runtime_units\":[],\"model_instances\":[],"
               "\"controllable_components\":[],\"control_domains\":[],"
               "\"control_bindings\":[],\"component_attachments\":[],"
               "\"extra\":[]}"),
      "unknown field 'extra'");
  expect_compute_error(document(empty_graph(), "[]", "{\"records\":[]}",
                                ",\"description\":\"Description\""),
                       "unknown field 'description'");
  expect_compute_error(
      document(empty_graph(), "[]", "{\"records\":[]}", ",\"assistant\":[]"),
      "$.assistant: expected object");
  expect_compute_error(document(empty_graph(), "[]", "{\"records\":[]}",
                                ",\"assistant\":{\"enabled\":false}"),
                       "$.assistant: unknown field 'enabled'");
  expect_compute_error(
      document(empty_graph(), "[]", "{\"records\":[]}", ",\"policies\":{}"),
      "missing required field 'retained_policy_records'");
  // OD-643: the compatibility labels are no longer part of a Deployment.
  expect_compute_error(document(empty_graph(), "[]", "{\"records\":[]}",
                                ",\"compatibility\":{"
                                "\"provides\":[],\"tags\":[]}"),
                       "unknown field 'compatibility'");
}

TEST(DeploymentArtifactCodec,
     ProducerMintsAndVerifierIndependentlyChecksNestedGraphRevisions) {
  const auto produced = produce(document(control_domain_graph()));
  ASSERT_EQ(produced.graph().graph().control_domains.size(), 1U);
  EXPECT_NE(produced.graph()
                .graph()
                .control_domains.front()
                .control_domain_revision.value(),
            kZeroDigest);

  const CanonicalValue *graph =
      produced.normalized_authored_root().find_object_member("graph");
  ASSERT_NE(graph, nullptr);
  CanonicalValue stale_graph = mutate_first_array_record(
      *graph, "control_domains", "control_domain_revision",
      std::string(kZeroDigest));
  CanonicalValue stale_root = replace_member(
      produced.normalized_authored_root(), "graph", std::move(stale_graph));
  expect_verify_error(stale_root, "graph-owned nested revision");
}

TEST(DeploymentArtifactCodec,
     ProducerMintsAndVerifierIndependentlyChecksProviderBindingRevisions) {
  const auto produced = produce(
      document(empty_graph(), std::string("[") + provider_binding() + "]"));
  ASSERT_EQ(produced.applicability_inputs()
                .value()
                .capability_provider_bindings.size(),
            1U);
  EXPECT_NE(produced.applicability_inputs()
                .value()
                .capability_provider_bindings.front()
                .capability_provider_binding_revision.value(),
            kZeroDigest);

  CanonicalValue stale_root = mutate_first_array_record(
      produced.normalized_authored_root(), "capability_provider_bindings",
      "capability_provider_binding_revision", std::string(kZeroDigest));
  expect_verify_error(stale_root,
                      "capability_provider_binding_revision does not match");
}

TEST(DeploymentArtifactCodec,
     VerifierRejectsStaleDeploymentRevisionAndCrossRootSplices) {
  const auto first = produce(document(control_domain_graph("domain_a"), "[]",
                                      "{\"records\":[]}", ",\"assistant\":{}"));
  const auto second = produce(document(control_domain_graph("domain_b"), "[]",
                                       "{\"records\":[]}", "", "cell_b"));

  CanonicalValue edited =
      remove_member(first.normalized_authored_root(), "assistant");
  expect_verify_error(edited, "deployment_revision does not match");

  const CanonicalValue *second_graph =
      second.normalized_authored_root().find_object_member("graph");
  ASSERT_NE(second_graph, nullptr);
  CanonicalValue cross_splice =
      replace_member(first.normalized_authored_root(), "graph", *second_graph);
  expect_verify_error(cross_splice, "deployment_revision does not match");
}

TEST(DeploymentArtifactCodec,
     RetainsAllNineQualifiedCatalogReferenceVariants) {
  constexpr std::array<std::size_t, 9> kQualifiedIndices{
      0U, 1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U};
  std::string records;
  for (const std::size_t index : kQualifiedIndices) {
    const auto &row = kAllCatalogKinds[index];
    if (!records.empty()) {
      records.push_back(',');
    }
    const char digit = "123456789a"[index];
    records += "{\"record_kind\":\"" + std::string(row.kind) +
               "\",\"record_id\":\"" + std::string(row.id) +
               "\",\"record_revision\":\"sha256:" + std::string(64U, digit) +
               "\",\"schema_id\":\"" + std::string(row.family) +
               "\",\"schema_revision\":\"sha256:" + std::string(64U, digit) +
               "\",\"content_digest\":\"sha256:" + std::string(64U, digit) +
               "\",\"content_addressed_store_key\":\"catalog/" +
               std::string(row.id) + "\"}";
  }
  const auto produced =
      produce(document(empty_graph(), "[]", "{\"records\":[" + records + "]}"));
  ASSERT_EQ(produced.catalog_records().size(), kQualifiedIndices.size());
  for (const std::size_t index : kQualifiedIndices) {
    const auto &expected = kAllCatalogKinds[index];
    const auto found = std::find_if(
        produced.catalog_records().begin(), produced.catalog_records().end(),
        [&expected](const core::CatalogRecordRefDTO &actual) {
          return core::to_string(core::catalog_record_kind(actual)) ==
                     expected.kind &&
                 core::catalog_record_id_value(actual) == expected.id;
        });
    EXPECT_NE(found, produced.catalog_records().end());
  }
  EXPECT_EQ(verify(produced.normalized_authored_root()).catalog_records(),
            produced.catalog_records());
}

TEST(DeploymentArtifactCodec,
     RejectsAggregateNormalizedEnvelopeExpansionBeforeIdentityOnBothPaths) {
  const std::string authored = aggregate_expanding_yaml_document();
  ASSERT_LT(authored.size(), kMaxArtifactEncodedBytes);
  const auto expect_envelope_budget_rejection = [](auto &&operation) {
    try {
      (void)operation();
      FAIL() << "expected DeploymentArtifactCodecError";
    } catch (const DeploymentArtifactCodecError &error) {
      const std::string_view message(error.what());
      // The envelope boundary carries the inner typed problem as its text.
      EXPECT_NE(message.find(
                    R"(deployment envelope: {"path":"canonical_value.members[)"),
                std::string_view::npos)
          << message;
      EXPECT_NE(message.find(R"("problem":"too_large")"), std::string_view::npos)
          << message;
      EXPECT_EQ(message.find("deployment_revision does not match"),
                std::string_view::npos)
          << message;
    }
  };

  expect_envelope_budget_rejection([&] { return produce(authored); });
  expect_envelope_budget_rejection([&] {
    return verify_deployment_artifact_revision(
        parse_strict_json_model_yaml(authored),
        std::span<const QualifiedRuntimeProfile>{});
  });
}

} // namespace
} // namespace manyforge::deployment

namespace manyforge::deployment {
namespace {

// Rewrite authored input before normal nested/outer revision computation.
CanonicalValue authored_gripper_field(const CanonicalValue &value,
                                      std::string_view field,
                                      const CanonicalValue &replacement,
                                      bool remove_field = false) {
  if (value.is_array()) {
    CanonicalValue::Array rows;
    for (const auto &row : value.as_array())
      rows.push_back(authored_gripper_field(row, field, replacement, remove_field));
    return CanonicalValue(std::move(rows));
  }
  if (!value.is_object()) return value;
  const bool gripper_row = value.find_object_member("actuation_kind") != nullptr &&
                           value.find_object_member("command_target_id") != nullptr;
  CanonicalValue::Object fields;
  for (const auto &[name, item] : value.as_object()) {
    if (gripper_row && name == field && remove_field) continue;
    fields.emplace_back(name, gripper_row && name == field
                                 ? replacement
                                 : authored_gripper_field(item, field, replacement, remove_field));
  }
  return CanonicalValue(std::move(fields));
}

TEST(DeploymentArtifactCodec, OnlyPositionGrippersGainTheSystemGraspLevel) {
  for (const std::string_view kind : {"pneumatic", "position_commanded"}) {
    const auto fixture = test::make_lite_gripper_only_retention_fixture({}, kind);
    auto graph = fixture.qualified.deployment().graph().graph();
    const auto binding = std::find_if(graph.control_bindings.begin(), graph.control_bindings.end(),
        [](const auto &b) { return b.capability_id.value() == kGripperCommandCapabilityId; });
    ASSERT_NE(binding, graph.control_bindings.end());
    const auto compiled = ResolveCompiledIoSignalCatalog(graph);
    ASSERT_TRUE(compiled.ok());
    const auto count = [&](std::string_view role) {
      return std::count_if(compiled.value().begin(), compiled.value().end(), [&](const auto &r) {
        return r.provider.profile == kSystemCarriedObjectProfile && r.resource_role_id.value() == role;
      });
    };
    EXPECT_EQ(count(kCarriedObjectLostResourceRole), 1);
    EXPECT_EQ(count(kWorkpieceGraspedResourceRole), kind == "position_commanded" ? 1 : 0);
    if (kind != "pneumatic") continue;
    const std::string name(kWorkpieceGraspedResourceRole);
    core::JsonObjectDTO sensor{
      {"controllable_component_id", core::JsonValueDTO{binding->controllable_component_id.value()}},
      {"command_target_id", core::JsonValueDTO{binding->command_target_id.value()}},
      {"resource_role_id", core::JsonValueDTO{name}},
      {"signal_name", core::JsonValueDTO{name}},
      {"source_id", core::JsonValueDTO{std::string("sensor.source")}},
      {"value_type", core::JsonValueDTO{std::string("bool")}},
      {"direction", core::JsonValueDTO{std::string("input")}},
      {"update_mode", core::JsonValueDTO{std::string("change_only")}},
      {"transition_capability", core::JsonValueDTO{std::string("sampled_only")}},
      {"freshness",
       core::JsonValueDTO{
           core::JsonObjectDTO{{"mode", core::JsonValueDTO{std::string("provider_validity")}}}}},
      {"provider",
       core::JsonValueDTO{core::JsonObjectDTO{{"profile", core::JsonValueDTO{std::string("mock")}},
                           {"initial_value", core::JsonValueDTO{false}},
                           {"ingress_depth", core::JsonValueDTO{4.0}}}}}};
    graph.runtime_units.front().configuration["io_signals"] =
        core::JsonValueDTO{core::JsonValueDTO::Array{core::JsonValueDTO{std::move(sensor)}}};
    EXPECT_TRUE(ResolveCompiledIoSignalCatalog(graph).ok());
  }
}

TEST(DeploymentArtifactCodec, RosGripperDwellPreservesDraftAndRetainedBoundaries) {
  for (const std::string_view kind : {"pneumatic", "position_commanded"}) {
    const auto fixture = test::make_lite_gripper_only_retention_fixture({}, kind);
    const auto &source = fixture.qualified.deployment().normalized_authored_root();
    for (const double duration : {0.0, 0.5, 60.0, -0.1, 60.1}) {
      SCOPED_TRACE(std::string(kind) + ":" + std::to_string(duration));
      const auto authored = authored_gripper_field(
          source, "command_duration_s", CanonicalValue(duration));
      const bool accepted = duration >= 0.0 && duration <= 60.0 &&
                            (kind == "pneumatic" || duration > 0.0);
      if (!accepted) {
        EXPECT_THROW((void)compile_deployment_draft(canonical_json(authored)),
                     DeploymentArtifactCodecError);
        EXPECT_THROW((void)verify_deployment_draft(canonical_json(authored)),
                     DeploymentArtifactCodecError);
        continue;
      }
      const auto compiled = compile_deployment_draft(canonical_json(authored));
      const auto verified = verify_deployment_draft(compiled.canonical_json);
      EXPECT_EQ(verified.canonical_json, compiled.canonical_json);
      EXPECT_EQ(verified.deployment_revision, compiled.deployment_revision);
      auto rows = std::get<core::JsonValueDTO::Array>(
          fixture.qualified.deployment().graph().graph().runtime_units.front()
              .configuration.at("gripper_target_configurations").value);
      ASSERT_EQ(rows.size(), 1U);
      auto &fields = std::get<core::JsonObjectDTO>(rows.front().value);
      fields.at("command_duration_s").value = duration;
      const auto decoded = detail::decode_ros2_control_execution_gripper_target_configurations(rows);
      ASSERT_EQ(decoded.size(), 1U);
      EXPECT_EQ(decoded.front().actuation_kind, kind);
      EXPECT_DOUBLE_EQ(decoded.front().command_duration_s, duration);
    }
    // This was permitted by Draft schema validation already. The narrow dwell
    // hook must not import the strict retained row's nonempty-description rule.
    const auto empty_description = authored_gripper_field(
        source, "description", CanonicalValue(""));
    EXPECT_NO_THROW((void)compile_deployment_draft(canonical_json(empty_description)));
  }
  for (const double duration : {std::numeric_limits<double>::quiet_NaN(),
                                std::numeric_limits<double>::infinity(),
                                -std::numeric_limits<double>::infinity()}) {
    EXPECT_FALSE(detail::execution_gripper_command_duration_is_valid("pneumatic", duration));
    EXPECT_FALSE(detail::execution_gripper_command_duration_is_valid("position_commanded", duration));
  }
  EXPECT_FALSE(detail::execution_gripper_command_duration_is_valid("unknown", 0.5));
}

TEST(DeploymentArtifactCodec, RosGripperOutputChoiceIsExplicitAndPositionAlwaysCommanded) {
  for (const std::string_view kind : {"pneumatic", "position_commanded"}) {
    const auto fixture = test::make_lite_gripper_only_retention_fixture({}, kind);
    const auto &source = fixture.qualified.deployment().normalized_authored_root();
    for (const std::string_view mode : {"commanded", "none", "unknown"}) {
      SCOPED_TRACE(std::string(kind) + ":" + std::string(mode));
      const auto authored = authored_gripper_field(source, "output_mode", CanonicalValue(std::string(mode)));
      auto rows = std::get<core::JsonValueDTO::Array>(
          fixture.qualified.deployment().graph().graph().runtime_units.front()
              .configuration.at("gripper_target_configurations").value);
      std::get<core::JsonObjectDTO>(rows.front().value).at("output_mode").value = std::string(mode);
      const bool accepted = mode == "commanded" || (kind == "pneumatic" && mode == "none");
      if (!accepted) {
        EXPECT_THROW((void)compile_deployment_draft(canonical_json(authored)), DeploymentArtifactCodecError);
        EXPECT_THROW((void)verify_deployment_draft(canonical_json(authored)), DeploymentArtifactCodecError);
        ExpectProblem(
            [&] { (void)detail::decode_ros2_control_execution_gripper_target_configurations(rows); },
            "gripper_target_configurations[0].output_mode", core::ProblemKind::invalid_value);
        continue;
      }
      const auto compiled = compile_deployment_draft(canonical_json(authored));
      EXPECT_EQ(verify_deployment_draft(compiled.canonical_json).canonical_json, compiled.canonical_json);
      if (mode == "none") {
        EXPECT_NE(compiled.graph_revision, fixture.qualified.deployment().graph().graph().graph_revision.value());
        EXPECT_NE(compiled.deployment_revision, fixture.qualified.deployment().deployment_revision().value());
      }
      const auto decoded = detail::decode_ros2_control_execution_gripper_target_configurations(rows);
      ASSERT_EQ(decoded.size(), 1U);
      EXPECT_EQ(decoded.front().output_mode, mode == "none" ? core::GripperOutputMode::kNone
                                                            : core::GripperOutputMode::kCommanded);
    }
    const auto missing = authored_gripper_field(source, "output_mode", CanonicalValue(), true);
    EXPECT_THROW((void)compile_deployment_draft(canonical_json(missing)), DeploymentArtifactCodecError);
    EXPECT_THROW((void)verify_deployment_draft(canonical_json(missing)), DeploymentArtifactCodecError);
    auto common = std::get<core::JsonValueDTO::Array>(
        fixture.qualified.deployment().graph().graph().runtime_units.front()
            .configuration.at("gripper_target_configurations").value);
    std::get<core::JsonObjectDTO>(common.front().value).erase("output_mode");
    ExpectProblem(
        [&] { (void)detail::decode_ros2_control_execution_gripper_target_configurations(common); },
        "gripper_target_configurations[0].output_mode", core::ProblemKind::missing);
    // Archival data still has exactly its twelve fields; no ROS output default
    // or live Native admission is restored by its common pure extraction.
    EXPECT_NO_THROW((void)detail::decode_execution_gripper_target_configurations(
        common, "ros2_control runtime configuration"));
  }
  for (const double dwell : {0.0, 0.25}) {
    const auto fixture = test::make_lite_gripper_only_retention_fixture({}, "pneumatic", dwell, "none");
    const auto &unit = fixture.qualified.deployment().graph().graph().runtime_units.front();
    const auto rows = std::get<core::JsonValueDTO::Array>(unit.configuration.at("gripper_target_configurations").value);
    const auto decoded = detail::decode_ros2_control_execution_gripper_target_configurations(rows);
    ASSERT_EQ(decoded.size(), 1U);
    EXPECT_EQ(decoded.front().output_mode, core::GripperOutputMode::kNone);
    EXPECT_DOUBLE_EQ(decoded.front().command_duration_s, dwell);
    EXPECT_EQ(decoded.front().actuation_kind, "pneumatic");
    EXPECT_TRUE(fixture.qualified.deployment().graph().graph().control_bindings.size() == 1U);
    EXPECT_TRUE(std::get<core::JsonValueDTO::Array>(unit.configuration.at("motion_target_limits").value).empty());
  }
}

TEST(DeploymentArtifactCodec, PneumaticIoResolvesTypedSignalsAndRejectsInvalidMappings) {
  const auto fixture = test::make_lite_gripper_only_retention_fixture({}, "pneumatic");
  const auto &unit = fixture.qualified.deployment().graph().graph().runtime_units.front();
  auto rows = std::get<core::JsonValueDTO::Array>(
      unit.configuration.at("gripper_target_configurations").value);
  ASSERT_EQ(rows.size(), 1U);
  auto &fields = std::get<core::JsonObjectDTO>(rows.front().value);
  const auto signal = [](std::string component, std::string name) {
    return core::JsonValueDTO{core::JsonObjectDTO{
        {"controllable_component_id", core::JsonValueDTO{std::move(component)}},
        {"signal_name", core::JsonValueDTO{std::move(name)}}}};
  };
  const auto output = [&](std::string component, std::string name, bool open, bool close) {
    return core::JsonValueDTO{core::JsonObjectDTO{
        {"signal", signal(std::move(component), std::move(name))},
        {"open_value", core::JsonValueDTO{open}},
        {"close_value", core::JsonValueDTO{close}}}};
  };
  fields.emplace("pneumatic_io", core::JsonValueDTO{core::JsonObjectDTO{
      {"outputs", core::JsonValueDTO{core::JsonValueDTO::Array{
          output("valve_io", "close_valve", false, true),
          output("valve_io", "open_valve", true, false)}}},
      {"inputs", core::JsonValueDTO{core::JsonObjectDTO{
          {"workpiece_grasped", core::JsonValueDTO{core::JsonObjectDTO{
              {"signal", signal("sensor_io", "workpiece")}}}}}}}}});

  const auto decoded = detail::decode_ros2_control_execution_gripper_target_configurations(rows);
  ASSERT_EQ(decoded.size(), 1U);
  ASSERT_TRUE(decoded.front().pneumatic_io.has_value());
  const auto &io = *decoded.front().pneumatic_io;
  ASSERT_EQ(io.outputs.size(), 2U);
  EXPECT_EQ(io.outputs[0].signal.controllable_component_id.value(), "valve_io");
  EXPECT_EQ(io.outputs[0].signal.name, "close_valve");
  EXPECT_FALSE(io.outputs[0].open_value);
  EXPECT_TRUE(io.outputs[0].close_value);
  EXPECT_EQ(io.outputs[1].signal.name, "open_valve");
  ASSERT_EQ(io.inputs.size(), 1U);
  EXPECT_EQ(io.inputs.at("workpiece_grasped").controllable_component_id.value(), "sensor_io");
  EXPECT_EQ(io.inputs.at("workpiece_grasped").name, "workpiece");

  auto invalid = rows;
  auto &invalid_fields = std::get<core::JsonObjectDTO>(invalid.front().value);
  invalid_fields.at("output_mode").value = std::string("none");
  ExpectProblem(
      [&] { (void)detail::decode_ros2_control_execution_gripper_target_configurations(invalid); },
      "gripper_target_configurations[0].pneumatic_io", core::ProblemKind::not_allowed);
  invalid = rows;
  auto &io_fields = std::get<core::JsonObjectDTO>(
      std::get<core::JsonObjectDTO>(invalid.front().value).at("pneumatic_io").value);
  auto &outputs = std::get<core::JsonValueDTO::Array>(io_fields.at("outputs").value);
  outputs[1] = outputs[0];
  ExpectProblem(
      [&] { (void)detail::decode_ros2_control_execution_gripper_target_configurations(invalid); },
      "gripper_target_configurations[0].pneumatic_io.outputs[1].signal",
      core::ProblemKind::duplicate);
  invalid = rows;
  auto &unknown_io = std::get<core::JsonObjectDTO>(
      std::get<core::JsonObjectDTO>(invalid.front().value).at("pneumatic_io").value);
  auto &inputs = std::get<core::JsonObjectDTO>(unknown_io.at("inputs").value);
  inputs.emplace("other", inputs.at("workpiece_grasped"));
  ExpectProblem(
      [&] { (void)detail::decode_ros2_control_execution_gripper_target_configurations(invalid); },
      "gripper_target_configurations[0].pneumatic_io.inputs.other",
      core::ProblemKind::unknown_member);
  // A second row repeating the first's target: the later row.
  invalid = rows;
  invalid.push_back(rows.front());
  ExpectProblem(
      [&] { (void)detail::decode_ros2_control_execution_gripper_target_configurations(invalid); },
      "gripper_target_configurations[1]", core::ProblemKind::duplicate);
}

TEST(DeploymentArtifactCodec, GraspConfirmationIsOptInAndNeedsItsEvidenceSource) {
  const auto rows_of = [](std::string_view kind) {
    const auto fixture =
        test::make_lite_gripper_only_retention_fixture({}, kind);
    return std::get<core::JsonValueDTO::Array>(
        fixture.qualified.deployment().graph().graph().runtime_units.front()
            .configuration.at("gripper_target_configurations").value);
  };
  const auto with = [](core::JsonValueDTO::Array rows, core::JsonObjectDTO grasp) {
    std::get<core::JsonObjectDTO>(rows.front().value)
        .emplace("grasp_confirmation", core::JsonValueDTO{std::move(grasp)});
    return rows;
  };
  const auto window = [](double low, double high) {
    return core::JsonValueDTO{core::JsonObjectDTO{
        {"min_position", core::JsonValueDTO{low}}, {"max_position", core::JsonValueDTO{high}}}};
  };
  const auto decode = [](const core::JsonValueDTO::Array &rows) {
    return detail::decode_ros2_control_execution_gripper_target_configurations(rows);
  };

  // Default: absent, so today's unconfirmed Close is unchanged.
  for (const std::string_view kind : {"pneumatic", "position_commanded"})
    EXPECT_FALSE(decode(rows_of(kind)).front().grasp_confirmation.has_value());

  // Position: the stall window is the evidence source.
  const auto position = rows_of("position_commanded");
  const auto required = decode(with(position, {
      {"policy", core::JsonValueDTO{std::string("required")}},
      {"stall_window", window(0.001, 0.02)}}));
  ASSERT_TRUE(required.front().grasp_confirmation.has_value());
  EXPECT_TRUE(required.front().grasp_confirmation->required);
  ASSERT_TRUE(required.front().grasp_confirmation->stall_window.has_value());
  EXPECT_DOUBLE_EQ(required.front().grasp_confirmation->stall_window->min_position, 0.001);
  EXPECT_DOUBLE_EQ(required.front().grasp_confirmation->stall_window->max_position, 0.02);
  const auto not_required = decode(with(position, {
      {"policy", core::JsonValueDTO{std::string("not_required")}}}));
  EXPECT_FALSE(not_required.front().grasp_confirmation->required);
  ExpectTypedError([&] { (void)decode(with(position, {{"policy", core::JsonValueDTO{std::string("required")}}})); },
                "grasp_confirmation_source_missing");
  ExpectTypedError([&] { (void)decode(with(position, {{"policy", core::JsonValueDTO{std::string("required")}},
                                            {"stall_window", window(0.02, 0.001)}})); },
                "grasp_confirmation_invalid");
  ExpectTypedError([&] { (void)decode(with(position, {{"policy", core::JsonValueDTO{std::string("always")}}})); },
                "grasp_confirmation_invalid");
  ExpectTypedError([&] { (void)decode(with(position, {{"policy", core::JsonValueDTO{std::string("required")}},
                                            {"stall_window", window(0.0, 0.01)},
                                            {"extra", core::JsonValueDTO{true}}})); },
                "grasp_confirmation_invalid");
  // The refusal names the row's target and the failing member.
  try {
    (void)decode(with(position, {{"policy", core::JsonValueDTO{std::string("always")}}}));
    ADD_FAILURE() << "an unknown grasp policy must refuse";
  } catch (const core::TypedError &error) {
    const auto *details =
        core::DetailsOf<manyforge::link::ErrorDetailsComponentReferenceT>(error.error());
    ASSERT_NE(details, nullptr);
    EXPECT_FALSE(details->component_id.empty());
    EXPECT_FALSE(details->command_target_id.empty());
    ASSERT_NE(details->problem, nullptr);
    EXPECT_EQ(details->problem->path, "grasp_confirmation.policy");
    EXPECT_EQ(details->problem->problem, core::ProblemKind::invalid_value);
  }

  // Pneumatic: the mapped workpiece_grasped input is the evidence source.
  auto pneumatic = rows_of("pneumatic");
  const auto required_pneumatic = core::JsonObjectDTO{
      {"policy", core::JsonValueDTO{std::string("required")}}};
  ExpectTypedError([&] { (void)decode(with(pneumatic, required_pneumatic)); },
                "grasp_confirmation_source_missing");
  const auto signal = [](std::string name) {
    return core::JsonValueDTO{core::JsonObjectDTO{
        {"controllable_component_id", core::JsonValueDTO{std::string("valve_io")}},
        {"signal_name", core::JsonValueDTO{std::move(name)}}}};
  };
  const auto io = [&](bool with_input) {
    core::JsonObjectDTO result{
        {"outputs", core::JsonValueDTO{core::JsonValueDTO::Array{core::JsonValueDTO{core::JsonObjectDTO{
            {"signal", signal("valve")}, {"open_value", core::JsonValueDTO{false}},
            {"close_value", core::JsonValueDTO{true}}}}}}}};
    if (with_input)
      result.emplace("inputs", core::JsonValueDTO{core::JsonObjectDTO{
          {"workpiece_grasped", core::JsonValueDTO{core::JsonObjectDTO{
              {"signal", signal("workpiece")}}}}}});
    return core::JsonValueDTO{std::move(result)};
  };
  auto unmapped = pneumatic;
  std::get<core::JsonObjectDTO>(unmapped.front().value).emplace("pneumatic_io", io(false));
  ExpectTypedError([&] { (void)decode(with(unmapped, required_pneumatic)); },
                "grasp_confirmation_source_missing");
  std::get<core::JsonObjectDTO>(pneumatic.front().value).emplace("pneumatic_io", io(true));
  const auto mapped = decode(with(pneumatic, required_pneumatic));
  ASSERT_TRUE(mapped.front().grasp_confirmation.has_value());
  EXPECT_TRUE(mapped.front().grasp_confirmation->required);
  EXPECT_FALSE(mapped.front().grasp_confirmation->stall_window.has_value());
  ExpectTypedError([&] { (void)decode(with(pneumatic, {{"policy", core::JsonValueDTO{std::string("required")}},
                                             {"stall_window", window(0.0, 0.01)}})); },
                "grasp_confirmation_invalid");
}

TEST(DeploymentArtifactCodec, StopFinishToleranceIsAnOptionalPositionGripperOverride) {
  const auto rows_of = [](std::string_view kind) {
    const auto fixture = test::make_lite_gripper_only_retention_fixture({}, kind);
    return std::get<core::JsonValueDTO::Array>(
        fixture.qualified.deployment().graph().graph().runtime_units.front()
            .configuration.at("gripper_target_configurations").value);
  };
  const auto with = [](core::JsonValueDTO::Array rows, core::JsonValueDTO value) {
    std::get<core::JsonObjectDTO>(rows.front().value)
        .emplace("stop_finish_tolerance", std::move(value));
    return rows;
  };
  const auto decode = [](const core::JsonValueDTO::Array &rows) {
    return detail::decode_ros2_control_execution_gripper_target_configurations(rows);
  };
  const auto position = rows_of("position_commanded");
  EXPECT_FALSE(decode(position).front().stop_finish_tolerance.has_value());
  EXPECT_DOUBLE_EQ(*decode(with(position, core::JsonValueDTO{0.02})).front().stop_finish_tolerance,
                   0.02);
  EXPECT_DOUBLE_EQ(*decode(with(position, core::JsonValueDTO{0.0})).front().stop_finish_tolerance,
                   0.0);
  ExpectProblem([&] { (void)decode(with(position, core::JsonValueDTO{-0.01})); },
                "gripper_target_configurations[0].stop_finish_tolerance",
                core::ProblemKind::out_of_range);
  ExpectProblem([&] { (void)decode(with(rows_of("pneumatic"), core::JsonValueDTO{0.02})); },
                "gripper_target_configurations[0].stop_finish_tolerance",
                core::ProblemKind::not_allowed);
}

// The authored ROS runtime configuration with its `component_streams` member
// replaced, or removed when no rows are given.
CanonicalValue authored_component_streams(const CanonicalValue &value,
                                          const std::optional<CanonicalValue> &rows) {
  if (value.is_array()) {
    CanonicalValue::Array result;
    for (const auto &row : value.as_array())
      result.push_back(authored_component_streams(row, rows));
    return CanonicalValue(std::move(result));
  }
  if (!value.is_object()) return value;
  const bool ros_configuration = value.find_object_member("controller_profiles") != nullptr;
  CanonicalValue::Object fields;
  for (const auto &[name, item] : value.as_object()) {
    if (ros_configuration && name == "component_streams") continue;
    fields.emplace_back(name, authored_component_streams(item, rows));
  }
  if (ros_configuration && rows.has_value()) fields.emplace_back("component_streams", *rows);
  return CanonicalValue(std::move(fields));
}

TEST(DeploymentArtifactCodec, RosComponentStreamsAreRequiredData) {
  const auto fixture = test::make_lite_gripper_only_retention_fixture({}, "pneumatic");
  const auto &source = fixture.qualified.deployment().normalized_authored_root();
  const auto &unit = fixture.qualified.deployment().graph().graph().runtime_units.front();
  const auto component = fixture.qualified.deployment().graph().graph()
                             .controllable_components.front().controllable_component_id.value();
  const auto row = [&](std::string_view stream, double budget_ns,
                       std::string_view owner = {}) {
    return CanonicalValue(CanonicalValue::Object{
        {"budget_ns", CanonicalValue(budget_ns)},
        {"controllable_component_id",
         CanonicalValue(owner.empty() ? component : std::string(owner))},
        {"stream_id", CanonicalValue(std::string(stream))},
    });
  };
  // A stream row has no severity or recovery any more.
  const auto with_field = [](CanonicalValue value, std::string name,
                             std::string text) {
    auto fields = value.as_object();
    fields.emplace_back(std::move(name), CanonicalValue(std::move(text)));
    return CanonicalValue(std::move(fields));
  };
  const auto rows = [](std::initializer_list<CanonicalValue> values) {
    return std::optional<CanonicalValue>(CanonicalValue(CanonicalValue::Array(values)));
  };
  const auto feedback = row("gripper_feedback", 1e9);
  const auto measured = row("measured_joints", 1e9);
  for (const double budget : {1e7, 2.5e8, 6e10}) {
    SCOPED_TRACE(std::to_string(budget));
    EXPECT_NO_THROW((void)compile_deployment_draft(canonical_json(authored_component_streams(
        source, rows({row("gripper_feedback", budget), measured})))));
  }
  for (const auto &rejected : {
           std::optional<CanonicalValue>{},
           rows({measured}),
           rows({feedback}),
           rows({feedback, measured, row("measured_joints", 1e9, "foreign_robot")}),
           rows({row("gripper_feedback", 9999999.0), measured}),
           rows({row("gripper_feedback", 60000000001.0), measured}),
           rows({row("gripper_feedback", 1e9 + 0.5), measured}),
           rows({feedback, measured, row("poses", 1e9)}),
           rows({with_field(feedback, "severity", "fault"), measured}),
           rows({with_field(feedback, "recovery", "ack"), measured}),
       }) {
    SCOPED_TRACE(rejected.has_value() ? canonical_json(*rejected) : "absent");
    EXPECT_THROW((void)compile_deployment_draft(
                     canonical_json(authored_component_streams(source, rejected))),
                 DeploymentArtifactCodecError);
  }

  // The strict retained decoder: typed rows sorted by (component, stream).
  const auto decoded = detail::decode_ros2_control_execution_component_streams(unit.configuration);
  ASSERT_EQ(decoded.size(), 2U);
  EXPECT_EQ(decoded.front().controllable_component_id.value(), component);
  EXPECT_EQ(decoded.front().stream_id, "gripper_feedback");
  EXPECT_EQ(decoded.front().budget_ns, 1'000'000'000);
  EXPECT_EQ(decoded.back().stream_id, "measured_joints");
  const auto edited = [&](auto &&edit) {
    auto configuration = unit.configuration;
    edit(std::get<core::JsonValueDTO::Array>(configuration.at("component_streams").value));
    return configuration;
  };
  const auto field = [](core::JsonValueDTO &value, const std::string &name) -> core::JsonValueDTO & {
    return std::get<core::JsonObjectDTO>(value.value).at(name);
  };
  ExpectProblem([&] {
    (void)detail::decode_ros2_control_execution_component_streams(edited([](auto &streams) {
      std::get<core::JsonObjectDTO>(streams.front().value)
          .emplace("severity", core::JsonValueDTO{std::string("fault")});
    }));
  }, "component_streams[0]", core::ProblemKind::unknown_member);
  ExpectProblem([&] {
    (void)detail::decode_ros2_control_execution_component_streams(
        edited([&](auto &streams) { field(streams.front(), "budget_ns").value = 5e6; }));
  }, "component_streams[0].budget_ns", core::ProblemKind::out_of_range);
  ExpectProblem([&] {
    (void)detail::decode_ros2_control_execution_component_streams(
        edited([](auto &streams) { streams.push_back(streams.front()); }));
  }, "component_streams[2]", core::ProblemKind::duplicate);
  ExpectProblem([&] {
    (void)detail::decode_ros2_control_execution_component_streams(
        edited([](auto &streams) { streams.pop_back(); }));
  }, "component_streams[" + component + "/measured_joints]", core::ProblemKind::missing);
  auto absent = unit.configuration;
  absent.erase("component_streams");
  ExpectProblem([&] { (void)detail::decode_ros2_control_execution_component_streams(absent); },
                "component_streams[" + component + "/gripper_feedback]",
                core::ProblemKind::missing);

  // Only a Real pneumatic target can omit its nonexistent gripper feedback.
  auto real = unit.configuration;
  auto &profiles = std::get<core::JsonValueDTO::Array>(real.at("controller_profiles").value);
  ASSERT_EQ(profiles.size(), 1U);
  auto &profile = std::get<core::JsonObjectDTO>(profiles.front().value);
  profile.at("lane").value = std::string("real");
  auto &streams = std::get<core::JsonValueDTO::Array>(real.at("component_streams").value);
  std::erase_if(streams, [&](const auto &entry) {
    const auto &fields = std::get<core::JsonObjectDTO>(entry.value);
    return std::get<std::string>(fields.at("stream_id").value) == "gripper_feedback";
  });
  EXPECT_NO_THROW((void)detail::decode_ros2_control_execution_component_streams(real));
  auto position = real;
  auto &targets = std::get<core::JsonValueDTO::Array>(
      position.at("gripper_target_configurations").value);
  std::get<core::JsonObjectDTO>(targets.front().value).at("actuation_kind").value =
      std::string("position_commanded");
  ExpectProblem([&] { (void)detail::decode_ros2_control_execution_component_streams(position); },
                "component_streams[" + component + "/gripper_feedback]",
                core::ProblemKind::missing);
  auto missing_measured = real;
  missing_measured.erase("component_streams");
  ExpectProblem(
      [&] { (void)detail::decode_ros2_control_execution_component_streams(missing_measured); },
      "component_streams[" + component + "/measured_joints]", core::ProblemKind::missing);
  // A row no component needs: the undeclared row.
  auto foreign = real;
  std::get<core::JsonValueDTO::Array>(foreign.at("component_streams").value)
      .push_back(core::JsonValueDTO{core::JsonObjectDTO{
          {"budget_ns", core::JsonValueDTO{1e9}},
          {"controllable_component_id", core::JsonValueDTO{std::string("foreign_robot")}},
          {"stream_id", core::JsonValueDTO{std::string("measured_joints")}}}});
  ExpectProblem([&] { (void)detail::decode_ros2_control_execution_component_streams(foreign); },
                "component_streams[1]", core::ProblemKind::not_allowed);
}

TEST(DeploymentArtifactCodec, ControllerProfileStopLeadInAnchorDecodesBothValues) {
  EXPECT_EQ(detail::decode_ros2_control_stop_lead_in_anchor(std::nullopt), std::nullopt);
  EXPECT_EQ(detail::decode_ros2_control_stop_lead_in_anchor(std::string("commanded")),
            std::optional<core::StopLeadInAnchor>(core::StopLeadInAnchor::kCommanded));
  EXPECT_EQ(detail::decode_ros2_control_stop_lead_in_anchor(std::string("measured")),
            std::optional<core::StopLeadInAnchor>(core::StopLeadInAnchor::kMeasured));
  ExpectProblem([] {
    static_cast<void>(detail::decode_ros2_control_stop_lead_in_anchor(std::string("feedback")));
  }, "stop_lead_in_anchor", core::ProblemKind::unsupported);
}

TEST(DeploymentArtifactCodec, ControllerProfileTcpOffsetSyncIsOnUnlessFalse) {
  // Absent is on (TCP updates are sent to the robot's controller).
  EXPECT_TRUE(detail::decode_ros2_control_tcp_offset_sync(nullptr));
  const core::JsonValueDTO on{true};
  const core::JsonValueDTO off{false};
  EXPECT_TRUE(detail::decode_ros2_control_tcp_offset_sync(&on));
  EXPECT_FALSE(detail::decode_ros2_control_tcp_offset_sync(&off));
  const core::JsonValueDTO text{std::string("false")};
  ExpectProblem([&] { static_cast<void>(detail::decode_ros2_control_tcp_offset_sync(&text)); },
                "controller_tcp_offset_sync", core::ProblemKind::wrong_type);
}

TEST(DeploymentArtifactCodec, ComponentStreamOverridesNameGraphComponents) {
  const auto policies = [](std::string_view streams) {
    return std::string(
               ",\"policies\":{\"retained_policy_records\":[],"
               "\"stop_stage_parameters\":[],"
               "\"commissioned_stop_interfaces\":[]") +
           std::string(streams) + "}";
  };
  // An absent or empty table keeps the existing Deployment identity.
  const auto ordinary =
      produce(document(empty_graph(), "[]", "{\"records\":[]}", policies("")));
  const auto empty_table =
      produce(document(empty_graph(), "[]", "{\"records\":[]}",
                       policies(",\"component_streams\":[]")));
  EXPECT_EQ(empty_table.deployment_revision(), ordinary.deployment_revision());
  expect_compute_error(
      document(empty_graph(), "[]", "{\"records\":[]}",
               policies(R"(,"component_streams":[{"controllable_component_id":"octomap_1","stream_id":"map_updates","budget_ns":5}])")),
      "$.policies.component_streams[0].controllable_component_id");

  const auto fixture =
      test::make_lite_gripper_only_retention_fixture({}, "pneumatic");
  const auto &deployment = fixture.qualified.deployment();
  ASSERT_FALSE(deployment.graph().graph().controllable_components.empty());
  const auto &component = deployment.graph()
                              .graph()
                              .controllable_components.front()
                              .controllable_component_id;
  CanonicalValue::Object root = deployment.normalized_authored_root().as_object();
  const auto found =
      std::find_if(root.begin(), root.end(),
                   [](const auto &member) { return member.first == "policies"; });
  ASSERT_NE(found, root.end());
  auto fields = found->second.as_object();
  fields.emplace_back(
      "component_streams",
      CanonicalValue(CanonicalValue::Array{CanonicalValue(CanonicalValue::Object{
          {"controllable_component_id", CanonicalValue(component.value())},
          {"stream_id", CanonicalValue("measured_joints")},
          {"budget_ns", CanonicalValue(300000000.0)},
      })}));
  found->second = CanonicalValue(std::move(fields));
  const auto compiled =
      compile_deployment_draft(canonical_json(CanonicalValue(std::move(root))));
  EXPECT_NE(compiled.canonical_json.find("\"component_streams\""),
            std::string::npos);
  EXPECT_NE(compiled.deployment_revision,
            deployment.deployment_revision().value());
  const auto verified = verify_deployment_draft(compiled.canonical_json);
  EXPECT_EQ(verified.deployment_revision, compiled.deployment_revision);
}

} // namespace
} // namespace manyforge::deployment
