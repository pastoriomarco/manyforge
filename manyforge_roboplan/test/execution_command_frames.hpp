#pragma once

// Test-only: execution commands as the exec sockets carry them (OD-470 (b),
// (s)), built from today's canonical JSON through the strict schema view
// (manyforge_link_schema/test/json_view.hpp). A shape error (unknown or
// missing member, wrong JSON type, unknown enum or command, wrong
// api_version) throws link::json_view::ViewError while the frame is built,
// before the host sees it; a value refusal is the decoder's
// std::runtime_error "Execution host: <text>" (answered
// execution_command_invalid).

#include "execution_host_commands.hpp"
#include "json_view.hpp"

#include <flatbuffers/flatbuffers.h>
#include <gtest/gtest.h>
#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::roboplan_backend::host_detail {

/// The frame of one command's canonical JSON. The root `schema_version`
/// (OD-470 (j)) is added when the JSON has none, so the JSON stays 0.4.1's.
inline std::vector<std::uint8_t> CommandFrame(const content_identity::CanonicalValue &json) {
  auto members = json.as_object();
  if (json.find_object_member("schema_version") == nullptr)
    members.emplace_back("schema_version",
                         content_identity::CanonicalValue(
                             static_cast<double>(link::catalog::kExecutionCommandSchemaVersion)));
  return link::json_view::MessageFromJson(
      "ExecutionCommand", content_identity::canonical_json(content_identity::CanonicalValue(std::move(members))));
}

inline std::vector<std::uint8_t> CommandFrameText(const std::string_view json) {
  return CommandFrame(content_identity::parse_canonical_json(
      json, {content_identity::kMaximumArtifactMessageBytes, 65U}));
}

/// A built frame through the host's verifier and typed decoder.
inline Command DecodeCommandFrame(const std::vector<std::uint8_t> &frame) {
  const auto *command = VerifiedExecutionCommand(
      std::string_view(reinterpret_cast<const char *>(frame.data()), frame.size()));
  if (command == nullptr) {
    ADD_FAILURE() << "the built frame does not verify";
    throw std::logic_error("the built frame does not verify");
  }
  return DecodeCommand(*command);
}

inline Command DecodeCommandJson(const std::string_view json) {
  return DecodeCommandFrame(CommandFrameText(json));
}

/// An OperationIntent from its canonical JSON (a sub-table of the schema),
/// decoded with `attribution`.
inline core::OperationIntentDTO DecodeOperationJson(const content_identity::CanonicalValue &json,
                                                    const core::RequestAttributionDTO &attribution) {
  flatbuffers::FlatBufferBuilder builder;
  builder.Finish(link::json_view::FromJson(builder, link::json_view::TableIndex("OperationIntent"), json));
  flatbuffers::Verifier verifier(builder.GetBufferPointer(), builder.GetSize());
  if (!verifier.VerifyBuffer<link::OperationIntent>(nullptr)) {
    ADD_FAILURE() << "the built operation does not verify";
    throw std::logic_error("the built operation does not verify");
  }
  return DecodeOperation(*flatbuffers::GetRoot<link::OperationIntent>(builder.GetBufferPointer()),
                         attribution);
}

/// `decode()` is refused with exactly the typed problem `path` / `kind` (a
/// value refusal); a shape error (ViewError) or another problem fails.
template <class Decode>
::testing::AssertionResult RefusedWith(Decode &&decode, const std::string_view path,
                                       const core::ProblemKind kind) {
  const auto expected = [&] {
    return std::string(path) + " " + link::EnumNameProblemKind(kind);
  };
  try {
    static_cast<void>(decode());
  } catch (const core::ProblemError &error) {
    if (error.problem().path == path && error.problem().problem == kind)
      return ::testing::AssertionSuccess();
    return ::testing::AssertionFailure() << "refused with " << error.what() << ", expected "
                                         << expected();
  }
  return ::testing::AssertionFailure() << "decoded; expected " << expected();
}

inline ::testing::AssertionResult CommandRefusedWith(const std::string_view json,
                                                     const std::string_view path,
                                                     const core::ProblemKind kind) {
  return RefusedWith([&] { return DecodeCommandJson(json); }, path, kind);
}

}  // namespace manyforge::roboplan_backend::host_detail
