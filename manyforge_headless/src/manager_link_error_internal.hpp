#pragma once

// The Manager's owned typed error (error_details.fbs `LinkError`, OD-470
// decision 8): the FlatBuffers object API type, so an error the Manager
// holds (a lost link, a refusal it answers later) or relays keeps its
// details shape by code. Cold path only (refusals, error frames, a link's
// end). Needs manyforge::link_schema_object_api (its readers first).

#include <manyforge_link_schema/error_details_generated.h>

#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace manyforge::headless::detail {

using LinkError = link::LinkErrorT;

/// One text member of a fallback error's details: {key, value}.
using TextMember = std::pair<std::string_view, std::string_view>;

/// A LinkError of a code with no details shape of its own: the `fallback`
/// arm with `members` as its text members (`rest_members`), given in key
/// order (the vector's key order, execution_error_details.fbs
/// ExecutionErrorDetailEntry `key`).
[[nodiscard]] inline LinkError TextError(const std::string_view code, std::string message,
                                         const std::string_view producer,
                                         const std::initializer_list<TextMember> members = {}) {
  link::HistErrorDetailsFallbackT fallback;
  for (const auto &[key, value] : members) {
    auto entry = std::make_unique<link::ExecutionErrorDetailEntryT>();
    entry->key = std::string(key);
    entry->value = std::string(value);
    fallback.rest_members.push_back(std::move(entry));
  }
  LinkError error;
  error.code = std::string(code);
  error.message = std::move(message);
  error.details.Set(std::move(fallback));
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
