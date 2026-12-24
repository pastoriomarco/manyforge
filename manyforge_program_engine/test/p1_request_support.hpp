#pragma once

// P1 requests built from today's JSON (the real producers' fixtures,
// fixtures/real_producers/p1) with the test-only canonical-JSON view, and
// decoded the engine's way (OD-470 (bj) 130): verified, then
// DecodeOperatorCommand on the request's command table.

#include "json_view.hpp"

#include "manyforge_program_engine/program_command_port.hpp"

#include <manyforge_link_schema/p1_generated.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace manyforge::program_engine::test {

[[nodiscard]] inline const link::json_view::EnumDesc &P1CommandValues() {
  namespace jv = link::json_view;
  return jv::Descriptors().enums[jv::EnumIndex("P1Command")];
}
[[nodiscard]] inline link::P1Command P1CommandOf(const std::string_view name) {
  const auto &values = P1CommandValues();
  for (std::size_t i = 0; i < values.count; ++i)
    if (name == values.values[i].name)
      return static_cast<link::P1Command>(values.values[i].value);
  throw std::runtime_error("no P1 command " + std::string(name));
}
[[nodiscard]] inline int P1TableOf(const link::P1Command command) {
  const auto &values = P1CommandValues();
  for (std::size_t i = 0; i < values.count; ++i)
    if (values.values[i].value == static_cast<std::int64_t>(command))
      return values.values[i].table;
  throw std::runtime_error("no P1 command table");
}

/// One request message whose command table is built from today's JSON
/// `request`.
[[nodiscard]] inline std::vector<std::uint8_t> P1RequestBytes(const link::P1Command command,
                                                              const CanonicalValue &request, const std::uint8_t slot,
                                                              const std::uint64_t generation) {
  flatbuffers::FlatBufferBuilder fbb;
  const auto body = link::json_view::FromJson(fbb, P1TableOf(command), request);
  const auto id = link::CreateP1RequestId(fbb, slot, generation);
  const auto frame = link::CreateP1RequestFrame(fbb, id, command, body);
  link::FinishP1RequestBuffer(fbb, link::CreateP1Request(fbb, link::P1RequestMessage::request, frame.Union()));
  return {fbb.GetBufferPointer(), fbb.GetBufferPointer() + fbb.GetSize()};
}

/// The command `name` with today's JSON `request`, through the wire and the
/// port's decoder: the typed command, or its refusal.
[[nodiscard]] inline std::variant<OperatorCommand, TypedError> DecodeP1(const std::string &name,
                                                                       const CanonicalValue &request) {
  const std::vector<std::uint8_t> bytes = P1RequestBytes(P1CommandOf(name), request, 1U, 1U);
  flatbuffers::Verifier verifier(bytes.data(), bytes.size());
  EXPECT_TRUE(link::VerifyP1RequestBuffer(verifier)) << name;
  const link::P1RequestFrame *frame = link::GetP1Request(bytes.data())->message_as_request();
  return DecodeOperatorCommand(frame->request_type(), frame->request());
}

/// A fixture's command (its envelope's `command` and `request`), decoded; a
/// refusal fails the test.
[[nodiscard]] inline OperatorCommand DecodeP1Fixture(const CanonicalValue &envelope) {
  const std::string name = envelope.find_object_member("command")->as_string();
  auto decoded = DecodeP1(name, *envelope.find_object_member("request"));
  if (const auto *refused = std::get_if<TypedError>(&decoded)) {
    ADD_FAILURE() << name << " refused: " << refused->code() << ": " << ErrorJson(*refused);
    return OperatorCommand{};
  }
  return std::get<OperatorCommand>(std::move(decoded));
}

}  // namespace manyforge::program_engine::test
