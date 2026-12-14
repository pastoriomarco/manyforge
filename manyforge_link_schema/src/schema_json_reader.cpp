// The canonical-JSON reader of the link schemas (L2 D6, decision 130; OD-493
// G-cat2: the one descriptor-driven converter of every typed L2 document);
// see manyforge_link_schema/schema_json.hpp FromCanonicalValue and the
// production entry document_converter.hpp. Moved from the test-only view
// (test/json_view.cpp), which keeps the engine-link frame mapping. Cold path
// only: it allocates and tries unions in scratch builders. Every schema
// `capacity` is checked before the value is written (C3): a typed refusal
// (SchemaJsonCode::kCapacityExceeded), never a cut.

#include "manyforge_link_schema/schema_json.hpp"

#include <algorithm>
#include <string_view>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace manyforge::link::schema_json {
namespace {

namespace fb = flatbuffers;
using Object = CanonicalValue::Object;

constexpr double kSafeInteger = 9007199254740991.0;

const TableDesc &T(int index) { return TableAt(index); }
const EnumDesc &E(int index) { return EnumAt(index); }

[[noreturn]] void Fail(const std::string &message) { throw SchemaJsonError(message); }

/// A vector or string over its schema capacity (nothing of it is written).
void RequireCapacity(const std::size_t size, const std::uint32_t capacity, const std::string &where,
                     const char *unit) {
  if (capacity != kNoCapacity && size > capacity)
    throw SchemaJsonError(where + ": " + std::to_string(size) + " " + unit + " over the capacity " +
                              std::to_string(capacity),
                          SchemaJsonCode::kCapacityExceeded);
}

/// The trials (union values, inline arrangements) of one value: a trial
/// refused only by a capacity is the value's reason when no trial fits (its
/// shape matched), so it is kept and rethrown; shape refusals are collected
/// as text.
class Trials final {
 public:
  void Refused(const SchemaJsonError &error, const std::string &label) {
    if (error.code() == SchemaJsonCode::kCapacityExceeded && !capacity_.has_value()) capacity_ = error;
    if (errors_.size() < 4000U) errors_ += "\n  " + label + error.what();
  }
  [[noreturn]] void Fail(const std::string &message) const {
    if (capacity_.has_value()) throw *capacity_;
    throw SchemaJsonError(message + errors_);
  }

 private:
  std::optional<SchemaJsonError> capacity_;
  std::string errors_;
};

const CanonicalValue *Find(const Object &object, std::string_view name) { return FindMember(object, name); }

// --- numbers -------------------------------------------------------------------

/// JSON number (or decimal text beyond the safe range) of an integer kind.
template <class I>
I ReadInteger(const CanonicalValue &json, const std::string &where) {
  if (json.is_string() && sizeof(I) == 8U) {
    const auto &text = json.as_string();
    if (text.empty() || text.size() > 20U) Fail(where + ": integer text");
    try {
      std::size_t used = 0;
      if constexpr (std::is_signed_v<I>) {
        const long long v = std::stoll(text, &used);
        if (used != text.size() || std::to_string(v) != text ||
            std::fabs(static_cast<double>(v)) <= kSafeInteger)
          Fail(where + ": integer text within the safe range");
        return static_cast<I>(v);
      } else {
        const unsigned long long v = std::stoull(text, &used);
        if (used != text.size() || std::to_string(v) != text ||
            static_cast<double>(v) <= kSafeInteger)
          Fail(where + ": integer text within the safe range");
        return static_cast<I>(v);
      }
    } catch (const std::logic_error &) {
      Fail(where + ": integer text");
    }
  }
  if (!json.is_number()) Fail(where + ": expected a number");
  const double v = json.as_number();
  if (std::floor(v) != v) Fail(where + ": expected an integer");
  if (v < static_cast<double>(std::numeric_limits<I>::lowest()) ||
      v > static_cast<double>(std::numeric_limits<I>::max()))
    Fail(where + ": integer out of range");
  return static_cast<I>(v);
}

// --- table building ----------------------------------------------------------------

/// A field's built value: a scalar's bits or a reference offset.
struct Built {
  FieldDesc field;
  bool present{false};
  std::uint64_t bits{0U};  // scalars, little-endian payload as integer
  double real{0.0};
  fb::uoffset_t offset{0U};
  std::uint8_t union_type{0U};
  fb::uoffset_t union_types{0U};  // vector of union types
};

fb::Offset<void> BuildTable(fb::FlatBufferBuilder &b, int table, const Object &members,
                            const Hints &hints, std::string where);

/// Scalar from JSON into `out` per kind.
void ScalarFromJson(const FieldDesc &f, FieldKind kind, const CanonicalValue &json, Built &out,
                    const std::string &where) {
  out.present = true;
  if (f.kind == FieldKind::kEnum) {
    if (!json.is_string()) Fail(where + ": expected an enum string");
    const auto &e = E(f.ref);
    for (std::size_t i = 0; i < e.count; ++i)
      if (json.as_string() == e.values[i].json) {
        out.bits = static_cast<std::uint64_t>(e.values[i].value);
        return;
      }
    Fail(where + ": " + json.as_string() + " is not in " + e.name);
  }
  switch (kind) {
    case FieldKind::kBool:
      if (!json.is_bool()) Fail(where + ": expected a bool");
      out.bits = json.as_bool() ? 1U : 0U;
      return;
    case FieldKind::kI8: out.bits = static_cast<std::uint64_t>(ReadInteger<std::int8_t>(json, where)); return;
    case FieldKind::kU8: out.bits = ReadInteger<std::uint8_t>(json, where); return;
    case FieldKind::kI16: out.bits = static_cast<std::uint64_t>(ReadInteger<std::int16_t>(json, where)); return;
    case FieldKind::kU16: out.bits = ReadInteger<std::uint16_t>(json, where); return;
    case FieldKind::kI32: out.bits = static_cast<std::uint64_t>(ReadInteger<std::int32_t>(json, where)); return;
    case FieldKind::kU32: out.bits = ReadInteger<std::uint32_t>(json, where); return;
    case FieldKind::kI64: out.bits = static_cast<std::uint64_t>(ReadInteger<std::int64_t>(json, where)); return;
    case FieldKind::kU64: out.bits = ReadInteger<std::uint64_t>(json, where); return;
    case FieldKind::kF32: case FieldKind::kF64:
      if (!json.is_number()) Fail(where + ": expected a number");
      out.real = json.as_number();
      return;
    default: Fail(where + ": not a scalar");
  }
}

template <class V>
void AddScalar(fb::FlatBufferBuilder &b, const Built &v, bool optional, double def) {
  const V value = static_cast<V>(v.bits);
  if (optional) b.AddElement<V>(v.field.voffset, value);
  else b.AddElement<V>(v.field.voffset, value, static_cast<V>(def));
}

void AddBuiltScalar(fb::FlatBufferBuilder &b, const Built &v) {
  const bool optional = (v.field.flags & kOptionalScalar) != 0U;
  const double def = v.field.default_value;
  switch (StorageKind(v.field)) {
    case FieldKind::kBool: AddScalar<std::uint8_t>(b, v, optional, def); return;
    case FieldKind::kI8: AddScalar<std::int8_t>(b, v, optional, def); return;
    case FieldKind::kU8: AddScalar<std::uint8_t>(b, v, optional, def); return;
    case FieldKind::kI16: AddScalar<std::int16_t>(b, v, optional, def); return;
    case FieldKind::kU16: AddScalar<std::uint16_t>(b, v, optional, def); return;
    case FieldKind::kI32: AddScalar<std::int32_t>(b, v, optional, def); return;
    case FieldKind::kU32: AddScalar<std::uint32_t>(b, v, optional, def); return;
    case FieldKind::kI64: AddScalar<std::int64_t>(b, v, optional, def); return;
    case FieldKind::kU64: AddScalar<std::uint64_t>(b, v, optional, def); return;
    case FieldKind::kF32:
      if (optional) b.AddElement<float>(v.field.voffset, static_cast<float>(v.real));
      else b.AddElement<float>(v.field.voffset, static_cast<float>(v.real), static_cast<float>(def));
      return;
    case FieldKind::kF64:
      if (optional) b.AddElement<double>(v.field.voffset, v.real);
      else b.AddElement<double>(v.field.voffset, v.real, def);
      return;
    default: return;
  }
}

/// Writes a built scalar's little-endian bytes at `p` (a struct member).
void WriteStructMember(std::uint8_t *p, const Built &v) {
  switch (StorageKind(v.field)) {
    case FieldKind::kBool: case FieldKind::kU8: fb::WriteScalar(p, static_cast<std::uint8_t>(v.bits)); return;
    case FieldKind::kI8: fb::WriteScalar(p, static_cast<std::int8_t>(v.bits)); return;
    case FieldKind::kI16: fb::WriteScalar(p, static_cast<std::int16_t>(v.bits)); return;
    case FieldKind::kU16: fb::WriteScalar(p, static_cast<std::uint16_t>(v.bits)); return;
    case FieldKind::kI32: fb::WriteScalar(p, static_cast<std::int32_t>(v.bits)); return;
    case FieldKind::kU32: fb::WriteScalar(p, static_cast<std::uint32_t>(v.bits)); return;
    case FieldKind::kI64: fb::WriteScalar(p, static_cast<std::int64_t>(v.bits)); return;
    case FieldKind::kU64: fb::WriteScalar(p, v.bits); return;
    case FieldKind::kF32: fb::WriteScalar(p, static_cast<float>(v.real)); return;
    case FieldKind::kF64: fb::WriteScalar(p, v.real); return;
    default: Fail("struct member kind");
  }
}

/// A vector of structs: each element an object with exactly the struct's
/// members, written into the vector's bytes (padding zero).
fb::uoffset_t BuildStructVector(fb::FlatBufferBuilder &b, const FieldDesc &f, const CanonicalValue &json,
                                const std::string &where) {
  if (!json.is_array()) Fail(where + ": expected an array");
  const auto &s = T(f.ref);
  const auto &items = json.as_array();
  RequireCapacity(items.size(), f.capacity, where, "elements");
  std::vector<std::uint8_t> bytes(items.size() * s.struct_bytes, 0U);
  std::size_t align = 1U;
  for (std::size_t i = 0; i < items.size(); ++i) {
    const std::string at = where + "[" + std::to_string(i) + "]";
    if (!items[i].is_object() || items[i].as_object().size() != s.count) Fail(at + ": expected " + s.name);
    for (std::size_t k = 0; k < s.count; ++k) {
      const auto *member = Find(items[i].as_object(), s.fields[k].json);
      if (member == nullptr) Fail(at + ": missing " + s.fields[k].json);
      Built v;
      v.field = s.fields[k];
      ScalarFromJson(v.field, StorageKind(v.field), *member, v, at + "." + s.fields[k].json);
      WriteStructMember(bytes.data() + i * s.struct_bytes + s.fields[k].voffset, v);
    }
  }
  for (std::size_t k = 0; k < s.count; ++k) {
    switch (StorageKind(s.fields[k])) {
      case FieldKind::kI16: case FieldKind::kU16: align = std::max<std::size_t>(align, 2U); break;
      case FieldKind::kI32: case FieldKind::kU32: case FieldKind::kF32: align = std::max<std::size_t>(align, 4U); break;
      case FieldKind::kI64: case FieldKind::kU64: case FieldKind::kF64: align = std::max<std::size_t>(align, 8U); break;
      default: break;
    }
  }
  std::uint8_t *data = nullptr;
  const auto offset = b.CreateUninitializedVector(items.size(), s.struct_bytes, align, &data);
  if (!bytes.empty()) std::memcpy(data, bytes.data(), bytes.size());
  return offset;
}

/// Whether a union value's `json` names `json`: equal to it, or one of its
/// space-separated names (common.fbs: an error details arm lists its codes).
bool JsonNames(std::string_view names, std::string_view json) {
  if (names == json) return true;
  if (json.empty()) return false;
  for (std::size_t start = 0; start < names.size();) {
    const auto end = std::min(names.find(' ', start), names.size());
    if (names.substr(start, end - start) == json) return true;
    start = end + 1;
  }
  return false;
}

/// Picks a union value by its JSON discriminator.
int UnionValueByJson(const EnumDesc &u, const std::string &json, const std::string &where) {
  for (std::size_t i = 1; i < u.count; ++i)
    if (JsonNames(u.values[i].json, json)) return static_cast<int>(i);
  // The fallback arm (json ""; common.fbs): taken when no other arm is named.
  for (std::size_t i = 1; i < u.count; ++i)
    if (u.values[i].json[0] == '\0') return static_cast<int>(i);
  Fail(where + ": " + json + " is not a value of " + u.name);
}

/// Builds one union value from `members` (the variant's own members).
std::pair<std::uint8_t, fb::uoffset_t> BuildUnionValue(fb::FlatBufferBuilder &b, const EnumDesc &u,
                                                       int value_index, const Object &members,
                                                       const Hints &hints, const std::string &where,
                                                       bool table_members = false) {
  const auto &v = u.values[value_index];
  // A json_bare arm table: the object is its only field's JSON (unless the
  // caller already gave the table's own members: json_bare unions).
  const auto &arm = T(v.table);
  const Object own = arm.bare && !table_members ? Object{{arm.fields[0].json, CanonicalValue(members)}} : members;
  return {static_cast<std::uint8_t>(v.value),
          BuildTable(b, v.table, own, hints, where + "<" + v.name + ">").o};
}

/// A union value whose JSON names no discriminator: the hint, or the first
/// value whose table accepts the object (tried in a scratch builder).
std::pair<std::uint8_t, fb::uoffset_t> BuildUntaggedUnion(fb::FlatBufferBuilder &b, const EnumDesc &u,
                                                          const Object &members, const Hints &hints,
                                                          const std::string &where) {
  if (const auto hint = hints.find(u.name); hint != hints.end()) {
    for (std::size_t i = 1; i < u.count; ++i)
      if (hint->second == u.values[i].name)
        return BuildUnionValue(b, u, static_cast<int>(i), members, hints, where);
    Fail(where + ": hint " + hint->second + " is not a value of " + u.name);
  }
  Trials trials;
  for (std::size_t i = 1; i < u.count; ++i) {
    try {
      fb::FlatBufferBuilder scratch;
      static_cast<void>(BuildUnionValue(scratch, u, static_cast<int>(i), members, hints, where));
    } catch (const SchemaJsonError &error) {
      trials.Refused(error, std::string(u.values[i].name) + ": ");
      continue;
    }
    return BuildUnionValue(b, u, static_cast<int>(i), members, hints, where);
  }
  trials.Fail(where + ": no value of " + u.name + " accepts the object");
}

/// Whether a `json_bare` union value takes this JSON: a one-field value by
/// its field's JSON kind (2: an integer field for an integral number, preferred
/// over 1: a real field), any other value when the JSON is an object.
int BareFit(const TableDesc &t, const CanonicalValue &json) {
  if (t.count != 1U) return json.is_object() ? 1 : 0;
  const auto &f = t.fields[0];
  if (IsVector(f)) return ((f.flags & kMap) != 0U ? json.is_object() : json.is_array()) ? 1 : 0;
  switch (f.kind) {
    case FieldKind::kString: return json.is_string() ? 1 : 0;
    case FieldKind::kEnum: {
      if (!json.is_string()) return 0;
      const auto &e = E(f.ref);
      for (std::size_t i = 0; i < e.count; ++i)
        if (json.as_string() == e.values[i].json) return 1;
      return 0;
    }
    case FieldKind::kTable: return (T(f.ref).tuple ? json.is_array() : json.is_object()) ? 1 : 0;
    case FieldKind::kUnion: return json.is_object() ? 1 : 0;
    case FieldKind::kBool: return json.is_bool() ? 1 : 0;
    case FieldKind::kF32: case FieldKind::kF64: return json.is_number() ? 1 : 0;
    default:
      return json.is_number() && std::trunc(json.as_number()) == json.as_number() ? 2 : 0;
  }
}

/// A `json_bare` union value (common.fbs): the values that take the JSON's
/// kind; of several, the one the sibling discriminator names, else the
/// best fit (an integer over a real field; objects: the first table that
/// accepts it, tried in a scratch builder).
std::pair<std::uint8_t, fb::uoffset_t> BuildBareUnion(fb::FlatBufferBuilder &b, const EnumDesc &u,
                                                      const CanonicalValue &json, const std::string &choice,
                                                      const Hints &hints, const std::string &where) {
  std::vector<int> fits;
  for (int best = 2; best >= 1; --best)
    for (std::size_t i = 1; i < u.count; ++i)
      if (BareFit(T(u.values[i].table), json) == best) fits.push_back(static_cast<int>(i));
  if (fits.empty()) Fail(where + ": no value of " + u.name + " takes this JSON");
  const auto build = [&](fb::FlatBufferBuilder &bb, int i) {
    const auto &t = T(u.values[i].table);
    return BuildUnionValue(bb, u, i, t.count == 1U ? Object{{t.fields[0].json, json}} : json.as_object(), hints,
                           where, true);
  };
  if (fits.size() > 1U && !choice.empty())
    for (const int i : fits)
      if (choice == u.values[i].json) return build(b, i);
  if (fits.size() == 1U || !json.is_object()) return build(b, fits.front());
  Trials trials;
  for (const int i : fits) {
    try {
      fb::FlatBufferBuilder scratch;
      static_cast<void>(build(scratch, i));
    } catch (const SchemaJsonError &error) {
      trials.Refused(error, std::string(u.values[i].name) + ": ");
      continue;
    }
    return build(b, i);
  }
  trials.Fail(where + ": no value of " + u.name + " accepts the object");
}

/// `sibling`: the JSON of the field's `json_discriminator` member, if any.
std::pair<std::uint8_t, fb::uoffset_t> BuildUnionFromJson(fb::FlatBufferBuilder &b, const FieldDesc &f,
                                                          const CanonicalValue &json, const Hints &hints,
                                                          const std::string &where,
                                                          const CanonicalValue *sibling = nullptr) {
  const auto &u = E(f.ref);
  const bool discriminated = f.discriminator[0] != '\0';
  bool has_fallback = false;  // a value of json "" takes a missing or null discriminator
  for (std::size_t i = 1; i < u.count; ++i) has_fallback |= u.values[i].json[0] == '\0';
  const bool named = sibling != nullptr && sibling->is_string();
  if (discriminated && !named && !has_fallback)
    Fail(where + ": no string " + f.discriminator + " names the value");
  const std::string choice = discriminated && named ? sibling->as_string() : std::string();
  if ((f.flags & kBare) != 0U) return BuildBareUnion(b, u, json, choice, hints, where);
  if (!json.is_object()) Fail(where + ": expected an object");
  const std::string tag = f.tag;
  if (tag.empty() && discriminated)
    return BuildUnionValue(b, u, UnionValueByJson(u, choice, where), json.as_object(), hints, where);
  if (tag.empty()) return BuildUntaggedUnion(b, u, json.as_object(), hints, where);
  const auto *t = Find(json.as_object(), tag);
  if (t == nullptr || !t->is_string()) Fail(where + ": missing discriminator " + tag);
  Object rest;
  for (const auto &m : json.as_object())
    if (m.first != tag) rest.push_back(m);
  return BuildUnionValue(b, u, UnionValueByJson(u, t->as_string(), where), rest, hints, where);
}

fb::uoffset_t BuildString(fb::FlatBufferBuilder &b, const CanonicalValue &json, const std::uint32_t capacity,
                          const std::string &where) {
  if (!json.is_string()) Fail(where + ": expected a string");
  RequireCapacity(json.as_string().size(), capacity, where, "bytes");
  return b.CreateString(json.as_string()).o;
}

/// The element of a vector, or a plain field's value.
void BuildValue(fb::FlatBufferBuilder &b, const FieldDesc &f, const CanonicalValue &json, Built &out,
                const Hints &hints, const std::string &where, const CanonicalValue *sibling = nullptr) {
  out.present = true;
  switch (f.kind) {
    case FieldKind::kString:
      if ((f.flags & kJsonText) != 0U) {  // any JSON, carried as its canonical text
        const auto text = content_identity::canonical_json(json);
        RequireCapacity(text.size(), f.capacity, where, "bytes");
        out.offset = b.CreateString(text).o;
        return;
      }
      out.offset = BuildString(b, json, f.capacity, where);
      return;
    case FieldKind::kTable:
      if (T(f.ref).bare) {  // the table's JSON is its only field's
        out.offset = BuildTable(b, f.ref, Object{{T(f.ref).fields[0].json, json}}, hints, where).o;
        return;
      }
      if (T(f.ref).tuple) {
        if (!json.is_array()) Fail(where + ": expected a tuple array");
        const auto &items = json.as_array();
        const auto &t = T(f.ref);
        if (items.size() != t.count) Fail(where + ": tuple length");
        Object members;
        for (std::size_t i = 0; i < t.count; ++i) members.emplace_back(t.fields[i].json, items[i]);
        out.offset = BuildTable(b, f.ref, members, hints, where).o;
        return;
      }
      if (std::string_view(T(f.ref).name) == "Value") {
        out.offset = BuildTable(b, f.ref, Object{{"", json}}, hints, where).o;
        return;
      }
      if (!json.is_object()) Fail(where + ": expected an object");
      out.offset = BuildTable(b, f.ref, json.as_object(), hints, where).o;
      return;
    case FieldKind::kUnion: {
      const auto [type, offset] = BuildUnionFromJson(b, f, json, hints, where, sibling);
      out.union_type = type;
      out.offset = offset;
      return;
    }
    default: ScalarFromJson(f, StorageKind(f), json, out, where);
  }
}

template <class V>
fb::uoffset_t ScalarVector(fb::FlatBufferBuilder &b, const std::vector<Built> &items, bool real) {
  std::vector<V> values;
  for (const auto &item : items)
    values.push_back(real ? static_cast<V>(item.real) : static_cast<V>(item.bits));
  return b.CreateVector(values).o;
}

void BuildVector(fb::FlatBufferBuilder &b, const FieldDesc &f, const CanonicalValue &json, Built &out,
                 const Hints &hints, const std::string &where) {
  out.present = true;
  if (f.kind == FieldKind::kStruct) {
    out.offset = BuildStructVector(b, f, json, where);
    return;
  }
  std::vector<CanonicalValue> items;
  if ((f.flags & kMap) != 0U) {
    if (!json.is_object()) Fail(where + ": expected a map object");
    const auto &entry = T(f.ref);
    if (entry.count < 2U) Fail(where + ": map entry table needs key and value");
    for (const auto &[key, value] : json.as_object())
      items.emplace_back(Object{{entry.fields[0].json, CanonicalValue(key)},
                                {entry.fields[1].json, value}});
  } else {
    if (!json.is_array()) Fail(where + ": expected an array");
    items = json.as_array();
  }
  RequireCapacity(items.size(), f.capacity, where, (f.flags & kMap) != 0U ? "entries" : "elements");
  FieldDesc element = f;
  element.flags = static_cast<std::uint8_t>(f.flags & ~kVector);
  // An element's own bound: a [string]'s string_capacity, else none.
  element.capacity = f.string_capacity;
  element.string_capacity = kNoCapacity;
  std::vector<Built> built(items.size());
  for (std::size_t i = 0; i < items.size(); ++i) {
    built[i].field = element;
    // Map entries are objects even when the entry is a tuple table.
    if ((f.flags & kMap) != 0U) {
      built[i].present = true;
      built[i].offset = BuildTable(b, f.ref, items[i].as_object(), hints, where + "{}").o;
    } else {
      BuildValue(b, element, items[i], built[i], hints, where + "[" + std::to_string(i) + "]");
    }
  }
  if (f.kind == FieldKind::kString || f.kind == FieldKind::kTable || f.kind == FieldKind::kUnion) {
    std::vector<fb::Offset<void>> offsets;
    for (const auto &item : built) offsets.emplace_back(item.offset);
    if (f.kind == FieldKind::kUnion) {
      std::vector<std::uint8_t> types;
      for (const auto &item : built) types.push_back(item.union_type);
      out.union_types = b.CreateVector(types).o;
    }
    out.offset = b.CreateVector(offsets).o;
    return;
  }
  const bool real = StorageKind(f) == FieldKind::kF32 || StorageKind(f) == FieldKind::kF64;
  switch (StorageKind(f)) {
    case FieldKind::kBool: case FieldKind::kU8: out.offset = ScalarVector<std::uint8_t>(b, built, real); return;
    case FieldKind::kI8: out.offset = ScalarVector<std::int8_t>(b, built, real); return;
    case FieldKind::kI16: out.offset = ScalarVector<std::int16_t>(b, built, real); return;
    case FieldKind::kU16: out.offset = ScalarVector<std::uint16_t>(b, built, real); return;
    case FieldKind::kI32: out.offset = ScalarVector<std::int32_t>(b, built, real); return;
    case FieldKind::kU32: out.offset = ScalarVector<std::uint32_t>(b, built, real); return;
    case FieldKind::kI64: out.offset = ScalarVector<std::int64_t>(b, built, real); return;
    case FieldKind::kU64: out.offset = ScalarVector<std::uint64_t>(b, built, real); return;
    case FieldKind::kF32: out.offset = ScalarVector<float>(b, built, real); return;
    case FieldKind::kF64: out.offset = ScalarVector<double>(b, built, real); return;
    default: Fail(where + ": vector kind");
  }
}

/// `Value`: any JSON. `members` holds one entry whose value is the JSON.
fb::Offset<void> BuildAny(fb::FlatBufferBuilder &b, int table, const CanonicalValue &json) {
  // Value { kind:ValueKind; boolean; number; text; items:[Value]; members:[Member]; }
  const auto &t = T(table);
  const int member_table = TableIndex("Member");
  std::uint8_t kind = 0U;
  fb::uoffset_t text = 0U, items = 0U, members = 0U;
  bool boolean = false;
  double number = 0.0;
  if (json.is_null()) kind = 0U;
  else if (json.is_bool()) { kind = 1U; boolean = json.as_bool(); }
  else if (json.is_number()) { kind = 2U; number = json.as_number(); }
  else if (json.is_string()) { kind = 3U; text = b.CreateString(json.as_string()).o; }
  else if (json.is_array()) {
    kind = 4U;
    std::vector<fb::Offset<void>> offsets;
    for (const auto &item : json.as_array()) offsets.push_back(BuildAny(b, table, item));
    items = b.CreateVector(offsets).o;
  } else {
    kind = 5U;
    std::vector<fb::Offset<void>> offsets;
    for (const auto &[key, value] : json.as_object()) {
      const auto name = b.CreateString(key);
      const auto v = BuildAny(b, table, value);
      const auto start = b.StartTable();
      b.AddOffset(T(member_table).fields[0].voffset, name);
      b.AddOffset(T(member_table).fields[1].voffset, v);
      offsets.emplace_back(b.EndTable(start));
    }
    members = b.CreateVector(offsets).o;
  }
  const auto start = b.StartTable();
  b.AddElement<std::uint8_t>(t.fields[0].voffset, kind, 0);
  b.AddElement<std::uint8_t>(t.fields[1].voffset, boolean ? 1 : 0, 0);
  b.AddElement<double>(t.fields[2].voffset, number, 0.0);
  if (text != 0U) b.AddOffset(t.fields[3].voffset, fb::Offset<void>(text));
  if (items != 0U) b.AddOffset(t.fields[4].voffset, fb::Offset<void>(items));
  if (members != 0U) b.AddOffset(t.fields[5].voffset, fb::Offset<void>(members));
  return fb::Offset<void>(b.EndTable(start));
}

// --- json_spread (common.fbs) ----------------------------------------------------

/// `value` at path[i..] with each target element's `member` moved into
/// `collected` (keyed by the element's key member, or the map member's name).
CanonicalValue SpreadOut(const CanonicalValue &value, const std::vector<std::string> &path, std::size_t i,
                         const FieldDesc &f, Object &collected) {
  if (i == path.size()) {
    const std::string member = f.spread_member;
    auto take = [&](const std::string &key, const CanonicalValue &element) {
      if (!element.is_object()) return element;
      Object kept;
      for (const auto &m : element.as_object()) {
        if (m.first == member) collected.emplace_back(key, m.second);
        else kept.push_back(m);
      }
      return CanonicalValue(std::move(kept));
    };
    if (f.spread_key[0] != '\0') {  // an array of objects keyed by a member
      if (!value.is_array()) return value;
      CanonicalValue::Array items;
      for (const auto &element : value.as_array()) {
        const auto *key = element.is_object() ? element.find_object_member(f.spread_key) : nullptr;
        items.push_back(key != nullptr && key->is_string() ? take(key->as_string(), element) : element);
      }
      return CanonicalValue(std::move(items));
    }
    if (!value.is_object()) return value;  // an object/map: member name = key
    Object out;
    for (const auto &m : value.as_object()) out.emplace_back(m.first, take(m.first, m.second));
    return CanonicalValue(std::move(out));
  }
  if (!value.is_object()) return value;
  Object out;
  for (const auto &m : value.as_object())
    out.emplace_back(m.first, m.first == path[i] ? SpreadOut(m.second, path, i + 1, f, collected) : m.second);
  return CanonicalValue(std::move(out));
}

/// Reading: the spread fields' members collected under the field's own name.
Object SpreadIn(const TableDesc &t, const Object &members) {
  Object out = members;
  for (std::size_t i = 0; i < t.count; ++i) {
    const auto &f = t.fields[i];
    if (f.spread[0] == '\0') continue;
    Object collected;
    const auto shaped = SpreadOut(CanonicalValue(out), SplitPath(f.spread), 0U, f, collected);
    out = shaped.as_object();
    if (!collected.empty()) out.emplace_back(f.json, CanonicalValue(std::move(collected)));
  }
  return out;
}

/// Builds a table from its JSON members. Inline fields take the members the
/// table's own fields do not claim (tried in turn when several could).
/// Reading: each `lean_cut` list keeps its first item; its `<json>_total` is
/// the given one, else the list's size (a whole record's list, OD-547 (2)).
Object LeanCutIn(const TableDesc &t, Object members) {
  for (std::size_t i = 0; i < t.count; ++i) {
    const auto &f = t.fields[i];
    if ((f.flags & kLeanCut) == 0U) continue;
    const std::string json = f.json;
    const std::string total = json + "_total";
    const auto list = std::find_if(members.begin(), members.end(),
                                   [&](const auto &member) { return member.first == json; });
    if (list == members.end() || !list->second.is_array()) continue;
    const auto size = list->second.as_array().size();
    if (size > 1U) list->second = CanonicalValue(CanonicalValue::Array{list->second.as_array().front()});
    // As the encoders: the total is present exactly when the list is.
    if (Find(members, total) == nullptr) members.emplace_back(total, CanonicalValue(static_cast<double>(size)));
  }
  return members;
}

fb::Offset<void> BuildTable(fb::FlatBufferBuilder &b, int table, const Object &given,
                            const Hints &hints, std::string where) {
  const auto &t = T(table);
  Object members = LeanCutIn(t, SpreadIn(t, given));
  if (std::string_view(t.name) == "Value") {
    if (members.size() != 1U || !members.front().first.empty()) Fail(where + ": Value");
    return BuildAny(b, table, members.front().second);
  }
  where += std::string(".") + t.name;
  std::vector<int> inline_fields;
  for (std::size_t i = 0; i < t.count; ++i)
    if ((t.fields[i].flags & kInline) != 0U) inline_fields.push_back(static_cast<int>(i));
  // Combinations of present inline fields, first success wins.
  const std::size_t combos = std::size_t{1} << inline_fields.size();
  Trials trials;
  for (std::size_t mask = 0; mask < combos; ++mask) {
    // Order: union-present first (mask bit set = present), most present first.
    const std::size_t present_mask = combos - 1U - mask;
    auto attempt = [&](fb::FlatBufferBuilder &bb) {
      std::set<std::string, std::less<>> claimed;
      std::vector<Built> built(t.count);
      // Inline unions claim their discriminator first.
      for (std::size_t k = 0; k < inline_fields.size(); ++k) {
        const auto &f = t.fields[inline_fields[k]];
        if ((present_mask >> k & 1U) != 0U && f.kind == FieldKind::kUnion && f.tag[0] != '\0')
          claimed.insert(f.tag);
      }
      for (std::size_t i = 0; i < t.count; ++i) {
        const auto &f = t.fields[i];
        built[i].field = f;
        if ((f.flags & kInline) != 0U) continue;
        if (claimed.contains(f.json)) {
          if (f.presence != Presence::kOmittable) Fail(where + ": " + f.json + " is claimed");
          continue;
        }
        const auto *json = Find(members, f.json);
        claimed.insert(f.json);
        if ((f.flags & kOuterTag) != 0U) claimed.insert(f.discriminator);  // view-only member
        if (json == nullptr) {
          if (f.presence != Presence::kOmittable) Fail(where + ": missing " + f.json);
          continue;
        }
        // JSON null reaches the value for `Value`, and for a json_bare wrapper
        // whose one field is nullable (three-state: absent, null, value).
        const bool null_wrapper = f.kind == FieldKind::kTable && !IsVector(f) && T(f.ref).bare &&
                                  T(f.ref).fields[0].presence == Presence::kNullable;
        if (json->is_null() && !null_wrapper &&
            !(f.kind == FieldKind::kTable && std::string_view(T(f.ref).name) == "Value" && !IsVector(f))) {
          if (f.presence != Presence::kNullable) Fail(where + ": null " + f.json);
          continue;
        }
        if (IsVector(f)) BuildVector(bb, f, *json, built[i], hints, where + "." + f.json);
        else BuildValue(bb, f, *json, built[i], hints, where + "." + f.json,
                        f.discriminator[0] != '\0' ? Find(members, f.discriminator) : nullptr);
      }
      // Members left for the inline fields.
      Object rest;
      for (const auto &m : members)
        if (!claimed.contains(m.first) || [&] {
              for (std::size_t k = 0; k < inline_fields.size(); ++k) {
                const auto &f = t.fields[inline_fields[k]];
                if ((present_mask >> k & 1U) != 0U && f.kind == FieldKind::kUnion && m.first == f.tag)
                  return true;
              }
              return false;
            }())
          rest.push_back(m);
      std::size_t present_count = 0;
      for (std::size_t k = 0; k < inline_fields.size(); ++k) present_count += present_mask >> k & 1U;
      if (present_count == 0U) {
        if (!rest.empty()) Fail(where + ": unknown member " + rest.front().first);
      }
      for (std::size_t k = 0; k < inline_fields.size(); ++k) {
        const auto &f = t.fields[inline_fields[k]];
        auto &out = built[inline_fields[k]];
        if ((present_mask >> k & 1U) == 0U) {
          if (f.presence == Presence::kRequired) Fail(where + ": inline " + f.json + " required");
          continue;
        }
        Object mine;
        if (present_count > 1U && f.kind == FieldKind::kTable) {
          // A table beside another inline field takes only its own names.
          const auto &sub = T(f.ref);
          Object others;
          for (const auto &m : rest) {
            bool own = false;
            for (std::size_t j = 0; j < sub.count; ++j) own |= m.first == sub.fields[j].json;
            (own ? mine : others).push_back(m);
          }
          rest = std::move(others);
        } else {
          mine = std::move(rest);
          rest.clear();
        }
        out.present = true;
        if (f.kind == FieldKind::kUnion) {
          const auto [type, offset] = BuildUnionFromJson(bb, f, CanonicalValue(mine), hints, where + "." + f.json);
          out.union_type = type;
          out.offset = offset;
        } else {
          out.offset = BuildTable(bb, f.ref, mine, hints, where + "." + f.json).o;
        }
      }
      if (!rest.empty()) Fail(where + ": unknown member " + rest.front().first);
      const auto start = bb.StartTable();
      for (const auto &v : built) {
        if (!v.present) continue;
        if (IsVector(v.field) || !IsScalarKind(v.field.kind)) {
          if (v.field.kind == FieldKind::kUnion) {
            if (IsVector(v.field)) bb.AddOffset(v.field.voffset - 2, fb::Offset<void>(v.union_types));
            else bb.AddElement<std::uint8_t>(v.field.voffset - 2, v.union_type, 0);
          }
          bb.AddOffset(v.field.voffset, fb::Offset<void>(v.offset));
        } else {
          AddBuiltScalar(bb, v);
        }
      }
      return fb::Offset<void>(bb.EndTable(start));
    };
    if (combos == 1U) return attempt(b);
    try {
      fb::FlatBufferBuilder scratch;
      static_cast<void>(attempt(scratch));
    } catch (const SchemaJsonError &error) {
      trials.Refused(error, "");
      continue;
    }
    return attempt(b);
  }
  trials.Fail(where + ": no inline arrangement fits");
}

}  // namespace

fb::Offset<void> FromCanonicalValue(fb::FlatBufferBuilder &builder, const int table_index,
                                    const CanonicalValue &json, const Hints &hints) {
  if (std::string_view(T(table_index).name) == "Value") return BuildAny(builder, table_index, json);
  if (!json.is_object()) Fail(std::string(T(table_index).name) + ": expected an object");
  return BuildTable(builder, table_index, json.as_object(), hints, "");
}

}  // namespace manyforge::link::schema_json
