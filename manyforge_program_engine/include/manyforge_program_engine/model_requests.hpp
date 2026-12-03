#pragma once

// The model receiver's requests on L3 (slice S2.6; contract §1, §3.1, §5.10;
// OD-416 D1). The receiver is stateless: each request carries what today's
// model port bound once per run (assistant_program_port.py `bind`, and the
// lookups of `_query_model` 2072-2136): the endpoint row, its AI model row,
// the prompt template, the audit policy and the projection digest of the
// retained assistant projection, the output key's declaration, the Program's
// declared scene resources and the captured deployment identity the scene
// reads are checked against.
//
// Request (element {"kind":"model"}, command = the node kind):
//   members {
//     "parameters": {...}  the attempt's resolved parameters (OwnerNodeInputs.parameters)
//     "blackboard": {...}  the keys the node reads, by parameter (OwnerNodeInputs.blackboard)
//     "context": {
//       "retained_bundle_id", "graph_revision",
//       "scene_resource_ids": [...]          sorted, the Program's `scene` rows
//       "assistant": null | {"projection_digest", "audit_policy",
//                            "endpoint": row|null, "ai_model": row|null,
//                            "template": row|null}
//       "output_declaration": row|null       query_model: the `output_key`'s declaration
//     }
//   }
// Answer: `result` ok {"output", "metadata"} (today's SUCCEEDED snapshot), or
// {"outcome": "interrupted", "reason_code", "message"} after a `cancel`;
// a failure is `ok:false` {code, message, details (the authored failure
// policy, OD-411 R22), producer "model_receiver"}.
//
// Memory only; built once per run from the Applied Program selection (L2
// `applied_selection`), never read again from the receiver.

#include "manyforge_program_engine/program_values.hpp"
#include "manyforge_program_engine/types.hpp"

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace manyforge::program_engine {

class ModelRunContext {
 public:
  /// From the Applied Program selection's `program`, `assistant_projection`,
  /// `retained_bundle_id` and `graph_revision`. A member that is absent or
  /// not of its shape reads as absent: the receiver then refuses the node
  /// typed (`model_contract_unavailable`), as the port did for a missing
  /// contract. The run-start check of today's `bind` is S2.7's (Describe).
  [[nodiscard]] static ModelRunContext FromAppliedSelection(
      const CanonicalValue::Object &applied);

  /// The `members` of one request of `node_id` (an `assistant.*` kind).
  [[nodiscard]] CanonicalValue::Object RequestMembers(
      std::string_view node_id, const CanonicalValue::Object &parameters,
      const KeyValues &blackboard) const;

 private:
  [[nodiscard]] CanonicalValue AssistantContext(const CanonicalValue::Object &parameters,
                                                bool query) const;

  CanonicalValue retained_bundle_id_;
  CanonicalValue graph_revision_;
  std::vector<std::string> scene_resource_ids_;
  /// The Program's blackboard declarations by key.
  std::map<std::string, CanonicalValue, std::less<>> declarations_;
  /// The retained assistant projection, or nullopt.
  std::optional<CanonicalValue::Object> assistant_;
};

}  // namespace manyforge::program_engine
