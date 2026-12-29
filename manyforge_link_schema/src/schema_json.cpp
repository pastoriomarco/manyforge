// The production canonical-JSON writer of the link schemas; see
// manyforge_link_schema/schema_json.hpp. Moved from the test-only view
// (test/json_view.cpp), whose reader side stays a test.

#include "manyforge_link_schema/schema_json.hpp"

#include <cmath>
#include <optional>
#include <type_traits>
#include <utility>

namespace manyforge::link::schema_json {
namespace {

namespace fb = flatbuffers;
using Object = CanonicalValue::Object;

constexpr double kSafeInteger = 9007199254740991.0;

/// A refusal of the writer (a table of the buffer the schema cannot read:
/// the descriptors and the buffer disagree); `member`: where.
[[noreturn]] void Fail(const ProblemKind kind, const std::string_view table = {}, const std::string_view member = {}) {
  // The same path form as the reader's: `.Table.member`.
  throw SchemaJsonError(kind, (table.empty() ? "" : "." + std::string(table)) + (member.empty() ? "" : "." + std::string(member)),
                        std::string(table), std::string(member));
}

/// An integer as JSON: a number up to 2^53 - 1, decimal text beyond (today's
/// codec, content_identity nonnegative_int64_value).
template <class I>
CanonicalValue WriteInteger(I v) {
  const double d = static_cast<double>(v);
  if (std::fabs(d) > kSafeInteger) return CanonicalValue(std::to_string(v));
  return CanonicalValue(d);
}

/// A real number as JSON. RFC 8785 writes both zeros as 0, and a canonical
/// value refuses the negative one.
CanonicalValue WriteReal(double v) { return CanonicalValue(v == 0.0 ? 0.0 : v); }

CanonicalValue ToJsonAt(const fb::Table *table, int table_index);

CanonicalValue ReadAny(const fb::Table *value, int table) {
  const auto &t = TableAt(table);
  const auto kind = value->GetField<std::uint8_t>(t.fields[0].voffset, 0);
  switch (kind) {
    case 0: return CanonicalValue(nullptr);
    case 1: return CanonicalValue(value->GetField<std::uint8_t>(t.fields[1].voffset, 0) != 0);
    case 2: return WriteReal(value->GetField<double>(t.fields[2].voffset, 0.0));
    case 3: {
      const auto *s = value->GetPointer<const fb::String *>(t.fields[3].voffset);
      return CanonicalValue(s ? s->str() : std::string());
    }
    case 4: {
      CanonicalValue::Array items;
      if (const auto *v = value->GetPointer<const fb::Vector<fb::Offset<fb::Table>> *>(t.fields[4].voffset))
        for (const auto *item : *v) items.push_back(ReadAny(item, table));
      return CanonicalValue(std::move(items));
    }
    default: {
      Object members;
      const int member_table = TableIndex("Member");
      if (const auto *v = value->GetPointer<const fb::Vector<fb::Offset<fb::Table>> *>(t.fields[5].voffset))
        for (const auto *m : *v)
          members.emplace_back(m->GetPointer<const fb::String *>(TableAt(member_table).fields[0].voffset)->str(),
                               ReadAny(m->GetPointer<const fb::Table *>(TableAt(member_table).fields[1].voffset),
                                       table));
      return CanonicalValue(std::move(members));
    }
  }
}

/// Enum field `f`'s value `bits` by its JSON name; invalid_value when the
/// schema declares no such value.
std::string_view EnumValueJson(const FieldDesc &f, std::uint64_t bits) {
  const auto &e = EnumAt(f.ref);
  for (std::size_t i = 0; i < e.count; ++i)
    if (static_cast<std::uint64_t>(e.values[i].value) == bits) return e.values[i].json;
  Fail(ProblemKind::invalid_value, {}, f.json);
}

/// Union field `f`'s value `type`: its index in the union's values (from
/// 1); invalid_value when the schema declares no such value.
std::size_t UnionValueAt(const FieldDesc &f, std::uint8_t type) {
  const auto &u = EnumAt(f.ref);
  for (std::size_t i = 1; i < u.count; ++i)
    if (u.values[i].value == type) return i;
  Fail(ProblemKind::invalid_value, {}, f.json);
}

CanonicalValue ScalarToJson(const FieldDesc &f, std::uint64_t bits, double real) {
  if (f.kind == FieldKind::kEnum) return CanonicalValue(std::string(EnumValueJson(f, bits)));
  switch (StorageKind(f)) {
    case FieldKind::kBool: return CanonicalValue(bits != 0U);
    case FieldKind::kI8: return WriteInteger(static_cast<std::int8_t>(bits));
    case FieldKind::kI16: return WriteInteger(static_cast<std::int16_t>(bits));
    case FieldKind::kI32: return WriteInteger(static_cast<std::int32_t>(bits));
    case FieldKind::kI64: return WriteInteger(static_cast<std::int64_t>(bits));
    case FieldKind::kF32: case FieldKind::kF64: return WriteReal(real);
    default: return WriteInteger(bits);
  }
}

template <class V>
std::pair<std::uint64_t, double> Raw(V v) {
  if constexpr (std::is_floating_point_v<V>) return {0U, static_cast<double>(v)};
  else return {static_cast<std::uint64_t>(v), 0.0};
}

/// A present (or defaulted) scalar field's stored value.
std::pair<std::uint64_t, double> RawScalar(const fb::Table *t, const FieldDesc &f) {
  const double d = f.default_value;
  std::pair<std::uint64_t, double> raw;
  switch (StorageKind(f)) {
    case FieldKind::kBool: case FieldKind::kU8: raw = Raw(t->GetField<std::uint8_t>(f.voffset, static_cast<std::uint8_t>(d))); break;
    case FieldKind::kI8: raw = Raw(t->GetField<std::int8_t>(f.voffset, static_cast<std::int8_t>(d))); break;
    case FieldKind::kI16: raw = Raw(t->GetField<std::int16_t>(f.voffset, static_cast<std::int16_t>(d))); break;
    case FieldKind::kU16: raw = Raw(t->GetField<std::uint16_t>(f.voffset, static_cast<std::uint16_t>(d))); break;
    case FieldKind::kI32: raw = Raw(t->GetField<std::int32_t>(f.voffset, static_cast<std::int32_t>(d))); break;
    case FieldKind::kU32: raw = Raw(t->GetField<std::uint32_t>(f.voffset, static_cast<std::uint32_t>(d))); break;
    case FieldKind::kI64: raw = Raw(t->GetField<std::int64_t>(f.voffset, static_cast<std::int64_t>(d))); break;
    case FieldKind::kU64: raw = Raw(t->GetField<std::uint64_t>(f.voffset, static_cast<std::uint64_t>(d))); break;
    case FieldKind::kF32: raw = Raw(t->GetField<float>(f.voffset, static_cast<float>(d))); break;
    case FieldKind::kF64: raw = Raw(t->GetField<double>(f.voffset, d)); break;
    default: Fail(ProblemKind::unsupported, {}, f.json);
  }
  return raw;
}

/// A scalar field: nullopt when an optional scalar is absent.
std::optional<CanonicalValue> ReadScalar(const fb::Table *t, const FieldDesc &f) {
  const bool optional = (f.flags & kOptionalScalar) != 0U;
  if (optional && !t->CheckField(f.voffset)) return std::nullopt;
  const auto raw = RawScalar(t, f);
  return ScalarToJson(f, raw.first, raw.second);
}

/// One struct of a vector of structs as its JSON object (every member present).
CanonicalValue StructToJson(const std::uint8_t *data, const TableDesc &s) {
  Object out;
  for (std::size_t i = 0; i < s.count; ++i) {
    const auto &f = s.fields[i];
    const std::uint8_t *p = data + f.voffset;
    std::pair<std::uint64_t, double> raw;
    switch (StorageKind(f)) {
      case FieldKind::kBool: case FieldKind::kU8: raw = Raw(fb::ReadScalar<std::uint8_t>(p)); break;
      case FieldKind::kI8: raw = Raw(fb::ReadScalar<std::int8_t>(p)); break;
      case FieldKind::kI16: raw = Raw(fb::ReadScalar<std::int16_t>(p)); break;
      case FieldKind::kU16: raw = Raw(fb::ReadScalar<std::uint16_t>(p)); break;
      case FieldKind::kI32: raw = Raw(fb::ReadScalar<std::int32_t>(p)); break;
      case FieldKind::kU32: raw = Raw(fb::ReadScalar<std::uint32_t>(p)); break;
      case FieldKind::kI64: raw = Raw(fb::ReadScalar<std::int64_t>(p)); break;
      case FieldKind::kU64: raw = Raw(fb::ReadScalar<std::uint64_t>(p)); break;
      case FieldKind::kF32: raw = Raw(fb::ReadScalar<float>(p)); break;
      case FieldKind::kF64: raw = Raw(fb::ReadScalar<double>(p)); break;
      default: Fail(ProblemKind::unsupported, {}, f.json);
    }
    out.emplace_back(f.json, ScalarToJson(f, raw.first, raw.second));
  }
  return CanonicalValue(std::move(out));
}

template <class V>
CanonicalValue::Array ScalarItems(const fb::Table *t, const FieldDesc &f) {
  CanonicalValue::Array out;
  for (const V v : *t->GetPointer<const fb::Vector<V> *>(f.voffset)) {
    const auto raw = Raw(v);
    out.push_back(ScalarToJson(f, raw.first, raw.second));
  }
  return out;
}

CanonicalValue UnionToJson(const FieldDesc &f, std::uint8_t type, const fb::Table *value, bool tagged);

CanonicalValue ElementToJson(const FieldDesc &f, const fb::Table *item) {
  const auto &t = TableAt(f.ref);
  if (std::string_view(t.name) == "Value") return ReadAny(item, f.ref);
  if (t.bare) return ToJsonAt(item, f.ref).as_object().front().second;
  if (!t.tuple) return ToJsonAt(item, f.ref);
  const auto object = ToJsonAt(item, f.ref);
  CanonicalValue::Array items;
  for (std::size_t i = 0; i < t.count; ++i)
    items.push_back(*object.find_object_member(t.fields[i].json));
  return CanonicalValue(std::move(items));
}

/// A present reference field's JSON.
CanonicalValue ReadReference(const fb::Table *t, const FieldDesc &f) {
  if (IsVector(f)) {
    if ((f.flags & kMap) != 0U) {
      Object out;
      const auto &entry = TableAt(f.ref);
      for (const auto *item : *t->GetPointer<const fb::Vector<fb::Offset<fb::Table>> *>(f.voffset)) {
        const auto e = ToJsonAt(item, f.ref);
        out.emplace_back(e.find_object_member(entry.fields[0].json)->as_string(),
                         *e.find_object_member(entry.fields[1].json));
      }
      return CanonicalValue(std::move(out));
    }
    CanonicalValue::Array items;
    switch (f.kind) {
      case FieldKind::kString:
        for (const auto *s : *t->GetPointer<const fb::Vector<fb::Offset<fb::String>> *>(f.voffset))
          items.emplace_back(s->str());
        return CanonicalValue(std::move(items));
      case FieldKind::kTable:
        for (const auto *item : *t->GetPointer<const fb::Vector<fb::Offset<fb::Table>> *>(f.voffset))
          items.push_back(ElementToJson(f, item));
        return CanonicalValue(std::move(items));
      case FieldKind::kUnion: {
        const auto *types = t->GetPointer<const fb::Vector<std::uint8_t> *>(f.voffset - 2);
        const auto *values = t->GetPointer<const fb::Vector<fb::Offset<fb::Table>> *>(f.voffset);
        for (fb::uoffset_t i = 0; i < values->size(); ++i)
          items.push_back(UnionToJson(f, types->Get(i), values->Get(i), true));
        return CanonicalValue(std::move(items));
      }
      case FieldKind::kStruct: {
        // A vector of structs: its length, then the structs back to back.
        const auto &s = TableAt(f.ref);
        const auto *v = t->GetPointer<const fb::Vector<std::uint8_t> *>(f.voffset);
        for (fb::uoffset_t i = 0; i < v->size(); ++i) items.push_back(StructToJson(v->Data() + i * s.struct_bytes, s));
        return CanonicalValue(std::move(items));
      }
      default: break;
    }
    switch (StorageKind(f)) {
      case FieldKind::kBool: case FieldKind::kU8: return CanonicalValue(ScalarItems<std::uint8_t>(t, f));
      case FieldKind::kI8: return CanonicalValue(ScalarItems<std::int8_t>(t, f));
      case FieldKind::kI16: return CanonicalValue(ScalarItems<std::int16_t>(t, f));
      case FieldKind::kU16: return CanonicalValue(ScalarItems<std::uint16_t>(t, f));
      case FieldKind::kI32: return CanonicalValue(ScalarItems<std::int32_t>(t, f));
      case FieldKind::kU32: return CanonicalValue(ScalarItems<std::uint32_t>(t, f));
      case FieldKind::kI64: return CanonicalValue(ScalarItems<std::int64_t>(t, f));
      case FieldKind::kU64: return CanonicalValue(ScalarItems<std::uint64_t>(t, f));
      case FieldKind::kF32: return CanonicalValue(ScalarItems<float>(t, f));
      case FieldKind::kF64: return CanonicalValue(ScalarItems<double>(t, f));
      default: Fail(ProblemKind::unsupported, {}, f.json);
    }
  }
  switch (f.kind) {
    case FieldKind::kString: {
      const auto *s = t->GetPointer<const fb::String *>(f.voffset);
      if ((f.flags & kJsonText) != 0U)
        return content_identity::parse_canonical_json(std::string_view(s->c_str(), s->size()),
                                                      {content_identity::kMaximumArtifactMessageBytes, 65U});
      return CanonicalValue(s->str());
    }
    case FieldKind::kTable:
      return ElementToJson(f, t->GetPointer<const fb::Table *>(f.voffset));
    case FieldKind::kUnion:
      return UnionToJson(f, t->GetField<std::uint8_t>(f.voffset - 2, 0),
                         t->GetPointer<const fb::Table *>(f.voffset), f.tag[0] != '\0');
    default: Fail(ProblemKind::unsupported, {}, f.json);
  }
}

CanonicalValue UnionToJson(const FieldDesc &f, std::uint8_t type, const fb::Table *value, bool tagged) {
  const auto &arm = EnumAt(f.ref).values[UnionValueAt(f, type)];
  auto json = ToJsonAt(value, arm.table);
  if ((f.flags & kBare) != 0U)
    return TableAt(arm.table).count == 1U ? json.as_object().front().second : json;
  if (TableAt(arm.table).bare) return json.as_object().front().second;  // a json_bare arm table
  if (!tagged) return json;
  Object members = json.as_object();
  members.emplace_back(f.tag, CanonicalValue(std::string(arm.json)));
  return CanonicalValue(std::move(members));
}

bool HasReference(const fb::Table *t, const FieldDesc &f) { return t->GetPointer<const void *>(f.voffset) != nullptr; }

/// `value` at path[i..] with `fields`' members written into the target
/// elements (json_spread).
CanonicalValue SpreadInto(const CanonicalValue &value, const std::vector<std::string> &path, std::size_t i,
                          const FieldDesc &f, const Object &fields) {
  if (i == path.size()) {
    auto give = [&](const std::string &key, const CanonicalValue &element) {
      const auto *found = FindMember(fields, key);
      if (found == nullptr || !element.is_object()) return element;
      Object out = element.as_object();
      out.emplace_back(f.spread_member, *found);
      return CanonicalValue(std::move(out));
    };
    if (f.spread_key[0] != '\0') {
      if (!value.is_array()) Fail(ProblemKind::wrong_type, {}, f.json);
      CanonicalValue::Array items;
      for (const auto &element : value.as_array()) {
        const auto *key = element.is_object() ? element.find_object_member(f.spread_key) : nullptr;
        items.push_back(key != nullptr && key->is_string() ? give(key->as_string(), element) : element);
      }
      return CanonicalValue(std::move(items));
    }
    if (!value.is_object()) Fail(ProblemKind::wrong_type, {}, f.json);
    Object out;
    for (const auto &m : value.as_object()) out.emplace_back(m.first, give(m.first, m.second));
    return CanonicalValue(std::move(out));
  }
  if (!value.is_object()) Fail(ProblemKind::missing, {}, f.json);
  Object out;
  for (const auto &m : value.as_object())
    out.emplace_back(m.first, m.first == path[i] ? SpreadInto(m.second, path, i + 1, f, fields) : m.second);
  return CanonicalValue(std::move(out));
}

/// The JSON name of union field `f`'s current value (the outer tag ToJsonAt
/// writes beside it).
std::string_view UnionValueName(const fb::Table *table, const FieldDesc &f) {
  return EnumAt(f.ref).values[UnionValueAt(f, table->GetField<std::uint8_t>(f.voffset - 2, 0))].json;
}

/// A reference field the buffer holds (its value is ReadReference's).
bool IsPresentReference(const fb::Table *table, const FieldDesc &f) {
  return (IsVector(f) || !IsScalarKind(f.kind)) && HasReference(table, f);
}

/// Field `f`'s JSON as ToJsonAt takes it, before placing it (an inline
/// field's members merged, a json_spread one spread, the outer tag added):
/// nullopt where the member is left out, null where it is written null.
std::optional<CanonicalValue> FieldJson(const fb::Table *table, const TableDesc &t, const FieldDesc &f) {
  if (!IsVector(f) && IsScalarKind(f.kind)) {
    auto v = ReadScalar(table, f);
    if (v || f.presence == Presence::kOmittable || f.presence == Presence::kAbsentOrNull) return v;
    return CanonicalValue(nullptr);
  }
  if (!HasReference(table, f)) {
    if (f.presence == Presence::kNullable && (f.flags & kInline) == 0U) return CanonicalValue(nullptr);
    if (f.presence == Presence::kRequired) Fail(ProblemKind::missing, t.name, f.json);
    return std::nullopt;
  }
  return ReadReference(table, f);
}

CanonicalValue ToJsonAt(const fb::Table *table, int table_index) {
  const auto &t = TableAt(table_index);
  if (std::string_view(t.name) == "Value") return ReadAny(table, table_index);
  Object out;
  std::vector<std::pair<const FieldDesc *, CanonicalValue>> spreads;  // json_spread fields
  for (std::size_t i = 0; i < t.count; ++i) {
    const auto &f = t.fields[i];
    auto value = FieldJson(table, t, f);
    if (!value) continue;
    if (!IsPresentReference(table, f)) {  // a scalar, or an absent reference written null
      out.emplace_back(f.json, std::move(*value));
      continue;
    }
    if ((f.flags & kInline) != 0U) {
      for (auto &m : value->as_object()) out.push_back(m);
      continue;
    }
    if (f.spread[0] != '\0') {  // no member of its own: spread after the siblings
      spreads.emplace_back(&f, std::move(*value));
      continue;
    }
    out.emplace_back(f.json, std::move(*value));
    if ((f.flags & kOuterTag) != 0U)  // the view-only member naming the union value
      out.emplace_back(f.discriminator, CanonicalValue(std::string(UnionValueName(table, f))));
  }
  for (const auto &[f, value] : spreads)
    out = SpreadInto(CanonicalValue(std::move(out)), SplitPath(f->spread), 0U, *f, value.as_object()).as_object();
  return CanonicalValue(std::move(out));
}

/// ToJsonAt's refusals of `table`'s values, without writing JSON: an enum
/// or union value the schema does not declare (invalid_value), a required
/// reference absent (missing) and a json_text string that is no canonical
/// JSON, each thrown as ToJsonAt throws it.
void CheckValuesAt(const fb::Table *table, int table_index);

void CheckStruct(const std::uint8_t *data, const TableDesc &s) {
  for (std::size_t i = 0; i < s.count; ++i) {
    const auto &f = s.fields[i];
    if (f.kind != FieldKind::kEnum) continue;
    const std::uint8_t *p = data + f.voffset;
    std::uint64_t bits = 0U;
    switch (StorageKind(f)) {
      case FieldKind::kBool: case FieldKind::kU8: bits = fb::ReadScalar<std::uint8_t>(p); break;
      case FieldKind::kI8: bits = static_cast<std::uint64_t>(fb::ReadScalar<std::int8_t>(p)); break;
      case FieldKind::kI16: bits = static_cast<std::uint64_t>(fb::ReadScalar<std::int16_t>(p)); break;
      case FieldKind::kU16: bits = fb::ReadScalar<std::uint16_t>(p); break;
      case FieldKind::kI32: bits = static_cast<std::uint64_t>(fb::ReadScalar<std::int32_t>(p)); break;
      case FieldKind::kU32: bits = fb::ReadScalar<std::uint32_t>(p); break;
      case FieldKind::kI64: bits = static_cast<std::uint64_t>(fb::ReadScalar<std::int64_t>(p)); break;
      case FieldKind::kU64: bits = fb::ReadScalar<std::uint64_t>(p); break;
      default: Fail(ProblemKind::unsupported, {}, f.json);
    }
    static_cast<void>(EnumValueJson(f, bits));
  }
}

template <class V>
void CheckEnumItems(const fb::Table *t, const FieldDesc &f) {
  for (const V v : *t->GetPointer<const fb::Vector<V> *>(f.voffset))
    static_cast<void>(EnumValueJson(f, static_cast<std::uint64_t>(v)));
}

void CheckEnumVector(const fb::Table *t, const FieldDesc &f) {
  switch (StorageKind(f)) {
    case FieldKind::kU8: return CheckEnumItems<std::uint8_t>(t, f);
    case FieldKind::kI8: return CheckEnumItems<std::int8_t>(t, f);
    case FieldKind::kI16: return CheckEnumItems<std::int16_t>(t, f);
    case FieldKind::kU16: return CheckEnumItems<std::uint16_t>(t, f);
    case FieldKind::kI32: return CheckEnumItems<std::int32_t>(t, f);
    case FieldKind::kU32: return CheckEnumItems<std::uint32_t>(t, f);
    case FieldKind::kI64: return CheckEnumItems<std::int64_t>(t, f);
    case FieldKind::kU64: return CheckEnumItems<std::uint64_t>(t, f);
    default: Fail(ProblemKind::unsupported, {}, f.json);
  }
}

void CheckElement(const FieldDesc &f, const fb::Table *item) {
  if (std::string_view(TableAt(f.ref).name) != "Value") CheckValuesAt(item, f.ref);
}

void CheckUnion(const FieldDesc &f, std::uint8_t type, const fb::Table *value) {
  CheckValuesAt(value, EnumAt(f.ref).values[UnionValueAt(f, type)].table);
}

void CheckReference(const fb::Table *t, const FieldDesc &f) {
  if (IsVector(f)) {
    switch (f.kind) {
      case FieldKind::kString: return;
      case FieldKind::kTable:  // a json_map's entries too
        for (const auto *item : *t->GetPointer<const fb::Vector<fb::Offset<fb::Table>> *>(f.voffset))
          if ((f.flags & kMap) != 0U) CheckValuesAt(item, f.ref);
          else CheckElement(f, item);
        return;
      case FieldKind::kUnion: {
        const auto *types = t->GetPointer<const fb::Vector<std::uint8_t> *>(f.voffset - 2);
        const auto *values = t->GetPointer<const fb::Vector<fb::Offset<fb::Table>> *>(f.voffset);
        for (fb::uoffset_t i = 0; i < values->size(); ++i) CheckUnion(f, types->Get(i), values->Get(i));
        return;
      }
      case FieldKind::kStruct: {
        const auto &s = TableAt(f.ref);
        const auto *v = t->GetPointer<const fb::Vector<std::uint8_t> *>(f.voffset);
        for (fb::uoffset_t i = 0; i < v->size(); ++i) CheckStruct(v->Data() + i * s.struct_bytes, s);
        return;
      }
      case FieldKind::kEnum: return CheckEnumVector(t, f);
      default: return;  // plain scalars: every value is valid
    }
  }
  switch (f.kind) {
    case FieldKind::kString:
      if ((f.flags & kJsonText) != 0U) static_cast<void>(ReadReference(t, f));
      return;
    case FieldKind::kTable: return CheckElement(f, t->GetPointer<const fb::Table *>(f.voffset));
    case FieldKind::kUnion:
      return CheckUnion(f, t->GetField<std::uint8_t>(f.voffset - 2, 0), t->GetPointer<const fb::Table *>(f.voffset));
    default: Fail(ProblemKind::unsupported, {}, f.json);
  }
}

void CheckValuesAt(const fb::Table *table, int table_index) {
  const auto &t = TableAt(table_index);
  if (std::string_view(t.name) == "Value") return;
  for (std::size_t i = 0; i < t.count; ++i) {
    const auto &f = t.fields[i];
    if (!IsVector(f) && IsScalarKind(f.kind)) {
      if (f.kind != FieldKind::kEnum) continue;
      if ((f.flags & kOptionalScalar) != 0U && !table->CheckField(f.voffset)) continue;
      static_cast<void>(EnumValueJson(f, RawScalar(table, f).first));
      continue;
    }
    if (!HasReference(table, f)) {
      if (f.presence == Presence::kRequired) Fail(ProblemKind::missing, t.name, f.json);
      continue;
    }
    CheckReference(table, f);
  }
}

}  // namespace

std::vector<std::string> SplitPath(std::string_view path) {
  std::vector<std::string> out;
  std::size_t start = 0;
  while (start <= path.size()) {
    const auto dot = path.find('.', start);
    out.emplace_back(path.substr(start, dot == std::string_view::npos ? std::string_view::npos : dot - start));
    if (dot == std::string_view::npos) break;
    start = dot + 1;
  }
  return out;
}

int TableIndex(std::string_view name) {
  const auto &c = Descriptors();
  for (std::size_t i = 0; i < c.table_count; ++i)
    if (name == c.tables[i].name) return static_cast<int>(i);
  Fail(ProblemKind::unknown_reference, name);
}

int EnumIndex(std::string_view name) {
  const auto &c = Descriptors();
  for (std::size_t i = 0; i < c.enum_count; ++i)
    if (name == c.enums[i].name) return static_cast<int>(i);
  Fail(ProblemKind::unknown_reference, name);
}

CanonicalValue ToCanonicalValue(const flatbuffers::Table *table, const int table_index) {
  return ToJsonAt(table, table_index);
}

std::size_t FieldIndex(const int table_index, const std::string_view json_name) {
  const auto &t = TableAt(table_index);
  for (std::size_t i = 0; i < t.count; ++i)
    if (json_name == t.fields[i].json) return i;
  Fail(ProblemKind::unknown_member, t.name, json_name);
}

std::optional<CanonicalValue> MemberToCanonicalValue(const flatbuffers::Table *table, const int table_index,
                                                     const std::size_t field_index) {
  const auto &t = TableAt(table_index);
  const auto &f = t.fields[field_index];
  if ((f.flags & kInline) != 0U || f.spread[0] != '\0') Fail(ProblemKind::unsupported, t.name, f.json);
  return FieldJson(table, t, f);
}

std::string_view UnionValueJson(const flatbuffers::Table *table, const int table_index,
                                const std::size_t field_index) {
  const auto &t = TableAt(table_index);
  const auto &f = t.fields[field_index];
  if (f.kind != FieldKind::kUnion || IsVector(f)) Fail(ProblemKind::unsupported, t.name, f.json);
  return UnionValueName(table, f);
}

void CheckValues(const flatbuffers::Table *table, const int table_index) {
  CheckValuesAt(table, table_index);
}

std::string CanonicalJson(const flatbuffers::Table *table, const int table_index) {
  // RFC 8785: canonical_json sorts members and writes numbers in ES6 form.
  return content_identity::canonical_json(ToJsonAt(table, table_index));
}

}  // namespace manyforge::link::schema_json
