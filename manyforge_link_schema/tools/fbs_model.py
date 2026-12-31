"""A reader for the FlatBuffers schema subset the link schemas use.

It reads the declarations, field ids, defaults and attributes that
generate_link_schema.py needs; flatc remains the authority on validity (the
build runs flatc on the same files). Supported: include, namespace, attribute,
enum, union (with aliased values and attributes), table, struct, root_type,
file_identifier, `//` and `///` comments.

A struct (OD-470 (bp) 145: fixed-size entries filled in place) holds scalar
and enum fields only, without defaults or attributes other than `json`, and
is used only as a vector element (`[S]`); it is kept in `Schema.tables` with
`struct` set, and `Schema.kind` names it "struct".

Explicit field ids are unsupported. A deprecated table field reserves
its original wire slots but has no accessor, JSON member or view.
"""

from __future__ import annotations

import re
from dataclasses import dataclass, field
from pathlib import Path

# flatc built-ins the generator handles; every other attribute is declared.
BUILTIN_ATTRIBUTES = {"required", "key"}
# flatc built-ins refused: the evolution of a released schema goes through
# regen.py's conform check, and the generator does not model them.
REFUSED_ATTRIBUTES = {"id"}

SCALARS = {
    "bool": "bool", "byte": "std::int8_t", "ubyte": "std::uint8_t", "short": "std::int16_t",
    "ushort": "std::uint16_t", "int": "std::int32_t", "uint": "std::uint32_t",
    "long": "std::int64_t", "ulong": "std::uint64_t", "float": "float", "double": "double",
    "int8": "std::int8_t", "uint8": "std::uint8_t", "int16": "std::int16_t",
    "uint16": "std::uint16_t", "int32": "std::int32_t", "uint32": "std::uint32_t",
    "int64": "std::int64_t", "uint64": "std::uint64_t", "float32": "float", "float64": "double",
}
SCALAR_BYTES = {name: {"bool": 1, "std::int8_t": 1, "std::uint8_t": 1, "std::int16_t": 2, "std::uint16_t": 2,
                       "std::int32_t": 4, "std::uint32_t": 4, "float": 4, "std::int64_t": 8,
                       "std::uint64_t": 8, "double": 8}[cpp] for name, cpp in SCALARS.items()}


class SchemaError(Exception):
    pass


@dataclass
class EnumValue:
    name: str
    value: int
    attrs: dict[str, str]
    table: str | None = None  # unions: the value's table

    @property
    def json(self) -> str:
        """The JSON name: `json`, else the name without a trailing `_` (the
        schemas escape C++ keywords that way, e.g. `none_`; the JSON keeps the
        plain name)."""
        if "json" in self.attrs:
            return self.attrs["json"]
        return self.name[:-1] if self.name.endswith("_") and len(self.name) > 1 else self.name


@dataclass
class Enum:
    name: str
    underlying: str
    values: list[EnumValue]
    is_union: bool
    file: str
    attrs: dict[str, str] = field(default_factory=dict)


@dataclass
class Field:
    name: str
    type: str  # scalar name, "string", or a declared name
    vector: bool
    default: str | None  # literal text, "null" for an optional scalar
    attrs: dict[str, str]
    slot: int = 0

    @property
    def json(self) -> str:
        return self.attrs.get("json", self.name)


@dataclass
class Table:
    name: str
    fields: list[Field]
    attrs: dict[str, str]
    file: str
    struct: bool = False
    wire_slots: int = 0


@dataclass
class StructLayout:
    """A struct's FlatBuffers layout: each field at its own alignment, the
    size padded to the largest (flatc's)."""
    size: int
    align: int
    offsets: list[int]


@dataclass
class Schema:
    descriptions: dict[str, str] = field(default_factory=dict)
    enums: dict[str, Enum] = field(default_factory=dict)
    tables: dict[str, Table] = field(default_factory=dict)
    roots: dict[str, tuple[str, str]] = field(default_factory=dict)  # file -> (root, ident)
    order: list[str] = field(default_factory=list)  # declaration order of every name
    files: list[str] = field(default_factory=list)  # parse order (includes first)
    includes: dict[str, list[str]] = field(default_factory=dict)
    attributes: set[str] = field(default_factory=set)  # declared with `attribute`
    used: list[tuple[str, str]] = field(default_factory=list)  # (attribute, where)

    def kind(self, name: str) -> str:
        if name in SCALARS:
            return "scalar"
        if name == "string":
            return "string"
        if name in self.tables:
            return "struct" if self.tables[name].struct else "table"
        if name in self.enums:
            return "union" if self.enums[name].is_union else "enum"
        raise SchemaError(f"unknown type {name}")

    def capacity(self, f: "Field", attr: str = "capacity") -> int | str | None:
        """A field's `capacity` (or `value_bytes`): None when absent; an int
        (a number, or a common.fbs TextCapacity name: identity, text,
        message); or the name of a common.fbs RuntimeCapacity value
        (`runtime:<name>`), a bound known only at configuration (OD-491)."""
        text = f.attrs.get(attr)
        if text is None:
            return None
        if text.isdigit():
            return int(text)
        if text.startswith("runtime:"):
            name = text[len("runtime:"):]
            runtime = self.enums.get("RuntimeCapacity")
            if runtime is None or name not in {v.name for v in runtime.values}:
                raise SchemaError(f"{f.name}: {attr} {text!r}: no RuntimeCapacity value {name!r}")
            return name
        named = self.enums.get("TextCapacity")
        value = next((v.value for v in named.values if v.name == text), None) if named else None
        if value is None:
            raise SchemaError(f"{f.name}: {attr} {text!r} is a number, a TextCapacity name or runtime:<name>")
        return value

    def scalar_bytes(self, name: str) -> int:
        """The bytes of a scalar or enum (its underlying type)."""
        if name in self.enums:
            name = self.enums[name].underlying
        return SCALAR_BYTES[name]

    def layout(self, name: str) -> StructLayout:
        offsets, at, align = [], 0, 1
        for f in self.tables[name].fields:
            size = self.scalar_bytes(f.type)
            at = (at + size - 1) // size * size
            offsets.append(at)
            at += size
            align = max(align, size)
        return StructLayout((at + align - 1) // align * align, align, offsets)


PUBLIC_DOC = "/// @public "
TOKEN = re.compile(r'\s*(?:(///[^\n]*)|(//[^\n]*)|("(?:[^"\\]|\\.)*")|([A-Za-z_][A-Za-z0-9_.]*)|'
                   r'(-?[0-9][0-9.eE+-]*)|(\S))', re.S)


def tokenize(text: str) -> list[str]:
    out = []
    pos = 0
    while pos < len(text):
        if text[pos:].strip() == "":
            break
        m = TOKEN.match(text, pos)
        if m is None or m.end() == pos:
            raise SchemaError(f"cannot read near {text[pos:pos + 40]!r}")
        pos = m.end()
        # Only explicitly public documentation belongs in REST and MCP.
        # Ordinary /// blocks also contain internal implementation notes.
        if m.group(1) and m.group(1).startswith(PUBLIC_DOC):
            out.append(m.group(1))
        if m.group(1) or m.group(2):
            continue
        tok = next(g for g in m.groups()[2:] if g is not None)
        out.append(tok)
    return out


class _Parser:
    def __init__(self, tokens: list[str], file: str, schema: Schema):
        self.t = tokens
        self.i = 0
        self.file = file
        self.s = schema

    def peek(self) -> str | None:
        return self.t[self.i] if self.i < len(self.t) else None

    def next(self) -> str:
        tok = self.peek()
        if tok is None:
            raise SchemaError(f"{self.file}: unexpected end")
        self.i += 1
        return tok

    def expect(self, tok: str) -> None:
        got = self.next()
        if got != tok:
            raise SchemaError(f"{self.file}: expected {tok!r}, got {got!r}")

    def attrs(self, where: str, *, table_field: bool = False) -> dict[str, str]:
        out: dict[str, str] = {}
        if self.peek() != "(":
            return out
        self.next()
        while self.peek() != ")":
            key = self.next()
            value = "true"
            if self.peek() == ":":
                self.next()
                value = self.next()
                if value.startswith('"'):
                    value = bytes(value[1:-1], "utf-8").decode("unicode_escape")
            if key == "deprecated":
                if not table_field or value != "true":
                    raise SchemaError(f"{where}: deprecated applies to table fields only")
            else:
                self.s.used.append((key, f"{self.file}: {where}"))
            out[key] = value
            if self.peek() == ",":
                self.next()
        self.expect(")")
        return out

    def description(self) -> str:
        lines = []
        while (token := self.peek()) and token.startswith(PUBLIC_DOC):
            lines.append(self.next().removeprefix(PUBLIC_DOC).strip())
        return " ".join(lines)

    def parse(self) -> list[str]:
        includes = []
        while self.peek() is not None:
            description = self.description()
            if description:
                if self.peek() not in ("enum", "union", "table", "struct") or self.i + 1 >= len(self.t):
                    raise SchemaError(f"{self.file}: public description must precede a declaration")
                self.s.descriptions[self.t[self.i + 1]] = description
            tok = self.next()
            if tok == "include":
                includes.append(self.next()[1:-1])
                self.expect(";")
            elif tok in ("namespace", "attribute", "root_type", "file_identifier"):
                value = self.next()
                self.expect(";")
                if tok == "attribute":
                    self.s.attributes.add(value[1:-1])
                elif tok == "root_type":
                    self.s.roots.setdefault(self.file, ("", ""))
                    self.s.roots[self.file] = (value, self.s.roots[self.file][1])
                elif tok == "file_identifier":
                    self.s.roots.setdefault(self.file, ("", ""))
                    self.s.roots[self.file] = (self.s.roots[self.file][0], value[1:-1])
            elif tok in ("enum", "union"):
                self.enum(tok == "union")
            elif tok in ("table", "struct"):
                self.table(tok == "struct")
            else:
                raise SchemaError(f"{self.file}: unsupported declaration {tok!r}")
        return includes

    def enum(self, is_union: bool) -> None:
        name = self.next()
        underlying = "ubyte"
        if not is_union:
            self.expect(":")
            underlying = self.next()
        attrs = self.attrs(name)
        self.expect("{")
        values = [EnumValue("NONE", 0, {})] if is_union else []
        nxt = 1 if is_union else 0
        while self.peek() != "}":
            vname = self.next()
            table = None
            if is_union:
                table = vname
                if self.peek() == ":":
                    self.next()
                    table = self.next()
            if self.peek() == "=":
                self.next()
                nxt = int(self.next())
            vattrs = self.attrs(f"{name}.{vname}")
            values.append(EnumValue(vname, nxt, vattrs, table))
            nxt += 1
            if self.peek() == ",":
                self.next()
        self.expect("}")
        self._declare(name)
        self.s.enums[name] = Enum(name, underlying, values, is_union, self.file, attrs)

    def table(self, struct: bool) -> None:
        name = self.next()
        attrs = self.attrs(name)
        if struct and attrs:
            raise SchemaError(f"{self.file}: struct {name} takes no attributes")
        self.expect("{")
        fields = []
        while self.peek() != "}":
            description = self.description()
            fname = self.next()
            if description:
                self.s.descriptions[f"{name}.{fname}"] = description
            self.expect(":")
            vector = False
            if self.peek() == "[":
                self.next()
                ftype = self.next()
                self.expect("]")
                vector = True
            else:
                ftype = self.next()
            default = None
            if self.peek() == "=":
                self.next()
                default = self.next()
            fattrs = self.attrs(f"{name}.{fname}", table_field=not struct)
            self.expect(";")
            if struct and (vector or default is not None or set(fattrs) - {"json"}):
                raise SchemaError(f"{self.file}: {name}.{fname}: a struct field is a scalar or enum, "
                                  "without default or attributes other than `json`")
            fields.append(Field(fname, ftype, vector, default, fattrs))
        self.expect("}")
        self._declare(name)
        self.s.tables[name] = Table(name, fields, attrs, self.file, struct)

    def _declare(self, name: str) -> None:
        if name in self.s.tables or name in self.s.enums:
            raise SchemaError(f"{self.file}: {name} declared twice")
        self.s.order.append(name)


def load(paths: list[Path]) -> Schema:
    """Reads every file and its includes (each once, includes first)."""
    schema = Schema()
    seen: set[Path] = set()

    def read(path: Path) -> None:
        path = path.resolve()
        if path in seen:
            return
        seen.add(path)
        parser = _Parser(tokenize(path.read_text(encoding="utf-8")), path.name, schema)
        # Includes are declared at the top: read them before this file's types.
        includes = []
        while parser.peek() == "include":
            parser.next()
            includes.append(parser.next()[1:-1])
            parser.expect(";")
        for inc in includes:
            read(path.parent / inc)
        schema.includes[path.name] = includes
        rest = parser.parse()
        if rest:
            raise SchemaError(f"{path.name}: include after declarations")
        schema.files.append(path.name)

    for p in paths:
        read(p)
    for attribute, where in schema.used:
        if attribute in REFUSED_ATTRIBUTES:
            raise SchemaError(f"{where}: `{attribute}` is not supported (fields keep declaration "
                              "order; evolution goes through regen.py's conform check)")
        if attribute not in schema.attributes and attribute not in BUILTIN_ATTRIBUTES:
            raise SchemaError(f"{where}: unknown attribute `{attribute}` (declare it in common.fbs)")
    replies(schema)  # every `reply` names a value of its `reply_union`
    for t in schema.tables.values():
        for f in t.fields:
            f.slot = t.wire_slots
            t.wire_slots += 2 if f.type in schema.enums and schema.enums[f.type].is_union else 1
            if "deprecated" in f.attrs:
                if len(f.attrs) != 1:
                    raise SchemaError(f"{t.name}.{f.name}: deprecated must stand alone")
                schema.descriptions.pop(f"{t.name}.{f.name}", None)
            if t.struct and (f.type not in SCALARS and (f.type not in schema.enums or schema.enums[f.type].is_union)):
                raise SchemaError(f"{t.name}.{f.name}: a struct field is a scalar or enum")
            if f.type in schema.tables and schema.tables[f.type].struct and not f.vector:
                raise SchemaError(f"{t.name}.{f.name}: a struct is used only as a vector element")
        t.fields = [f for f in t.fields if "deprecated" not in f.attrs]
    # flatc still needs the definitions of types referenced only by retired
    # fields. Do not export empty models for those types in REST or bindings.
    active = {f.type for t in schema.tables.values() for f in t.fields}
    active.update(v.table for e in schema.enums.values() for v in e.values if v.table)
    active.update(root for root, _ in schema.roots.values())
    for name, table in list(schema.tables.items()):
        if table.wire_slots and not table.fields and name not in active:
            del schema.tables[name]
            schema.order.remove(name)
            schema.descriptions.pop(name, None)
    return schema


def replies(schema: Schema) -> dict[str, tuple[str, dict[str, list[str]]]]:
    """Request union -> (reply union, request value -> the reply values that
    answer it), for every union with `reply_union` (common.fbs `reply`): the
    values `reply` names, else the reply value of the same name; [] = no reply.
    Raises SchemaError when a name is not a value of the reply union."""
    out: dict[str, tuple[str, dict[str, list[str]]]] = {}
    for name, union in schema.enums.items():
        reply_union = union.attrs.get("reply_union")
        if reply_union is None:
            if any("reply" in v.attrs for v in union.values):
                raise SchemaError(f"{name}: `reply` without the union's `reply_union`")
            continue
        target = schema.enums.get(reply_union)
        if target is None or not target.is_union:
            raise SchemaError(f"{name}: reply_union {reply_union} is no union")
        names = {v.name for v in target.values[1:]}
        rows: dict[str, list[str]] = {}
        for v in union.values[1:]:
            answers = v.attrs["reply"].split() if "reply" in v.attrs else [v.name]
            for answer in answers:
                if answer not in names:
                    raise SchemaError(f"{name}.{v.name}: reply {answer} is no value of {reply_union}")
            rows[v.name] = answers
        out[name] = (reply_union, rows)
    return out
