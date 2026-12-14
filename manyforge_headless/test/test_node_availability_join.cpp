// The node-availability join, the run-start check the Manager makes and
// Headless's node-environment read (S1.10). Ported from
// manyforge_headless_api/tests/test_app.py (node_environment rows).

#include "manyforge_headless/node_availability_join.hpp"

#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/typed_error.hpp>

#include <gtest/gtest.h>

#include <string>
#include <utility>

namespace manyforge::headless {
namespace {

using content_identity::CanonicalValue;
using Object = CanonicalValue::Object;
using Array = CanonicalValue::Array;

CanonicalValue Text(const std::string &text) { return CanonicalValue(text); }

const std::string kDigest = "sha256:" + std::string(64U, 'e');

CanonicalValue Row(const bool extra) {
  Object row{{"adapter_build_qualified", CanonicalValue(true)},
             {"authoring_available", CanonicalValue(true)},
             {"engine_id", Text("program_engine")},
             {"executable_package_id", Text("package")},
             {"implementation_id", Text("impl")},
             {"implementation_identity_resolved", CanonicalValue(true)},
             {"node_id", Text("wait.duration")},
             {"reasons", CanonicalValue(Array{})}};
  if (extra) row.emplace_back("execution_available", CanonicalValue(true));
  return CanonicalValue(std::move(row));
}

CanonicalValue Environment() {
  return CanonicalValue(Object{
      {"availability", CanonicalValue(Object{{"implementations",
                                              CanonicalValue(Array{Row(false)})}})},
      {"environment_digest", Text(kDigest)},
      {"graph_revision", Text("graph")},
      {"retained_bundle_id", Text("bundle")}});
}

CanonicalValue Applied() {
  return CanonicalValue(Object{
      {"graph_revision", Text("graph")},
      {"node_environment_digest", Text(kDigest)},
      {"program_binding_id", Text("binding")},
      {"program_revision", Text("revision")},
      {"retained_bundle_id", Text("bundle")},
      {"scenario_id", Text("cell")},
      {"source", CanonicalValue(Object{{"record_digest", Text("record")}})}});
}

CanonicalValue Availability(std::string program_revision = "revision") {
  const CanonicalValue runner(Object{
      {"environment_digest", Text(kDigest)},
      {"implementations", CanonicalValue(Array{Row(true)})},
      {"program_binding_id", Text("binding")},
      {"schema_version", Text("manyforge.node_execution_availability.v2")}});
  Object source{{"admission_generation", CanonicalValue(1.0)},
                {"applied_record_digest", Text("record")},
                {"cycle_generation", CanonicalValue(2.0)},
                {"graph_revision", Text("graph")},
                {"node_environment_digest", Text(kDigest)},
                {"owner_id", Text("runner")},
                {"program_binding_id", Text("binding")},
                {"program_revision", Text(std::move(program_revision))},
                {"retained_bundle_id", Text("bundle")},
                {"scenario_id", Text("cell")}};
  Object digested = source;
  digested.emplace_back("availability", runner);
  source.emplace_back("content_digest",
                      Text(content_identity::sha256_digest(content_identity::canonical_json(
                          CanonicalValue(std::move(digested))))));
  return CanonicalValue(Object{
      {"availability", runner},
      {"schema_version", Text("manyforge.program_node_availability.v2")},
      {"source", CanonicalValue(std::move(source))}});
}

TEST(NodeAvailabilityJoin, ReturnsTheEngineRowsOnTheEnvironmentMembers) {
  const auto rows = JoinNodeAvailability(Environment(), Availability(), Applied(), kDigest);
  ASSERT_EQ(rows.size(), 1U);
  EXPECT_EQ(rows.front().find_object_member("reasons"), nullptr);
  EXPECT_EQ(rows.front().find_object_member("execution_available"), nullptr);
  EXPECT_EQ(rows.front().find_object_member("node_id")->as_string(), "wait.duration");
}

TEST(NodeAvailabilityJoin, StaleEngineIdentityIsRefusedWithItsFields) {
  try {
    static_cast<void>(
        JoinNodeAvailability(Environment(), Availability("other"), Applied(), kDigest));
    FAIL() << "a stale availability was joined";
  } catch (const NodeAvailabilityRefusal &refusal) {
    EXPECT_EQ(refusal.code(), "program_node_availability_stale");
    const auto encoded = core::ErrorCanonicalValue(refusal.error());
    const auto *details = encoded.find_object_member("details");
    ASSERT_NE(details, nullptr);
    ASSERT_TRUE(details->is_object());
    const auto *digests = details->find_object_member("node_environment_digest");
    ASSERT_NE(digests, nullptr);
    ASSERT_TRUE(digests->is_object());
    EXPECT_EQ(digests->find_object_member("active")->as_string(), kDigest);
    EXPECT_EQ(digests->find_object_member("applied")->as_string(), kDigest);
    EXPECT_EQ(digests->find_object_member("runner")->as_string(), kDigest);
    // Every stale field is named, also those outside the selection's three.
    const auto *fields = details->find_object_member("mismatched_fields");
    ASSERT_NE(fields, nullptr);
    EXPECT_EQ(fields->as_array(), (CanonicalValue::Array{CanonicalValue("program_revision")}));
  }
}

TEST(NodeAvailabilityJoin, StaleSelectionFieldIsTheTypedEnumMember) {
  auto environment = Environment().as_object();
  for (auto &[name, value] : environment)
    if (name == "graph_revision") value = Text("other-graph");
  try {
    static_cast<void>(JoinNodeAvailability(CanonicalValue(std::move(environment)),
                                           Availability(), Applied(), kDigest));
    FAIL() << "a stale graph revision was joined";
  } catch (const NodeAvailabilityRefusal &refusal) {
    EXPECT_EQ(refusal.code(), "program_node_availability_stale");
    const auto encoded = core::ErrorCanonicalValue(refusal.error());
    const auto *details = encoded.find_object_member("details");
    ASSERT_NE(details, nullptr);
    ASSERT_TRUE(details->is_object());
    const auto *fields = details->find_object_member("mismatched_fields");
    ASSERT_NE(fields, nullptr);
    ASSERT_TRUE(fields->is_array());
    ASSERT_EQ(fields->as_array().size(), 1U);
    EXPECT_EQ(fields->as_array().front().as_string(), "graph_revision");
  }
}

TEST(NodeAvailabilityJoin, WrongDigestIsAnInvalidResponse) {
  auto availability = Availability().as_object();
  for (auto &[name, value] : availability)
    if (name == "source") {
      auto source = value.as_object();
      for (auto &[field, member] : source)
        if (field == "content_digest") member = Text(kDigest);
      value = CanonicalValue(std::move(source));
    }
  try {
    static_cast<void>(JoinNodeAvailability(
        Environment(), CanonicalValue(std::move(availability)), Applied(), kDigest));
    FAIL() << "a forged availability was joined";
  } catch (const OperatorAlarmError &error) {
    EXPECT_EQ(error.code(), "program_runner_response_invalid");
  }
}

TEST(NodeAvailabilityJoin, AnotherInstalledPaletteIsStaleAfterTheRows) {
  // Headless's order: the rows agree, then the installed palette is checked.
  try {
    static_cast<void>(JoinNodeAvailability(Environment(), Availability(), Applied(),
                                           "sha256:" + std::string(64U, 'f')));
    FAIL() << "another installed palette was joined";
  } catch (const NodeAvailabilityRefusal &refusal) {
    EXPECT_EQ(refusal.code(), "program_node_availability_stale");
    const auto error = core::ErrorCanonicalValue(refusal.error());
    const auto *details = error.find_object_member("details");
    if (details != nullptr) {
      ASSERT_TRUE(details->is_object());
      EXPECT_EQ(details->find_object_member("node_environment_digest"), nullptr);
    }
  }
}

}  // namespace
}  // namespace manyforge::headless
