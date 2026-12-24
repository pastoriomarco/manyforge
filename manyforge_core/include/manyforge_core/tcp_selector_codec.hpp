#pragma once

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/tcp_entry.hpp>
#include <manyforge_link_schema/shared_generated.h>

#include <flatbuffers/flatbuffers.h>

namespace manyforge::core {

/// The TCP forms of shared.fbs (C7, OD-497 (23)): the DTO is written into
/// `TcpEntryReference` / the `TcpSelector` union and the link schema's
/// canonical writer gives the JSON:
///   entry: {"target": {"component_id", "command_target_id"},
///           "frame": {"component_id", "frame_id"}}
///   selector: {"kind": "current"}
///           | {"kind": "default_of_target", "target": <target>}
///           | {"kind": "entry", "target": <target>, "frame": <frame>}
[[nodiscard]] flatbuffers::Offset<link::TcpEntryReference> WriteTcpEntryReference(
    flatbuffers::FlatBufferBuilder& fbb, const TcpEntryReferenceDTO& entry);
[[nodiscard]] content_identity::CanonicalValue EncodeTcpEntryReference(const TcpEntryReferenceDTO& entry);
[[nodiscard]] content_identity::CanonicalValue EncodeTcpSelector(const TcpSelectorDTO& selector);

}  // namespace manyforge::core
