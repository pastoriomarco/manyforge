// Round trip of every message type (C7, OD-470): for each table of the link
// schemas, a sample JSON with every member present and one with every optional
// member absent or null converts to FlatBuffers, passes flatc's verifier for
// that table, and converts back to the identical canonical JSON. Then every
// request, accepted, result and fact union value of L1, L2 and L3 and every
// execution command and reply goes through its whole message (envelope
// included) the same way. L2 D6: the typed documents the Manager builds from
// its canonical JSON (FromCanonicalValue, Encoder::Adopt, `In::built`) read
// back byte-identical from their enclosing message.

#include "json_view.hpp"
#include "manyforge_link_schema/l2_link_encode.generated.hpp"
#include "manyforge_link_schema/link_catalog.generated.hpp"
#include "manyforge_link_schema/manager_status_encode.generated.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace jv = manyforge::link::json_view;
namespace cat = manyforge::link::catalog;
using jv::CanonicalValue;
using Object = CanonicalValue::Object;
namespace ci = manyforge::content_identity;

const jv::Catalog &C() { return jv::Descriptors(); }

CanonicalValue Sample(int table, bool full, int depth);

CanonicalValue AnyValue(bool full) {
  if (!full) return CanonicalValue(nullptr);
  return CanonicalValue(Object{{"a", CanonicalValue(CanonicalValue::Array{
                                         CanonicalValue(1.0), CanonicalValue("x"), CanonicalValue(true),
                                         CanonicalValue(nullptr)})}});
}

CanonicalValue Scalar(const jv::FieldDesc &f, bool full) {
  using K = jv::FieldKind;
  if (f.kind == K::kEnum) {
    const auto &e = C().enums[f.ref];
    return CanonicalValue(std::string(e.values[full ? e.count - 1U : 0U].json));
  }
  switch (f.kind) {
    case K::kBool: return CanonicalValue(full);
    case K::kF32: case K::kF64: return CanonicalValue(full ? 1.5 : 0.25);
    case K::kU64:
      // Beyond the JSON safe range: decimal text, as today's codec writes it.
      return full ? CanonicalValue("18446744073709551615") : CanonicalValue(7.0);
    case K::kI64: return full ? CanonicalValue("-9007199254740993") : CanonicalValue(-7.0);
    case K::kI8: case K::kI16: case K::kI32: return CanonicalValue(-3.0);
    default: return CanonicalValue(3.0);
  }
}

/// The union value a sample takes: the last when full, else the first.
const jv::EnumValueDesc &SampleArm(const jv::FieldDesc &f, bool full) {
  const auto &u = C().enums[f.ref];
  return u.values[full ? u.count - 1U : 1U];
}

/// The first name of a union value's `json` (an arm shared by several codes
/// lists them space-separated, OD-520).
std::string_view FirstName(std::string_view json) { return json.substr(0, json.find(' ')); }

/// Whether a union value's space-separated `json` lists `name`.
bool Lists(std::string_view json, std::string_view name) {
  for (std::size_t at = 0; at <= json.size();) {
    const std::size_t end = std::min(json.find(' ', at), json.size());
    if (json.substr(at, end - at) == name) return true;
    at = end + 1U;
  }
  return false;
}

/// The value of union field `f` that lists `json`, or nullptr.
const jv::EnumValueDesc *ArmNamed(const jv::FieldDesc &f, std::string_view json) {
  const auto &u = C().enums[f.ref];
  for (std::size_t i = 1; i < u.count; ++i)
    if (Lists(u.values[i].json, json)) return &u.values[i];
  return nullptr;
}

/// The enum of the field of `t` whose JSON member is `json`, or nullptr when
/// that member is no enum field (a string, or a view-only member).
const jv::EnumDesc *SiblingEnum(const jv::TableDesc &t, std::string_view json) {
  for (std::size_t i = 0; i < t.count; ++i)
    if (std::string_view(t.fields[i].json) == json && t.fields[i].kind == jv::FieldKind::kEnum && !IsVector(t.fields[i]))
      return &C().enums[t.fields[i].ref];
  return nullptr;
}

/// The first name union value `v` lists that the sibling enum `e` has (any
/// first name when there is no such enum), or empty.
std::string NameFor(const jv::EnumValueDesc &v, const jv::EnumDesc *e) {
  const std::string_view json(v.json);
  if (e == nullptr) return std::string(FirstName(json));
  for (std::size_t at = 0; at < json.size();) {
    const std::size_t end = std::min(json.find(' ', at), json.size());
    const auto name = json.substr(at, end - at);
    for (std::size_t k = 0; k < e->count; ++k)
      if (std::string_view(e->values[k].json) == name) return std::string(name);
    at = end + 1U;
  }
  return {};
}

/// The value name each json_discriminator of table `t` names: one every union
/// field sharing that discriminator has (e.g. a journal record's `intent` and
/// `result` by `record_kind`), the last such when full, else the first. When
/// the discriminator is an enum field (a component fault's `code`), the name
/// is one of that enum's values.
std::map<std::string, std::string> DiscriminatorChoices(const jv::TableDesc &t, bool full) {
  std::map<std::string, std::string> chosen;
  for (std::size_t i = 0; i < t.count; ++i) {
    const auto &f = t.fields[i];
    if (f.kind != jv::FieldKind::kUnion || f.discriminator[0] == '\0' || IsVector(f) ||
        chosen.contains(f.discriminator))
      continue;
    const auto *sibling = SiblingEnum(t, f.discriminator);
    const auto &u = C().enums[f.ref];
    for (std::size_t k = 1; k < u.count; ++k) {
      const auto &v = u.values[full ? u.count - k : k];
      const auto name = NameFor(v, sibling);
      if (name.empty()) continue;
      bool shared = true;
      for (std::size_t j = 0; j < t.count; ++j) {
        const auto &g = t.fields[j];
        if (g.kind == jv::FieldKind::kUnion && !IsVector(g) && std::string_view(g.discriminator) == f.discriminator)
          shared &= ArmNamed(g, name) != nullptr;
      }
      if (!shared) continue;
      chosen.emplace(f.discriminator, name);
      break;
    }
  }
  return chosen;
}

/// A union value's JSON: its table, plus the tag when the field has one.
/// `json_bare`: a one-field value is that field's JSON, any other value its
/// object (common.fbs). A `json_discriminator` names the value in a sibling
/// member, which Sample sets (a field) or adds (a view-only member).
CanonicalValue UnionSample(const jv::FieldDesc &f, bool full, int depth, const jv::EnumValueDesc *arm = nullptr) {
  const auto &v = arm != nullptr ? *arm : SampleArm(f, full);
  auto json = Sample(v.table, full, depth + 1);
  if ((f.flags & jv::kBare) != 0U)
    return C().tables[v.table].count == 1U ? json.as_object().front().second : json;
  if (f.tag[0] == '\0') return json;
  Object members = json.as_object();
  members.emplace_back(f.tag, CanonicalValue(std::string(v.json)));
  return CanonicalValue(std::move(members));
}

CanonicalValue ElementSample(const jv::FieldDesc &f, bool full, int depth) {
  // Map values can themselves be maps (formula nodes -> paths -> lists).
  // Resolve the JSON shape before treating a vector as an array.
  if (IsVector(f) && (f.flags & jv::kMap) != 0U) {
    Object map;
    if (full && depth <= 6) {
      const auto &entry = C().tables[f.ref];
      const auto &value = entry.fields[1];
      std::string a = "a", b = "b";
      if (entry.fields[0].kind == jv::FieldKind::kEnum) {
        const auto &e = C().enums[entry.fields[0].ref];
        a = e.values[e.count - 1U].json;
        b = e.values[0].json;
      }
      if (f.capacity >= 1U) map.emplace_back(a, ElementSample(value, true, depth + 1));
      if (b != a && f.capacity >= 2U) map.emplace_back(b, ElementSample(value, false, depth + 1));
    }
    return CanonicalValue(std::move(map));
  }
  if (IsVector(f)) {
    CanonicalValue::Array items;
    if (full && depth <= 6) {
      jv::FieldDesc element = f;
      element.flags = static_cast<std::uint8_t>(f.flags & ~jv::kVector);
      // At most the field's capacity (the reader refuses past it).
      if (f.capacity >= 1U) items.push_back(ElementSample(element, true, depth));
      if (f.capacity >= 2U) items.push_back(ElementSample(element, false, depth));
    }
    return CanonicalValue(std::move(items));
  }
  using K = jv::FieldKind;
  switch (f.kind) {
    case K::kString: return CanonicalValue(full ? "sé" : "");
    case K::kTable: {
      const auto &t = C().tables[f.ref];
      if (std::string_view(t.name) == "Value") return AnyValue(full);
      auto json = Sample(f.ref, full, depth + 1);
      if (t.bare) return json.as_object().front().second;  // json_bare: its only field's JSON
      if (!t.tuple) return json;
      CanonicalValue::Array items;
      for (std::size_t i = 0; i < t.count; ++i) items.push_back(*json.find_object_member(t.fields[i].json));
      return CanonicalValue(std::move(items));
    }
    case K::kUnion: return UnionSample(f, full, depth);
    case K::kStruct: return Sample(f.ref, full, depth + 1);  // every member present
    default: return Scalar(f, full);
  }
}

CanonicalValue Sample(int table, bool full, int depth) {
  const auto &t = C().tables[table];
  Object out;
  std::vector<std::string> inline_tags;
  bool inline_used = false;
  for (std::size_t i = 0; i < t.count; ++i)
    if ((t.fields[i].flags & jv::kInline) != 0U && t.fields[i].kind == jv::FieldKind::kUnion)
      inline_tags.emplace_back(t.fields[i].tag);
  // Deep samples stop at optional members (recursive tables).
  const bool deep = depth > 6;
  const auto choices = DiscriminatorChoices(t, full);
  const auto arm_of = [&](const jv::FieldDesc &f) -> const jv::EnumValueDesc * {
    if (f.kind != jv::FieldKind::kUnion || f.discriminator[0] == '\0' || IsVector(f)) return nullptr;
    const auto it = choices.find(f.discriminator);
    return it == choices.end() ? nullptr : ArmNamed(f, it->second);
  };
  for (std::size_t i = 0; i < t.count; ++i) {
    const auto &f = t.fields[i];
    const bool is_inline = (f.flags & jv::kInline) != 0U;
    if (is_inline) {
      // One inline field per sample: the first.
      if (inline_used && f.presence != jv::Presence::kRequired) continue;
      inline_used = true;
      const auto json = IsVector(f) ? CanonicalValue(CanonicalValue::Array{}) : ElementSample(f, full, depth);
      for (const auto &m : json.as_object()) out.push_back(m);
      continue;
    }
    bool tag_clash = false;
    for (const auto &tag : inline_tags) tag_clash |= tag == f.json;
    if (tag_clash) continue;
    // A json_spread field has no member of its own (its JSON lives in sibling
    // rows); covered by LinkSchemaRoundTrip.CatalogDefaultsSpread.
    if (f.spread[0] != '\0') continue;
    if ((f.presence == jv::Presence::kOmittable || f.presence == jv::Presence::kAbsentOrNull) && (!full || deep))
      continue;
    if (f.presence == jv::Presence::kNullable && (!full || deep)) {
      out.emplace_back(f.json, CanonicalValue(nullptr));
      continue;
    }
    if (const auto *arm = arm_of(f)) {
      out.emplace_back(f.json, UnionSample(f, full, depth, arm));
      continue;
    }
    out.emplace_back(f.json, ElementSample(f, full, depth));
  }
  // A union chosen by a sibling member (json_discriminator): that member
  // names the sampled value; added when it is no field (view-only member).
  for (std::size_t i = 0; i < t.count; ++i) {
    const auto &f = t.fields[i];
    if (f.discriminator[0] == '\0' || IsVector(f)) continue;
    bool present = false;
    for (const auto &m : out) present |= m.first == f.json;
    if (!present) continue;
    const auto choice = choices.find(f.discriminator);
    const CanonicalValue name(choice != choices.end() ? choice->second
                                                      : std::string(FirstName(SampleArm(f, full).json)));
    bool set = false;
    for (auto &m : out)
      if (m.first == f.discriminator) {
        m.second = name;
        set = true;
      }
    if (!set) out.emplace_back(f.discriminator, name);
  }
  return CanonicalValue(std::move(out));
}

std::vector<std::uint8_t> Build(int table, const CanonicalValue &json) {
  flatbuffers::FlatBufferBuilder b;
  b.Finish(jv::FromJson(b, table, json));
  return {b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize()};
}

TEST(LinkSchemaRoundTrip, FormulaNodesMapPathsToReferenceLists) {
  const auto json = Sample(jv::TableIndex("ComposerFormulaReferences"), true, 0);
  const auto *nodes = json.find_object_member("nodes");
  ASSERT_NE(nodes, nullptr);
  const auto *paths = nodes->find_object_member("a");
  ASSERT_NE(paths, nullptr);
  ASSERT_TRUE(paths->is_object());
  const auto *references = paths->find_object_member("a");
  ASSERT_NE(references, nullptr);
  ASSERT_TRUE(references->is_array());
  ASSERT_FALSE(references->as_array().empty());
  EXPECT_TRUE(references->as_array().front().is_string());
}

TEST(LinkSchemaRoundTrip, EveryTableFullAndMinimal) {
  std::size_t checked = 0;
  std::size_t structs = 0;
  std::vector<std::string> failures;
  for (std::size_t i = 0; i < C().table_count; ++i) {
    const auto &t = C().tables[i];
    if (t.struct_bytes != 0U) {  // a struct is a vector element only (its tables cover it)
      ++structs;
      continue;
    }
    for (const bool full : {true, false}) {
      const auto json = std::string_view(t.name) == "Value" ? AnyValue(full)
                                                            : Sample(static_cast<int>(i), full, 0);
      const auto expected = t.tuple ? std::string() : ci::canonical_json(json);
      try {
        const auto buffer = Build(static_cast<int>(i), json);
        if (!t.verify(buffer.data(), buffer.size())) {
          failures.push_back(std::string(t.name) + (full ? " full" : " minimal") + ": flatc verifier refuses");
          continue;
        }
        const auto back = jv::ToJson(flatbuffers::GetRoot<flatbuffers::Table>(buffer.data()), static_cast<int>(i));
        if (!t.tuple && ci::canonical_json(back) != expected)
          failures.push_back(std::string(t.name) + (full ? " full" : " minimal") + ": " + expected +
                             " != " + ci::canonical_json(back));
        ++checked;
      } catch (const std::exception &error) {
        failures.push_back(std::string(t.name) + (full ? " full" : " minimal") + ": " + error.what());
      }
    }
  }
  for (const auto &f : failures) ADD_FAILURE() << f;
  EXPECT_EQ(checked, 2U * (C().table_count - structs));
  EXPECT_EQ(structs, 1U);  // FactEdge
}

// --- whole messages ----------------------------------------------------------------

/// The one error with every member (OD-516 (3.3)-(3.5), OD-547): a reason, a
/// typed cause one level deep by reference, external text marked cut, and
/// the reference to the record that holds the error whole.
Object FullError() {
  const auto reference = [](double epoch, double sequence) {
    return CanonicalValue(Object{{"sequence", CanonicalValue(sequence)},
                                 {"writer_epoch", CanonicalValue(epoch)}});
  };
  const Object cause{{"code", CanonicalValue("c")}, {"producer", CanonicalValue("kernel")},
                     {"external_text", CanonicalValue(Object{{"cut", CanonicalValue(false)},
                                                             {"text", CanonicalValue("errno 11")}})},
                     {"reference", reference(5.0, 9.0)}};
  return {{"cause", CanonicalValue(cause)},
          {"code", CanonicalValue("execution_owner_unavailable")},
          {"details", CanonicalValue(Object{})},
          {"external_text", CanonicalValue(Object{{"cut", CanonicalValue(true)},
                                                  {"text", CanonicalValue("t")}})},
          {"producer", CanonicalValue("p")},
          {"reason", CanonicalValue("limit_expired")},
          {"reference", reference(7.0, 17.0)}};
}


const jv::EnumDesc &Union(std::string_view name) { return C().enums[jv::EnumIndex(name)]; }

void ExpectMessage(std::string_view root, const Object &message, const jv::Hints &hints,
                   std::vector<std::string> &failures, const std::string &label) {
  const auto text = ci::canonical_json(CanonicalValue(message));
  try {
    const auto buffer = jv::MessageFromJson(root, text, hints);
    const auto &t = C().tables[jv::TableIndex(root)];
    if (!t.verify(buffer.data(), buffer.size())) {
      failures.push_back(label + ": flatc verifier refuses");
      return;
    }
    const auto back = jv::MessageToJson(root, buffer.data());
    if (back != text) failures.push_back(label + ": " + text + " != " + back);
  } catch (const std::exception &error) {
    failures.push_back(label + ": " + error.what());
  }
}

Object Members(int table, bool full) { return Sample(table, full, 0).as_object(); }

void Frames(std::string_view prefix, double schema_version, std::vector<std::string> &failures, std::size_t &count) {
  const std::string root = std::string(prefix) + "Frame";
  const auto api = CanonicalValue(std::string(C().tables[jv::TableIndex(root)].json_api_version));
  for (const bool full : {true, false}) {
    const auto &requests = Union(std::string(prefix) + "Request");
    for (std::size_t i = 1; i < requests.count; ++i) {
      const auto &v = requests.values[i];
      Object element{{"kind", CanonicalValue(v.element)}};
      Object frame{{"api_version", api}, {"type", CanonicalValue("request")},
                   {"request_id", CanonicalValue(12.0)},
                   {"program_run_id", full ? CanonicalValue(7.0) : CanonicalValue(nullptr)},
                   {"node", full ? CanonicalValue(Object{{"node_attempt_id", CanonicalValue(3.0)},
                                                         {"node_instance_id", CanonicalValue("n")}})
                                 : CanonicalValue(nullptr)},
                   {"element", CanonicalValue(element)}, {"command", CanonicalValue(v.command)},
                   {"members", CanonicalValue(Members(v.table, full))}};
      ExpectMessage(root, frame, {{std::string(prefix) + "Request", v.name}}, failures,
                    std::string(prefix) + " request " + v.name);
      ++count;
    }
    for (const char *kind : {"Accepted", "Result"}) {
      const std::string name = std::string(prefix) + kind;
      if (jv::Descriptors().enum_count == 0U) break;
      bool exists = false;
      for (std::size_t e = 0; e < C().enum_count; ++e) exists |= name == C().enums[e].name;
      if (!exists) continue;
      const auto &u = Union(name);
      for (std::size_t i = 1; i < u.count; ++i) {
        const auto &v = u.values[i];
        Object frame{{"api_version", api}, {"request_id", CanonicalValue(12.0)},
                     {"value", CanonicalValue(Members(v.table, full))}};
        if (std::string_view(kind) == "Accepted") {
          frame.emplace_back("type", CanonicalValue("accepted"));
        } else {
          frame.emplace_back("type", CanonicalValue("result"));
          frame.emplace_back("ok", CanonicalValue(true));
        }
        ExpectMessage(root, frame, {{name, v.name}}, failures, name + " " + v.name);
        ++count;
      }
    }
    bool has_facts = false;
    for (std::size_t e = 0; e < C().enum_count; ++e) has_facts |= std::string(prefix) + "Fact" == C().enums[e].name;
    if (has_facts) {
      const auto &facts = Union(std::string(prefix) + "Fact");
      for (std::size_t i = 1; i < facts.count; ++i) {
        const auto &v = facts.values[i];
        // OD-470 (bp) 145: every fact frame carries its delivery's edges (a
        // vector of FactEdge structs): one set entry, one unused placeholder.
        const auto edge = [](double row, double member, double element, double value) {
          return CanonicalValue(Object{{"row", CanonicalValue(row)}, {"member", CanonicalValue(member)},
                                       {"element", CanonicalValue(element)}, {"value", CanonicalValue(value)}});
        };
        Object frame{{"api_version", api}, {"type", CanonicalValue("fact")},
                     {"edges", CanonicalValue(CanonicalValue::Array{
                                   edge(0.0, 1.0, 2.0, 3.0),
                                   edge(4294967295.0, 255.0, 4294967295.0, 4294967295.0)})},
                     {"edge_count", CanonicalValue(1.0)},
                     {"fact", CanonicalValue(v.json)}};
        for (const auto &m : Members(v.table, full)) frame.push_back(m);
        ExpectMessage(root, frame, {}, failures, std::string(prefix) + " fact " + v.name);
        ++count;
      }
    }
  }
  // A refusal and the hello and error frames.
  const Object error = FullError();
  ExpectMessage(root, {{"api_version", api}, {"type", CanonicalValue("result")},
                       {"request_id", CanonicalValue(2.0)}, {"ok", CanonicalValue(false)},
                       {"error", CanonicalValue(error)}},
                {}, failures, std::string(prefix) + " refusal");
  ExpectMessage(root, {{"api_version", api}, {"type", CanonicalValue("hello")},
                       {"application_start_id", CanonicalValue("00000000000000ab")},
                       {"role", CanonicalValue("execution_host")}, {"schema_version", CanonicalValue(schema_version)},
                       {"owner_routes", CanonicalValue(64.0)}},
                {}, failures, std::string(prefix) + " hello");
  ExpectMessage(root, {{"api_version", api}, {"type", CanonicalValue("error")}, {"error", CanonicalValue(error)}},
                {}, failures, std::string(prefix) + " error");
  count += 3U;
  // L2, L3 (OD-470 (bo), (bp) 145): a run's route room at its open and close.
  if (prefix != "L1") {
    for (const bool closed : {false, true})
      ExpectMessage(root, {{"api_version", api}, {"type", CanonicalValue("run_capacity")},
                           {"program_run_id", CanonicalValue(7.0)}, {"routes", CanonicalValue(9.0)},
                           {"closed", CanonicalValue(closed)}},
                    {}, failures, std::string(prefix) + " run_capacity");
    count += 2U;
  }
}

/// json_spread (OD-470 (bb), decision 8): a catalog entry's typed defaults
/// read from and written back into its parameter rows' `default` members, and
/// a schema type's into its properties (node_catalog.yaml `parallel`,
/// `pick_motion_options`).
/// OD-516 (3.3): an error details arm is shared by every code with its
/// members; its `json` lists them. Each code picks that arm when read, and
/// an unlisted code the `none` arm (json "").
TEST(LinkSchemaRoundTrip, EveryErrorDetailsArmByEachOfItsCodes) {
  const auto &arms = Union("ErrorDetails");
  const int error = jv::TableIndex("LinkError");
  std::size_t codes = 0;
  bool none = false;
  std::vector<std::string> failures;
  const auto read_arm = [&](const std::string &code, const Object &details) {
    const Object json{{"code", CanonicalValue(code)}, {"details", CanonicalValue(details)},
                      {"producer", CanonicalValue("p")}};
    const auto buffer = Build(error, CanonicalValue(json));
    const auto *table = flatbuffers::GetRoot<flatbuffers::Table>(buffer.data());
    const auto back = jv::ToJson(table, error);
    if (ci::canonical_json(back) != ci::canonical_json(CanonicalValue(json)))
      failures.push_back(code + ": " + ci::canonical_json(back));
    return flatbuffers::GetRoot<manyforge::link::LinkError>(buffer.data())->details_type();
  };
  for (std::size_t i = 1; i < arms.count; ++i) {
    const auto &v = arms.values[i];
    const std::string names = v.json;
    if (names.empty()) {
      none = true;
      continue;
    }
    for (std::size_t start = 0; start < names.size();) {
      const auto end = std::min(names.find(' ', start), names.size());
      const auto code = names.substr(start, end - start);
      start = end + 1;
      ++codes;
      try {
        if (static_cast<std::int64_t>(read_arm(code, Members(v.table, true))) != v.value)
          failures.push_back(code + ": not read as arm " + v.name);
      } catch (const std::exception &e) {
        failures.push_back(code + ": " + e.what());
      }
    }
  }
  EXPECT_TRUE(none);
  EXPECT_GT(codes, 0U);
  EXPECT_EQ(read_arm("example_code_without_members", Object{}), manyforge::link::ErrorDetails::none);
  for (const auto &f : failures) ADD_FAILURE() << f;
}

// OD-642: the model receiver's two records, each full and minimal, round-trip
// as the commit request's bare `record` and as a History event's bare
// `payload` (the Manager's stored event and REST's event detail): the bare
// union reads each as its own arm, never as the other.
TEST(LinkSchemaRoundTrip, BothModelReceiverRecordsInEveryBareUnionThatCarriesThem_OD642) {
  const std::pair<const char *, const char *> carriers[] = {
      {"ManagerHistoryCommitModelAttemptRequest", "record"},
      {"ManagerHistoryEvent", "payload"},
      {"RestEvent", "payload"}};
  for (const char *record : {"ManagerHistoryModelAttemptV3", "ManagerHistorySceneSelectionBuildV1"}) {
    for (const bool full : {true, false}) {
      const auto sample = Sample(jv::TableIndex(record), full, 1);
      for (const auto &[carrier, member] : carriers) {
        const int table = jv::TableIndex(carrier);
        auto members = Sample(table, full, 0).as_object();
        bool replaced = false;
        for (auto &[name, value] : members)
          if (name == member) {
            value = sample;
            replaced = true;
          }
        ASSERT_TRUE(replaced) << carrier;
        const CanonicalValue json(std::move(members));
        const auto buffer = Build(table, json);
        ASSERT_TRUE(C().tables[table].verify(buffer.data(), buffer.size())) << carrier;
        const auto back = jv::ToJson(flatbuffers::GetRoot<flatbuffers::Table>(buffer.data()), table);
        EXPECT_EQ(ci::canonical_json(back), ci::canonical_json(json))
            << record << (full ? " full in " : " minimal in ") << carrier;
      }
    }
  }
}

TEST(LinkSchemaRoundTrip, CatalogDefaultsSpread) {
  const auto entry = ci::parse_canonical_json(
      R"({"category":"control_flow","children":{"max":4096,"min":1},"description":"d",)"
      R"("execution":{"awaits_result":true,"cancellable":true,"owner_api":"orchestration.composite"},)"
      R"("id":"parallel","kind":"composite","name":"Parallel",)"
      R"("parameters":[{"default":"all","id":"success_policy","required":false,)"
      R"("schema":{"type":"enum","values":["all","one"]}}],)"
      R"("required_capabilities":[],"runners":{"program_engine":{"implementation_id":"parallel"}}})");
  // The defaults table holds exactly the type's defaulted properties, each
  // present (a null default is JSON null): one property per field.
  Object properties;
  const auto &defaults = C().tables[jv::TableIndex("PickMotionOptionsDefaults")];
  for (std::size_t i = 0; i < defaults.count; ++i) {
    const auto &f = defaults.fields[i];
    if (f.kind == jv::FieldKind::kEnum) {
      const auto &e = C().enums[f.ref];
      CanonicalValue::Array values;
      for (std::size_t k = 0; k < e.count; ++k) values.emplace_back(std::string(e.values[k].json));
      properties.emplace_back(f.json, CanonicalValue(Object{{"default", values.back()},
                                                            {"type", CanonicalValue("enum")},
                                                            {"values", CanonicalValue(std::move(values))}}));
    } else {
      ASSERT_EQ(f.kind, jv::FieldKind::kF64) << f.json;
      properties.emplace_back(f.json, CanonicalValue(Object{{"default", CanonicalValue(0.35)},
                                                            {"type", CanonicalValue("float")}}));
    }
  }
  const CanonicalValue type(Object{
      {"name", CanonicalValue("pick_motion_options")},
      {"schema", CanonicalValue(Object{{"additional_properties", CanonicalValue(false)},
                                       {"properties", CanonicalValue(std::move(properties))},
                                       {"type", CanonicalValue("object")}})}});
  for (const auto &[name, json] : {std::pair{"CatalogEntry", entry}, std::pair{"CatalogSchemaType", type}}) {
    const int index = jv::TableIndex(name);
    const auto buffer = Build(index, json);
    ASSERT_TRUE(C().tables[index].verify(buffer.data(), buffer.size())) << name;
    // The default lives in the typed `defaults` table, not in the row.
    const auto *root = flatbuffers::GetRoot<flatbuffers::Table>(buffer.data());
    bool has_defaults = false;
    for (std::size_t i = 0; i < C().tables[index].count; ++i)
      if (std::string_view(C().tables[index].fields[i].json) == "defaults")
        has_defaults = root->GetPointer<const void *>(C().tables[index].fields[i].voffset) != nullptr;
    EXPECT_TRUE(has_defaults) << name;
    EXPECT_EQ(ci::canonical_json(jv::ToJson(root, index)), ci::canonical_json(json)) << name;
  }
}

TEST(LinkSchemaRoundTrip, EveryEngineLinkMessage) {
  std::vector<std::string> failures;
  std::size_t count = 0;
  Frames("L1", cat::kL1FrameSchemaVersion, failures, count);
  Frames("L2", cat::kL2FrameSchemaVersion, failures, count);
  Frames("L3", cat::kL3FrameSchemaVersion, failures, count);
  for (const auto &f : failures) ADD_FAILURE() << f;
  EXPECT_GT(count, 150U);
}

// --- one member (MemberToCanonicalValue, UnionValueJson) ---------------------------

const flatbuffers::Table *Root(const std::vector<std::uint8_t> &buffer) {
  return flatbuffers::GetRoot<flatbuffers::Table>(buffer.data());
}

TEST(LinkSchemaMember, EveryMemberIsWhatTheWholeTableWrites) {
  std::size_t checked = 0;
  std::vector<std::string> failures;
  for (std::size_t i = 0; i < C().table_count; ++i) {
    const auto &t = C().tables[i];
    if (t.struct_bytes != 0U || std::string_view(t.name) == "Value") continue;
    // A json_spread field writes into its siblings: they are not their own JSON.
    if (std::any_of(t.fields, t.fields + t.count, [](const jv::FieldDesc &f) { return f.spread[0] != '\0'; }))
      continue;
    const int index = static_cast<int>(i);
    for (const bool full : {true, false}) {
      try {
        const auto buffer = Build(index, Sample(index, full, 0));
        const auto whole = jv::ToJson(Root(buffer), index);
        for (std::size_t k = 0; k < t.count; ++k) {
          const auto &f = t.fields[k];
          if ((f.flags & jv::kInline) != 0U) continue;
          const auto where = std::string(t.name) + "." + f.json + (full ? " full" : " minimal");
          const auto member = jv::MemberToCanonicalValue(Root(buffer), index, k);
          const auto *expected = whole.find_object_member(f.json);
          if ((expected == nullptr) != !member.has_value() ||
              (member && ci::canonical_json(*member) != ci::canonical_json(*expected)))
            failures.push_back(where);
          if ((f.flags & jv::kOuterTag) != 0U)
            if (const auto *tag = whole.find_object_member(f.discriminator);
                tag != nullptr && !(*tag == CanonicalValue(std::string(jv::UnionValueJson(Root(buffer), index, k)))))
              failures.push_back(where + " (discriminator)");
          ++checked;
        }
      } catch (const std::exception &error) {
        failures.push_back(std::string(t.name) + (full ? " full" : " minimal") + ": " + error.what());
      }
    }
  }
  for (const auto &f : failures) ADD_FAILURE() << f;
  EXPECT_GT(checked, 1000U);
}

TEST(LinkSchemaMember, OmittedNullAndValueAsTheTableWritesThem) {
  const int attempt = jv::TableIndex("P4NodeAttempt");
  const Object base{{"program_run_id", CanonicalValue("9007199254740993")},
                    {"node_instance_id", CanonicalValue("pick_1")},
                    {"node_id", CanonicalValue("motion.move_to_pose")},
                    {"node_attempt_id", CanonicalValue(12.0)},
                    {"started_at_utc_ns", CanonicalValue("1795514400125000000")},
                    {"finished_at_ns", CanonicalValue("5000000000")},
                    {"finished_at_utc_ns", CanonicalValue("1795514401365000000")},
                    {"duration_ms", CanonicalValue(1240.0)},
                    {"outcome", CanonicalValue("succeeded")},
                    {"error", CanonicalValue(nullptr)},
                    {"scene_operation", CanonicalValue(nullptr)},
                    {"scene_resource_id", CanonicalValue(nullptr)},
                    {"caused_by", CanonicalValue(nullptr)},
                    {"ended_by", CanonicalValue(nullptr)},
                    {"assessment", CanonicalValue(nullptr)}};
  const auto buffer = Build(attempt, CanonicalValue(base));
  const auto member = [&](const std::vector<std::uint8_t> &b, const std::string_view name) {
    return jv::MemberToCanonicalValue(Root(b), attempt, jv::FieldIndex(attempt, name));
  };
  // Beyond 2^53 - 1: decimal text; a safe integer: a number.
  EXPECT_EQ(member(buffer, "program_run_id"), CanonicalValue("9007199254740993"));
  EXPECT_EQ(member(buffer, "node_attempt_id"), CanonicalValue(12.0));
  EXPECT_EQ(member(buffer, "outcome"), CanonicalValue("succeeded"));  // an enum: its JSON name
  // Nullable and absent: null (an optional scalar and a reference).
  EXPECT_EQ(member(buffer, "ended_by"), CanonicalValue(nullptr));
  EXPECT_EQ(member(buffer, "error"), CanonicalValue(nullptr));
  // Omittable and absent: left out.
  EXPECT_FALSE(member(buffer, "detail").has_value());
  EXPECT_FALSE(member(buffer, "resolved_inputs").has_value());
  auto with = base;
  with.emplace_back("detail", CanonicalValue("effect_not_observed"));
  for (auto &[name, value] : with)
    if (name == "ended_by") value = CanonicalValue("target");
  const auto present = Build(attempt, CanonicalValue(with));
  EXPECT_EQ(member(present, "detail"), CanonicalValue("effect_not_observed"));
  EXPECT_EQ(member(present, "ended_by"), CanonicalValue("target"));
}

TEST(LinkSchemaMember, AUnionValueNameAndTheRefusals) {
  const int event = jv::TableIndex("P4RunEvent");
  const auto buffer = Build(event, CanonicalValue(Object{
                                       {"program_run_id", CanonicalValue(3.0)},
                                       {"event", CanonicalValue("program_run_finished")},
                                       {"outcome", CanonicalValue("succeeded")},
                                       {"occurred_at_ns", CanonicalValue("5000000000")},
                                       {"occurred_at_utc_ns", CanonicalValue("1795514400125000000")},
                                       {"error", CanonicalValue(nullptr)},
                                       {"facts", CanonicalValue(Object{{"run_revision", CanonicalValue(4.0)}})}}));
  const auto facts = jv::FieldIndex(event, "facts");
  EXPECT_EQ(jv::UnionValueJson(Root(buffer), event, facts), "program_run_finished");
  // The union member is the arm table's own JSON (json_tag "": untagged).
  EXPECT_EQ(jv::MemberToCanonicalValue(Root(buffer), event, facts),
            CanonicalValue(Object{{"run_revision", CanonicalValue(4.0)}}));
  const auto kind = [](const auto &call) -> std::optional<manyforge::link::ProblemKind> {
    try {
      static_cast<void>(call());
    } catch (const jv::SchemaJsonError &error) {
      return error.kind();
    }
    return std::nullopt;
  };
  EXPECT_EQ(kind([&] { return jv::FieldIndex(event, "event"); }), manyforge::link::ProblemKind::unknown_member);
  EXPECT_EQ(kind([&] { return jv::UnionValueJson(Root(buffer), event, jv::FieldIndex(event, "outcome")); }),
            manyforge::link::ProblemKind::unsupported);
  // An inline field has no member of its own.
  const int halt = jv::TableIndex("P4AuditHaltResumed");
  EXPECT_EQ(kind([&] { return jv::MemberToCanonicalValue(Root(buffer), halt, jv::FieldIndex(halt, "facts")); }),
            manyforge::link::ProblemKind::unsupported);
}

TEST(PreparationElement, RequiresTheCapturedNodeInstance) {
  const int table = jv::TableIndex("PrepareMembers");
  // The minimal sample writes every string empty; the captured node is named.
  auto sample = Sample(table, false, 0).as_object();
  for (auto &[name, value] : sample)
    if (name == "node_instance_id") value = CanonicalValue("node.7");
  const CanonicalValue json(std::move(sample));
  const auto encoded = Build(table, json);
  const auto *request = flatbuffers::GetRoot<flatbuffers::Table>(encoded.data());
  const auto decoded = jv::ToJson(request, table);
  const auto *node = decoded.find_object_member("node_instance_id");
  ASSERT_NE(node, nullptr);
  ASSERT_TRUE(node->is_string());
  EXPECT_EQ(node->as_string(), "node.7");

  auto members = json.as_object();
  std::erase_if(members, [](const auto &member) { return member.first == "node_instance_id"; });
  EXPECT_THROW(Build(table, CanonicalValue(std::move(members))), jv::ViewError);
}

TEST(PreparationElement, ReadinessAndPrivateFailureRoundTrip) {
  const auto round_trip = [](const char *arm, const std::string_view value) {
    const auto frame = ci::canonical_json(CanonicalValue(Object{
        {"api_version", CanonicalValue("manyforge.engine_link.v2")},
        {"type", CanonicalValue("result")}, {"request_id", CanonicalValue(12.0)},
        {"ok", CanonicalValue(true)}, {"value", ci::parse_canonical_json(value)}}));
    const auto encoded = jv::MessageFromJson("L1Frame", frame, {{"L1Result", arm}});
    EXPECT_EQ(jv::MessageToJson("L1Frame", encoded.data()), frame);
  };
  // The values are canonical JSON (members in sorted order), as the frame is.
  round_trip("target_prepare", R"({"joined_path_ready":true,"preparation_id":12,"status":"ready"})");
  round_trip("target_prepare", R"({"join_miss":"joined_path_in_collision","joined_path_ready":false,)"
                               R"("preparation_id":12,"status":"ready"})");
  round_trip("target_prepare", R"({"error":{"code":"planning_failed","details":{},"producer":"kernel"},)"
                               R"("joined_path_ready":false,"preparation_id":12,"status":"failed"})");
  round_trip("target_discard_preparation", "{}");
  EXPECT_THROW(round_trip("target_prepare",
                          R"({"joined_path_ready":false,"preparation_id":12,"status":"unknown"})"),
               jv::ViewError);
}

TEST(BlendElement, CommitAndMissAreOrdinaryMotionResults) {
  const auto round_trip = [](const char *arm, const std::string_view value) {
    const auto frame = ci::canonical_json(CanonicalValue(Object{
        {"api_version", CanonicalValue("manyforge.engine_link.v2")},
        {"type", CanonicalValue("result")}, {"request_id", CanonicalValue(12.0)},
        {"ok", CanonicalValue(true)}, {"value", ci::parse_canonical_json(value)}}));
    const auto encoded = jv::MessageFromJson("L1Frame", frame, {{"L1Result", arm}});
    EXPECT_EQ(jv::MessageToJson("L1Frame", encoded.data()), frame);
  };
  // The values are canonical JSON (members in sorted order), as the frame is.
  round_trip("target_submit", R"({"caused_by":null,"ended_by":"commit","outcome":"succeeded"})");
  round_trip("target_arm", R"({"caused_by":null,"ended_by":null,"outcome":"not_started"})");
  round_trip("target_disarm", "{}");
}

TEST(PerceptionElement, RequestsRoundTripUnderTheirCommandAndAreClosed) {
  const auto request = [](const char *command, const char *members) {
    return ci::canonical_json(CanonicalValue(Object{
        {"api_version", CanonicalValue("manyforge.engine_link.v2")},
        {"type", CanonicalValue("request")}, {"request_id", CanonicalValue(12.0)},
        {"program_run_id", CanonicalValue(7.0)}, {"node", CanonicalValue(nullptr)},
        {"element", CanonicalValue(Object{{"kind", CanonicalValue("perception")},
                                          {"component_id", CanonicalValue("bin_camera")}})},
        {"command", CanonicalValue(command)}, {"members", ci::parse_canonical_json(members)}}));
  };
  for (const auto &frame : {request("observe", "{}"), request("observe", R"({"best_effort_budget_s":1.5})"),
                            request("select_part", "{}"), request("mark_part", R"({"part_key":"bin_camera.part.3.0"})")}) {
    const auto encoded = jv::MessageFromJson("L1Frame", frame);
    EXPECT_EQ(jv::MessageToJson("L1Frame", encoded.data()), frame);
  }
  for (const auto &frame : {request("mark_part", R"({"part_key":"p","reason":"part_pick_failed"})"),
                            request("observe", R"({"best_effort_budget_s":null})"),
                            request("select_part", R"({"order":"best_score"})"), request("estimate", "{}")})
    EXPECT_THROW(static_cast<void>(jv::MessageFromJson("L1Frame", frame)), jv::ViewError);
}

TEST(PerceptionElement, ResultsCarryTheStoredPoseAndObservationCounts) {
  const auto result = [](const char *value) {
    return ci::canonical_json(CanonicalValue(Object{
        {"api_version", CanonicalValue("manyforge.engine_link.v2")}, {"type", CanonicalValue("result")},
        {"request_id", CanonicalValue(12.0)}, {"ok", CanonicalValue(true)},
        {"value", ci::parse_canonical_json(value)}}));
  };
  const auto check = [](const char *arm, const std::string &frame) {
    const auto bytes = jv::MessageFromJson("L1Frame", frame, {{"L1Result", arm}});
    EXPECT_EQ(jv::MessageToJson("L1Frame", bytes.data()), frame);
  };
  for (const auto *value : {R"({"outcome":"observed","parts_observed":4,"scene_revision_id":12})",
                            R"({"outcome":"empty","parts_observed":0,"scene_revision_id":13})",
                            R"({"outcome":"nothing_recognised","parts_observed":0,"scene_revision_id":14})",
                            R"({"outcome":"interrupted"})"})
    check("perception_observe", result(value));
  check("perception_mark_part", result("{}"));
  check("perception_select_part",
        result(R"({"part_class":"bracket","part_key":"bin_camera.part.3.1","part_pose":{"frame_ref":{"kind":"cell_frame"},)"
               R"("orientation":{"xyzw":[0,0,0.7071,0.7071]},"position_m":[0.4,-0.1,0.05]},"part_score":0.93})"));
  EXPECT_THROW(check("perception_mark_part", result(R"({"reason":"x"})")), jv::ViewError);
  EXPECT_THROW(check("perception_observe", result(R"({"outcome":"partial","parts_observed":1,"scene_revision_id":2})")),
               jv::ViewError);
}

TEST(PerceptionElement, RefusalsCarryTypedReasonsAndTheSceneOwnersCause) {
  std::vector<std::string> failures;
  auto check = [&](const char *code, const char *reason, Object details = {}) {
    Object error{{"code", CanonicalValue(code)}, {"producer", CanonicalValue("kernel")},
                 {"details", CanonicalValue(std::move(details))}};
    if (reason != nullptr) error.emplace_back("reason", CanonicalValue(reason));
    if (reason != nullptr && std::string_view(reason) == "observed_set_commit_refused")
      error.emplace_back("cause", CanonicalValue(Object{{"code", CanonicalValue("scene_revision_conflict")},
                                                         {"producer", CanonicalValue("manager")}}));
    ExpectMessage("L1Frame", {{"api_version", CanonicalValue("manyforge.engine_link.v2")},
                              {"type", CanonicalValue("result")}, {"request_id", CanonicalValue(12.0)},
                              {"ok", CanonicalValue(false)}, {"error", CanonicalValue(std::move(error))}},
                  {}, failures, code);
  };
  for (const char *reason : {"rejected", "cancelled", "failed", "pose_not_in_cell_frame", "provider_not_answering", "provider_exited",
                             "observed_set_commit_refused"})
    check("observation_failed", reason);
  for (const char *fault : {"fault_provider_not_answering", "fault_perception_configuration_invalid",
                            "component_process_stop_failed", "component_owner_failed"})
    check("component_fault", "component_fault", {{"component_id", CanonicalValue("bin_camera")},
                                                  {"fault_code", CanonicalValue(fault)}});
  for (const char *reason : {"empty", "nothing_recognised", "all_parts_tried", "not_observed"})
    check("no_part_pickable", reason);
  check("part_not_listed", nullptr, {{"part_key", CanonicalValue("p")}});
  for (const auto &failure : failures) ADD_FAILURE() << failure;
}

TEST(LinkSchemaRoundTrip, EveryExecutionCommandAndReply) {
  // OD-470 (j): each root carries the link's schema version (one request per packet).
  const CanonicalValue command_schema_version(static_cast<double>(cat::kExecutionCommandSchemaVersion));
  const CanonicalValue reply_schema_version(static_cast<double>(cat::kExecutionReplySchemaVersion));
  std::vector<std::string> failures;
  for (const bool full : {true, false}) {
    const auto &commands = Union("Command");
    for (std::size_t i = 1; i < commands.count; ++i) {
      const auto &v = commands.values[i];
      Object message{{"api_version", CanonicalValue("manyforge.execution_command.v6")},
                     {"schema_version", command_schema_version}, {"command", CanonicalValue(v.json)}};
      for (const auto &m : Members(v.table, full)) message.push_back(m);
      ExpectMessage("ExecutionCommand", message, {}, failures, std::string("command ") + v.name);
    }
    const auto &replies = Union("Reply");
    for (std::size_t i = 1; i < replies.count; ++i) {
      const auto &v = replies.values[i];
      Object message{{"api_version", CanonicalValue("manyforge.execution_command_response.v8")},
                     {"schema_version", reply_schema_version}, {"command", CanonicalValue(v.json)},
                     {"ok", CanonicalValue(true)}};
      for (const auto &m : Members(v.table, full)) message.push_back(m);
      ExpectMessage("ExecutionReply", message, {}, failures, std::string("reply ") + v.name);
    }
  }
  // Refusals: the plain error, the full one, a cell-admission refusal that
  // keeps `command` (response v5).
  const Object plain{{"code", CanonicalValue("c")}, {"details", CanonicalValue(Object{})},
                     {"producer", CanonicalValue("kernel")}};
  ExpectMessage("ExecutionReply",
                {{"api_version", CanonicalValue("manyforge.execution_command_response.v8")},
                 {"schema_version", reply_schema_version}, {"ok", CanonicalValue(false)}, {"error", CanonicalValue(plain)}},
                {}, failures, "plain refusal");
  const Object error = FullError();
  ExpectMessage("ExecutionReply",
                {{"api_version", CanonicalValue("manyforge.execution_command_response.v8")},
                 {"schema_version", reply_schema_version}, {"ok", CanonicalValue(false)}, {"error", CanonicalValue(error)}},
                {}, failures, "refusal");
  ExpectMessage("ExecutionReply",
                {{"api_version", CanonicalValue("manyforge.execution_command_response.v5")},
                 {"schema_version", reply_schema_version}, {"command", CanonicalValue("cell_admission_get")},
                 {"ok", CanonicalValue(false)},
                 {"error", CanonicalValue(error)}},
                {}, failures, "cell admission refusal");
  for (const auto &f : failures) ADD_FAILURE() << f;
}

/// The volatile motion trace's reply is the size its recorder bounded: the
/// recorder (signal_recorder.cpp Snapshot) sizes its rows by their canonical
/// JSON text and the host (execution_host_surface.cpp ReadVolatileMotionTrace)
/// leaves 256 bytes of the client's atomic response capacity for the rest. A
/// trace with P05-sized goals (300 points x 6 joints, p/v/a) and controller
/// samples must fit that bound and read back unchanged; as [Value] rows the
/// same trace encoded about twice its text and every reply during motion was
/// refused `execution_command_response_oversized`.
TEST(LinkSchemaRoundTrip, VolatileMotionTraceReplyIsTheSizeOfItsText) {
  constexpr std::size_t kInlineTraceEnvelopeBytes = 256U;  // execution_host_surface.cpp
  const auto number = [](const std::size_t i) { return CanonicalValue(0.7853981633974483 + 1e-3 * double(i)); };
  const auto joints = [&](const std::size_t seed) {
    CanonicalValue::Array values;
    for (std::size_t j = 0; j < 6U; ++j) values.push_back(number(seed + j));
    return CanonicalValue(std::move(values));
  };
  CanonicalValue::Array goals, samples;
  for (std::size_t g = 0; g < 4U; ++g) {
    CanonicalValue::Array points;
    for (std::size_t p = 0; p < 300U; ++p)
      points.push_back(CanonicalValue(Object{{"a", joints(p + 2U)},
                                             {"effort", CanonicalValue(CanonicalValue::Array{})},
                                             {"p", joints(p)},
                                             {"time_nanosec", CanonicalValue(double(p * 4000000U))},
                                             {"time_sec", CanonicalValue(double(p / 250U))},
                                             {"v", joints(p + 1U)}}));
    goals.push_back(CanonicalValue(Object{
        {"action", CanonicalValue("uf850_traj_controller/follow_joint_trajectory")},
        {"binding_epoch", CanonicalValue(double(g + 1U))},
        {"predecessor", CanonicalValue(nullptr)},
        {"trajectory", CanonicalValue(Object{{"joint_names", joints(g)}, {"points", CanonicalValue(std::move(points))}})}}));
  }
  for (std::size_t s = 0; s < 400U; ++s)
    samples.push_back(CanonicalValue(Object{
        {"action", CanonicalValue("uf850_traj_controller")}, {"applied_factor", CanonicalValue(nullptr)},
        {"binding_epoch", CanonicalValue(1.0)}, {"commanded_p", joints(s)}, {"commanded_v", joints(s + 1U)},
        {"cursor_s", number(s)}, {"local_receipt_stamp_ns", CanonicalValue(double(1734567890123456U + s))},
        {"measured_p", joints(s + 2U)}, {"measured_v", joints(s + 3U)}, {"reference_a", joints(s + 4U)},
        {"reference_p", joints(s + 5U)}, {"reference_v", joints(s + 6U)},
        {"source_stamp_ns", CanonicalValue(double(1734567890123000U + s))}}));
  auto trace = Members(jv::TableIndex("VolatileMotionTrace"), true);
  for (auto &[name, value] : trace) {
    if (name == "goals") value = CanonicalValue(goals);
    if (name == "controller_samples") value = CanonicalValue(samples);
    if (name == "scale_events") value = CanonicalValue(CanonicalValue::Array{});
  }
  const auto trace_text = ci::canonical_json(CanonicalValue(trace));
  const Object message{{"api_version", CanonicalValue("manyforge.execution_command_response.v8")},
                       {"schema_version", CanonicalValue(static_cast<double>(cat::kExecutionReplySchemaVersion))},
                       {"command", CanonicalValue("read_volatile_motion_trace")},
                       {"ok", CanonicalValue(true)},
                       {"trace", CanonicalValue(trace)}};
  const auto text = ci::canonical_json(CanonicalValue(message));
  const auto buffer = jv::MessageFromJson("ExecutionReply", text);
  EXPECT_LE(buffer.size(), trace_text.size() + kInlineTraceEnvelopeBytes);
  EXPECT_GT(trace_text.size(), 512U * 1024U);
  ASSERT_TRUE(C().tables[jv::TableIndex("ExecutionReply")].verify(buffer.data(), buffer.size()));
  EXPECT_EQ(jv::MessageToJson("ExecutionReply", buffer.data()), text);
}

/// The one lenient presence (C20, OD-492 A1/A3): `absent_or_null` reads either
/// form as "no value" and writes the member left out; a strict `omittable`
/// member still refuses null.
TEST(LinkSchemaRoundTrip, AbsentOrNullReadsBothFormsAndWritesAbsent) {
  const int planner = jv::TableIndex("PlannerOverride");
  for (const char *given : {R"({"n":null,"search":null})", R"({})"}) {
    const auto buffer = Build(planner, ci::parse_canonical_json(given));
    const auto back = jv::ToJson(flatbuffers::GetRoot<flatbuffers::Table>(buffer.data()), planner);
    EXPECT_EQ(ci::canonical_json(back), "{}") << given;
  }
}

/// §8.4: a host target row's JSON is today's through the typed command
/// (shared.fbs TargetCommand, chosen by `presentation`): a motion target with
/// its TCP and Stop response, one with no TCP and a null Stop response beside
/// its error, and a pneumatic gripper with its outputs and grasp confirmation.
TEST(LinkSchemaRoundTrip, TargetRowsKeepTodaysJson) {
  using V = CanonicalValue;
  using Array = CanonicalValue::Array;
  const auto text = [](const char *value) { return V(value); };
  const auto obj = [](Object members) { return V(std::move(members)); };
  const auto target = [&] {
    return obj({{"command_target_id", text("arm")}, {"component_id", text("robot.1")}});
  };
  const auto frame = [&](const char *id) { return obj({{"component_id", text("robot.1")}, {"frame_id", text(id)}}); };
  const auto manual = [&] {
    return obj({{"program_binding_id", text("binding")}, {"program_revision", text("revision")}});
  };
  const auto contracts = [&](V command_schema) {
    return obj({{"command_schema", std::move(command_schema)},
                {"control_path", obj({{"control_binding_id", text("cb")}, {"control_binding_revision", text("1")},
                                      {"control_interface_contract_id", text("ci")},
                                      {"control_interface_revision", text("1")},
                                      {"controller_topology_id", text("topology")},
                                      {"stop_evidence_policy_id", text("policy")},
                                      {"stop_evidence_policy_revision", text("1")},
                                      {"topology_revision", text("1")}})},
                {"operation_capability_definition_revision", text("1")},
                {"operation_capability_id", text("execution.trajectory.execute")},
                {"supporting_providers",
                 V(Array{obj({{"capability_definition_revision", text("1")}, {"capability_id", text("cap")},
                              {"capability_provider_binding_id", text("pb")},
                              {"capability_provider_binding_revision", text("1")},
                              {"provider_manifest_id", text("manifest")},
                              {"provider_manifest_revision", text("1")}})})}});
  };
  const auto descriptor_frame = [&](const char *id) {
    return obj({{"compiled_frame_name", text(id)}, {"model_instance_id", text("model.robot.1")},
                {"model_revision", text("1")}, {"reference", frame(id)}});
  };
  const auto motion_descriptor = [&](const bool with_tcp) {
    Array tcps;
    if (with_tcp)
      tcps.push_back(obj({{"contact_body_role_ids", V(Array{text("finger")})},
                          {"default", V(true)},
                          {"display", text("tool.1 / tcp / tcp")},
                          {"entry", obj({{"frame", frame("tool0")}, {"target", target()}})},
                          {"frame", descriptor_frame("tool0")},
                          {"mounted_elsewhere", V(false)},
                          {"mounted_here", V(true)}}));
    return obj({{"command_target_id", text("arm")},
                {"contracts", contracts(V())},
                {"controllable_component_id", text("robot.1")},
                {"end_effector_component_id", with_tcp ? text("tool.1") : V()},
                {"frames", V(Array{descriptor_frame("base"), descriptor_frame("tool0")})},
                {"joints", V(Array{obj({{"compiled_joint_name", text("joint1")}, {"max_acceleration_rad_s2", V()},
                                        {"max_position_rad", V(3.0)}, {"max_velocity_rad_s", V(2.5)},
                                        {"min_position_rad", V(-3.0)}, {"source_joint_name", text("joint1")},
                                        {"unit", text("rad")}})})},
                {"operational_joint_limits",
                 V(Array{obj({{"deployment_max_acceleration_rad_s2", V()}, {"deployment_max_jerk_rad_s3", V()},
                              {"deployment_max_velocity_rad_s", V(2.0)}, {"effective_max_acceleration_rad_s2", V()},
                              {"effective_max_jerk_rad_s3", V(40.0)}, {"effective_max_velocity_rad_s", V(2.0)},
                              {"model_max_acceleration_rad_s2", V()}, {"model_max_velocity_rad_s", V(2.5)},
                              {"source_joint_name", text("joint1")}})})},
                {"operational_limit", obj({{"maximum_tcp_linear_speed_mps", V(0.5)}})},
                {"ordinary_jerk", obj({{"enabled", V(true)},
                                       {"joint_limits", V(Array{obj({{"maximum_rad_s3", V(80.0)},
                                                                     {"preset_rad_s3", V(40.0)},
                                                                     {"source", text("override")},
                                                                     {"source_joint_name", text("joint1")}})})},
                                       {"preset_reference_time_s", V(0.1)}})},
                {"schema_version", text("manyforge.manual_control_motion_descriptor.v8")},
                {"target", target()},
                {"tcps", V(std::move(tcps))}});
  };
  const auto motion = [&](const bool with_tcp) {
    Object command{{"base_frame", frame("base")},
                   {"frames", V(Array{frame("base"), frame("tool0")})},
                   {"joints", V(Array{obj({{"max_acceleration_rad_s2", V()}, {"max_position_rad", V(3.0)},
                                           {"max_velocity_rad_s", V(2.5)}, {"min_position_rad", V(-3.0)},
                                           {"source_joint_name", text("joint1")}})})},
                   {"manual_control", manual()},
                   {"planning_capability_ids", V(Array{text("planning.motion")})},
                   {"target", target()},
                   {"target_descriptor", motion_descriptor(with_tcp)},
                   {"tcp_frame", with_tcp ? frame("tool0") : V()}};
    if (with_tcp) {
      command.emplace_back(
          "stop_response",
          obj({{"control_binding_id", text("cb")},
               {"control_binding_revision", text("1")},
               {"control_route_id", text("route")},
               {"nominal_stop_mode", V()},
               {"stages", V(Array{obj({{"command_kind", text("controller_goal_cancel")},
                                       {"entry", V(false)},
                                       {"stage_id", text("controller_goal_cancel")},
                                       {"stage_kind", text("nominal")}}),
                                  obj({{"command_kind", text("motion_controlled_stop")},
                                       {"entry", V(true)},
                                       {"stage_id", text("motion_controlled_stop")},
                                       {"stage_kind", text("controlled_fallback")}})})}}));
    } else {
      command.emplace_back("stop_response", V());
      command.emplace_back("stop_response_error", obj({{"code", text("c")}, {"details", obj({})},
                                                       {"producer", text("kernel")}}));
    }
    return obj({{"command", obj(std::move(command))},
                {"command_target_id", text("arm")},
                {"operation_capability_id", text("execution.trajectory.execute")},
                {"presentation", text("motion")}});
  };
  const auto preset = [&](const char *name, const double value) {
    return obj({{"coordinates", V(Array{obj({{"position", V(value)}, {"source_coordinate_name", text("finger")}})})},
                {"master_position", V(value)},
                {"name", text(name)}});
  };
  const V schema = obj({{"command_schema_id", text("gripper.command_position")},
                        {"command_schema_revision", text("1")}});
  const V gripper_target = obj({{"command_target_id", text("gripper.command")}, {"component_id", text("tool.1")}});
  const V gripper_descriptor = obj(
      {{"actuation_kind", text("pneumatic")},
       {"attach_frame", text("tool.1/tcp")},
       {"auxiliary_frames", V(Array{text("tool.1/tip")})},
       {"closed_state_ref", text("grasp")},
       {"command_duration_s", V(0.5)},
       {"command_kind", text("gripper_position")},
       {"command_target_id", text("gripper.command")},
       {"completion_policy", text("output_delivery")},
       {"contracts", contracts(schema)},
       {"control_interface_contract_id", V()},
       {"controllable_component_id", text("tool.1")},
       {"coordinate_kind", text("linear_m")},
       {"description", text("A parallel gripper")},
       {"grasp_confirmation", text("required")},
       {"grasp_confirmation_policy", text("not_required")},
       {"grip_body_links", V(Array{text("finger_left"), text("finger_right")})},
       {"max_position", V(0.04)},
       {"mimic_followers", V(Array{obj({{"compiled_coordinate_name", text("tool.1/finger_right")},
                                        {"multiplier", V(1.0)}, {"offset", V(0.0)},
                                        {"source_coordinate_name", text("finger_right")}})})},
       {"min_position", V(0.0)},
       {"mount_frame", text("tool.1/mount")},
       {"named_presets", V(Array{preset("grasp", 0.0), preset("released", 0.04)})},
       {"open_state_ref", text("released")},
       {"output_mode", text("commanded")},
       {"pneumatic_outputs", V(Array{obj({{"close_value", V(true)}, {"controllable_component_id", text("io.1")},
                                          {"open_value", V(false)}, {"signal_name", text("valve.a")}})})},
       {"schema_version", text("manyforge.manual_control_gripper_descriptor.v5")},
       {"source_coordinate_name", text("finger")},
       {"source_group_name", text("gripper")},
       {"source_kind", text("model_role")},
       {"state_authority_class", text("commanded")},
       {"state_authority_id", V()},
       {"target", gripper_target},
       {"tcp_frame", text("tool.1/tcp")},
       {"transport_kind", text("resolved_binding")},
       {"unit", text("m")}});
  const V gripper = obj(
      {{"command", obj({{"command_schema_id", text("gripper.command_position")},
                        {"command_schema_revision", text("1")},
                        {"manual_control", manual()},
                        {"resource", obj({{"coordinate_kind", text("linear_m")}, {"max_position", V(0.04)},
                                          {"min_position", V(0.0)}, {"source_coordinate_name", text("finger")},
                                          {"source_kind", text("model_role")}})},
                        {"target", gripper_target},
                        {"target_descriptor", gripper_descriptor}})},
       {"command_target_id", text("gripper.command")},
       {"operation_capability_id", text("tool.gripper.command")},
       {"presentation", text("gripper")}});
  const V unsupported = obj({{"command", V()},
                             {"command_target_id", text("camera")},
                             {"operation_capability_id", text("camera.capture")},
                             {"presentation", text("unsupported")}});
  const int table = jv::TableIndex("ExecutionTarget");
  for (const auto &[name, row] : std::vector<std::pair<std::string, V>>{
           {"motion", motion(true)}, {"motion without TCP or Stop response", motion(false)},
           {"pneumatic gripper", gripper}, {"unsupported", unsupported}}) {
    SCOPED_TRACE(name);
    const auto buffer = Build(table, row);
    ASSERT_TRUE(C().tables[table].verify(buffer.data(), buffer.size()));
    EXPECT_EQ(ci::canonical_json(jv::ToJson(flatbuffers::GetRoot<flatbuffers::Table>(buffer.data()), table)),
              ci::canonical_json(row));
  }
}

/// A vector of structs (FactEdge) takes exactly its members, each in range.
TEST(LinkSchemaRoundTrip, FactEdgesAreStrict) {
  const auto &fact = Union("L2Fact").values[1];
  const auto frame = [&](const char *edge) {
    Object message{{"api_version", CanonicalValue("manyforge.engine_link.v2")}, {"type", CanonicalValue("fact")},
                   {"edge_count", CanonicalValue(1.0)},
                   {"edges", CanonicalValue(CanonicalValue::Array{ci::parse_canonical_json(edge)})},
                   {"fact", CanonicalValue(fact.json)}};
    for (const auto &m : Members(fact.table, false)) message.push_back(m);
    return ci::canonical_json(CanonicalValue(std::move(message)));
  };
  EXPECT_NO_THROW(static_cast<void>(
      jv::MessageFromJson("L2Frame", frame(R"({"element":0,"member":0,"row":0,"value":0})"))));
  for (const char *edge : {R"({"element":0,"member":0,"row":0})", R"({"element":0,"member":0,"row":0,"value":0,"x":1})",
                           R"({"element":0,"member":256,"row":0,"value":0})", R"({"element":0,"member":0,"row":-1,"value":0})"})
    EXPECT_THROW(static_cast<void>(jv::MessageFromJson("L2Frame", frame(edge))), jv::ViewError) << edge;
}

// --- L2 D6: typed documents built from the Manager's canonical JSON ---------------

namespace ln = manyforge::link;

/// An input whose `built` is `json` (table `name`) written by the production
/// reader into the encoder's builder, as the Manager does at Apply.
template <class In>
In Built(ln::Encoder &e, std::string_view name, const CanonicalValue &json) {
  In in{};
  const auto offset = jv::FromCanonicalValue(e.builder(), jv::TableIndex(name), json);
  in.built = e.Adopt(decltype(in.built)(offset.o));
  return in;
}

CanonicalValue Full(std::string_view name) { return Sample(jv::TableIndex(name), true, 0); }

/// The document read back from the verified message is the input, byte for byte.
template <class T>
void ExpectDocument(const T *document, std::string_view name, const CanonicalValue &input, bool full) {
  ASSERT_NE(document, nullptr) << name;
  EXPECT_EQ(jv::CanonicalJsonOf(document, name), ci::canonical_json(input)) << name << (full ? " full" : " minimal");
}

std::span<const std::uint8_t> FinishL2(ln::Encoder &e, const ln::L2ResultFrameIn &frame) {
  ln::L2FrameIn root{};
  root.message = {ln::L2Message::result, &frame};
  const auto bytes = e.Finish(ln::Encode(e, root), ln::L2FrameIdentifier());
  flatbuffers::Verifier verifier(bytes.data(), bytes.size());
  EXPECT_TRUE(ln::VerifyL2FrameBuffer(verifier));
  return bytes;
}

TEST(LinkSchemaDocuments, ProgramInsideTheAppliedProgramAnswer) {
  for (const bool full : {true, false}) {
    const auto program = Sample(jv::TableIndex("ProgramDocument"), full, 0);
    ln::Encoder e(ln::catalog::kL2FrameAnswerBytes, ln::catalog::kL2FrameAnswerOffsets, false);
    e.Begin();
    const auto document = Built<ln::ProgramDocumentIn>(e, "ProgramDocument", program);
    ln::AppliedProgramArtifactIn artifact{};
    artifact.program = &document;
    artifact.program_revision = "sha256:r";
    ln::ManagerAppliedProgramResultIn result{};
    result.read = ln::RunStartRead::applied_program;
    result.value = &artifact;
    ln::L2ResultFrameIn frame{};
    frame.request_id = 2U;
    frame.value = {ln::L2Result::manager_applied_program, &result};
    const auto bytes = FinishL2(e, frame);
    ASSERT_EQ(e.error(), ln::EncodeError::kNone);
    ExpectDocument(ln::GetL2Frame(bytes.data())
                       ->message_as_result()
                       ->value_as_manager_applied_program()
                       ->value()
                       ->program(),
                   "ProgramDocument", program, full);
  }
}

// The node environment answer carries no catalog or manifest (l2.fbs
// NodeEnvironmentProjection, OD-493): their identities only.

/// The receipt is no L2 member: the Manager's own message carrying it is the
/// status stream's manager section (ApplyRecord.prepared_activation).
TEST(LinkSchemaDocuments, ReceiptInsideTheManagerStatusSection) {
  for (const bool full : {true, false}) {
    const auto receipt = Sample(jv::TableIndex("PreparedActivationReceipt"), full, 0);
    ln::Encoder e(ln::catalog::kManagerStatusFrameAnswerBytes, ln::catalog::kManagerStatusFrameAnswerOffsets, false);
    e.Begin();
    const auto document = Built<ln::PreparedActivationReceiptIn>(e, "PreparedActivationReceipt", receipt);
    const auto revision = Built<ln::ProjectionRevisionIn>(e, "ProjectionRevision", Full("ProjectionRevision"));
    const auto fence = Built<ln::ApplyFenceIn>(e, "ApplyFence", Full("ApplyFence"));
    const auto request = Built<ln::ApplyRequestIn>(e, "ApplyRequest", Full("ApplyRequest"));
    const auto active = Built<ln::ManagerActiveIn>(e, "ManagerActive", Full("ManagerActive"));
    const auto runtime = Built<ln::ManagerRuntimeIn>(e, "ManagerRuntime", Full("ManagerRuntime"));
    ln::ApplyRecordIn record{};
    record.candidate_graph_revision = "sha256:g";
    record.candidate_retained_bundle_id = "sha256:b";
    record.expected_active_projection_revision = &revision;
    record.fence = &fence;
    record.intent_digest = "sha256:i";
    record.prepared_activation = &document;
    record.request = &request;
    ln::ManagerApplyIn apply{};
    apply.records = {&record, 1U};
    ln::ManagerSourcePayloadIn payload{};
    payload.active = &active;
    payload.api_version = "manyforge.manager_source.v3";
    payload.apply = &apply;
    payload.cell_id = "cell";
    payload.runtime = &runtime;
    ln::ManagerSectionStateIn state{};
    state.generation = 1U;
    state.payload = &payload;
    ln::ManagerSectionIn section{};
    section.section = &state;
    ln::ManagerStatusSectionFrameIn section_frame{};
    section_frame.section = {ln::ManagerStatusSectionValue::manager, &section};
    ln::ManagerStatusFrameIn root{};
    root.message = {ln::ManagerStatusMessage::section, &section_frame};
    const auto bytes = e.Finish(ln::Encode(e, root), ln::ManagerStatusFrameIdentifier());
    ASSERT_EQ(e.error(), ln::EncodeError::kNone);
    flatbuffers::Verifier verifier(bytes.data(), bytes.size());
    ASSERT_TRUE(ln::VerifyManagerStatusFrameBuffer(verifier));
    ExpectDocument(ln::GetManagerStatusFrame(bytes.data())
                       ->message_as_section()
                       ->section_as_manager()
                       ->section()
                       ->payload()
                       ->apply()
                       ->records()
                       ->Get(0)
                       ->prepared_activation(),
                   "PreparedActivationReceipt", receipt, full);
  }
}

/// Encoder::Adopt: a document past the encoder's bound is refused (kOversized),
/// and the refusal stays (Encode returns nothing).
TEST(LinkSchemaDocuments, AnOversizedDocumentIsRefused) {
  ln::Encoder e(256U, 64U, false);
  e.Begin();
  const auto document = Built<ln::ProgramDocumentIn>(e, "ProgramDocument", Full("ProgramDocument"));
  EXPECT_TRUE(document.built.IsNull());
  EXPECT_EQ(e.error(), ln::EncodeError::kOversized);
}

}  // namespace
