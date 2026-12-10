#pragma once

#include <optional>
#include <string>
#include <string_view>

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/scene_transaction.hpp>
#include <manyforge_scene/scene_transaction_rules.hpp>

namespace manyforge::scene::logical_scene_codec_internal {

/// `with_caller`: also the request's HTTP caller (`request_id`, `transport`)
/// in its `request_context`, as the Manager command carries it (OD-400);
/// stored and digested forms never carry it.
[[nodiscard]] std::string
EncodeRequest(const manyforge::core::SceneTransactionRequestDTO &request,
              bool with_caller = false);
/// Canonical public payload/precondition projection used for request replay.
/// Transport-stamped attribution is deliberately absent.
[[nodiscard]] std::string EncodeRequestDigestInput(
    const manyforge::core::SceneTransactionRequestDTO &request);
[[nodiscard]] manyforge::core::SceneTransactionRequestDTO
DecodeRequest(std::string_view bytes);
/// The same from an already parsed member of a canonical value (no
/// re-encoding: a member of a canonical value is canonical).
[[nodiscard]] manyforge::core::SceneTransactionRequestDTO
DecodeRequest(const manyforge::content_identity::CanonicalValue &root);

// The shared request rules (scene_transaction_rules.hpp), by their names.
using transaction_rules::CheckedAttribution;
using transaction_rules::CheckedMass;
using transaction_rules::CheckedProgramCycleState;
using transaction_rules::CheckedRequestKey;
using transaction_rules::CheckGraspLostResponse;
using transaction_rules::CheckMeshContentDigest;
using transaction_rules::CheckProgramResetSceneAuthorization;
using transaction_rules::CheckRequest;
using transaction_rules::CheckRequestId;
using transaction_rules::CheckRequestTransport;
[[nodiscard]] std::string EncodeResolvedOperation(
    const manyforge::core::ResolvedSceneOperationDTO &operation);
[[nodiscard]] std::string
EncodeSnapshot(const manyforge::core::LogicalSceneSnapshotDTO &snapshot);
[[nodiscard]] manyforge::core::LogicalSceneSnapshotDTO
DecodeSnapshot(std::string_view bytes);

} // namespace manyforge::scene::logical_scene_codec_internal
