#pragma once

// Shared loader for real-producer golden JSON fixtures (DX-4324 / DX-4325).
// Fixtures live under:
//   manyforge_program_engine/test/fixtures/real_producers/<link>/<name>.json
// where <link> is one of "p1", "l1", "l2", "l3".

#include "json_view.hpp"

#include "manyforge_program_engine/json_text.hpp"
#include "manyforge_program_engine/types.hpp"
#include "manyforge_program_engine/run_event.hpp"

#include <manyforge_private_stream/engine_link.hpp>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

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

/// An L1 fixture's frame bytes: its canonical JSON read by the test-only
/// json_view into the L1 root (OD-470 (b)), a union it does not name taken
/// from `hints` (`{"L1Result", "target_submit"}`). A fixture that is no valid
/// L1 frame throws.
[[nodiscard]] inline std::vector<std::uint8_t> LoadL1FrameBytes(const std::string_view name,
                                                                const link::json_view::Hints &hints = {}) {
  auto text = ReadFixtureText("l1", name);
  if (text.ends_with('\n'))
    text.pop_back();
  return link::json_view::MessageFromJson("L1Frame", text, hints);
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

/// `base` (a real producer's members) with the members a test varies written
/// over it: where both are objects the change is written over the base's the
/// same way; any other member is replaced, or added where the base omits it
/// (the schema's strict reading refuses a member it does not know).
[[nodiscard]] inline CanonicalValue::Object Overlaid(CanonicalValue::Object base, CanonicalValue::Object changes) {
  for (auto &[name, change] : changes) {
    auto member = base.begin();
    while (member != base.end() && member->first != name)
      ++member;
    if (member == base.end())
      base.emplace_back(std::move(name), std::move(change));
    else if (member->second.is_object() && change.is_object())
      member->second = CanonicalValue(Overlaid(member->second.as_object(), change.as_object()));
    else
      member->second = std::move(change);
  }
  return base;
}

/// The `value` of L1 fixture `name` with `changes` written over it (Overlaid).
[[nodiscard]] inline CanonicalValue::Object L1FixtureValue(const std::string_view name,
                                                           CanonicalValue::Object changes = {}) {
  CanonicalValue::Object frame = LoadFixtureObject("l1", name);
  for (auto &[member, value] : frame)
    if (member == "value" && value.is_object())
      return Overlaid(value.as_object(), std::move(changes));
  throw std::runtime_error("L1 fixture has no object value: " + std::string(name));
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

/// P1 fixture `name`'s members (LoadP1Members) with `changes` written over
/// them (Overlaid).
[[nodiscard]] inline CanonicalValue::Object P1FixtureMembers(const std::string_view name,
                                                             CanonicalValue::Object changes = {}) {
  return Overlaid(LoadP1Members(name), std::move(changes));
}

/// A Reset's request members as its real producer writes them (P1 fixture),
/// keyed `key`, its choices off but those `choices` names. Its fences are left
/// out: CycleRig::Post takes them from the current cycle, as the GUI takes
/// them from `cycle_status`.
[[nodiscard]] inline CanonicalValue::Object ResetCycleMembers(const std::string &key,
                                                              CanonicalValue::Object choices = {}) {
  CanonicalValue::Object members = P1FixtureMembers("reset_cycle", {{"request_key", CanonicalValue(key)},
                                                                    {"reload_initial_scene", CanonicalValue(false)},
                                                                    {"reset_robot_position", CanonicalValue(false)},
                                                                    {"reset_stored_values", CanonicalValue(false)}});
  std::erase_if(members, [](const auto &member) {
    return member.first == "program_run_id" || member.first == "expected_cycle_generation" ||
           member.first == "expected_claim_generation" || member.first == "terminal_reference" ||
           member.first == "settlement_evidence_digest";
  });
  return Overlaid(std::move(members), std::move(choices));
}

}  // namespace manyforge::program_engine::test_fixtures
