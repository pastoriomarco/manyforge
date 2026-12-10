#pragma once

#include <string>
#include <string_view>

#include <manyforge_core/types/scene_transaction.hpp>

namespace manyforge::content_identity {
class CanonicalValue;
} // namespace manyforge::content_identity

namespace manyforge::scene {

/// Encode one already-normalized scene request for the same-user Manager
/// command transport, its HTTP caller (`request_id`, `transport`) in its
/// `request_context` when it has one (OD-400). This is not a public wire
/// format.
[[nodiscard]] std::string EncodeCanonicalSceneTransactionRequest(
    const manyforge::core::SceneTransactionRequestDTO &request);

/// Decode the exact canonical internal scene-transaction packet carried over
/// the same-user Manager command socket.
///
/// The public HTTP body does not contain RequestAttributionDTO. The receiving
/// headless adapter stamps that value before encoding this internal packet;
/// the logical-scene owner still validates and durably digests the complete
/// normalized request.
[[nodiscard]] manyforge::core::SceneTransactionRequestDTO
DecodeCanonicalSceneTransactionRequest(std::string_view bytes);

/// The same request from the already parsed value of a strictly parsed
/// canonical command (its `transaction` member): the same checks, without
/// encoding the member again and parsing it a second time.
[[nodiscard]] manyforge::core::SceneTransactionRequestDTO
DecodeSceneTransactionRequest(
    const manyforge::content_identity::CanonicalValue &value);

/// The link's typed table (l2.fbs SceneTransactionRequest) is decoded by
/// the Manager (manyforge_headless), with scene_transaction_rules.hpp.

} // namespace manyforge::scene
