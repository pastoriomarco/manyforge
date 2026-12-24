// The engine's native node parameters (OD-493, slice S0d): the guard that
// `parameters_digest` stays byte-equal to 0.4.1's on every example Program,
// the per-kind round trips, and the value-source setters against 0.4.1's
// `Replaced`. Vectors: tools/node_parameters_vectors.py (generated at build
// time).

#include "fixture_json.hpp"

#include "manyforge_link_schema/node_parameters_native.generated.hpp"
#include "manyforge_link_schema/schema_json.hpp"

#include <manyforge_content_identity/content_identity.hpp>

#include <gtest/gtest.h>

#include <cmath>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace ci = manyforge::content_identity;
namespace link = manyforge::link;
namespace lp = manyforge::link::params;
namespace sj = manyforge::link::schema_json;
using ci::CanonicalValue;

const CanonicalValue &Vectors() {
  static const CanonicalValue vectors = link::test::ReadFixture(MANYFORGE_NODE_PARAMETER_VECTORS);
  return vectors;
}

const CanonicalValue &Member(const CanonicalValue &object, const std::string_view name) {
  const CanonicalValue *found = object.find_object_member(name);
  if (found == nullptr)
    throw std::runtime_error("vectors: no member " + std::string(name));
  return *found;
}

/// 0.4.1's resolution without sources (attempt_inputs.cpp:113-118): the
/// catalog defaults, then the authored literals.
CanonicalValue OldResolved(const std::string &node_id, const CanonicalValue &literals) {
  std::map<std::string, CanonicalValue> resolved;
  for (const auto &[id, value] : Member(Member(Vectors(), "defaults"), node_id).as_object())
    resolved[id] = value;
  for (const auto &[id, value] : literals.as_object())
    resolved[id] = value;
  CanonicalValue::Object members;
  for (auto &[id, value] : resolved)
    members.emplace_back(id, std::move(value));
  return CanonicalValue(std::move(members));
}

/// 0.4.1's `Replaced` (attempt_inputs.cpp:55-93), verbatim in behaviour.
std::optional<CanonicalValue> Replaced(const CanonicalValue &value, const std::vector<lp::PathSegment> &segments,
                                       const std::size_t at, const CanonicalValue &replacement) {
  if (at == segments.size())
    return replacement;
  const bool last = at + 1U == segments.size();
  if (const auto *index = std::get_if<std::size_t>(&segments[at])) {
    if (!value.is_array() || *index >= value.as_array().size())
      return std::nullopt;
    auto items = value.as_array();
    auto inner = Replaced(items[*index], segments, at + 1U, replacement);
    if (!inner.has_value())
      return std::nullopt;
    items[*index] = std::move(*inner);
    return CanonicalValue(std::move(items));
  }
  const auto &name = std::get<std::string>(segments[at]);
  if (!value.is_object())
    return std::nullopt;
  auto members = value.as_object();
  for (auto &[member, item] : members) {
    if (member != name)
      continue;
    auto inner = Replaced(item, segments, at + 1U, replacement);
    if (!inner.has_value())
      return std::nullopt;
    item = std::move(*inner);
    return CanonicalValue(std::move(members));
  }
  if (!last)
    return std::nullopt;
  members.emplace_back(name, replacement);
  return CanonicalValue(std::move(members));
}

/// 0.4.1's application of one source to the resolved object
/// (attempt_inputs.cpp:330-344): the root replaced, or nullopt.
std::optional<CanonicalValue> OldSet(const CanonicalValue &resolved, const std::vector<lp::PathSegment> &segments,
                                     const CanonicalValue &value) {
  const auto &root = std::get<std::string>(segments.front());
  const CanonicalValue *present = resolved.find_object_member(root);
  if (segments.size() > 1U && present == nullptr)
    return std::nullopt;
  auto replaced = Replaced(present == nullptr ? CanonicalValue() : *present, segments, 1U, value);
  if (!replaced.has_value())
    return std::nullopt;
  auto members = resolved.as_object();
  bool set = false;
  for (auto &[name, item] : members)
    if (name == root) {
      item = std::move(*replaced);
      set = true;
    }
  if (!set)
    members.emplace_back(root, std::move(*replaced));
  return CanonicalValue(std::move(members));
}

std::vector<lp::PathSegment> Segments(const CanonicalValue &list) {
  std::vector<lp::PathSegment> out;
  for (const auto &item : list.as_array()) {
    if (item.is_string())
      out.emplace_back(item.as_string());
    else
      out.emplace_back(static_cast<std::size_t>(item.as_number()));
  }
  return out;
}

/// Splits a value-source path (`a.b[0]`; the vectors' paths have plain names).
std::vector<lp::PathSegment> ParsePath(const std::string &text) {
  std::vector<lp::PathSegment> out;
  std::string name;
  for (std::size_t i = 0U; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '.' || c == '[') {
      if (!name.empty())
        out.emplace_back(std::move(name));
      name.clear();
      if (c == '[') {
        const auto close = text.find(']', i);
        out.emplace_back(static_cast<std::size_t>(std::stoul(text.substr(i + 1U, close - i - 1U))));
        i = close;
      }
      continue;
    }
    name += c;
  }
  if (!name.empty())
    out.emplace_back(std::move(name));
  return out;
}

std::optional<link::ProgramValueType> ValueType(const CanonicalValue *text) {
  if (text == nullptr || !text->is_string())
    return std::nullopt;
  const auto &type = sj::EnumAt(sj::EnumIndex("ProgramValueType"));
  for (std::size_t i = 0U; i < type.count; ++i)
    if (text->as_string() == type.values[i].json)
      return static_cast<link::ProgramValueType>(type.values[i].value);
  throw std::runtime_error("vectors: no Program value type " + text->as_string());
}

link::NodeParameters KindOf(const std::string &node_id) {
  const auto kind = lp::KindOf(node_id);
  if (!kind.has_value())
    throw std::runtime_error("no node kind " + node_id);
  return *kind;
}

/// The authored literals as the Manager's L2 encoder writes them (the
/// production reader, L2 D6), then read by the engine (FromTable).
lp::Parameters ThroughTable(const std::string &node_id, const CanonicalValue &literals) {
  const auto &table_name = Member(Member(Vectors(), "kinds"), node_id).as_string();
  const int table = sj::TableIndex(table_name);
  flatbuffers::FlatBufferBuilder builder;
  builder.Finish(sj::FromCanonicalValue(builder, table, literals));
  const auto &desc = sj::TableAt(table);
  if (desc.verify != nullptr && !desc.verify(builder.GetBufferPointer(), builder.GetSize()))
    throw std::runtime_error(node_id + ": the encoded parameters do not verify");
  return lp::FromTable(KindOf(node_id), flatbuffers::GetRoot<flatbuffers::Table>(builder.GetBufferPointer()));
}

}  // namespace

TEST(NodeParametersNative, CatalogIdentityIsTheBuildsOwn) {
  EXPECT_EQ(lp::kCatalogDigest, Member(Vectors(), "catalog_digest").as_string());
  EXPECT_EQ(lp::kKindCount, Member(Vectors(), "kinds").as_object().size());
  for (const auto &[node_id, table] : Member(Vectors(), "kinds").as_object()) {
    const auto kind = KindOf(node_id);
    EXPECT_EQ(lp::NodeIdOf(kind), node_id);
    EXPECT_EQ(lp::Defaults(kind).index(), static_cast<std::size_t>(kind)) << node_id;
  }
  EXPECT_FALSE(lp::KindOf("no.such_kind").has_value());
}

/// D3: a kind's catalog defaults are its struct's initializers.
TEST(NodeParametersNative, DefaultsAreTheCatalogs) {
  for (const auto &[node_id, defaults] : Member(Vectors(), "defaults").as_object()) {
    const auto kind = KindOf(node_id);
    EXPECT_EQ(ci::canonical_json(lp::ToCanonicalValue(lp::Defaults(kind))), ci::canonical_json(defaults))
        << node_id;
    const auto parameters = lp::ParametersOf(kind);
    const auto held = lp::Defaults(kind);
    for (std::size_t i = 0U; i < parameters.size(); ++i)
      EXPECT_EQ(lp::Present(held, i), parameters[i].has_default) << node_id << "." << parameters[i].id;
  }
}

/// The guard (OD-493): parameters_digest byte-equal to 0.4.1's on every node
/// of every example Program, through the L2 table and through JSON.
TEST(NodeParametersNative, ParametersDigestEqualOnEveryExampleProgram) {
  std::size_t nodes = 0U;
  for (const auto &row : Member(Vectors(), "examples").as_array()) {
    const auto &node_id = Member(row, "node_id").as_string();
    const auto &literals = Member(row, "parameters");
    const std::string where =
        Member(row, "program").as_string() + ":" + Member(row, "instance_id").as_string();
    const auto old_bytes = ci::canonical_json(OldResolved(node_id, literals));
    const auto old_digest = ci::sha256_digest(old_bytes);
    // The 0.4.1 C++ computation agrees with the runner's (Python rfc8785).
    ASSERT_EQ(old_digest, Member(row, "digest").as_string()) << where;

    const auto typed = ThroughTable(node_id, literals);
    EXPECT_EQ(lp::CanonicalJson(typed), old_bytes) << where;
    EXPECT_EQ(lp::ParametersDigest(typed), old_digest) << where;

    lp::Parameters parsed;
    const auto problem = lp::FromCanonicalValue(KindOf(node_id), literals, parsed);
    ASSERT_FALSE(problem.has_value()) << where << ": " << static_cast<int>(problem->code) << " "
                                      << problem->member;
    EXPECT_EQ(parsed, typed) << where;
    ++nodes;
  }
  EXPECT_GE(nodes, 600U);
}

/// Every value source of every example Program: its path compiles, and the
/// setter gives 0.4.1's result for a value of the source's declared type.
TEST(NodeParametersNative, ExampleValueSourcesSetAsBefore) {
  std::size_t sources = 0U;
  for (const auto &row : Member(Vectors(), "examples").as_array()) {
    const auto &node_id = Member(row, "node_id").as_string();
    const auto &literals = Member(row, "parameters");
    const auto kind = KindOf(node_id);
    for (const auto &source : Member(row, "sources").as_array()) {
      const auto &path_text = Member(source, "path").as_string();
      const std::string where = Member(row, "instance_id").as_string() + "." + path_text;
      const auto segments = ParsePath(path_text);
      const auto compiled = lp::CompilePath(kind, segments);
      ASSERT_TRUE(std::holds_alternative<lp::ParameterPath>(compiled))
          << where << ": " << static_cast<int>(std::get<lp::PathProblem>(compiled));
      const auto &value = Member(source, "value");
      auto typed = ThroughTable(node_id, literals);
      const auto problem =
          lp::Set(typed, std::get<lp::ParameterPath>(compiled), value, ValueType(source.find_object_member("value_type")));
      const auto expected = OldSet(OldResolved(node_id, literals), segments, value);
      ASSERT_TRUE(expected.has_value()) << where;
      ASSERT_FALSE(problem.has_value()) << where << ": " << static_cast<int>(problem->code) << " "
                                        << problem->member;
      EXPECT_EQ(lp::CanonicalJson(typed), ci::canonical_json(*expected)) << where;
      ++sources;
    }
  }
  EXPECT_GE(sources, 400U);
}

/// Every kind, every union arm and enum value in turn, every member present:
/// JSON -> L2 table -> native -> JSON, and JSON -> native -> JSON.
TEST(NodeParametersNative, EveryKindRoundTrips) {
  std::map<std::string, std::size_t> kinds;
  for (const auto &row : Member(Vectors(), "samples").as_array()) {
    const auto &node_id = Member(row, "node_id").as_string();
    const auto &sample = Member(row, "parameters");
    const std::string where = node_id + "#" + std::to_string(static_cast<int>(Member(row, "variant").as_number()));
    const auto expected = ci::canonical_json(OldResolved(node_id, sample));
    lp::Parameters typed;
    ASSERT_NO_THROW(typed = ThroughTable(node_id, sample)) << where;
    EXPECT_EQ(lp::CanonicalJson(typed), expected) << where;
    lp::Parameters parsed;
    const auto problem = lp::FromCanonicalValue(KindOf(node_id), sample, parsed);
    ASSERT_FALSE(problem.has_value()) << where << ": " << static_cast<int>(problem->code) << " "
                                      << problem->member;
    EXPECT_EQ(lp::CanonicalJson(parsed), expected) << where;
    EXPECT_EQ(parsed, typed) << where;
    ++kinds[node_id];
  }
  EXPECT_EQ(kinds.size(), lp::kKindCount);
}

/// Every path into every sample (whole members, list items, map entries, an
/// added map entry, members of the held union arm, changed leaves): the
/// setter gives 0.4.1's `Replaced` result.
TEST(NodeParametersNative, EveryPathSetsAsReplaced) {
  std::size_t checked = 0U;
  for (const auto &row : Member(Vectors(), "samples").as_array()) {
    const auto &node_id = Member(row, "node_id").as_string();
    const auto kind = KindOf(node_id);
    const auto &sample = Member(row, "parameters");
    const auto base = lp::FromTable(kind, nullptr);
    lp::Parameters typed;
    ASSERT_FALSE(lp::FromCanonicalValue(kind, sample, typed).has_value()) << node_id;
    const auto resolved = OldResolved(node_id, sample);
    for (const auto &set : Member(row, "sets").as_array()) {
      const auto segments = Segments(Member(set, "segments"));
      std::string where = node_id;
      for (const auto &s : segments)
        where += std::holds_alternative<std::string>(s) ? "." + std::get<std::string>(s)
                                                        : "[" + std::to_string(std::get<std::size_t>(s)) + "]";
      const auto compiled = lp::CompilePath(kind, segments);
      ASSERT_TRUE(std::holds_alternative<lp::ParameterPath>(compiled))
          << where << ": " << static_cast<int>(std::get<lp::PathProblem>(compiled));
      const auto expected = OldSet(resolved, segments, Member(set, "value"));
      ASSERT_TRUE(expected.has_value()) << where;
      auto copy = typed;
      const auto problem = lp::Set(copy, std::get<lp::ParameterPath>(compiled), Member(set, "value"),
                                   ValueType(set.find_object_member("value_type")));
      ASSERT_FALSE(problem.has_value()) << where << ": " << static_cast<int>(problem->code) << " "
                                        << problem->member;
      EXPECT_EQ(lp::CanonicalJson(copy), ci::canonical_json(*expected)) << where;
      ++checked;
    }
    static_cast<void>(base);
  }
  EXPECT_GE(checked, 10000U);
}

/// The paths 0.4.1's `Replaced` refuses are refused (kNoValueAtPath), and the
/// value is left unchanged.
TEST(NodeParametersNative, PathsWithoutValueAreRefused) {
  const auto kind = KindOf("motion.move_to_pose");
  lp::Parameters typed = lp::Defaults(kind);
  const auto unchanged = lp::CanonicalJson(typed);
  // `goal` is absent: a step beneath it names no value.
  const std::vector<lp::PathSegment> beneath{std::string("goal"), std::string("position_m"), std::size_t{0}};
  const auto compiled = lp::CompilePath(kind, beneath);
  ASSERT_TRUE(std::holds_alternative<lp::ParameterPath>(compiled));
  const auto problem = lp::Set(typed, std::get<lp::ParameterPath>(compiled), CanonicalValue(1.0));
  ASSERT_TRUE(problem.has_value());
  EXPECT_EQ(problem->code, lp::ValueProblem::kNoValueAtPath);
  EXPECT_EQ(lp::CanonicalJson(typed), unchanged);
  // A wrong-typed value is refused typed, nothing changes.
  const std::vector<lp::PathSegment> scale{std::string("velocity_scale")};
  const auto scale_path = std::get<lp::ParameterPath>(lp::CompilePath(kind, scale));
  const auto wrong = lp::Set(typed, scale_path, CanonicalValue("fast"));
  ASSERT_TRUE(wrong.has_value());
  EXPECT_EQ(wrong->code, lp::ValueProblem::kWrongType);
  EXPECT_EQ(lp::CanonicalJson(typed), unchanged);
  // Paths that name nothing in the schema do not compile.
  const std::vector<lp::PathSegment> unknown{std::string("no_such_parameter")};
  EXPECT_EQ(std::get<lp::PathProblem>(lp::CompilePath(kind, unknown)), lp::PathProblem::kNotAParameter);
  const std::vector<lp::PathSegment> member{std::string("goal"), std::string("no_such_member")};
  EXPECT_EQ(std::get<lp::PathProblem>(lp::CompilePath(kind, member)), lp::PathProblem::kNoSuchMember);
  const std::vector<lp::PathSegment> into_scalar{std::string("velocity_scale"), std::string("x")};
  EXPECT_EQ(std::get<lp::PathProblem>(lp::CompilePath(kind, into_scalar)), lp::PathProblem::kNotAnObject);
  const std::vector<lp::PathSegment> index_object{std::string("goal"), std::size_t{0}};
  EXPECT_EQ(std::get<lp::PathProblem>(lp::CompilePath(kind, index_object)), lp::PathProblem::kNotAList);
}

/// C3: a list longer than its capacity is refused typed when set.
TEST(NodeParametersNative, ListOverCapacityIsRefused) {
  const auto kind = KindOf("motion.move_to_pose");
  lp::Parameters typed = lp::Defaults(kind);
  const std::vector<lp::PathSegment> triggers{std::string("triggers")};
  const auto path = std::get<lp::ParameterPath>(lp::CompilePath(kind, triggers));
  CanonicalValue::Array nine(9U, CanonicalValue(CanonicalValue::Object{}));
  const auto problem = lp::Set(typed, path, CanonicalValue(std::move(nine)));
  ASSERT_TRUE(problem.has_value());
  EXPECT_EQ(problem->code, lp::ValueProblem::kCapacityExceeded);
}
