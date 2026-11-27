// The node-availability join; see node_availability_join.hpp. A port of the
// identity part of manyforge_headless_api/service.py `node_environment`.

#include "manyforge_headless/node_availability_join.hpp"

#include <manyforge_content_identity/content_identity.hpp>

#include <algorithm>
#include <array>
#include <set>
#include <string>
#include <string_view>
#include <utility>

namespace manyforge::headless {
namespace {

using content_identity::CanonicalValue;

constexpr std::string_view kResponseInvalid = "program_runner_response_invalid";

[[noreturn]] void ResponseInvalid(const std::string &message) {
  throw OperatorAlarmError(std::string(kResponseInvalid), message);
}

/// `object.get(name)`: the member, or null when absent or not an object.
CanonicalValue Get(const CanonicalValue &object, const std::string_view name) {
  if (!object.is_object()) return CanonicalValue(nullptr);
  const auto *member = object.find_object_member(name);
  return member != nullptr ? *member : CanonicalValue(nullptr);
}

/// An exact JSON integer (Python `type(value) is int`).
bool IsInteger(const CanonicalValue &value) {
  if (!value.is_number()) return false;
  const double number = value.as_number();
  return number == static_cast<double>(static_cast<long long>(number));
}

}  // namespace

CanonicalValue NodeAvailabilityRequest(const CanonicalValue &applied) {
  // Identities only (S1.10, E5): the owner resolves the selection itself, so
  // the request stays far inside P1's 1 MiB request bound.
  CanonicalValue::Object identities;
  for (const auto name : {"graph_revision", "node_environment_digest", "program_binding_id",
                          "program_revision", "retained_bundle_id", "scenario_id"})
    identities.emplace_back(name, Get(applied, name));
  identities.emplace_back(
      "source", CanonicalValue(CanonicalValue::Object{
                    {"record_digest", Get(Get(applied, "source"), "record_digest")}}));
  return CanonicalValue(CanonicalValue::Object{
      {"applied", CanonicalValue(std::move(identities))}});
}

CanonicalValue::Array JoinNodeAvailability(const CanonicalValue &environment,
                                           const CanonicalValue &availability,
                                           const CanonicalValue &applied,
                                           const std::string &installed_environment_digest) {
  if (!availability.is_object() || availability.as_object().size() != 3U ||
      !Get(availability, "availability").is_object() ||
      !Get(availability, "source").is_object() ||
      Get(availability, "schema_version") !=
          CanonicalValue("manyforge.program_node_availability.v2"))
    ResponseInvalid("Program runner returned an invalid node-availability projection");
  const auto &source = *availability.find_object_member("source");
  const auto &runner = *availability.find_object_member("availability");
  const auto applied_source = Get(applied, "source");
  const auto core_availability = Get(environment, "availability");
  const auto implementations = Get(runner, "implementations");
  const auto core_implementations = Get(core_availability, "implementations");

  std::string expected_digest;
  try {
    CanonicalValue::Object digested{{"availability", runner}};
    for (const auto &[name, value] : source.as_object())
      if (name != "content_digest") digested.emplace_back(name, value);
    expected_digest = content_identity::sha256_digest(
        content_identity::canonical_json(CanonicalValue(std::move(digested))));
  } catch (const std::exception &) {
    expected_digest.clear();
  }
  static const std::set<std::string, std::less<>> kSourceFields{
      "admission_generation", "applied_record_digest", "content_digest",
      "cycle_generation",     "graph_revision",        "node_environment_digest",
      "owner_id",             "program_binding_id",    "program_revision",
      "retained_bundle_id",   "scenario_id"};
  std::set<std::string, std::less<>> source_fields;
  for (const auto &[name, value] : source.as_object()) source_fields.insert(name);
  if (source_fields != kSourceFields || expected_digest.empty() ||
      Get(source, "content_digest") != CanonicalValue(expected_digest) ||
      !applied_source.is_object() ||
      !IsInteger(Get(source, "admission_generation")) ||
      !IsInteger(Get(source, "cycle_generation")) ||
      Get(runner, "schema_version") !=
          CanonicalValue("manyforge.node_execution_availability.v2") ||
      !implementations.is_array() || !core_implementations.is_array() ||
      implementations.as_array().size() != core_implementations.as_array().size())
    ResponseInvalid("Program node availability does not identify the active environment");

  std::set<std::string> stale;
  const std::array<std::pair<std::string_view, std::string_view>, 3> kActive{{
      {"graph_revision", "graph_revision"},
      {"node_environment_digest", "environment_digest"},
      {"retained_bundle_id", "retained_bundle_id"},
  }};
  for (const auto &[field, active] : kActive)
    if (Get(source, field) != Get(environment, active)) stale.emplace(field);
  for (const auto field : {"graph_revision", "node_environment_digest",
                           "program_binding_id", "program_revision",
                           "retained_bundle_id", "scenario_id"})
    if (Get(source, field) != Get(applied, field)) stale.emplace(field);
  if (Get(source, "applied_record_digest") != Get(applied_source, "record_digest"))
    stale.emplace("applied_record_digest");
  if (Get(runner, "environment_digest") != Get(environment, "environment_digest"))
    stale.emplace("availability.environment_digest");
  if (Get(runner, "program_binding_id") != Get(source, "program_binding_id"))
    stale.emplace("availability.program_binding_id");
  if (!stale.empty()) {
    std::string message =
        "Program node availability has not reached the active environment: ";
    CanonicalValue::Array fields;
    for (const auto &field : stale) {
      if (!fields.empty()) message += ", ";
      message += field;
      fields.emplace_back(field);
    }
    throw NodeAvailabilityRefusal(
        "program_node_availability_stale", std::move(message),
        CanonicalValue::Object{
            {"mismatched_fields", CanonicalValue(std::move(fields))},
            {"node_environment_digest",
             CanonicalValue(CanonicalValue::Object{
                 {"active", Get(environment, "environment_digest")},
                 {"applied", Get(applied, "node_environment_digest")},
                 {"runner", Get(source, "node_environment_digest")},
             })},
        });
  }

  CanonicalValue::Array projected;
  const auto &runner_rows = implementations.as_array();
  const auto &core_rows = core_implementations.as_array();
  for (std::size_t index = 0U; index < core_rows.size(); ++index) {
    const auto &runner_row = runner_rows[index];
    const auto &core_row = core_rows[index];
    static constexpr std::array<std::string_view, 7> kAgreeing{
        "adapter_build_qualified", "authoring_available", "engine_id",
        "executable_package_id",   "implementation_id",
        "implementation_identity_resolved", "node_id"};
    const bool agree =
        runner_row.is_object() && core_row.is_object() &&
        std::all_of(kAgreeing.begin(), kAgreeing.end(),
                    [&](const std::string_view field) {
                      return Get(runner_row, field) == Get(core_row, field);
                    });
    if (!agree)
      ResponseInvalid("Program node availability disagrees with the active registry");
    CanonicalValue::Object row;
    for (const auto &[name, value] : core_row.as_object()) {
      if (name == "reasons") continue;
      const auto *member = runner_row.find_object_member(name);
      if (member == nullptr)
        ResponseInvalid("Program node availability disagrees with the active registry");
      row.emplace_back(name, *member);
    }
    projected.emplace_back(std::move(row));
  }
  if (Get(environment, "environment_digest") !=
      CanonicalValue(installed_environment_digest))
    throw NodeAvailabilityRefusal(
        "program_node_availability_stale",
        "Installed palette catalog does not match the active environment", {});
  return projected;
}

}  // namespace manyforge::headless
