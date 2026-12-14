#pragma once

// The link schemas' canonical-JSON view, PRODUCTION part (OD-470 (bj) 130,
// L2 D6: "one shared generated converter"): the generated field descriptors
// (link_schema_descriptors.generated.cpp) and the schema-driven writer
// table -> RFC 8785 canonical JSON that reproduces today's bytes exactly
// (common.fbs mapping): union values named by their json_tag (or inline,
// bare, by a sibling discriminator), json_map vectors as objects, integers
// beyond 2^53 - 1 as decimal text, nullable members as null, omittable ones
// left out, enum values by their JSON names, members in RFC 8785 order.
//
// Uses: digests over today's canonical form computed from typed rows (the
// host's intent_digest = sha256(canonical_json(operation)), the engine-owned
// digests). The reader (FromCanonicalValue, src/schema_json_reader.cpp; L2
// D6, decision 130) builds the typed L2 documents (program, catalog,
// manifest, prepared_activation receipt) from the Manager's validated
// CanonicalValue at Apply. Both allocate: never on a hot path.

#include <manyforge_content_identity/canonical_value.hpp>

#include <flatbuffers/flatbuffers.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace manyforge::link::schema_json {

using content_identity::CanonicalValue;

enum class FieldKind : std::uint8_t {
  kBool, kI8, kU8, kI16, kU16, kI32, kU32, kI64, kU64, kF32, kF64,
  kString, kTable, kEnum, kUnion,
  /// A vector of structs (`ref`: the struct's TableDesc, whose fields' voffset
  /// is the member's byte offset in the struct).
  kStruct,
};

enum class Presence : std::uint8_t { kRequired, kNullable, kOmittable };

enum FieldFlag : std::uint8_t {
  kInline = 1U,
  kMap = 2U,
  kOptionalScalar = 4U,
  kVector = 8U,
  /// `json_bare` (union): a one-field value written as that field's JSON, any
  /// other value as its object; the value chosen by the JSON kind.
  kBare = 16U,
  /// `json_text` (string): the member is any JSON, carried as its canonical text.
  kJsonText = 32U,
  /// `json_discriminator` naming no field: the member exists only in the JSON
  /// and holds the union value's name (or `json`).
  kOuterTag = 64U,
  /// `lean_cut` (a list of an error's details, OD-547 (2)): the reader keeps
  /// the first item and sets the sibling `<json>_total` to the list's size
  /// when the JSON names none (a whole record's list); never refused for its
  /// size.
  kLeanCut = 128U,
};

struct FieldDesc {
  const char *json;
  FieldKind kind;
  /// Table index (kTable), enum index (kEnum, kUnion), else -1.
  std::int32_t ref;
  /// The value's vtable offset (a union's type is at voffset - 2).
  std::uint16_t voffset;
  Presence presence;
  double default_value;
  /// A union's discriminator member ("" = none: chosen by hint or by trial).
  const char *tag;
  std::uint8_t flags;
  /// `json_discriminator`: the sibling member whose JSON string names the
  /// union value (its `json`), "" = none.
  const char *discriminator;
  /// `json_spread` path ("" = none), `json_spread_key` ("" = an object/map
  /// target), `json_spread_member` (common.fbs).
  const char *spread;
  const char *spread_key;
  const char *spread_member;
  /// The schema `capacity` (common.fbs): the most elements of a vector
  /// (a json_map's entries) or bytes of a string; kNoCapacity when the field
  /// has none or a `runtime:` one (held by its source, not checked here).
  std::uint32_t capacity;
  /// A [string]'s `string_capacity`: the most bytes of each string.
  std::uint32_t string_capacity;
};

/// FieldDesc::capacity / string_capacity of a field without a numeric one.
inline constexpr std::uint32_t kNoCapacity = 0xFFFFFFFFU;

struct EnumValueDesc {
  const char *name;
  /// The JSON name (`json`, else the value's name; common.fbs).
  const char *json;
  std::int64_t value;
  /// Unions: the value's table index.
  std::int32_t table;
  /// Request unions: the catalog's element and wire command.
  const char *element;
  const char *command;
};

struct EnumDesc {
  const char *name;
  FieldKind underlying;
  const EnumValueDesc *values;
  std::size_t count;
  bool is_union;
};

/// flatc's verifier of a buffer whose root is this table (no identifier).
using VerifyFn = bool (*)(const std::uint8_t *buffer, std::size_t size);

struct TableDesc {
  const char *name;
  const FieldDesc *fields;
  std::size_t count;
  bool tuple;
  const char *json_api_version;
  VerifyFn verify;
  /// `json_bare` (table): the JSON is its only field's JSON.
  bool bare;
  /// `json_api_member` (root): the member holding json_api_version.
  const char *api_member;
  /// A struct's bytes (its fields are scalars or enums); 0 for a table.
  std::uint16_t struct_bytes;
};

struct RootDesc {
  const char *table;
  const char *identifier;
};

struct Catalog {
  const TableDesc *tables;
  std::size_t table_count;
  const EnumDesc *enums;
  std::size_t enum_count;
  const RootDesc *roots;
  std::size_t root_count;
};

/// The generated descriptors.
[[nodiscard]] const Catalog &Descriptors() noexcept;

/// Why the schema refused a value (L2 D6: the reader's typed refusals).
enum class SchemaJsonCode : std::uint8_t {
  /// The value does not have the schema's shape: an unknown or missing
  /// member, a wrong type, an out-of-range number, an enum or union value
  /// outside its declaration, an unknown name.
  kShape,
  /// A vector holds more elements, or a string more bytes, than its schema
  /// `capacity` (common.fbs); nothing is cut.
  kCapacityExceeded,
};

/// A table or value the schema cannot write (an absent required member, an
/// enum or union value outside its declaration), or an unknown name; from
/// the reader also a value over a schema capacity. `code()` is the typed
/// reason, what() names where.
class SchemaJsonError : public std::runtime_error {
 public:
  explicit SchemaJsonError(const std::string &message, const SchemaJsonCode code = SchemaJsonCode::kShape)
      : std::runtime_error(message), code_(code) {}
  [[nodiscard]] SchemaJsonCode code() const noexcept { return code_; }

 private:
  SchemaJsonCode code_;
};

[[nodiscard]] int TableIndex(std::string_view name);
[[nodiscard]] int EnumIndex(std::string_view name);

/// One table as today's JSON value (common.fbs mapping).
[[nodiscard]] CanonicalValue ToCanonicalValue(const flatbuffers::Table *table, int table_index);

/// One table as today's RFC 8785 canonical JSON bytes.
[[nodiscard]] std::string CanonicalJson(const flatbuffers::Table *table, int table_index);

/// Union name -> the value name to use where JSON carries no discriminator.
using Hints = std::map<std::string, std::string, std::less<>>;

/// The reader (L2 D6): one JSON value (an object, a json_tuple array or any
/// JSON for `Value`) as table `table_index`, written into `builder`; the
/// inverse of ToCanonicalValue. Strict: an unknown or missing member, a wrong
/// type or an out-of-range number throws SchemaJsonError (kShape); a vector
/// or string over its numeric schema `capacity` throws it with
/// kCapacityExceeded before anything of it is written. A union the JSON
/// does not name is taken from `hints`, else the first value whose table
/// accepts it (tried in a scratch builder).
[[nodiscard]] flatbuffers::Offset<void> FromCanonicalValue(flatbuffers::FlatBufferBuilder &builder,
                                                           int table_index, const CanonicalValue &json,
                                                           const Hints &hints = {});

/// The same for a typed table of the schema, by its table name (e.g.
/// CanonicalJsonOf(operation, "OperationIntent")); a caller on a repeated path
/// keeps the TableIndex instead.
template <class T>
[[nodiscard]] std::string CanonicalJsonOf(const T *table, const std::string_view table_name) {
  return CanonicalJson(reinterpret_cast<const flatbuffers::Table *>(table), TableIndex(table_name));
}

// --- shared by the writer and the reader -------------------------------------

[[nodiscard]] inline const TableDesc &TableAt(const int index) { return Descriptors().tables[index]; }
[[nodiscard]] inline const EnumDesc &EnumAt(const int index) { return Descriptors().enums[index]; }
[[nodiscard]] inline bool IsVector(const FieldDesc &f) noexcept { return (f.flags & kVector) != 0U; }
[[nodiscard]] inline bool IsScalarKind(const FieldKind kind) noexcept {
  return kind != FieldKind::kString && kind != FieldKind::kTable && kind != FieldKind::kUnion &&
         kind != FieldKind::kStruct;
}
/// An enum's storage kind, else the field's own.
[[nodiscard]] inline FieldKind StorageKind(const FieldDesc &f) {
  return f.kind == FieldKind::kEnum ? EnumAt(f.ref).underlying : f.kind;
}
/// The member `name` of `object`, or nullptr.
[[nodiscard]] inline const CanonicalValue *FindMember(const CanonicalValue::Object &object,
                                                      const std::string_view name) {
  for (const auto &[key, value] : object)
    if (key == name)
      return &value;
  return nullptr;
}
/// A `json_spread` path's members.
[[nodiscard]] std::vector<std::string> SplitPath(std::string_view path);

}  // namespace manyforge::link::schema_json
