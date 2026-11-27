#pragma once

// The join of the active node environment with the Program owner's node
// availability (industrial execution S1.10, OD-416 D5). The Manager makes it
// before it relays a run start (the start check), and Headless through the
// Python binding for `GET /api/node-environment`, whose palette rows it adds
// itself. It was the identity part of `HeadlessService.node_environment`
// (Python) before; its refusals are unchanged:
//   program_runner_response_invalid  the availability is malformed or its
//                                    rows disagree with the active registry;
//   program_node_availability_stale  it has not reached the active
//                                    environment (details: mismatched_fields,
//                                    node_environment_digest).
// Pure: no I/O, no lock, no state; refusals are OperatorAlarmError.

#include "manyforge_headless/operator_alarm_owner.hpp"

#include <manyforge_content_identity/canonical_value.hpp>

#include <string>
#include <utility>

namespace manyforge::headless {

/// A join refusal with its structured details (`program_node_availability_stale`).
/// Its text is the refusal's own message (the code is `code()`), as the
/// Python Headless join raised it.
class NodeAvailabilityRefusal final : public OperatorAlarmError {
 public:
  NodeAvailabilityRefusal(std::string code, std::string message,
                          content_identity::CanonicalValue::Object details)
      : OperatorAlarmError(std::move(code), message), message_(std::move(message)),
        details_(std::move(details)) {}
  [[nodiscard]] const char *what() const noexcept override { return message_.c_str(); }
  [[nodiscard]] const content_identity::CanonicalValue::Object &details() const noexcept {
    return details_;
  }

 private:
  std::string message_;
  content_identity::CanonicalValue::Object details_;
};

/// The request body of the Program owner's `node_availability` read:
/// `{"applied": {graph_revision, node_environment_digest, program_binding_id,
/// program_revision, retained_bundle_id, scenario_id, source:
/// {record_digest}}}`, the applied selection's identities only (S1.10).
[[nodiscard]] content_identity::CanonicalValue
NodeAvailabilityRequest(const content_identity::CanonicalValue &applied);

/// Checks `availability` (the owner's `manyforge.program_node_availability.v2`
/// value) against `environment` (the node environment projection) and
/// `applied` (the applied Program selection), and returns the owner's
/// implementation rows restricted to the members of the environment's rows,
/// without `reasons`, in the environment's order. Last, the installed
/// palette catalog's environment (`installed_environment_digest`: Headless's
/// built-in palette, the Manager's verified catalog and manifest) must be the
/// active environment's: else `program_node_availability_stale`
/// ("Installed palette catalog does not match the active environment").
[[nodiscard]] content_identity::CanonicalValue::Array
JoinNodeAvailability(const content_identity::CanonicalValue &environment,
                     const content_identity::CanonicalValue &availability,
                     const content_identity::CanonicalValue &applied,
                     const std::string &installed_environment_digest);

}  // namespace manyforge::headless
