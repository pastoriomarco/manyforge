#pragma once

// The one way an object-API error (ErrorDTO) goes onto a link (OD-547 (2)):
// packed whole into scratch (PackLinkError, the record form), then copied
// into the link's encoder through the generated Copy, which applies the lean
// cut (a lean_cut list keeps its first item and sets `<list>_total`) and the
// schema's capacities. flatc's Pack straight into a link's builder would
// bypass the cut. Cold paths: the scratch allocates.

#include "manyforge_core/types/typed_error.hpp"

#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/error_details_encode.generated.hpp>

#include <flatbuffers/flatbuffers.h>

namespace manyforge::core {

/// `error`, lean, written into `encoder`: for a `LinkErrorIn`'s `built`. A
/// member past its capacity fails the encoder (Encoder::failed), as Encode.
[[nodiscard]] inline flatbuffers::Offset<link::LinkError> LinkErrorOffset(link::Encoder &encoder,
                                                                          const ErrorDTO &error) {
  flatbuffers::FlatBufferBuilder scratch;
  PackLinkError(scratch, error);
  return link::Copy(encoder, *flatbuffers::GetRoot<link::LinkError>(scratch.GetBufferPointer()));
}

}  // namespace manyforge::core
