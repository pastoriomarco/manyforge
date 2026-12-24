#pragma once

// One record of the Manager's `scene_change` events (OD-400 and its
// amendment): a scene commit outcome its command lane decided outside a
// Program node attempt, in memory only, for History. Each record is one
// event frame of the status stream (manager_status_stream.hpp); Headless
// records each once, whoever made the change.

#include "manyforge_headless/source_contract.hpp"

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_content_identity/content_identity.hpp>
#include <manyforge_core/types/client_address.hpp>
#include <manyforge_core/types/scene_transaction.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/external_text.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace manyforge::headless::detail {

/// The bounds of one record's free texts: a caller, object or source label,
/// and a request key. The typed error is carried lean (OD-547 (2)), the form
/// its bound below measures; its whole form is its writer's record.
inline constexpr std::size_t kSceneChangeNameBytes = 256U;
inline constexpr std::size_t kSceneChangeRequestIdBytes = 64U;
/// The largest encoded error: the LinkError's canonical JSON at its schema
/// maxima (`catalog::kLinkErrorMaxJsonBytes`, a constant: lean details and
/// the cause by reference, OD-547; C16). The record is JSON, so its bound is
/// the JSON one, not the FlatBuffers wire size.
inline constexpr std::size_t kSceneChangeErrorMaximumBytes =
    link::catalog::kLinkErrorMaxJsonBytes;

/// The largest encoded record: the error, the bounded free texts with their
/// quotes (each cut by its encoded size, SceneChangeText), the longest
/// operation kind, outcome and transport, three numbers of at most 24 bytes
/// each, the client address (at most 45 bytes with its quotes) and 300 bytes
/// for the member names.
inline constexpr std::size_t kSceneChangeRecordMaximumBytes =
    kSceneChangeErrorMaximumBytes + 3U * (kSceneChangeNameBytes + 2U) +
    (kSceneChangeRequestIdBytes + 2U) + 6U * (4U + 2U) +
    (std::string_view("detach_carried_object_at_current_pose").size() + 2U) +
    (std::string_view("succeeded").size() + 2U) + (std::string_view("http").size() + 2U) +
    3U * 24U + (core::kMaximumClientAddressTextBytes + 2U) + 300U;

/// The JSON-encoded length of one UTF-8 sequence starting with `byte`
/// (RFC 8785: two-character escapes, `\u00XX` for other control bytes).
[[nodiscard]] constexpr std::size_t SceneChangeEncodedBytes(const unsigned char byte) {
  switch (byte) {
  case 0x08: case 0x09: case 0x0a: case 0x0c: case 0x0d: case '"': case '\\':
    return 2U;
  default:
    return byte <= 0x1fU ? 6U : 1U;
  }
}

/// `text` cut at a code point boundary so that its JSON encoding (without
/// quotes) is at most `limit` bytes; a text without escaped characters is
/// cut at `limit` bytes, as History cuts it.
[[nodiscard]] inline std::string SceneChangeText(const std::string_view text,
                                                 const std::size_t limit) {
  std::size_t encoded = 0U;
  std::size_t end = 0U;
  while (end < text.size()) {
    const auto lead = static_cast<unsigned char>(text[end]);
    std::size_t length = 1U;
    while (end + length < text.size() &&
           (static_cast<unsigned char>(text[end + length]) & 0xC0U) == 0x80U)
      ++length;
    const auto cost = lead < 0x80U ? SceneChangeEncodedBytes(lead) : length;
    if (encoded + cost > limit)
      break;
    encoded += cost;
    end += length;
  }
  return std::string(text.substr(0U, end));
}

/// The operation kind of one scene request and the object it names.
[[nodiscard]] inline std::pair<std::string_view, std::optional<std::string>>
SceneChangeTarget(const core::SceneOperationRequestDTO &operation) {
  return std::visit(
      [](const auto &value)
          -> std::pair<std::string_view, std::optional<std::string>> {
        using Operation = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<Operation, core::AddObjectRequestDTO>)
          return {"add_object", value.scene_resource_id.value()};
        else if constexpr (std::is_same_v<Operation, core::UpsertObjectRequestDTO>)
          return {"upsert_object", value.scene_resource_id.value()};
        else if constexpr (std::is_same_v<Operation, core::RemoveObjectRequestDTO>)
          return {"remove_object", value.scene_resource_id.value()};
        else if constexpr (std::is_same_v<Operation,
                                          core::UpdateObjectPoseRequestDTO>)
          return {"update_object_pose", value.scene_resource_id.value()};
        else if constexpr (std::is_same_v<Operation,
                                          core::AttachCarriedObjectRequestDTO>)
          return {"attach_carried_object", value.scene_resource_id.value()};
        else if constexpr (std::is_same_v<Operation,
                                          core::DetachCarriedObjectRequestDTO>)
          return {"detach_carried_object", std::nullopt};
        else if constexpr (std::is_same_v<
                               Operation,
                               core::DetachCarriedObjectAtCurrentPoseRequestDTO>)
          return {"detach_carried_object_at_current_pose",
                  value.expected_scene_resource_id.value()};
        else if constexpr (std::is_same_v<Operation,
                                          core::ReplaceObservedSetRequestDTO>)
          return {"replace_observed_set", std::nullopt};
        else {
          static_assert(
              std::is_same_v<Operation, core::SetCollisionPolicyRequestDTO>);
          return {"set_collision_policy", std::nullopt};
        }
      },
      operation);
}

/// One record: `{client_address, duration_ms, error, operation_kind, outcome, principal_id,
/// request_id, scene_resource_id, scene_revision_id, sequence, source_label,
/// transport}` as canonical JSON. `outcome` is succeeded, refused or unknown;
/// `error` the refusal's typed error in its lean form (ErrorLeanCanonicalValue,
/// the encoder kSceneChangeErrorMaximumBytes bounds; null on success).
[[nodiscard]] inline std::string
SceneChangeRecord(const std::uint64_t sequence,
                  const core::SceneTransactionRequestDTO &request,
                  const std::string_view outcome, const core::ErrorDTO *error,
                  const std::optional<std::uint64_t> scene_revision_id,
                  const double duration_ms) {
  using content_identity::CanonicalValue;
  const auto optional_text = [](const std::optional<std::string> &value,
                                 const std::size_t limit) {
    return value.has_value()
               ? CanonicalValue(SceneChangeText(*value, limit))
               : CanonicalValue(nullptr);
  };
  const auto [operation_kind, scene_resource_id] =
      SceneChangeTarget(request.operation);
  return content_identity::canonical_json(CanonicalValue(CanonicalValue::Object{
      {"client_address",
       request.attribution.client_address.known()
           ? CanonicalValue(core::FormatClientAddress(request.attribution.client_address))
           : CanonicalValue(nullptr)},
      {"duration_ms", CanonicalValue(duration_ms)},
      {"error", error != nullptr ? core::ErrorLeanCanonicalValue(*error)
                                 : CanonicalValue(nullptr)},
      {"operation_kind", CanonicalValue(std::string(operation_kind))},
      {"outcome", CanonicalValue(std::string(outcome))},
      {"principal_id",
       optional_text(request.attribution.principal_id, kSceneChangeNameBytes)},
      {"request_id", optional_text(request.request_id, kSceneChangeRequestIdBytes)},
      {"scene_resource_id", optional_text(scene_resource_id, kSceneChangeNameBytes)},
      {"scene_revision_id",
       scene_revision_id.has_value()
           ? CanonicalValue(static_cast<double>(*scene_revision_id))
           : CanonicalValue(nullptr)},
      {"sequence", CanonicalValue(static_cast<double>(sequence))},
      {"source_label", CanonicalValue(SceneChangeText(
                           request.request_context.source_label,
                           kSceneChangeNameBytes))},
      {"transport", optional_text(request.request_transport, 4U)},
  }));
}

} // namespace manyforge::headless::detail
