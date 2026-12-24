#pragma once

#include <manyforge_core/types/scene_transaction.hpp>

namespace manyforge::link {
struct SceneTransactionRequest;
}  // namespace manyforge::link

namespace manyforge::headless::detail {

/// The scene transaction request from the link's verified typed table
/// (l2.fbs SceneTransactionRequest, the engine's L2 `scene_commit`) with the
/// canonical decoders' checks (scene_transaction_rules.hpp). A failure throws
/// std::invalid_argument ("logical-scene codec: ..."), as the canonical
/// decoders do.
[[nodiscard]] manyforge::core::SceneTransactionRequestDTO
DecodeSceneTransactionRequest(const manyforge::link::SceneTransactionRequest &request);

}  // namespace manyforge::headless::detail
