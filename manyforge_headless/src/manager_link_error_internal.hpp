#pragma once

// The Manager's owned typed error (error_details.fbs `LinkError`, OD-470
// decision 8, OD-520): the FlatBuffers object API type, so an error the
// Manager holds (a lost link, a refusal it answers later) or relays keeps its
// code, reason, details arm, producer, cause and external text whole. Cold
// path only (refusals, error frames, a link's end). Needs
// manyforge::link_schema_object_api (its readers first).

#include <manyforge_core/types/error_code.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/error_details_generated.h>

#include <optional>
#include <string>
#include <string_view>

namespace manyforge::headless::detail {

using LinkError = link::LinkErrorT;

/// The typed error of `code` (the code's own details arm, OD-520 (1)), with
/// `reason` when the condition has one, produced at `producer`.
[[nodiscard]] inline LinkError
ErrorOf(const std::string_view code, const std::optional<link::ErrorReason> reason,
        const std::string_view producer) {
  auto error = reason.has_value() ? core::MakeError(code, *reason) : core::MakeError(code);
  error.producer = std::string(producer);
  return error;
}

/// The owned copy of a verified error (a peer's error frame or refusal).
[[nodiscard]] inline LinkError Unpacked(const link::LinkError &error) {
  LinkError owned;
  error.UnPackTo(&owned);
  return owned;
}

}  // namespace manyforge::headless::detail
