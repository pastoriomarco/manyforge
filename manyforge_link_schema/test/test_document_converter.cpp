// The production converter of the typed L2 documents (OD-493 G-cat2, L2 D6;
// document_converter.hpp): every example Program, as the Manager holds it,
// through the generic L2 answer path and back byte for byte; every L2 result
// and every node-parameter kind the same way (descriptor-driven: no per-kind
// code); and the typed refusals: a capacity passed, a shape the schema does
// not have, the message's byte bound, an unknown request.

#include "manyforge_link_schema/document_converter.hpp"
#include "manyforge_link_schema/l2_link_generated.h"
#include "manyforge_link_schema/link_catalog.generated.hpp"
#include "manyforge_link_schema/link_minimal.generated.hpp"

#include <gtest/gtest.h>

#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace doc = manyforge::link::document;
namespace sj = manyforge::link::schema_json;
namespace ln = manyforge::link;
namespace ci = manyforge::content_identity;
using ci::CanonicalValue;
using Object = CanonicalValue::Object;

constexpr std::string_view kProgramsDir = MANYFORGE_EXAMPLE_PROGRAMS_DIR;

std::string ReadFile(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream bytes;
  bytes << in.rdbuf();
  return bytes.str();
}

CanonicalValue Parse(const std::string &bytes) {
  return ci::parse_canonical_json(
      bytes, {ci::kMaximumArtifactMessageBytes, ci::kMaximumCanonicalJsonDepth, ci::kMaximumCanonicalJsonNodes});
}

ln::Encoder L2Encoder() {
  return ln::Encoder(ln::catalog::kL2FrameAnswerBytes, ln::catalog::kL2FrameAnswerOffsets, false);
}

/// The verified frame's result (the L2 root's verifier options), else null.
const ln::L2ResultFrame *ResultOf(const std::span<const std::uint8_t> bytes) {
  flatbuffers::Verifier::Options options;
  options.max_depth = ln::catalog::kL2FrameVerifierMaxDepth;
  options.max_tables = ln::catalog::kL2FrameVerifierMaxTables;
  flatbuffers::Verifier verifier(bytes.data(), bytes.size(), options);
  if (!ln::VerifyL2FrameBuffer(verifier)) return nullptr;
  return ln::GetL2Frame(bytes.data())->message_as_result();
}

/// The L2Request value of the same name as L2Result value `result`.
const sj::EnumValueDesc &RequestOf(const sj::EnumValueDesc &result) {
  const auto &requests = sj::EnumAt(sj::EnumIndex("L2Request"));
  for (std::size_t i = 1; i < requests.count; ++i)
    if (std::string_view(requests.values[i].name) == result.name) return requests.values[i];
  ADD_FAILURE() << "no request for " << result.name;
  return requests.values[0];
}

/// `value` as the answer to `element`/`command`, then read back from the
/// verified frame: the canonical JSON of the result table.
std::string AnswerRoundTrip(const std::string_view element, const std::string_view command,
                            const CanonicalValue &value, const int result_table) {
  auto e = L2Encoder();
  const auto frame = doc::EncodeL2Result(e, 42U, element, command, value);
  EXPECT_TRUE(frame.ok()) << frame.refusal.path;
  if (!frame.ok()) return {};
  const auto *result = ResultOf(frame.bytes);
  EXPECT_NE(result, nullptr);
  if (result == nullptr) return {};
  EXPECT_EQ(result->request_id(), 42U);
  EXPECT_EQ(result->error(), nullptr);
  return sj::CanonicalJson(reinterpret_cast<const flatbuffers::Table *>(result->value()), result_table);
}

struct Example {
  std::string kind;
  std::string name;
  std::string detail;
};

std::vector<Example> Examples() {
  std::vector<Example> rows;
  std::istringstream lines(ReadFile(std::string(kProgramsDir) + "/programs.txt"));
  std::string line;
  while (std::getline(lines, line)) {
    if (line.empty()) continue;
    const auto a = line.find('\t');
    const auto b = line.find('\t', a + 1U);
    rows.push_back({line.substr(0, a), line.substr(a + 1U, b - a - 1U), line.substr(b + 1U)});
  }
  return rows;
}

/// The first example Program (the refusal tests mutate it).
CanonicalValue FirstProgram() {
  for (const auto &row : Examples())
    if (row.kind == "program") return Parse(ReadFile(std::string(kProgramsDir) + "/" + row.detail));
  ADD_FAILURE() << "no example Program";
  return CanonicalValue(Object{});
}

CanonicalValue ProgramAnswer(CanonicalValue program) {
  const auto revision = *program.find_object_member("program_revision");
  return CanonicalValue(Object{
      {"read", CanonicalValue("applied_program")},
      {"value", CanonicalValue(Object{{"program", std::move(program)}, {"program_revision", revision}})}});
}

/// `object` with member `name` set to `value`.
CanonicalValue With(const CanonicalValue &object, const std::string &name, CanonicalValue value) {
  Object out;
  bool set = false;
  for (const auto &[k, v] : object.as_object()) {
    if (k == name) {
      out.emplace_back(k, value);
      set = true;
    } else {
      out.emplace_back(k, v);
    }
  }
  if (!set) out.emplace_back(name, std::move(value));
  return CanonicalValue(std::move(out));
}

// --- round trips ----------------------------------------------------------------------

/// Every example Program (examples/, normalized by the Program loader as the
/// Manager stores it) inside the applied_program answer, read back from the
/// verified frame byte for byte. Examples whose expressions need the built
/// manyforge_headless_py module are named, not run (programs.txt
/// `unavailable`); a refused example fails.
TEST(DocumentConverter, EveryExampleProgramRoundTrips) {
  const auto table = sj::TableIndex("ManagerAppliedProgramResult");
  std::size_t converted = 0U;
  for (const auto &row : Examples()) {
    if (row.kind == "unavailable") {
      std::cout << "[ NOT RUN  ] " << row.name << ": " << row.detail.substr(0, 120) << "\n";
      continue;
    }
    ASSERT_EQ(row.kind, "program") << row.name << ": " << row.detail;
    const auto program = Parse(ReadFile(std::string(kProgramsDir) + "/" + row.detail));
    const auto answer = ProgramAnswer(program);
    EXPECT_EQ(AnswerRoundTrip("manager", "applied_program", answer, table), ci::canonical_json(answer))
        << row.name;
    ++converted;
  }
  EXPECT_GE(converted, 40U);
}

/// Every L2 answer (each L2Result value: the scene and manager elements'
/// documents, binding, status, graph, node environment, frame facts, ...):
/// its generated minimal instance and, per vector member, the instance with
/// one minimal element, as JSON through EncodeL2Result and back. The
/// applied_program answer is the example Programs' (above): a minimal
/// ProgramNode's node_id "" names no node kind, so its JSON has no arm.
TEST(DocumentConverter, EveryL2ResultRoundTrips) {
  const auto &results = sj::EnumAt(sj::EnumIndex("L2Result"));
  std::size_t checked = 0U;
  for (std::size_t i = 1; i < results.count; ++i) {
    const auto &result = results.values[i];
    if (std::string_view(result.name) == "manager_applied_program") continue;
    const auto &request = RequestOf(result);
    const std::string name = sj::TableAt(result.table).name;
    for (const auto &row : ln::minimal::Rows()) {
      if (row.name != name && !(row.name.starts_with(name + ".") && row.name.find('.', name.size() + 1U) ==
                                                                         std::string_view::npos))
        continue;
      auto e = L2Encoder();
      e.Begin();
      const auto offset = row.encode(e);
      ASSERT_FALSE(e.failed()) << row.name;
      e.builder().Finish(offset);
      const auto json = sj::ToCanonicalValue(flatbuffers::GetRoot<flatbuffers::Table>(e.builder().GetBufferPointer()),
                                             result.table);
      EXPECT_EQ(AnswerRoundTrip(request.element, request.command, json, result.table), ci::canonical_json(json))
          << row.name;
      ++checked;
    }
  }
  EXPECT_GE(checked, results.count - 2U);
}

/// Every node kind's parameters (the NodeParameters union keyed by node_id,
/// generated from node_catalog.yaml: OD-493, slice S0d): each kind's minimal
/// instance and its one-element vector forms through the same converter, by
/// descriptor only. Runs over whatever node_parameters.fbs the build has, so
/// S0d's regenerated schema is covered without a change here.
TEST(DocumentConverter, EveryNodeParameterKindRoundTrips) {
  const auto &kinds = sj::EnumAt(sj::EnumIndex("NodeParameters"));
  std::size_t checked = 0U;
  for (std::size_t i = 1; i < kinds.count; ++i) {
    const std::string name = sj::TableAt(kinds.values[i].table).name;
    for (const auto &row : ln::minimal::Rows()) {
      if (row.name != name && !(row.name.starts_with(name + ".") && row.name.find('.', name.size() + 1U) ==
                                                                         std::string_view::npos))
        continue;
      auto e = L2Encoder();
      e.Begin();
      const auto offset = row.encode(e);
      ASSERT_FALSE(e.failed()) << row.name;
      e.builder().Finish(offset);
      const auto json = sj::ToCanonicalValue(flatbuffers::GetRoot<flatbuffers::Table>(e.builder().GetBufferPointer()),
                                             kinds.values[i].table);
      auto back = L2Encoder();
      back.Begin();
      const auto converted = doc::Convert(back, kinds.values[i].table, json);
      ASSERT_TRUE(converted.ok()) << row.name << ": " << converted.refusal.path;
      back.builder().Finish(converted.offset);
      EXPECT_EQ(sj::CanonicalJson(flatbuffers::GetRoot<flatbuffers::Table>(back.builder().GetBufferPointer()),
                                  kinds.values[i].table),
                ci::canonical_json(json))
          << row.name;
      ++checked;
    }
  }
  EXPECT_GE(checked, kinds.count - 1U);
}

// --- refusals -------------------------------------------------------------------------

/// A vector past its capacity (ProgramCompatibility.requires, 4096:
/// kMaxProgramRoleRequirements) is refused typed; nothing is sent.
TEST(DocumentConverter, AVectorOverItsCapacityIsRefused) {
  const auto program = FirstProgram();
  const auto at = [&](const std::size_t count) {
    CanonicalValue::Array roles;
    for (std::size_t i = 0; i < count; ++i) roles.emplace_back("r" + std::to_string(100000U + i));
    const auto *compatibility = program.find_object_member("compatibility");
    const auto base = compatibility != nullptr ? *compatibility : CanonicalValue(Object{});
    return ProgramAnswer(With(program, "compatibility", With(base, "requires", CanonicalValue(roles))));
  };
  auto e = L2Encoder();
  EXPECT_TRUE(doc::EncodeL2Result(e, 1U, "manager", "applied_program", at(4096U)).ok());
  const auto refused = doc::EncodeL2Result(e, 1U, "manager", "applied_program", at(4097U));
  EXPECT_EQ(refused.refusal.error, doc::DocumentError::kCapacityExceeded);
  EXPECT_NE(refused.refusal.path.find("requires"), std::string::npos) << refused.refusal.path;
  EXPECT_EQ(refused.refusal.problem, ln::ProblemKind::too_large);
  EXPECT_TRUE(refused.bytes.empty());
}

/// A string past its capacity (an identity, 128 bytes: OD-487 item 27) and a
/// fixed-size array past its size (a pose's four orientation components).
TEST(DocumentConverter, AStringOrFixedArrayOverItsCapacityIsRefused) {
  const auto attachment = [](const std::size_t bytes) {
    const CanonicalValue id(std::string(bytes, 'a'));
    return CanonicalValue(Object{{"carried_object_attachment_id", id},
                                 {"carried_object_attachment_revision", CanonicalValue("r")},
                                 {"command_target_id", CanonicalValue("t")},
                                 {"controllable_component_id", CanonicalValue("c")},
                                 {"scene_resource_id", CanonicalValue("s")}});
  };
  const auto table = sj::TableIndex("SceneRevisionAttachment");
  auto e = L2Encoder();
  e.Begin();
  EXPECT_TRUE(doc::Convert(e, table, attachment(128U)).ok());
  e.Begin();
  const auto refused = doc::Convert(e, table, attachment(129U));
  EXPECT_EQ(refused.refusal.error, doc::DocumentError::kCapacityExceeded);
  EXPECT_EQ(e.error(), ln::EncodeError::kCapacityExceeded);

  const auto pose = [](const std::size_t components) {
    CanonicalValue::Array orientation(components, CanonicalValue(0.5));
    return CanonicalValue(Object{{"orientation_xyzw", CanonicalValue(orientation)},
                                 {"position_m", CanonicalValue(Object{{"x", CanonicalValue(0.0)},
                                                                      {"y", CanonicalValue(0.0)},
                                                                      {"z", CanonicalValue(0.0)}})}});
  };
  const auto pose_table = sj::TableIndex("PoseInCell");
  e.Begin();
  EXPECT_TRUE(doc::Convert(e, pose_table, pose(4U)).ok());
  e.Begin();
  EXPECT_EQ(doc::Convert(e, pose_table, pose(5U)).refusal.error, doc::DocumentError::kCapacityExceeded);
}

/// A member of the wrong type, and a member the schema does not have, are
/// shape refusals (the producer and the schema disagree).
TEST(DocumentConverter, AShapeMismatchIsRefused) {
  const auto program = FirstProgram();
  auto e = L2Encoder();
  const auto wrong_type = doc::EncodeL2Result(
      e, 1U, "manager", "applied_program", ProgramAnswer(With(program, "program_profile", CanonicalValue(3.0))));
  EXPECT_EQ(wrong_type.refusal.error, doc::DocumentError::kShape);
  EXPECT_NE(wrong_type.refusal.path.find("program_profile"), std::string::npos) << wrong_type.refusal.path;
  const auto unknown = doc::EncodeL2Result(e, 1U, "manager", "applied_program",
                                           ProgramAnswer(With(program, "not_in_the_schema", CanonicalValue(true))));
  EXPECT_EQ(unknown.refusal.error, doc::DocumentError::kShape);
  EXPECT_TRUE(unknown.bytes.empty());
}

/// The reader's refusal is typed (C19): the ProblemKind, the table, the member
/// and one exact path, no text to parse. Two different missing members of one
/// table are two different refusals.
TEST(DocumentConverter, ASchemaRefusalNamesItsKindTableMemberAndExactPath) {
  const auto refused = [&](const char *table, CanonicalValue json) {
    flatbuffers::FlatBufferBuilder builder;
    try {
      static_cast<void>(sj::FromCanonicalValue(builder, sj::TableIndex(table), json));
    } catch (const sj::SchemaJsonError &error) {
      return error;
    }
    ADD_FAILURE() << "the schema took the value";
    return sj::SchemaJsonError(ln::ProblemKind::mismatch, "", "", "");
  };
  // ErrorCause: `code` and `producer` are both required.
  const auto no_producer = refused("ErrorCause", CanonicalValue(Object{{"code", CanonicalValue("c")}}));
  EXPECT_EQ(no_producer.kind(), ln::ProblemKind::missing);
  EXPECT_EQ(no_producer.table(), "ErrorCause");
  EXPECT_EQ(no_producer.member(), "producer");
  EXPECT_EQ(no_producer.path(), ".ErrorCause.producer");
  const auto no_code = refused("ErrorCause", CanonicalValue(Object{{"producer", CanonicalValue("p")}}));
  EXPECT_EQ(no_code.kind(), ln::ProblemKind::missing);
  EXPECT_EQ(no_code.member(), "code");
  EXPECT_EQ(no_code.path(), ".ErrorCause.code");
  const auto unknown = refused("ErrorCause", CanonicalValue(Object{{"code", CanonicalValue("c")},
                                                                   {"producer", CanonicalValue("p")},
                                                                   {"not_a_member", CanonicalValue(true)}}));
  EXPECT_EQ(unknown.kind(), ln::ProblemKind::unknown_member);
  EXPECT_EQ(unknown.member(), "not_a_member");
  EXPECT_EQ(unknown.path(), ".ErrorCause.not_a_member");
  const auto wrong = refused("ErrorCause", CanonicalValue(Object{{"code", CanonicalValue(3.0)},
                                                                 {"producer", CanonicalValue("p")}}));
  EXPECT_EQ(wrong.kind(), ln::ProblemKind::wrong_type);
  EXPECT_EQ(wrong.member(), "code");
  EXPECT_EQ(wrong.path(), ".ErrorCause.code");
}

/// A document past the message's byte bound is refused kOversized.
TEST(DocumentConverter, AnOversizedAnswerIsRefused) {
  ln::Encoder small(1024U, 1024U, false);
  const auto refused = doc::EncodeL2Result(small, 1U, "manager", "applied_program", ProgramAnswer(FirstProgram()));
  EXPECT_EQ(refused.refusal.error, doc::DocumentError::kOversized);
  EXPECT_TRUE(refused.bytes.empty());
}

/// An element/command L2 does not serve has no result arm.
TEST(DocumentConverter, AnUnknownRequestHasNoResult) {
  auto e = L2Encoder();
  EXPECT_EQ(doc::EncodeL2Result(e, 1U, "manager", "no_such_read", CanonicalValue(Object{})).refusal.error,
            doc::DocumentError::kShape);
  EXPECT_EQ(doc::EncodeL2Result(e, 1U, "scene", "applied_program", CanonicalValue(Object{})).refusal.error,
            doc::DocumentError::kShape);
}

}  // namespace
