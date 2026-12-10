#pragma once

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/tcp_entry.hpp>

namespace manyforge::core {

/// Authored v3 entries carry separate direct target and frame references:
///   entry: {"target": {"component_id", "command_target_id"},
///           "frame": {"component_id", "frame_id"}}
///   selector: {"kind": "current"}
///           | {"kind": "default_of_target", "target": <target>}
///           | {"kind": "entry", "target": <target>, "frame": <frame>}
[[nodiscard]] content_identity::CanonicalValue EncodeTcpEntryReference(const TcpEntryReferenceDTO& entry);
[[nodiscard]] content_identity::CanonicalValue EncodeTcpSelector(const TcpSelectorDTO& selector);

}  // namespace manyforge::core
