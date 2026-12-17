#pragma once

#include <optional>
#include <string>
#include <string_view>

#include <manyforge_core/types/scene_transaction.hpp>

// The scene-transaction request rules beyond a codec's own form (one
// definition each): shared by the canonical-value decoder here and by the
// Manager's decoder of the link's typed table (manyforge_headless
// scene_transaction_link_decode, OD-499 (47); manyforge_scene stays
// independent of the link schema). A failure throws std::invalid_argument
// ("logical-scene codec: ...").
namespace manyforge::scene::transaction_rules {

void CheckRequestId(std::string_view text);
[[nodiscard]] double CheckedMass(double mass_kg);
void CheckGraspLostResponse(const manyforge::core::GraspLostResponseDTO &response);
void CheckMeshContentDigest(std::string_view digest);
[[nodiscard]] manyforge::core::RequestKey
CheckedRequestKey(std::string_view text, std::string_view label);
[[nodiscard]] manyforge::core::RequestAttributionDTO
CheckedAttribution(std::string_view transport, std::string_view assurance,
                   std::optional<std::string> principal_id,
                   std::optional<std::string> client_address = std::nullopt);
void CheckRequestTransport(std::string_view transport);
[[nodiscard]] manyforge::core::ProgramCycleStateDTO
CheckedProgramCycleState(std::string_view state);
void CheckProgramResetSceneAuthorization(
    const manyforge::core::ProgramResetSceneAuthorizationDTO &authorization);
/// The whole request's own checks (attribution, expected projection).
void CheckRequest(const manyforge::core::SceneTransactionRequestDTO &request);

} // namespace manyforge::scene::transaction_rules
