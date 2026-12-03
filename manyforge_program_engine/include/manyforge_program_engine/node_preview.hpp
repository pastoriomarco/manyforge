#pragma once

// The node-correction preview (RP-11; P1 `preview_node_correction`). Runner
// map: manyforge_program_runner/runtime.py `preview_node_correction`,
// manyforge_behavior/program_runtime.py `preview_node_inputs`
// (`NodeInputProposalError`, `_BINDING_SELECTION_PARAMETERS`) and
// production_ports.py `motion_preview_intent`.
//
// One effect-free read of one held motion node: its inputs resolved as a
// fresh attempt would resolve them (ResolveAttemptInputs over the run's
// store), each proposal replacing the value at its path and shadowing every
// value source at or under it, and translated by the motion builder the
// node's own request uses (MotionPayload). Nothing is ticked, submitted,
// retried or written; no attempt is minted.
//
// - Target, component, capability and key parameters stay as captured
//   (`tcp_endpoint` and the catalog's capability and key parameters); of a
//   collision rule only a row's `clearance_m` may change. A foreign or
//   invalid proposal is `program_node_preview_input_invalid` (with the
//   problem's details); so is a motion the binding refuses.
// - A sourced input that cannot be resolved now, a kind with no preview, a
//   relative target or a goal outside the base frame make the reply's
//   `unavailable_reason`.
//
// Event loop only; memory only.

#include "manyforge_program_engine/catalog_rules.hpp"
#include "manyforge_program_engine/node_actions.hpp"
#include "manyforge_program_engine/value_store.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace manyforge::program_engine {

inline constexpr std::string_view kNodePreviewRequestSchema =
    "manyforge.program_node_correction_preview_request.v2";
inline constexpr std::string_view kNodePreviewIntentSchema =
    "manyforge.program_node_correction_preview_intent.v3";

struct ProposedInput {
  std::string path;
  CanonicalValue value;
};

/// P1's request body (`ProgramNodeCorrectionPreviewRequest`).
struct NodePreviewRequest {
  std::string request_key;
  RunId program_run_id{};
  std::string program_revision;
  std::string program_binding_id;
  std::string node_instance_id;
  std::uint64_t node_attempt_id{};
  std::vector<ProposedInput> proposed;
};

/// What the preview reads of the run (the starter's capture).
struct NodePreviewCapture {
  const ValueStore &store;
  const CatalogParameterRules &rules;
  /// The node environment's catalog (its capability and key parameters).
  const CanonicalValue &catalog;
  const CapturedBinding &binding;
  const LeafCapture &leaf;
};

/// The reply members the preview fills.
struct NodePreviewOutcome {
  /// Empty while the inputs did not resolve.
  std::string node_id;
  std::optional<std::string> parameters_digest;
  /// The participant target and the operation intent (null when unavailable).
  CanonicalValue target;
  CanonicalValue operation;
  /// {code, message}: the preview cannot be made now.
  std::optional<std::pair<std::string, std::string>> unavailable;
};

/// The preview of `capture.leaf` with `request`'s proposals, or the refusal
/// (`program_node_preview_input_invalid`).
[[nodiscard]] std::variant<NodePreviewOutcome, TypedError> PreviewNode(const NodePreviewCapture &capture,
                                                                      const NodePreviewRequest &request);

/// The decoded P1 body, or nullopt when it is malformed (the former 422).
[[nodiscard]] std::optional<NodePreviewRequest> DecodeNodePreviewRequest(RunId path_run,
                                                                         const CanonicalValue::Object &body);

}  // namespace manyforge::program_engine
