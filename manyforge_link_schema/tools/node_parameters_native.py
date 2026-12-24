"""The engine's native node parameters, generated from node_parameters.fbs and
the node catalog (OD-493, L2-DOCUMENTS-042.md §7.2 G-cat3). Imported by
generate_node_parameters.py (`--native-out`), which runs it at build time
only: generated code is never checked in (OD-470 (bb)).

Outputs (namespace manyforge::link::params):
- manyforge_link_schema/node_parameters_native.generated.hpp: one plain C++
  struct per table node_parameters.fbs reaches from the node kinds (the
  reused shared.fbs tables included, same names), one struct per union (its
  `value` a std::variant over the arm structs, arms in union order), the
  link enums themselves; `Parameters`, a std::variant whose index is the
  NodeParameters union value (0 = NONE); per kind its catalog parameters;
  the API.
- node_parameters_native.generated.cpp: the functions.

The native form is the node's RESOLVED parameters (attempt_inputs.cpp
ResolveAttemptInputs, before value sources): a kind's struct is the catalog
defaults (D3: each parameter default is the member's default initializer, so
`XParameters{}` is the catalog defaults of the build's own catalog), then
every parameter the L2 table carries (FromTable). Value sources are set with
a path compiled once (CompilePath) and applied per attempt (Set). The writer
(ToCanonicalValue, ParametersDigest) gives today's JSON object, so
`parameters_digest` is byte-equal to 0.4.1's
`sha256(canonical_json(resolved parameters))` (node_preview.cpp).

Mapping (common.fbs conventions):
- scalar -> bool / std::int64_t / std::uint64_t / double; string ->
  std::string; enum -> the link enum (flatc's, ::manyforge::link::E);
  table -> struct; union -> struct with `std::variant<arms...> value`.
- Presence: a required member is the value itself. The other presences use
  std::optional<T>, or Boxed<T> where the type contains itself (the interrupt
  grammar's `not`). An unset nullable member writes JSON null. An
  `absent_or_null` member reads null as unset and omits it when written
  (OD-492 A1/A3, C20).
- A vector of scalars with a numeric capacity of at most 16 (a pose's
  components) -> InlineVector<T, N> (copying it never allocates); any other
  vector -> std::vector<T>; a `json_map` vector -> Map<Entry> (entries in key
  order).
- Schema-level member defaults (catalog `default` inside a schema type; the
  engine applies them where it reads the member, they are not part of the
  resolved parameters) -> `static constexpr` constants `k<Member>Default`.
- A union's tag (`json_tag`, default "kind") and bareness (`json_bare`) are
  the union's: every field that uses a union must agree (generation fails
  otherwise).
- A union member path (`target.pose.position_m[0]`) names a member of the
  arm the value holds: CompilePath gives each name a union member id, Set
  resolves it against the held arm; a name two arms share must have one
  type (asserted here).
- Program values (`json_bare` ProgramValue / ComparisonValue): the arm by
  the source's declared type (Set's `value_type`), else by the JSON kind,
  the first arm that accepts the value (schema_json_reader's rule:
  int64 before float64 for an integral number).
- Capacities: a vector's numeric `capacity` is checked when a value is set
  from JSON (kCapacityExceeded, C3). Text byte capacities are the wire's
  (the encoders refuse them); native strings are not bounded here.
- A tagged union set from a source whose declared Program value type's table
  has the members of one of its arms (OD-499 (62) B4: `tcp_entry` into a
  TcpSelector) takes that arm: the value converts typed (no tag).
- Exclusive member groups (OD-499 (60) P8, C7): a schema type's catalog
  `mutually_exclusive` and `exactly_one` groups (each "at most one of") are
  checked by the reader: FromCanonicalValue, and CheckGroups for parameters
  read from an L2 table (FromTable reads a verified buffer and cannot refuse;
  the engine's capture calls CheckGroups). A second present member of a group
  is kExclusiveMembers naming that member.
"""

from __future__ import annotations

import json
import re
from dataclasses import dataclass
from typing import Any

from fbs_model import SCALARS, Enum, Field, Schema, Table

NS = "::manyforge::link::"
HPP_NAME = "node_parameters_native.generated.hpp"
CPP_NAME = "node_parameters_native.generated.cpp"
INLINE_MAX = 16  # largest numeric capacity held inline (InlineVector)

CPP_KEYWORDS = set("""alignas alignof and and_eq asm auto bitand bitor bool break case catch char
char8_t char16_t char32_t class compl concept const consteval constexpr constinit const_cast
continue co_await co_return co_yield decltype default delete do double dynamic_cast else enum
explicit export extern false float for friend goto if inline int long mutable namespace new
noexcept not not_eq nullptr operator or or_eq private protected public register
reinterpret_cast requires return short signed sizeof static static_assert static_cast struct
switch template this thread_local throw true try typedef typeid typename union unsigned using
virtual void volatile wchar_t while xor xor_eq""".split())
NATIVE_SCALAR = {"bool": "bool", "byte": "std::int64_t", "short": "std::int64_t", "int": "std::int64_t",
                 "long": "std::int64_t", "int8": "std::int64_t", "int16": "std::int64_t",
                 "int32": "std::int64_t", "int64": "std::int64_t",
                 "ubyte": "std::uint64_t", "ushort": "std::uint64_t", "uint": "std::uint64_t",
                 "ulong": "std::uint64_t", "uint8": "std::uint64_t", "uint16": "std::uint64_t",
                 "uint32": "std::uint64_t", "uint64": "std::uint64_t",
                 "float": "double", "double": "double", "float32": "double", "float64": "double"}
# ProgramValueType JSON names (shared.fbs) -> the Program value arm table that
# holds a value of that type (a bare union's arm chosen by a declared type).
VALUE_TYPE_ARMS = {"bool": "BoolValue", "int64": "Int64Value", "float64": "Float64Value",
                   "string": "TextValue", "scene_resource": "TextValue",
                   "string_list": "TextListValue", "stored_pose": "StoredPose",
                   "tcp_entry": "TcpEntryReference"}


class NativeError(Exception):
    """A schema construct the native mapping does not cover (generation fails)."""


def member(name: str) -> str:
    """flatc's C++ name of a field or enum value (C++ keywords get `_`)."""
    return name + "_" if name in CPP_KEYWORDS else name


def camel(text: str) -> str:
    return "".join(part[:1].upper() + part[1:] for part in re.split(r"[._\-]", text) if part)


def cstr(text: str) -> str:
    """A C++ string literal of UTF-8 text (non-ASCII bytes as octal escapes)."""
    out = []
    for byte in text.encode("utf-8"):
        ch = chr(byte)
        if ch in ('"', "\\"):
            out.append("\\" + ch)
        elif 0x20 <= byte < 0x7F:
            out.append(ch)
        else:
            out.append(f"\\{byte:03o}")
    return '"' + "".join(out) + '"'


def cdouble(value: Any) -> str:
    text = repr(float(value))
    return text if any(ch in text for ch in ".eEn") else text + ".0"


@dataclass
class FieldInfo:
    owner: str
    index: int
    f: Field
    presence: str  # required | omittable | nullable | absent_or_null
    category: str  # scalar | string | enum | table | union
    vector: bool
    is_map: bool
    boxed: bool
    capacity: int  # 0 = none checked

    @property
    def name(self) -> str:
        return member(self.f.name)

    @property
    def json(self) -> str:
        return self.f.json


class Native:
    def __init__(self, schema: Schema, kinds: list[tuple[str, str]], catalog: Any,
                 schema_defaults: dict[str, Any]):
        """kinds: (node_id, kind table) in NodeParameters order; schema_defaults:
        fbs table -> its CatalogSchema (members with a schema-level default)."""
        self.s = schema
        self.kinds = kinds
        self.catalog = catalog
        self.schema_defaults = schema_defaults
        self.kind_tables = {table for _, table in kinds}
        self.tables: list[str] = []
        self.unions: list[str] = []
        self.enums: list[str] = []
        self._closure()
        self.fields = {t: [self._field_info(t, i, f) for i, f in enumerate(self.s.tables[t].fields)]
                       for t in self.tables}
        self.union_tag: dict[str, str] = {}
        self.union_bare: dict[str, bool] = {}
        self._union_uses()
        self.union_members = {u: self._union_members(u) for u in self.unions}
        self.groups = self._groups()
        self.group_reach = self._group_reach()

    # --- model ---------------------------------------------------------------

    def kind_of(self, name: str) -> str:
        if name in SCALARS:
            return "scalar"
        return self.s.kind(name)

    def _closure(self) -> None:
        seen: set[str] = set()

        def visit(name: str) -> None:
            if name in seen or name == "string" or name in SCALARS:
                return
            seen.add(name)
            kind = self.s.kind(name)
            if kind == "struct":
                raise NativeError(f"{name}: a FlatBuffers struct in node parameters")
            if kind == "table":
                for f in self.s.tables[name].fields:
                    visit(f.type)
                self.tables.append(name)
            elif kind == "union":
                for v in self.s.enums[name].values[1:]:
                    visit(v.table)
                self.unions.append(name)
            else:
                self.enums.append(name)

        for _, table in self.kinds:
            visit(table)

    def _groups(self) -> dict[str, list[list[FieldInfo]]]:
        """table -> its exclusive member groups (catalog `mutually_exclusive`
        and `exactly_one`, each at most one present), as its fields."""
        out: dict[str, list[list[FieldInfo]]] = {}
        for t in self.tables:
            c = self.schema_defaults.get(t)
            if c is None:
                continue
            by_json = {fi.json: fi for fi in self.fields[t]}
            for group in tuple(getattr(c, "mutually_exclusive", ())) + tuple(getattr(c, "exactly_one", ())):
                missing = [name for name in group if name not in by_json]
                if missing:
                    raise NativeError(f"{t}: exclusive group names no members {missing}")
                out.setdefault(t, []).append([by_json[name] for name in group])
        return out

    def _group_reach(self) -> set[str]:
        """The tables and unions that hold (at any depth) a table with groups."""
        reach = set(self.groups)
        changed = True
        while changed:
            changed = False
            for t in self.tables:
                if t not in reach and any(fi.f.type in reach for fi in self.fields[t]):
                    reach.add(t)
                    changed = True
            for u in self.unions:
                if u not in reach and any(table in reach for _, _, table, _ in self.arms(u)):
                    reach.add(u)
                    changed = True
        return reach

    def group_functions(self) -> list[str]:
        """CheckGroups per reaching table and union (P8)."""
        out: list[str] = []
        for t in self.tables:
            if t not in self.group_reach:
                continue
            out += [f"Result CheckGroups(const {t} &v) {{"]
            for group in self.groups.get(t, []):
                out.append("  {")
                out.append("    unsigned present = 0U;")
                for fi in group:
                    test = "true" if fi.presence == "required" and not fi.boxed else f"v.{fi.name}.has_value()"
                    out.append(f"    if ({test} && ++present == 2U) "
                               f"return Problem{{ValueProblem::kExclusiveMembers, {cstr(fi.json)}}};")
                out.append("  }")
            for fi in self.fields[t]:
                if fi.f.type not in self.group_reach:
                    continue
                held = "*" if (fi.presence != "required" or fi.boxed) else ""
                pad = "  "
                if held:
                    out.append(f"  if (v.{fi.name}.has_value())")
                    pad = "    "
                if fi.is_map:
                    out.append(f"{pad}for (const auto &e : ({held}v.{fi.name}).entries)")
                    out.append(f"{pad}  if (auto p = CheckGroups(e)) return p;")
                elif fi.vector:
                    out.append(f"{pad}for (const auto &e : {held}v.{fi.name})")
                    out.append(f"{pad}  if (auto p = CheckGroups(e)) return p;")
                else:
                    out.append(f"{pad}if (auto p = CheckGroups({held}v.{fi.name})) return p;")
            if not self.groups.get(t) and not any(fi.f.type in self.group_reach for fi in self.fields[t]):
                out.append("  static_cast<void>(v);")
            out += ["  return std::nullopt;", "}", ""]
        for u in self.unions:
            if u not in self.group_reach:
                continue
            out += [f"Result CheckGroups(const {u} &v) {{", "  switch (v.value.index()) {"]
            for i, _, table, _ in self.arms(u):
                if table in self.group_reach:
                    out.append(f"    case {i}U: return CheckGroups(std::get<{i}>(v.value));")
            out += ["    default: return std::nullopt;", "  }", "}", ""]
        return out

    def _reaches(self, start: str, target: str) -> bool:
        """`start` contains `target` by value (not through a vector)."""
        stack, seen = [start], set()
        while stack:
            name = stack.pop()
            if name in seen:
                continue
            seen.add(name)
            kind = self.kind_of(name) if name != "string" else "string"
            if kind == "table":
                for f in self.s.tables[name].fields:
                    if f.type == target and not f.vector:
                        return True
                    if not f.vector:
                        stack.append(f.type)
            elif kind == "union":
                for v in self.s.enums[name].values[1:]:
                    if v.table == target:
                        return True
                    stack.append(v.table)
        return False

    def _field_info(self, owner: str, index: int, f: Field) -> FieldInfo:
        if f.type == "string":
            category = "string"
        else:
            category = self.kind_of(f.type)
        for attr in f.attrs:
            if attr not in {"required", "omittable", "nullable", "absent_or_null", "json", "json_tag",
                            "json_bare", "json_map", "key", "capacity"}:
                raise NativeError(f"{owner}.{f.name}: attribute {attr} has no native mapping")
        if "absent_or_null" in f.attrs:
            presence = "absent_or_null"
        elif category in ("scalar", "enum") and not f.vector:
            if f.default == "null":
                presence = "nullable" if "nullable" in f.attrs else "omittable"
            elif f.default is not None:
                raise NativeError(f"{owner}.{f.name}: a scalar default other than null")
            else:
                presence = "required"
        else:
            presence = ("nullable" if "nullable" in f.attrs else
                        "omittable" if "omittable" in f.attrs else "required")
        cap = self.s.capacity(f)
        capacity = cap if (f.vector and isinstance(cap, int)) else 0
        boxed = (category == "table" and not f.vector and presence != "required"
                 and self._reaches(f.type, owner))
        if category == "table" and not f.vector and not boxed and self._reaches(f.type, owner):
            raise NativeError(f"{owner}.{f.name}: a required member whose type contains its owner")
        return FieldInfo(owner, index, f, presence, category, f.vector, "json_map" in f.attrs,
                         boxed, capacity)

    def _union_uses(self) -> None:
        for t in self.tables:
            for fi in self.fields[t]:
                if fi.category != "union":
                    continue
                tag = fi.f.attrs.get("json_tag", "kind")
                bare = "json_bare" in fi.f.attrs
                u = fi.f.type
                if tag == "" and not bare:
                    raise NativeError(f"{t}.{fi.f.name}: a union without a tag (json_tag \"\")")
                for store, value in ((self.union_tag, tag), (self.union_bare, bare)):
                    prior = store.setdefault(u, value)
                    if prior != value:
                        raise NativeError(f"{u}: used with two JSON forms ({t}.{fi.f.name})")
        for u in self.unions:
            if u not in self.union_tag:
                raise NativeError(f"{u}: a union no member uses")

    def is_bare_table(self, t: str) -> bool:
        return "json_bare" in self.s.tables[t].attrs

    def arms(self, u: str) -> list[tuple[int, str, str, str]]:
        """(index in the variant, flatc arm name, arm table, arm JSON)."""
        return [(i, member(v.name), v.table, v.json)
                for i, v in enumerate(self.s.enums[u].values[1:])]

    def object_arm(self, u: str, table: str) -> bool:
        """The arm is written as an object (a tagged union, or a bare union's
        arm whose table has other than exactly one field)."""
        return not self.union_bare[u] or len(self.s.tables[table].fields) != 1

    def _union_members(self, u: str) -> list[tuple[str, dict[int, int], str]]:
        """Distinct member names over the union's object arms: (JSON name,
        {arm index: field index}, the native type every arm agrees on)."""
        out: dict[str, tuple[dict[int, int], str]] = {}
        for i, _, table, _ in self.arms(u):
            if not self.object_arm(u, table):
                continue
            for fi in self.fields[table]:
                vt = self.value_type(fi)
                by_arm, prior = out.setdefault(fi.json, ({}, vt))
                if prior != vt:
                    raise NativeError(f"{u}: member {fi.json} has two types ({prior}, {vt})")
                by_arm[i] = fi.index
        return [(name, by_arm, vt) for name, (by_arm, vt) in out.items()]

    # --- C++ types -------------------------------------------------------------

    def elem_type(self, t: str) -> str:
        if t == "string":
            return "std::string"
        kind = self.kind_of(t)
        if kind == "scalar":
            return NATIVE_SCALAR[t]
        if kind == "enum":
            return NS + t
        return t

    def value_type(self, fi: FieldInfo) -> str:
        base = self.elem_type(fi.f.type)
        if fi.is_map:
            return f"Map<{fi.f.type}>"
        if fi.vector:
            if fi.category in ("scalar", "enum") and 0 < fi.capacity <= INLINE_MAX:
                return f"InlineVector<{base}, {fi.capacity}>"
            return f"std::vector<{base}>"
        return base

    def member_type(self, fi: FieldInfo) -> str:
        vt = self.value_type(fi)
        if fi.boxed:
            return f"Boxed<{vt}>"
        if fi.presence == "required":
            return vt
        return f"std::optional<{vt}>"

    # --- defaults ------------------------------------------------------------------

    def init(self, t: str, vector: bool, is_map: bool, capacity: int, category: str,
             value: Any, where: str) -> str:
        """A C++ expression of the native value of JSON `value` (type `t`)."""
        if is_map:
            if not isinstance(value, dict):
                raise NativeError(f"{where}: a map default that is not an object")
            entry_fields = self.fields[t]
            vfi = entry_fields[1]
            items = [f"{t}{{.name = std::string({cstr(k)}), .value = "
                     f"{self.init(vfi.f.type, vfi.vector, vfi.is_map, vfi.capacity, vfi.category, v, where)}}}"
                     for k, v in sorted(value.items())]
            return f"Map<{t}>{{{{{', '.join(items)}}}}}"
        if vector:
            if not isinstance(value, list):
                raise NativeError(f"{where}: a list default that is not a list")
            items = [self.init(t, False, False, 0, category, v, where) for v in value]
            if category in ("scalar", "enum") and 0 < capacity <= INLINE_MAX:
                return f"InlineVector<{self.elem_type(t)}, {capacity}>{{{', '.join(items)}}}"
            return f"std::vector<{self.elem_type(t)}>{{{', '.join(items)}}}"
        if category == "string":
            return f"std::string({cstr(value)})"
        if category == "scalar":
            native = NATIVE_SCALAR[t]
            if native == "bool":
                return "true" if value else "false"
            if native == "double":
                return cdouble(value)
            if isinstance(value, bool) or not isinstance(value, int):
                raise NativeError(f"{where}: integer default {value!r}")
            return f"{native}{{{value}}}"
        if category == "enum":
            e = self.s.enums[t]
            for v in e.values:
                if v.json == value:
                    return f"{NS}{t}::{member(v.name)}"
            raise NativeError(f"{where}: {value!r} is no value of {t}")
        if category == "table":
            return self.table_init(t, value, where)
        if category == "union":
            return self.union_init(t, value, where)
        raise NativeError(f"{where}: default of {category}")

    def table_init(self, t: str, value: Any, where: str) -> str:
        if self.is_bare_table(t):
            (fi,) = self.fields[t]
            if value is None:
                if fi.presence not in ("nullable", "absent_or_null"):
                    raise NativeError(f"{where}: null for {t}")
                return f"{t}{{.{fi.name} = std::nullopt}}"
            return f"{t}{{.{fi.name} = {self.field_init(fi, value, where)}}}"
        if not isinstance(value, dict):
            raise NativeError(f"{where}: a {t} default that is not an object")
        parts = []
        known = {fi.json for fi in self.fields[t]}
        unknown = set(value) - known
        if unknown:
            raise NativeError(f"{where}: {t} has no members {sorted(unknown)}")
        for fi in self.fields[t]:
            if fi.json in value:
                parts.append(f".{fi.name} = {self.field_init(fi, value[fi.json], where)}")
            elif fi.presence == "required":
                raise NativeError(f"{where}: {t}.{fi.json} is required")
            else:
                parts.append(f".{fi.name} = {{}}")  # absent (every member named: -Wextra)
        return f"{t}{{{', '.join(parts)}}}"

    def field_init(self, fi: FieldInfo, value: Any, where: str) -> str:
        if value is None:
            if fi.category == "table" and self.is_bare_table(fi.f.type):
                return self.table_init(fi.f.type, None, where)  # the wrapper's null
            if fi.presence not in ("nullable", "absent_or_null"):
                raise NativeError(f"{where}: null for {fi.owner}.{fi.json}")
            return "std::nullopt"
        expr = self.init(fi.f.type, fi.vector, fi.is_map, fi.capacity, fi.category, value, where)
        if fi.boxed:
            raise NativeError(f"{where}: a default inside a recursive member")
        return expr

    def union_init(self, u: str, value: Any, where: str) -> str:
        if self.union_bare[u]:
            raise NativeError(f"{where}: a default of the bare union {u}")
        tag = self.union_tag[u]
        if not isinstance(value, dict) or tag not in value:
            raise NativeError(f"{where}: a {u} default without its tag {tag}")
        rest = {k: v for k, v in value.items() if k != tag}
        for i, _, table, arm_json in self.arms(u):
            if arm_json == value[tag]:
                return (f"{u}{{decltype({u}::value){{std::in_place_index<{i}>, "
                        f"{self.table_init(table, rest, where)}}}}}")
        raise NativeError(f"{where}: {value[tag]!r} is no arm of {u}")

    def parameter_defaults(self) -> dict[str, dict[str, Any]]:
        """kind table -> {parameter id: catalog default (JSON)}."""
        out: dict[str, dict[str, Any]] = {}
        for entry, (_, table) in zip(self.catalog.entries, self.kinds):
            out[table] = {p.id: thaw(p.default) for p in entry.parameters if p.has_default}
        return out

    # --- header -------------------------------------------------------------------

    def struct_order(self) -> list[str]:
        """Tables and unions, each after the types it holds by value."""
        out: list[str] = []
        done: set[str] = set()
        busy: set[str] = set()

        def deps(name: str) -> list[str]:
            if name in self.s.tables:
                res = []
                for fi in self.fields[name]:
                    if fi.vector or fi.is_map or fi.boxed:
                        continue
                    if fi.category in ("table", "union"):
                        res.append(fi.f.type)
                return res
            return [table for _, _, table, _ in self.arms(name)]

        def visit(name: str) -> None:
            if name in done:
                return
            if name in busy:
                raise NativeError(f"{name}: contains itself by value")
            busy.add(name)
            for d in deps(name):
                visit(d)
            busy.discard(name)
            done.add(name)
            out.append(name)

        for name in self.tables + self.unions:
            visit(name)
        return out

    def struct_text(self, name: str, defaults: dict[str, Any]) -> list[str]:
        if name in self.unions:
            arms = ", ".join(table for _, _, table, _ in self.arms(name))
            kind = ("bare (the arm by the JSON kind or the declared type)" if self.union_bare[name]
                    else f"tag \"{self.union_tag[name]}\"")
            return [f"/// Union {name} ({kind}): the arm held, in union order",
                    f"/// (`value.index()` + 1 = the {NS}{name} value).",
                    f"struct {name} {{",
                    f"  std::variant<{arms}> value;",
                    f"  friend bool operator==(const {name} &, const {name} &) = default;",
                    "};"]
        t = self.s.tables[name]
        lines = []
        if name in self.kind_tables:
            node_id = next(n for n, table in self.kinds if table == name)
            lines.append(f"/// {node_id}: its resolved parameters (catalog defaults, then the L2 literals).")
        else:
            lines.append(f"/// Table {name}.")
        lines.append(f"struct {name} {{")
        for fi in self.fields[name]:
            mtype = self.member_type(fi)
            init = ""
            if fi.json in defaults:
                init = "{" + self.field_init(fi, defaults[fi.json], f"{name}.{fi.json}") + "}"
            lines.append(f"  {mtype} {fi.name}{init};")
        sdef = self.schema_defaults.get(name)
        if sdef is not None:
            for fi in self.fields[name]:
                prop = sdef.properties.get(fi.json)
                if prop is None or not prop.has_default:
                    continue
                vt = self.value_type(fi)
                expr = self.field_init(fi, thaw(prop.default), f"{name}.{fi.json}")
                if not (fi.category in ("scalar", "enum") and (not fi.vector or vt.startswith("InlineVector"))):
                    raise NativeError(f"{name}.{fi.json}: a schema-level default of {vt}")
                lines.append(f"  /// Catalog default of `{fi.json}` (applied by its reader when absent).")
                lines.append(f"  static constexpr {vt} k{camel(fi.f.name)}Default{{{expr}}};")
        lines.append(f"  friend bool operator==(const {name} &, const {name} &) = default;")
        lines.append("};")
        return lines

    def header(self) -> str:
        cat = self.catalog
        defaults = self.parameter_defaults()
        out = [
            "// Generated by manyforge_link_schema/tools/generate_node_parameters.py",
            "// (node_parameters_native.py) from node_parameters.fbs and",
            "// manyforge_behavior/resources/node_catalog.yaml. Do not edit.",
            "",
            "#pragma once",
            "",
            HEADER_DOC,
            "",
            '#include "manyforge_link_schema/node_parameters_generated.h"',
            "",
            "#include <manyforge_content_identity/canonical_value.hpp>",
            "",
            "#include <algorithm>",
            "#include <array>",
            "#include <cstddef>",
            "#include <cstdint>",
            "#include <initializer_list>",
            "#include <memory>",
            "#include <optional>",
            "#include <span>",
            "#include <string>",
            "#include <string_view>",
            "#include <utility>",
            "#include <variant>",
            "#include <vector>",
            "",
            "namespace manyforge::link::params {",
            "",
            "using content_identity::CanonicalValue;",
            "",
            "/// The catalog these types are generated from (the build's own; OD-493 D3).",
            f"inline constexpr std::string_view kCatalogId = {cstr(cat.catalog_id)};",
            f"inline constexpr std::string_view kContentVersion = {cstr(cat.content_version)};",
            f"inline constexpr std::string_view kCatalogDigest = {cstr(cat.catalog_digest)};",
            f"inline constexpr std::size_t kKindCount = {len(self.kinds)}U;",
            "",
            PRELUDE_HPP,
            "",
        ]
        out += [f"struct {name};" for name in self.tables + self.unions]
        out.append("")
        for name in self.struct_order():
            out += self.struct_text(name, defaults.get(name, {}))
            out.append("")
        variants = ",\n                                ".join(table for _, table in self.kinds)
        out += [
            "/// A node's resolved parameters: the alternative index is the",
            f"/// {NS}NodeParameters value (0 = NONE, then one per catalog kind).",
            f"using Parameters = std::variant<std::monostate,\n                                {variants}>;",
            "",
            API_HPP,
            "",
            "}  // namespace manyforge::link::params",
            "",
        ]
        return "\n".join(out)

    # --- source ----------------------------------------------------------------

    def fb_type(self, name: str) -> str:
        return NS + name

    def read_field(self, fi: FieldInfo) -> list[str]:
        acc = f"t->{fi.name}()"
        dst = f"out.{fi.name}"
        opt = fi.presence != "required"
        if not fi.vector:
            if fi.category in ("scalar", "enum"):
                if fi.presence == "required":
                    return [f"  {dst} = static_cast<{self.elem_type(fi.f.type)}>({acc});"]
                return [f"  if (const auto v = {acc}; v.has_value()) {dst} = "
                        f"static_cast<{self.elem_type(fi.f.type)}>(v.value());"]
            if fi.category == "string":
                target = f"{dst}.emplace()" if opt else dst
                return [f"  if (const auto *s = {acc}) {target}.assign(s->c_str(), s->size());"]
            if fi.category == "table":
                target = f"{dst}.emplace()" if opt else dst
                return [f"  if (const auto *p = {acc}) Read(p, {target});"]
            # union
            cond = f"t->{fi.name}_type() != {NS}{fi.f.type}::NONE"
            target = f"{dst}.emplace()" if opt else dst
            return [f"  if ({cond}) Read(t->{fi.name}_type(), {acc}, {target});"]
        target = f"{dst}.emplace()" if opt else dst
        if fi.is_map:
            return [f"  if (const auto *v = {acc}) {{",
                    f"    auto &m = {target};",
                    "    m.entries.reserve(v->size());",
                    "    for (const auto *item : *v) Read(item, m.entries.emplace_back());",
                    "  }"]
        if fi.category in ("scalar", "enum"):
            et = self.elem_type(fi.f.type)
            return [f"  if (const auto *v = {acc}) {{",
                    f"    auto &dst = {target};",
                    "    for (const auto item : *v) Append(dst, static_cast<" + et + ">(item));",
                    "  }"]
        if fi.category == "string":
            return [f"  if (const auto *v = {acc}) {{",
                    f"    auto &dst = {target};",
                    "    dst.reserve(v->size());",
                    "    for (const auto *s : *v) dst.emplace_back(s->c_str(), s->size());",
                    "  }"]
        if fi.category == "table":
            return [f"  if (const auto *v = {acc}) {{",
                    f"    auto &dst = {target};",
                    "    dst.reserve(v->size());",
                    "    for (const auto *item : *v) Read(item, dst.emplace_back());",
                    "  }"]
        return [f"  if (const auto *v = {acc}; v != nullptr && t->{fi.name}_type() != nullptr) {{",
                f"    auto &dst = {target};",
                "    dst.reserve(v->size());",
                f"    for (::flatbuffers::uoffset_t i = 0U; i < v->size(); ++i)",
                f"      Read(static_cast<{NS}{fi.f.type}>(t->{fi.name}_type()->Get(i)), v->Get(i), dst.emplace_back());",
                "  }"]

    def write_field(self, fi: FieldInfo) -> str:
        key = cstr(fi.json)
        v = f"v.{fi.name}"
        if fi.presence == "required":
            return f"  o.emplace_back({key}, WriteValue({v}));"
        if fi.presence in ("omittable", "absent_or_null"):
            return f"  if ({v}) o.emplace_back({key}, WriteValue(*{v}));"
        return f"  o.emplace_back({key}, {v} ? WriteValue(*{v}) : CanonicalValue());"

    def parse_field(self, fi: FieldInfo, bit: int | None) -> list[str]:
        dst = f"out.{fi.name}"
        leaf = f"Leaf{{{{}}, {fi.capacity}U}}"
        mark = f" seen |= (std::uint64_t{{1}} << {bit}U);" if bit is not None else ""
        lines = [f"    if (name == {cstr(fi.json)}) {{"]
        if fi.presence == "required":
            lines.append(f"      if (auto r = ParseValue(value, {dst}, {leaf})) return At(*r, {cstr(fi.json)});")
        else:
            if fi.presence in ("nullable", "absent_or_null"):
                lines.append(f"      if (value.is_null()) {{ {dst}.reset(); continue; }}")
            lines.append(f"      if (auto r = ParseValue(value, {dst}.emplace(), {leaf})) return At(*r, {cstr(fi.json)});")
        if mark:
            lines.append(f"     {mark}")
        lines.append("      continue;")
        lines.append("    }")
        return lines

    def table_functions(self, name: str) -> list[str]:
        fields = self.fields[name]
        fb = self.fb_type(name)
        out = [f"// --- {name}", "",
               f"void Read(const {fb} *t, {name} &out) {{"]
        if not fields:
            out.append("  static_cast<void>(t);")
            out.append("  static_cast<void>(out);")
        for fi in fields:
            out += self.read_field(fi)
        out += ["}", ""]
        if self.is_bare_table(name):
            (fi,) = fields
            v = f"v.{fi.name}"
            out += [f"CanonicalValue WriteValue(const {name} &v) {{"]
            if fi.presence == "required":
                out.append(f"  return WriteValue({v});")
            else:
                out.append(f"  return {v} ? WriteValue(*{v}) : CanonicalValue();")
            out += ["}", "",
                    f"Result ParseValue(const CanonicalValue &json, {name} &out, const Leaf &leaf) {{"]
            if fi.presence == "required":
                out.append(f"  return ParseValue(json, out.{fi.name}, leaf);")
            else:
                if fi.presence in ("nullable", "absent_or_null"):
                    out.append(f"  if (json.is_null()) {{ out.{fi.name}.reset(); return std::nullopt; }}")
                out.append(f"  return ParseValue(json, out.{fi.name}.emplace(), leaf);")
            out += ["}", ""]
            return out
        out += [f"void WriteMembers(const {name} &v, Object &o) {{"]
        if not fields:
            out.append("  static_cast<void>(v);")
            out.append("  static_cast<void>(o);")
        out += [self.write_field(fi) for fi in fields]
        out += ["}", "",
                f"CanonicalValue WriteValue(const {name} &v) {{",
                "  Object o;",
                "  WriteMembers(v, o);",
                "  return CanonicalValue(std::move(o));",
                "}", ""]
        required = [fi for fi in fields if fi.presence == "required"]
        if len(fields) > 64:
            raise NativeError(f"{name}: more than 64 members")
        bits = {fi.index: n for n, fi in enumerate(required)}
        out += [f"Result ParseMembers(const Object &object, {name} &out, std::string_view skip) {{"]
        if required:
            out.append("  std::uint64_t seen = 0U;")
        out.append("  for (const auto &[name, value] : object) {")
        out.append("    if (name == skip) continue;")
        for fi in fields:
            out += self.parse_field(fi, bits.get(fi.index))
        # OD-499 (60) P5: the problem names the unknown member (C19, OD-491).
        out.append("    return Problem{ValueProblem::kUnknownMember, name};")
        out.append("  }")
        if not fields:
            out.append("  static_cast<void>(out);")
        for fi in required:
            out.append(f"  if ((seen & (std::uint64_t{{1}} << {bits[fi.index]}U)) == 0U) "
                       f"return Problem{{ValueProblem::kMissingMember, {cstr(fi.json)}}};")
        out += ["  return std::nullopt;", "}", "",
                f"Result ParseValue(const CanonicalValue &json, {name} &out, const Leaf &) {{",
                "  if (!json.is_object()) return Problem{ValueProblem::kWrongType, {}};",
                "  return ParseMembers(json.as_object(), out, {});",
                "}", "",
                f"Result SetField({name} &v, const std::uint16_t field, const PathStep *s, const std::size_t n,",
                "                const CanonicalValue &value, const Leaf &leaf) {"]
        if fields:
            out.append("  switch (field) {")
            for fi in fields:
                out.append(f"    case {fi.index}U: return SetSlot(v.{fi.name}, s, n, value, "
                           f"Leaf{{leaf.hint, {fi.capacity}U}});")
            out.append("    default: break;")
            out.append("  }")
        else:
            out += ["  static_cast<void>(v);", "  static_cast<void>(field);", "  static_cast<void>(s);",
                    "  static_cast<void>(n);", "  static_cast<void>(value);", "  static_cast<void>(leaf);"]
        out += ["  return NoValue();", "}", "",
                f"Result Descend({name} &v, const PathStep *s, const std::size_t n, const CanonicalValue &value,",
                "               const Leaf &leaf) {",
                "  if (s->kind != PathStep::Kind::kMember) return NoValue();",
                "  return SetField(v, s->member, s + 1, n - 1U, value, leaf);",
                "}", "",
                f"std::optional<PathProblem> CompileAt(Tag<{name}>, const std::span<const PathSegment> segments,",
                "                                     const std::size_t i, std::vector<PathStep> &steps) {",
                "  if (i == segments.size()) return std::nullopt;",
                "  const auto *name = std::get_if<std::string>(&segments[i]);",
                "  if (name == nullptr) return PathProblem::kNotAList;"]
        for fi in fields:
            out.append(f"  if (*name == {cstr(fi.json)}) {{")
            out.append(f"    steps.push_back(PathStep{{PathStep::Kind::kMember, {fi.index}U, 0U, {{}}}});")
            out.append(f"    return CompileAt(Tag<{self.member_type(fi)}>{{}}, segments, i + 1U, steps);")
            out.append("  }")
        if not fields:
            out.append("  static_cast<void>(steps);")
        out += ["  return PathProblem::kNoSuchMember;", "}", ""]
        return out

    def union_functions(self, u: str) -> list[str]:
        arms = self.arms(u)
        fb = NS + u
        bare = self.union_bare[u]
        tag = self.union_tag[u]
        out = [f"// --- {u}", "",
               f"void Read(const {fb} type, const void *value, {u} &out) {{",
               "  switch (type) {"]
        for i, arm, table, _ in arms:
            out += [f"    case {fb}::{arm}: {{",
                    f"      auto &a = out.value.template emplace<{i}>();",
                    f"      Read(static_cast<const {NS}{table} *>(value), a);",
                    "      return;",
                    "    }"]
        out += ["    default: return;", "  }", "}", "",
                f"CanonicalValue WriteValue(const {u} &v) {{",
                "  switch (v.value.index()) {"]
        for i, _, table, arm_json in arms:
            if bare and not self.object_arm(u, table):
                (fi,) = self.fields[table]
                out.append(f"    case {i}U: return WriteValue(std::get<{i}>(v.value).{fi.name});")
            elif bare:
                out.append(f"    case {i}U: return WriteValue(std::get<{i}>(v.value));")
            else:
                out += [f"    case {i}U: {{",
                        "      Object o;",
                        f"      WriteMembers(std::get<{i}>(v.value), o);",
                        f"      o.emplace_back({cstr(tag)}, CanonicalValue({cstr(arm_json)}));",
                        "      return CanonicalValue(std::move(o));",
                        "    }"]
        out += ["    default: return CanonicalValue();", "  }", "}", ""]
        # Parse.
        out.append(f"Result ParseValue(const CanonicalValue &json, {u} &out, const Leaf &leaf) {{")
        if bare:
            out += self.bare_parse(u)
        else:
            out.append("  static_cast<void>(leaf);")
            # OD-499 (62) B4: a Program value of a declared type whose table
            # has an arm's members (a `tcp_entry` key into a TcpSelector: its
            # `entry` arm) converts typed to that arm; the value has no tag.
            vt = self.s.enums["ProgramValueType"]
            for v in vt.values:
                vt_table = VALUE_TYPE_ARMS.get(v.json)
                if vt_table is None or vt_table not in self.s.tables:
                    continue
                for i, _, table, _ in arms:
                    if self.same_members(table, vt_table):
                        out += [f"  if (leaf.hint == {NS}ProgramValueType::{member(v.name)}) {{",
                                "    if (!json.is_object()) return Problem{ValueProblem::kWrongType, {}};",
                                f"    {table} a{{}};",
                                "    if (auto r = ParseMembers(json.as_object(), a, {})) return r;",
                                f"    out.value.template emplace<{i}>(std::move(a));",
                                "    return std::nullopt;",
                                "  }"]
                        break
            out += ["  if (!json.is_object()) return Problem{ValueProblem::kWrongType, {}};",
                    f"  const CanonicalValue *tag = json.find_object_member({cstr(tag)});",
                    f"  if (tag == nullptr) return Problem{{ValueProblem::kMissingMember, {cstr(tag)}}};",
                    f"  if (!tag->is_string()) return Problem{{ValueProblem::kWrongType, {cstr(tag)}}};",
                    "  const std::string &arm = tag->as_string();"]
            for i, _, table, arm_json in arms:
                out += [f"  if (arm == {cstr(arm_json)}) {{",
                        f"    {table} a{{}};",
                        f"    if (auto r = ParseMembers(json.as_object(), a, {cstr(tag)})) return r;",
                        f"    out.value.template emplace<{i}>(std::move(a));",
                        "    return std::nullopt;",
                        "  }"]
            out.append(f"  return Problem{{ValueProblem::kUnknownChoice, {cstr(tag)}}};")
        out += ["}", ""]
        # Set: a member of the arm held.
        members = self.union_members[u]
        out += [f"Result Descend({u} &v, const PathStep *s, const std::size_t n, const CanonicalValue &value,",
                "               const Leaf &leaf) {",
                "  if (s->kind != PathStep::Kind::kMember) return NoValue();"]
        if members:
            out.append("  switch (v.value.index()) {")
            for i, _, table, _ in arms:
                cases = [(mid, by_arm[i]) for mid, (_, by_arm, _) in enumerate(members) if i in by_arm]
                if not cases:
                    continue
                out.append(f"    case {i}U:")
                out.append("      switch (s->member) {")
                for mid, field in cases:
                    out.append(f"        case {mid}U: return SetField(std::get<{i}>(v.value), {field}U, "
                               "s + 1, n - 1U, value, leaf);")
                out.append("        default: return NoValue();")
                out.append("      }")
            out.append("    default: break;")
            out.append("  }")
        else:
            out += ["  static_cast<void>(v);", "  static_cast<void>(n);", "  static_cast<void>(value);",
                    "  static_cast<void>(leaf);"]
        out += ["  return NoValue();", "}", "",
                f"std::optional<PathProblem> CompileAt(Tag<{u}>, const std::span<const PathSegment> segments,",
                "                                     const std::size_t i, std::vector<PathStep> &steps) {",
                "  if (i == segments.size()) return std::nullopt;",
                "  const auto *name = std::get_if<std::string>(&segments[i]);",
                "  if (name == nullptr) return PathProblem::kNotAList;"]
        for mid, (mname, by_arm, _) in enumerate(members):
            arm_i = min(by_arm)
            table = arms[arm_i][2]
            fi = self.fields[table][by_arm[arm_i]]
            out.append(f"  if (*name == {cstr(mname)}) {{")
            out.append(f"    steps.push_back(PathStep{{PathStep::Kind::kMember, {mid}U, 0U, {{}}}});")
            out.append(f"    return CompileAt(Tag<{self.member_type(fi)}>{{}}, segments, i + 1U, steps);")
            out.append("  }")
        if not members:
            out.append("  static_cast<void>(steps);")
        out += ["  return PathProblem::kNoSuchMember;", "}", ""]
        return out

    def same_members(self, a: str, b: str) -> bool:
        """Tables `a` and `b` have the same members (names, types, presence)."""
        def shape(t: str) -> list[tuple[str, str, bool, str]]:
            return [(f.name, f.type, f.vector, fi.presence)
                    for f, fi in zip(self.s.tables[t].fields, self._infos(t))]
        return a != b and shape(a) == shape(b)

    def _infos(self, t: str) -> list[FieldInfo]:
        return self.fields[t] if t in self.fields else [self._field_info(t, i, f)
                                                       for i, f in enumerate(self.s.tables[t].fields)]

    def bare_parse(self, u: str) -> list[str]:
        """A bare union: the arm the declared type names, else the first arm
        whose JSON kind matches and whose table accepts the value."""
        arms = self.arms(u)
        out = []

        def attempt(i: int, table: str, indent: str) -> list[str]:
            if self.object_arm(u, table):
                return [f"{indent}{{",
                        f"{indent}  {table} a{{}};",
                        f"{indent}  if (!ParseValue(json, a, Leaf{{}})) {{",
                        f"{indent}    out.value.template emplace<{i}>(std::move(a));",
                        f"{indent}    return std::nullopt;",
                        f"{indent}  }}",
                        f"{indent}}}"]
            (fi,) = self.fields[table]
            return [f"{indent}{{",
                    f"{indent}  {table} a{{}};",
                    f"{indent}  if (!ParseValue(json, a.{fi.name}, Leaf{{{{}}, {fi.capacity}U}})) {{",
                    f"{indent}    out.value.template emplace<{i}>(std::move(a));",
                    f"{indent}    return std::nullopt;",
                    f"{indent}  }}",
                    f"{indent}}}"]

        out.append("  if (leaf.hint.has_value()) {")
        out.append("    switch (*leaf.hint) {")
        vt = self.s.enums["ProgramValueType"]
        for v in vt.values:
            table = VALUE_TYPE_ARMS.get(v.json)
            arm = next(((i, t) for i, _, t, _ in arms if t == table), None)
            if arm is None:
                continue
            i, t = arm
            out.append(f"      case {NS}ProgramValueType::{member(v.name)}: {{")
            if self.object_arm(u, t):
                out += [f"        {t} a{{}};",
                        "        if (auto r = ParseValue(json, a, Leaf{})) return r;"]
            else:
                (fi,) = self.fields[t]
                out += [f"        {t} a{{}};",
                        f"        if (auto r = ParseValue(json, a.{fi.name}, Leaf{{{{}}, {fi.capacity}U}})) return r;"]
            out += [f"        out.value.template emplace<{i}>(std::move(a));",
                    "        return std::nullopt;",
                    "      }"]
        out += ["      default: return Problem{ValueProblem::kWrongType, {}};", "    }", "  }"]
        for i, _, table, _ in arms:
            if self.object_arm(u, table):
                cond = "json.is_object()"
            else:
                (fi,) = self.fields[table]
                if fi.presence != "required":
                    raise NativeError(f"{u}: the bare arm {table} has an optional member")
                if fi.vector:
                    cond = "json.is_array()"
                elif fi.category in ("string", "enum"):
                    cond = "json.is_string()"
                elif fi.category == "scalar":
                    cond = "json.is_bool()" if NATIVE_SCALAR[fi.f.type] == "bool" else "json.is_number()"
                else:
                    cond = "json.is_object()"
            out.append(f"  if ({cond})")
            out += attempt(i, table, "  ")
        out.append("  return Problem{ValueProblem::kWrongType, {}};")
        return out

    def enum_functions(self, e: str) -> list[str]:
        fb = NS + e
        vals = self.s.enums[e].values
        out = [f"CanonicalValue WriteValue(const {fb} v) {{", "  switch (v) {"]
        for v in vals:
            out.append(f"    case {fb}::{member(v.name)}: return CanonicalValue({cstr(v.json)});")
        out += ["    default: return CanonicalValue();", "  }", "}", "",
                f"Result ParseValue(const CanonicalValue &json, {fb} &out, const Leaf &) {{",
                "  if (!json.is_string()) return Problem{ValueProblem::kWrongType, {}};",
                "  const std::string &text = json.as_string();"]
        for v in vals:
            out.append(f"  if (text == {cstr(v.json)}) {{ out = {fb}::{member(v.name)}; return std::nullopt; }}")
        out += ["  return Problem{ValueProblem::kUnknownChoice, {}};", "}", ""]
        return out

    def source(self) -> str:
        out = [
            "// Generated by manyforge_link_schema/tools/generate_node_parameters.py",
            "// (node_parameters_native.py). Do not edit.",
            "",
            f'#include "manyforge_link_schema/{HPP_NAME}"',
            "",
            "#include <manyforge_content_identity/content_identity.hpp>",
            "",
            "#include <cmath>",
            "",
            "namespace manyforge::link::params {",
            "namespace detail {",
            "",
            PRELUDE_CPP_DECLS,
            "",
            "// --- the generated functions, declared before the templates use them",
        ]
        for t in self.tables:
            out.append(f"void Read(const {NS}{t} *t, {t} &out);")
            out.append(f"CanonicalValue WriteValue(const {t} &v);")
            out.append(f"Result ParseValue(const CanonicalValue &json, {t} &out, const Leaf &leaf);")
            if not self.is_bare_table(t):
                out.append(f"void WriteMembers(const {t} &v, Object &o);")
                out.append(f"Result ParseMembers(const Object &object, {t} &out, std::string_view skip);")
                out.append(f"Result SetField({t} &v, std::uint16_t field, const PathStep *s, std::size_t n, "
                           "const CanonicalValue &value, const Leaf &leaf);")
                out.append(f"Result Descend({t} &v, const PathStep *s, std::size_t n, const CanonicalValue &value, "
                           "const Leaf &leaf);")
                out.append(f"std::optional<PathProblem> CompileAt(Tag<{t}>, std::span<const PathSegment> segments, "
                           "std::size_t i, std::vector<PathStep> &steps);")
        for u in self.unions:
            out.append(f"void Read({NS}{u} type, const void *value, {u} &out);")
            out.append(f"CanonicalValue WriteValue(const {u} &v);")
            out.append(f"Result ParseValue(const CanonicalValue &json, {u} &out, const Leaf &leaf);")
            out.append(f"Result Descend({u} &v, const PathStep *s, std::size_t n, const CanonicalValue &value, "
                       "const Leaf &leaf);")
            out.append(f"std::optional<PathProblem> CompileAt(Tag<{u}>, std::span<const PathSegment> segments, "
                       "std::size_t i, std::vector<PathStep> &steps);")
        for name in self.tables + self.unions:
            if name in self.group_reach:
                out.append(f"Result CheckGroups(const {name} &v);")
        for e in self.enums:
            out.append(f"CanonicalValue WriteValue({NS}{e} v);")
            out.append(f"Result ParseValue(const CanonicalValue &json, {NS}{e} &out, const Leaf &leaf);")
        out += ["", PRELUDE_CPP_TEMPLATES, ""]
        for e in self.enums:
            out += self.enum_functions(e)
        for t in self.tables:
            out += self.table_functions(t)
        for u in self.unions:
            out += self.union_functions(u)
        out += self.group_functions()
        out += ["}  // namespace detail", "", "using namespace detail;", ""]
        out += self.api_source()
        out += ["}  // namespace manyforge::link::params", ""]
        return "\n".join(out)

    def api_source(self) -> list[str]:
        out = []
        kinds = list(enumerate(self.kinds, start=1))
        out.append("namespace {")
        out.append("")
        out.append("/// A top-level parameter's text (a key parameter), or null: absent or not text.")
        out.append("template <class T>")
        out.append("const std::string *TextOf(const std::optional<T> &member) noexcept {")
        out.append("  if constexpr (std::is_same_v<T, std::string>)")
        out.append("    return member ? &*member : nullptr;")
        out.append("  else")
        out.append("    return nullptr;")
        out.append("}")
        out.append("")
        out.append("struct KindRow {")
        out.append("  std::string_view node_id;")
        out.append(f"  {NS}NodeParameters kind;")
        out.append("};")
        out.append(f"constexpr std::array<KindRow, {len(self.kinds)}> kKinds{{{{")
        arm_names = {v.table: member(v.name) for v in self.s.enums["NodeParameters"].values[1:]}
        for _, (node_id, table) in kinds:
            out.append(f"    KindRow{{{cstr(node_id)}, {NS}NodeParameters::{arm_names[table]}}},")
        out.append("}};")
        for _, (node_id, table) in kinds:
            entry = self.catalog.get(node_id)
            rows = ", ".join(f"ParameterInfo{{{cstr(p.id)}, {'true' if p.required else 'false'}, "
                             f"{'true' if p.has_default else 'false'}}}" for p in entry.parameters)
            if [p.id for p in entry.parameters] != [fi.json for fi in self.fields[table]]:
                raise NativeError(f"{node_id}: catalog parameters and {table} fields differ")
            out.append(f"constexpr std::array<ParameterInfo, {len(entry.parameters)}> "
                       f"kParameters{table}{{{{{rows}}}}};")
        out += ["", "}  // namespace", ""]
        out.append("std::optional<NodeParameters> KindOf(const std::string_view node_id) noexcept {")
        out.append("  for (const auto &row : kKinds)")
        out.append("    if (row.node_id == node_id) return row.kind;")
        out.append("  return std::nullopt;")
        out.append("}")
        out.append("")
        out.append("std::string_view NodeIdOf(const NodeParameters kind) noexcept {")
        out.append("  const auto index = static_cast<std::size_t>(kind);")
        out.append("  return index == 0U || index > kKinds.size() ? std::string_view() : kKinds[index - 1U].node_id;")
        out.append("}")
        out.append("")
        out.append("std::span<const ParameterInfo> ParametersOf(const NodeParameters kind) noexcept {")
        out.append("  switch (kind) {")
        for _, (_, table) in kinds:
            out.append(f"    case NodeParameters::{arm_names[table]}: return kParameters{table};")
        out.append("    default: return {};")
        out.append("  }")
        out.append("}")
        out.append("")
        out.append("Parameters Defaults(const NodeParameters kind) {")
        out.append("  switch (kind) {")
        for index, (_, table) in kinds:
            out.append(f"    case NodeParameters::{arm_names[table]}: return Parameters(std::in_place_index<{index}>);")
        out.append("    default: return Parameters();")
        out.append("  }")
        out.append("}")
        out.append("")
        out.append("Parameters FromTable(const NodeParameters kind, const void *table) {")
        out.append("  Parameters out = Defaults(kind);")
        out.append("  if (table == nullptr) return out;")
        out.append("  switch (kind) {")
        for index, (_, table) in kinds:
            out.append(f"    case NodeParameters::{arm_names[table]}: "
                       f"Read(static_cast<const {NS}{table} *>(table), std::get<{index}>(out)); break;")
        out.append("    default: break;")
        out.append("  }")
        out.append("  return out;")
        out.append("}")
        out.append("")
        out.append("Result FromCanonicalValue(const NodeParameters kind, const CanonicalValue &object, Parameters &out) {")
        out.append("  out = Defaults(kind);")
        out.append("  if (!object.is_object()) return Problem{ValueProblem::kWrongType, {}};")
        out.append("  switch (kind) {")
        for index, (_, table) in kinds:
            out.append(f"    case NodeParameters::{arm_names[table]}: {{")
            out.append(f"      if (auto problem = ParseMembers(object.as_object(), std::get<{index}>(out), {{}}))")
            out.append("        return problem;")
            out.append("      return CheckGroups(out);")
            out.append("    }")
        out.append("    default: return Problem{ValueProblem::kUnknownChoice, {}};")
        out.append("  }")
        out.append("}")
        out.append("")
        out.append("Result CheckGroups(const Parameters &parameters) {")
        out.append("  switch (parameters.index()) {")
        for index, (_, table) in kinds:
            if table in self.group_reach:
                out.append(f"    case {index}U: return detail::CheckGroups(std::get<{index}>(parameters));")
        out.append("    default: return std::nullopt;")
        out.append("  }")
        out.append("}")
        out.append("")
        out.append("CanonicalValue ToCanonicalValue(const Parameters &parameters) {")
        out.append("  switch (parameters.index()) {")
        for index, (_, table) in kinds:
            out.append(f"    case {index}U: return WriteValue(std::get<{index}>(parameters));")
        out.append("    default: return CanonicalValue(CanonicalValue::Object{});")
        out.append("  }")
        out.append("}")
        out.append("")
        out.append("bool Present(const Parameters &parameters, const std::size_t parameter) noexcept {")
        out.append("  switch (parameters.index()) {")
        for index, (_, table) in kinds:
            if not self.fields[table]:
                continue
            out.append(f"    case {index}U: {{")
            out.append(f"      const auto &p = std::get<{index}>(parameters);")
            out.append("      switch (parameter) {")
            for fi in self.fields[table]:
                out.append(f"        case {fi.index}U: return p.{fi.name}.has_value();")
            out.append("        default: return false;")
            out.append("      }")
            out.append("    }")
        out.append("    default: return false;")
        out.append("  }")
        out.append("}")
        out.append("")
        for fn, ret, body, fallback in (
                ("MemberValue", "std::optional<CanonicalValue>",
                 "if (!p.{m}) return std::nullopt; return WriteValue(*p.{m});", "std::nullopt"),
                ("MemberText", "const std::string *", "return TextOf(p.{m});", "nullptr")):
            out.append(f"{ret} {fn}(const Parameters &parameters, const std::size_t parameter) {{")
            out.append("  switch (parameters.index()) {")
            for index, (_, table) in kinds:
                if not self.fields[table]:
                    continue
                out.append(f"    case {index}U: {{")
                out.append(f"      const auto &p = std::get<{index}>(parameters);")
                out.append("      switch (parameter) {")
                for fi in self.fields[table]:
                    out.append(f"        case {fi.index}U: {{ {body.format(m=fi.name)} }}")
                out.append(f"        default: return {fallback};")
                out.append("      }")
                out.append("    }")
            out.append(f"    default: return {fallback};")
            out.append("  }")
            out.append("}")
            out.append("")
        out.append("std::variant<ParameterPath, PathProblem> CompilePath(const NodeParameters kind,")
        out.append("                                                    const std::span<const PathSegment> segments) {")
        out.append("  ParameterPath path{kind, {}};")
        out.append("  if (segments.empty() || !std::holds_alternative<std::string>(segments.front()))")
        out.append("    return PathProblem::kNotAParameter;")
        out.append("  path.steps.reserve(segments.size());")
        out.append("  std::optional<PathProblem> problem = PathProblem::kNotAParameter;")
        out.append("  switch (kind) {")
        for index, (_, table) in kinds:
            out.append(f"    case NodeParameters::{arm_names[table]}: "
                       f"problem = CompileAt(Tag<{table}>{{}}, segments, 0U, path.steps); break;")
        out.append("    default: break;")
        out.append("  }")
        out.append("  if (problem.has_value())")
        out.append("    return *problem == PathProblem::kNoSuchMember && path.steps.empty() ? PathProblem::kNotAParameter")
        out.append("                                                                     : *problem;")
        out.append("  return path;")
        out.append("}")
        out.append("")
        out.append("Result Set(Parameters &parameters, const ParameterPath &path, const CanonicalValue &value,")
        out.append("           const std::optional<ProgramValueType> value_type) {")
        out.append("  if (parameters.index() != static_cast<std::size_t>(path.kind) || path.steps.empty())")
        out.append("    return NoValue();")
        out.append("  const Leaf leaf{value_type, 0U};")
        out.append("  switch (parameters.index()) {")
        for index, (_, table) in kinds:
            out.append(f"    case {index}U: return Descend(std::get<{index}>(parameters), path.steps.data(), "
                       "path.steps.size(), value, leaf);")
        out.append("    default: return NoValue();")
        out.append("  }")
        out.append("}")
        out.append("")
        out.append("std::string CanonicalJson(const Parameters &parameters) {")
        out.append("  return content_identity::canonical_json(ToCanonicalValue(parameters));")
        out.append("}")
        out.append("")
        out.append("std::string ParametersDigest(const Parameters &parameters) {")
        out.append("  return content_identity::sha256_digest(CanonicalJson(parameters));")
        out.append("}")
        out.append("")
        return out


def thaw(value: Any) -> Any:
    if isinstance(value, dict) or (hasattr(value, "items") and not isinstance(value, (str, bytes))):
        return {k: thaw(v) for k, v in value.items()}
    if isinstance(value, (tuple, list)):
        return [thaw(v) for v in value]
    return value


def render(schema: Schema, kinds: list[tuple[str, str]], catalog: Any,
           schema_defaults: dict[str, Any]) -> tuple[str, str]:
    native = Native(schema, kinds, catalog, schema_defaults)
    return native.header(), native.source()


HEADER_DOC = """// The engine's native node parameters (OD-493; L2-DOCUMENTS-042.md §7.2
// G-cat3): one struct per node kind with the kind's catalog defaults as the
// members' default initializers (D3: the build's own catalog), the readers
// from the L2 tables (FromTable), the value-source setters (CompilePath once
// at capture, Set per attempt), and the writer that reproduces today's JSON
// object of the resolved parameters (ToCanonicalValue; ParametersDigest is
// 0.4.1's `parameters_digest`).
//
// Paths: FromTable, CompilePath and the writer run on configuration or
// rate-bounded paths (run capture, node preview). Per attempt the engine
// copies a captured struct (copy-assignment into a kept struct reuses its
// storage) and Sets the sourced paths: memory only, no name lookup (C6) except
// a map entry's key; a value parsed from JSON allocates what it holds.
// Problems are typed (ValueProblem / PathProblem); text is the caller's."""

PRELUDE_HPP = r"""/// A list of at most N scalars held inline (a pose's components): copying it
/// never allocates.
template <class T, std::size_t N>
class InlineVector {
 public:
  constexpr InlineVector() = default;
  constexpr InlineVector(std::initializer_list<T> items) {
    for (const T &item : items)
      items_[size_++] = item;
  }
  [[nodiscard]] constexpr std::size_t size() const noexcept { return size_; }
  [[nodiscard]] constexpr bool empty() const noexcept { return size_ == 0U; }
  [[nodiscard]] static constexpr std::size_t capacity() noexcept { return N; }
  [[nodiscard]] constexpr const T &operator[](const std::size_t i) const noexcept { return items_[i]; }
  [[nodiscard]] constexpr T &operator[](const std::size_t i) noexcept { return items_[i]; }
  [[nodiscard]] constexpr const T *begin() const noexcept { return items_.data(); }
  [[nodiscard]] constexpr const T *end() const noexcept { return items_.data() + size_; }
  /// False when full (nothing is added).
  constexpr bool push_back(const T &item) noexcept {
    if (size_ == N)
      return false;
    items_[size_++] = item;
    return true;
  }
  constexpr void clear() noexcept { size_ = 0U; }
  friend constexpr bool operator==(const InlineVector &a, const InlineVector &b) noexcept {
    return std::equal(a.begin(), a.end(), b.begin(), b.end());
  }

 private:
  std::array<T, N> items_{};
  std::size_t size_{0U};
};

/// An optional member whose type contains itself (the interrupt grammar's
/// `not`): owned, copied deeply.
template <class T>
class Boxed {
 public:
  Boxed() = default;
  Boxed(const Boxed &other) : value_(other.value_ ? std::make_unique<T>(*other.value_) : nullptr) {}
  Boxed(Boxed &&) noexcept = default;
  Boxed &operator=(const Boxed &other) {
    if (this != &other)
      value_ = other.value_ ? std::make_unique<T>(*other.value_) : nullptr;
    return *this;
  }
  Boxed &operator=(Boxed &&) noexcept = default;
  ~Boxed() = default;
  [[nodiscard]] bool has_value() const noexcept { return value_ != nullptr; }
  explicit operator bool() const noexcept { return has_value(); }
  [[nodiscard]] const T &operator*() const noexcept { return *value_; }
  [[nodiscard]] T &operator*() noexcept { return *value_; }
  const T *operator->() const noexcept { return value_.get(); }
  T *operator->() noexcept { return value_.get(); }
  T &emplace() {
    value_ = std::make_unique<T>();
    return *value_;
  }
  void reset() noexcept { value_.reset(); }
  friend bool operator==(const Boxed &a, const Boxed &b) {
    return a.has_value() == b.has_value() && (!a.has_value() || *a == *b);
  }

 private:
  std::unique_ptr<T> value_;
};

/// A JSON object of author-named members (`json_map`): its entries (each
/// `{name, value}`), in key order.
template <class Entry>
struct Map {
  std::vector<Entry> entries;
  friend bool operator==(const Map &, const Map &) = default;
};

/// Why a value could not be read or set (typed; text is the caller's).
enum class ValueProblem : std::uint8_t {
  /// The JSON kind is not the member's (or null where null is not allowed).
  kWrongType,
  /// An object member the type does not declare.
  kUnknownMember,
  /// A required member is absent.
  kMissingMember,
  /// A text that names no enum value, or a union tag that names no arm.
  kUnknownChoice,
  /// A number for an integer member that is not integral.
  kNotIntegral,
  /// An integer outside its member's range.
  kOutOfRange,
  /// A list longer than its capacity (C3).
  kCapacityExceeded,
  /// A second present member of an exclusive group (catalog
  /// `mutually_exclusive` / `exactly_one`; `member` names it; OD-499 P8).
  kExclusiveMembers,
  /// The path names no value: an absent member before the last step, an
  /// index past the list, a member the held union arm does not have
  /// (attempt_inputs.cpp Replaced: nullopt).
  kNoValueAtPath,
};
struct Problem {
  ValueProblem code;
  /// The member's JSON name where it is known.
  std::string_view member;
};
using Result = std::optional<Problem>;

/// Why a value path does not compile (CompilePath).
enum class PathProblem : std::uint8_t {
  /// Empty, or its first step is not one of the kind's parameters.
  kNotAParameter,
  /// A name that is no member of the value it steps into.
  kNoSuchMember,
  /// An index into a value that is not a list (or a name into a list).
  kNotAList,
  /// A step into a value that has no members (a scalar, text or choice).
  kNotAnObject,
};

/// One step of a value path (deployment::ValuePathSegment's form).
using PathSegment = std::variant<std::string, std::size_t>;

/// A compiled step: a member (a table's field index; in a union, the union's
/// member id), a list index, or a map entry's key.
struct PathStep {
  enum class Kind : std::uint8_t { kMember, kIndex, kEntry };
  Kind kind{Kind::kMember};
  std::uint16_t member{0U};
  std::size_t index{0U};
  std::string entry;
  friend bool operator==(const PathStep &, const PathStep &) = default;
};

/// A value source's destination, compiled once (at capture).
struct ParameterPath {
  NodeParameters kind{NodeParameters::NONE};
  std::vector<PathStep> steps;
  friend bool operator==(const ParameterPath &, const ParameterPath &) = default;
};

/// One catalog parameter of a kind: the member of the same index.
struct ParameterInfo {
  std::string_view id;
  bool required;
  bool has_default;
};"""

API_HPP = r"""/// The node kind of a catalog node_id (configuration path); nullopt for a
/// node_id this build's catalog does not have.
[[nodiscard]] std::optional<NodeParameters> KindOf(std::string_view node_id) noexcept;
[[nodiscard]] std::string_view NodeIdOf(NodeParameters kind) noexcept;

/// The kind's catalog parameters, in catalog order: parameter i is the
/// kind struct's member i.
[[nodiscard]] std::span<const ParameterInfo> ParametersOf(NodeParameters kind) noexcept;
/// Whether parameter i of the held kind has a value (a literal, a default or
/// a source).
[[nodiscard]] bool Present(const Parameters &parameters, std::size_t parameter) noexcept;

/// Parameter i's value in today's JSON form (ToCanonicalValue's member), or
/// nullopt when absent. Cold: the engine checks a sourced parameter with it.
[[nodiscard]] std::optional<CanonicalValue> MemberValue(const Parameters &parameters, std::size_t parameter);
/// Parameter i's text when it is a text parameter (a key parameter the node
/// reads, `blackboard.reads[].key_parameter`) and present; else null. No copy.
[[nodiscard]] const std::string *MemberText(const Parameters &parameters, std::size_t parameter);

/// The kind's catalog defaults (a value-initialized kind struct).
[[nodiscard]] Parameters Defaults(NodeParameters kind);
/// The catalog defaults, then every parameter the L2 table carries
/// (`table`: ProgramNode::parameters() of a verified buffer, the arm
/// ProgramNode::parameters_type() names).
[[nodiscard]] Parameters FromTable(NodeParameters kind, const void *table);
/// The catalog defaults, then every member of `object` (a node's authored
/// `parameters` JSON); a Program value arm by its JSON kind.
[[nodiscard]] Result FromCanonicalValue(NodeParameters kind, const CanonicalValue &object, Parameters &out);
/// The exclusive member groups of every value the parameters hold (catalog
/// `mutually_exclusive` / `exactly_one`: at most one present; OD-499 P8, C7):
/// FromCanonicalValue checks them; a caller of FromTable checks them here.
[[nodiscard]] Result CheckGroups(const Parameters &parameters);

/// Today's JSON object of the resolved parameters (members as the catalog
/// names them; present members only; Program values bare).
[[nodiscard]] CanonicalValue ToCanonicalValue(const Parameters &parameters);
/// Its RFC 8785 bytes.
[[nodiscard]] std::string CanonicalJson(const Parameters &parameters);
/// `parameters_digest` (node_preview.cpp): sha256 of CanonicalJson.
[[nodiscard]] std::string ParametersDigest(const Parameters &parameters);

/// A value path of the kind (a value source's key, parsed), compiled to
/// member indices. Configuration path.
[[nodiscard]] std::variant<ParameterPath, PathProblem> CompilePath(NodeParameters kind,
                                                                  std::span<const PathSegment> segments);
/// Sets the value at `path` (attempt_inputs.cpp `Replaced`: every step but
/// the last names a present value; the last may add an absent member or map
/// entry). `value_type`: the source's declared Program value type, which
/// picks a Program value's arm (ProgramValue destinations); otherwise unused.
/// On a problem `parameters` is unchanged.
[[nodiscard]] Result Set(Parameters &parameters, const ParameterPath &path, const CanonicalValue &value,
                         std::optional<ProgramValueType> value_type = std::nullopt);"""

PRELUDE_CPP_DECLS = r"""using Object = CanonicalValue::Object;

/// What a value is parsed for: the declared Program value type (only the
/// destination's own Program value uses it) and the list capacity (0 = none).
struct Leaf {
  std::optional<ProgramValueType> hint;
  std::size_t capacity{0U};
};

template <class T>
struct Tag {};

[[nodiscard]] Result NoValue() { return Problem{ValueProblem::kNoValueAtPath, {}}; }
[[nodiscard]] Result At(Problem problem, const std::string_view member) {
  if (problem.member.empty())
    problem.member = member;
  return problem;
}

template <class T, std::size_t N>
void Append(InlineVector<T, N> &list, const T &item) {
  static_cast<void>(list.push_back(item));  // a verified buffer holds at most N
}
template <class T>
void Append(std::vector<T> &list, const T &item) {
  list.push_back(item);
}

CanonicalValue WriteValue(const bool v) { return CanonicalValue(v); }
CanonicalValue WriteValue(const double v) { return CanonicalValue(v); }
CanonicalValue WriteValue(const std::int64_t v) { return CanonicalValue(static_cast<double>(v)); }
CanonicalValue WriteValue(const std::uint64_t v) { return CanonicalValue(static_cast<double>(v)); }
CanonicalValue WriteValue(const std::string &v) { return CanonicalValue(v); }

Result ParseValue(const CanonicalValue &json, bool &out, const Leaf &) {
  if (!json.is_bool())
    return Problem{ValueProblem::kWrongType, {}};
  out = json.as_bool();
  return std::nullopt;
}
Result ParseValue(const CanonicalValue &json, double &out, const Leaf &) {
  if (!json.is_number())
    return Problem{ValueProblem::kWrongType, {}};
  out = json.as_number();
  return std::nullopt;
}
Result ParseValue(const CanonicalValue &json, std::int64_t &out, const Leaf &) {
  if (!json.is_number())
    return Problem{ValueProblem::kWrongType, {}};
  const double number = json.as_number();
  if (std::trunc(number) != number)
    return Problem{ValueProblem::kNotIntegral, {}};
  if (number < -9223372036854775808.0 || number >= 9223372036854775808.0)
    return Problem{ValueProblem::kOutOfRange, {}};
  out = static_cast<std::int64_t>(number);
  return std::nullopt;
}
Result ParseValue(const CanonicalValue &json, std::uint64_t &out, const Leaf &) {
  if (!json.is_number())
    return Problem{ValueProblem::kWrongType, {}};
  const double number = json.as_number();
  if (std::trunc(number) != number)
    return Problem{ValueProblem::kNotIntegral, {}};
  if (number < 0.0 || number >= 18446744073709551616.0)
    return Problem{ValueProblem::kOutOfRange, {}};
  out = static_cast<std::uint64_t>(number);
  return std::nullopt;
}
Result ParseValue(const CanonicalValue &json, std::string &out, const Leaf &) {
  if (!json.is_string())
    return Problem{ValueProblem::kWrongType, {}};
  out = json.as_string();
  return std::nullopt;
}"""

PRELUDE_CPP_TEMPLATES = r"""// --- containers and presence (after the generated declarations: the element
// overloads are visible here)

template <class T, std::size_t N>
CanonicalValue WriteValue(const InlineVector<T, N> &list) {
  CanonicalValue::Array items;
  items.reserve(list.size());
  for (const T &item : list)
    items.push_back(WriteValue(item));
  return CanonicalValue(std::move(items));
}
template <class T>
CanonicalValue WriteValue(const std::vector<T> &list) {
  CanonicalValue::Array items;
  items.reserve(list.size());
  for (const T &item : list)
    items.push_back(WriteValue(item));
  return CanonicalValue(std::move(items));
}
template <class Entry>
CanonicalValue WriteValue(const Map<Entry> &map) {
  Object members;
  members.reserve(map.entries.size());
  for (const Entry &entry : map.entries)
    members.emplace_back(entry.name, WriteValue(entry.value));
  return CanonicalValue(std::move(members));
}
template <class T>
CanonicalValue WriteValue(const Boxed<T> &value) {
  return WriteValue(*value);
}

template <class T, std::size_t N>
Result ParseValue(const CanonicalValue &json, InlineVector<T, N> &out, const Leaf &leaf) {
  if (!json.is_array())
    return Problem{ValueProblem::kWrongType, {}};
  const auto &items = json.as_array();
  if (items.size() > N || (leaf.capacity != 0U && items.size() > leaf.capacity))
    return Problem{ValueProblem::kCapacityExceeded, {}};
  out.clear();
  for (const auto &item : items) {
    T value{};
    if (auto r = ParseValue(item, value, Leaf{}))
      return r;
    static_cast<void>(out.push_back(value));
  }
  return std::nullopt;
}
template <class T>
Result ParseValue(const CanonicalValue &json, std::vector<T> &out, const Leaf &leaf) {
  if (!json.is_array())
    return Problem{ValueProblem::kWrongType, {}};
  const auto &items = json.as_array();
  if (leaf.capacity != 0U && items.size() > leaf.capacity)
    return Problem{ValueProblem::kCapacityExceeded, {}};
  out.clear();
  out.reserve(items.size());
  for (const auto &item : items)
    if (auto r = ParseValue(item, out.emplace_back(), Leaf{}))
      return r;
  return std::nullopt;
}
template <class Entry>
Result ParseValue(const CanonicalValue &json, Map<Entry> &out, const Leaf &leaf) {
  if (!json.is_object())
    return Problem{ValueProblem::kWrongType, {}};
  const auto &members = json.as_object();
  if (leaf.capacity != 0U && members.size() > leaf.capacity)
    return Problem{ValueProblem::kCapacityExceeded, {}};
  out.entries.clear();
  out.entries.reserve(members.size());
  for (const auto &[name, value] : members) {
    Entry &entry = out.entries.emplace_back();
    entry.name = name;
    if (auto r = ParseValue(value, entry.value, Leaf{}))
      return r;
  }
  std::sort(out.entries.begin(), out.entries.end(),
            [](const Entry &a, const Entry &b) { return a.name < b.name; });
  return std::nullopt;
}
template <class T>
Result ParseValue(const CanonicalValue &json, Boxed<T> &out, const Leaf &leaf) {
  return ParseValue(json, out.emplace(), leaf);
}

// --- Set: walk the compiled steps; the last one takes the value.

/// A step into a value without members or entries (scalar, text, choice, a
/// bare table): the path names no value.
template <class X>
Result Descend(X &, const PathStep *, std::size_t, const CanonicalValue &, const Leaf &) {
  return NoValue();
}
template <class T, std::size_t N>
Result Descend(InlineVector<T, N> &list, const PathStep *s, const std::size_t n, const CanonicalValue &value,
               const Leaf &leaf);
template <class T>
Result Descend(std::vector<T> &list, const PathStep *s, std::size_t n, const CanonicalValue &value,
               const Leaf &leaf);
template <class Entry>
Result Descend(Map<Entry> &map, const PathStep *s, std::size_t n, const CanonicalValue &value, const Leaf &leaf);

template <class X>
Result SetSlot(X &slot, const PathStep *s, const std::size_t n, const CanonicalValue &value, const Leaf &leaf) {
  if (n == 0U) {
    X parsed{};
    if (auto r = ParseValue(value, parsed, leaf))
      return r;
    slot = std::move(parsed);
    return std::nullopt;
  }
  return Descend(slot, s, n, value, leaf);
}
template <class X>
Result SetSlot(std::optional<X> &slot, const PathStep *s, const std::size_t n, const CanonicalValue &value,
               const Leaf &leaf) {
  if (n == 0U) {
    X parsed{};
    if (auto r = ParseValue(value, parsed, leaf))
      return r;
    slot = std::move(parsed);
    return std::nullopt;
  }
  if (!slot.has_value())
    return NoValue();
  return Descend(*slot, s, n, value, leaf);
}
template <class X>
Result SetSlot(Boxed<X> &slot, const PathStep *s, const std::size_t n, const CanonicalValue &value,
               const Leaf &leaf) {
  if (n == 0U) {
    Boxed<X> parsed;
    if (auto r = ParseValue(value, parsed.emplace(), leaf))
      return r;
    slot = std::move(parsed);
    return std::nullopt;
  }
  if (!slot.has_value())
    return NoValue();
  return Descend(*slot, s, n, value, leaf);
}

template <class T, std::size_t N>
Result Descend(InlineVector<T, N> &list, const PathStep *s, const std::size_t n, const CanonicalValue &value,
               const Leaf &leaf) {
  if (s->kind != PathStep::Kind::kIndex || s->index >= list.size())
    return NoValue();
  return SetSlot(list[s->index], s + 1, n - 1U, value, Leaf{leaf.hint, 0U});
}
template <class T>
Result Descend(std::vector<T> &list, const PathStep *s, const std::size_t n, const CanonicalValue &value,
               const Leaf &leaf) {
  if (s->kind != PathStep::Kind::kIndex || s->index >= list.size())
    return NoValue();
  return SetSlot(list[s->index], s + 1, n - 1U, value, Leaf{leaf.hint, 0U});
}
template <class Entry>
Result Descend(Map<Entry> &map, const PathStep *s, const std::size_t n, const CanonicalValue &value,
               const Leaf &leaf) {
  if (s->kind != PathStep::Kind::kEntry)
    return NoValue();
  const auto at = std::lower_bound(map.entries.begin(), map.entries.end(), s->entry,
                                   [](const Entry &entry, const std::string &name) { return entry.name < name; });
  if (at != map.entries.end() && at->name == s->entry)
    return SetSlot(at->value, s + 1, n - 1U, value, Leaf{leaf.hint, 0U});
  if (n != 1U)
    return NoValue();
  // The last step may add an absent entry (Replaced).
  Entry entry{};
  entry.name = s->entry;
  if (auto r = ParseValue(value, entry.value, Leaf{leaf.hint, 0U}))
    return r;
  map.entries.insert(at, std::move(entry));
  return std::nullopt;
}

// --- CompilePath: the static walk over the types.

/// A value without members or entries: the path must end here.
template <class X>
std::optional<PathProblem> CompileAt(Tag<X>, const std::span<const PathSegment> segments, const std::size_t i,
                                     std::vector<PathStep> &) {
  if (i == segments.size())
    return std::nullopt;
  return std::holds_alternative<std::string>(segments[i]) ? PathProblem::kNotAnObject : PathProblem::kNotAList;
}
template <class X>
std::optional<PathProblem> CompileAt(Tag<std::optional<X>>, const std::span<const PathSegment> segments,
                                     const std::size_t i, std::vector<PathStep> &steps) {
  return CompileAt(Tag<X>{}, segments, i, steps);
}
template <class X>
std::optional<PathProblem> CompileAt(Tag<Boxed<X>>, const std::span<const PathSegment> segments,
                                     const std::size_t i, std::vector<PathStep> &steps) {
  return CompileAt(Tag<X>{}, segments, i, steps);
}
template <class T>
std::optional<PathProblem> CompileList(const std::span<const PathSegment> segments, const std::size_t i,
                                       std::vector<PathStep> &steps) {
  if (i == segments.size())
    return std::nullopt;
  const auto *index = std::get_if<std::size_t>(&segments[i]);
  if (index == nullptr)
    return PathProblem::kNotAnObject;
  steps.push_back(PathStep{PathStep::Kind::kIndex, 0U, *index, {}});
  return CompileAt(Tag<T>{}, segments, i + 1U, steps);
}
template <class T, std::size_t N>
std::optional<PathProblem> CompileAt(Tag<InlineVector<T, N>>, const std::span<const PathSegment> segments,
                                     const std::size_t i, std::vector<PathStep> &steps) {
  return CompileList<T>(segments, i, steps);
}
template <class T>
std::optional<PathProblem> CompileAt(Tag<std::vector<T>>, const std::span<const PathSegment> segments,
                                     const std::size_t i, std::vector<PathStep> &steps) {
  return CompileList<T>(segments, i, steps);
}
template <class Entry>
std::optional<PathProblem> CompileAt(Tag<Map<Entry>>, const std::span<const PathSegment> segments,
                                     const std::size_t i, std::vector<PathStep> &steps) {
  if (i == segments.size())
    return std::nullopt;
  const auto *name = std::get_if<std::string>(&segments[i]);
  if (name == nullptr)
    return PathProblem::kNotAList;
  steps.push_back(PathStep{PathStep::Kind::kEntry, 0U, 0U, *name});
  return CompileAt(Tag<decltype(Entry::value)>{}, segments, i + 1U, steps);
}"""
