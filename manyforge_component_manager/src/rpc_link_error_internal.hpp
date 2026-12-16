#pragma once
// The one typed error of the Manager's private RPC wires (kernel Apply
// fence, kernel cell admission, native projection, selected runtime
// composition): the schema's LinkError table as a raw blob, written lean.

#include <manyforge_core/types/link_error_encode.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>

#include <cstddef>
#include <string>

namespace manyforge::component_manager::detail {

/// `error` as its LinkError blob, so its external text keeps its exact bytes
/// (C7, C19). OD-547 (2): the carried copy is lean (core::LinkErrorOffset);
/// the error whole is its writer's record. The encoder is bounded as
/// core::ErrorLeanCanonicalValue's: the lean error's wire bound, 64 pending
/// offsets for its details members. An empty code, or a member past its
/// schema capacity, is the producer's defect, refused as the packet's
/// (core::ProblemError at `error`).
[[nodiscard]] inline std::string PackRpcLinkError(const core::ErrorDTO &error) {
  if (error.code.empty()) throw core::ProblemError("error", core::ProblemKind::empty);
  link::Encoder encoder(link::catalog::kLinkErrorMaxWireBytes + link::Encoder::kFinishOverhead, 64U,
                        false);
  encoder.Begin();
  const auto bytes = encoder.Finish(core::LinkErrorOffset(encoder, error), nullptr);
  if (encoder.failed() || bytes.empty())
    throw core::ProblemError("error", core::ProblemKind::too_large);
  return std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

}  // namespace manyforge::component_manager::detail
