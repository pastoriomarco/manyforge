#pragma once

// Shared loader for real-producer golden JSON fixtures (DX-4324 / DX-4325).
// Fixtures live under:
//   manyforge_program_engine/test/fixtures/real_producers/<link>/<name>.json
// where <link> is one of "p1", "l1", "l2", "l3".

#include "manyforge_program_engine/json_text.hpp"
#include "manyforge_program_engine/types.hpp"
#include "manyforge_private_stream/engine_link.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace manyforge::program_engine::test_fixtures {

[[nodiscard]] inline std::filesystem::path FixturesRoot() {
#ifdef REAL_PRODUCER_FIXTURES_DIR
  return std::filesystem::path(REAL_PRODUCER_FIXTURES_DIR);
#else
  return std::filesystem::path(__FILE__).parent_path() / "fixtures" / "real_producers";
#endif
}

[[nodiscard]] inline std::string ReadFixtureText(const std::string_view link,
                                                 const std::string_view name) {
  const std::filesystem::path path =
      FixturesRoot() / std::string(link) / (std::string(name) + ".json");
  std::ifstream input(path);
  if (!input.is_open())
    throw std::runtime_error("cannot open real-producer fixture: " + path.string());
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

[[nodiscard]] inline CanonicalValue LoadFixtureValue(const std::string_view link,
                                                     const std::string_view name) {
  const std::string text = ReadFixtureText(link, name);
  auto parsed = json_text::Parse(text, 4U * 1024U * 1024U);
  if (!std::holds_alternative<CanonicalValue>(parsed))
    throw std::runtime_error("real-producer fixture is not valid JSON: " +
                             std::string(link) + "/" + std::string(name));
  return std::move(std::get<CanonicalValue>(parsed));
}

[[nodiscard]] inline engine_link::ReceiverFrame LoadL1Frame(const std::string_view name) {
  auto text = ReadFixtureText("l1", name);
  if (text.ends_with('\n'))
    text.pop_back();
  return engine_link::DecodeReceiverFrame(text, engine_link::kMaximumHostFrameBytes);
}

inline void ReplaceFixtureMember(CanonicalValue::Object &object, const std::string_view name,
                                 CanonicalValue value) {
  for (auto &[key, member] : object) {
    if (key == name) {
      member = std::move(value);
      return;
    }
  }
  throw std::runtime_error("missing producer fixture member: " + std::string(name));
}

[[nodiscard]] inline CanonicalValue::Object LoadFixtureObject(const std::string_view link,
                                                              const std::string_view name) {
  CanonicalValue value = LoadFixtureValue(link, name);
  if (!value.is_object())
    throw std::runtime_error("real-producer fixture root is not an object: " +
                             std::string(link) + "/" + std::string(name));
  return value.as_object();
}

/// For a P1 fixture (`{"api_version", "command", "request"}`): returns `request.body`
/// for scoped run commands or `request` for unscoped commands.
[[nodiscard]] inline CanonicalValue::Object LoadP1Members(const std::string_view name) {
  const CanonicalValue envelope = LoadFixtureValue("p1", name);
  const CanonicalValue *request = envelope.find_object_member("request");
  if (request == nullptr || !request->is_object())
    throw std::runtime_error("P1 fixture missing request object: " + std::string(name));
  if (const CanonicalValue *body = request->find_object_member("body");
      body != nullptr && body->is_object() &&
      request->find_object_member("program_run_id") != nullptr &&
      request->as_object().size() == 2U)
    return body->as_object();
  return request->as_object();
}

}  // namespace manyforge::program_engine::test_fixtures
