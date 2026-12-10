#pragma once

#include <manyforge_core/types/io_blackboard.hpp>
#include <memory>

namespace manyforge::core::detail {

// The one snapshot DTO lives in types/io_blackboard.hpp so rule evidence can
// retain the same immutable source-owned pointer without copying values.

/// Pure preflight and construction: previous remains unchanged on every path.
/// A null previous accepts only baseline 1 with exact trusted binding W.
/// Otherwise only a nonempty changed-key update is valid; frames come in link
/// order, so no sequence is compared (C22). Source replacement, loss and ACK
/// decisions belong to the existing source owner. Null values preserve each key's declared type and
/// mark only that key unavailable. Result values contain full W, name sorted.
///
/// maximum_value_bytes counts each retained key name once plus scalar payload:
/// unavailable=0, bool=1, int64/float64=8, string=actual bytes. The source owner
/// separately qualifies compiled key counts/identity limits; no smaller string
/// cap or new public capacity setting is introduced here.
[[nodiscard]] Result<std::shared_ptr<const IoProgramBlackboardSnapshotDTO>>
ValidateAndBuildProgramBlackboardSnapshot(
    const IoProgramBlackboardSourceBindingDTO& binding,
    const std::shared_ptr<const IoProgramBlackboardSnapshotDTO>& previous,
    const IoProgramBlackboardPublicationDTO& publication);

}  // namespace manyforge::core::detail
