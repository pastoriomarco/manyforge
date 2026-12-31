#!/usr/bin/env python3
"""Generate the History payloads' closed shapes (OD-470 (bh) 117).

    python3 manyforge_link_schema/tools/generate_history_schema.py [--check]

Writes schema/manager_history_closed.fbs, a generated SCHEMA kept in the
repository (like node_parameters.fbs; regen.py --check fails CI when stale),
from:

- data/*.yaml (format `manyforge.history_closed_shapes.v1`): the closed shapes
  built from today's producers (per-definition alarm details and
  correlations, the activity facts, the operation journal rows, the
  node-attempt triggers, the model template arguments);
- data/error_details.yaml (format `manyforge.error_details.v1`, below): the
  one typed error model of every link (OD-516 (3.3), (3.4));
- schema/p4.fbs: the run events' facts, flattened as History stores them
  (RunEventActivityRecord, history_records.cpp:1212-1285 of 0.4.1).

Hard requirement (OD-470 (be) 107): every typed record encodes to exactly the
bytes History stores today, so stored v10 rows decode unchanged. The mapping
keeps each member's JSON type and presence as the producers write them:

- string -> string (an `enum` list -> a generated enum; `ref: <Enum>` -> that
  enum); integer -> long; unsigned -> ulong; number -> double; bool -> bool.
  An integer beyond 2^53 is decimal text in the JSON, as the view writes it.
- presence required / nullable / omittable -> the common.fbs presences;
  absent_or_null (sometimes left out, sometimes null) -> a json_bare wrapper
  table `HistNullable<T> { value:T (nullable) }`, the field omittable (absent:
  no wrapper; null: the wrapper without its value).
- object: `members` -> a table; `ref: <Table>` -> that table (`"<Table>
  (json_map)"` -> a json_map vector of it; a list -> a json_bare union of the
  tables); `shape: <name>` -> that shape's type; `values` -> a json_map of
  `HistEntry` rows (name -> value).
- array: `items` -> a vector of the item's type.
- `types: [bool, number]` -> a json_bare union of BoolValue / Float64Value.
- `one_of: {discriminator: D, variants}`: when every variant has `members`
  holding D, or is a `shape` whose members hold D, a union tagged by D
  (`json_tag`, D removed from the arm tables; such a shape is an arm only);
  otherwise a union chosen by the sibling member D (`json_discriminator`,
  `json_tag: ""`; `sibling:` prefixes name the enclosing payload's member),
  json_bare when a variant is a scalar (`type`) or JSON null (`type: "null"`:
  the field nullable). A discriminator that is no member (a template
  declaration) gives a json_bare union chosen by JSON kind.
- Scalar union arms use the shared one-field tables (BoolValue, Int64Value,
  Float64Value, TextValue, TextListValue).

Member order (OD-650 (3)): a table's members, and a keyed union's arms (its
fallback arm where it is declared), come out in the order the data files
declare them (files in name order, so a keyed family stays in one file), never
sorted: a FlatBuffers
member's implicit id is its position, so a new member is appended to its
shape's `members` (the release conformance check, scripts/regen.py
step_link_schema_conform, fails an inserted one).

Generated names: `Hist` + CamelCase(shape name), nested parts appended.
Run-event facts: one table `HistRunEvent<Event>Facts` per P4RunEventFacts arm,
union `HistRunEventFacts` (json_bare, arm json = the event name). The
operation journal shapes (`journal_payload` and what it reaches) go to
operation_journal.fbs, which includes only shared.fbs (execution_reply.fbs
includes it). Alarm details and correlations: unions `HistAlarmDetails` and
`HistAlarmCorrelations` (json_discriminator on `definition_id`, arm json = the
definition id; the acknowledge-all row has no definition: its arm json "").

The error model (data/error_details.yaml, OD-516 (3.3)-(3.5), OD-511 (b)):

    schema_version: manyforge.error_details.v1
    reasons: [token, ...]   # ErrorReason, append-only: new tokens at the end
    codes:                  # every code that carries members or a reason
      <code>: {arm: <arm>, members: [name, ...], reasons: [token, ...], producers: [...], note: ...}
    arms:                   # one per concept (OD-520); a code fills only its `members`
      <arm>: {members: {...}, note: ...}

It goes to schema/error_details.fbs (includes only common.fbs; shared.fbs
includes it, so every link reaches the one error), with the hand-written
data/error_details.fbs.in (the error tables, ExternalText and the few tables
an arm refers to) copied verbatim after it:

- `enum ErrorReason : ushort`, the tokens in file order (the catalog CI keeps
  the order of the release baseline); each value's `error_codes` attribute
  lists the codes that allow it (the generated allowed set per wrapper);
- one table `ErrorDetails<Arm>` per arm (at most 64 members) and the empty
  table `ErrorDetailsNone`;
- `union ErrorDetails`: one arm per concept, its `json` the codes that
  carry it, space-separated (json_discriminator on the error's `code`:
  schema_json_reader.cpp and the Python runtime pick the arm whose list holds
  the code); `none` (json "") for every code without members. At most 255
  arms (a union's type is a ubyte).

Every live code is listed (OD-518 B2), with its producers; a code without
members and without reasons names no arm (the union's `none`). A member typed
as a second-level reason (`ref: ErrorReason`, OD-518 C-3) may list its own
allowed values in `reasons` (field attribute `error_reasons`).

Two arms with the same members, an arm no code names, a code that is not
snake_case, a reason neither a code nor a reason member allows, or a code
naming an unknown reason fail generation. The encoders check a table marked `error_shape` against these
sets (generate_link_schema.py).

Bounds (C3; OD-491 (157), (160)): a member's `capacity` (common.fbs: a number,
a TextCapacity name or `runtime:<RuntimeCapacity>`) becomes the field's
`capacity`; on an array, `capacity` is the element count and the items'
`capacity` the field's `string_capacity`; on `types`, the string arm's bytes
(a bounded box `HistTextValue<Capacity>`). A string without `capacity` stays
unbounded. absent_or_null strings get one wrapper per capacity
(`HistNullableString<Capacity>`).

Anything else fails generation (an unknown construct, a ref no schema
declares, a name clash). `--check` writes nothing and exits 1 when the output
is stale.
"""

from __future__ import annotations

import argparse
import re
import shutil
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import yaml

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

from fbs_model import Schema, load  # noqa: E402
from retired_fields import reserve_fields  # noqa: E402

PACKAGE = HERE.parent
SCHEMA_DIR = PACKAGE / "schema"
DATA_DIR = PACKAGE / "data"
OUT = SCHEMA_DIR / "manager_history_closed.fbs"
INCLUDES = ["manager_history_reports.fbs", "p4.fbs", "l1_values.fbs", "operation_journal.fbs"]
HEADER = ("// Generated by manyforge_link_schema/tools/generate_history_schema.py from\n"
          "// manyforge_link_schema/data/*.yaml and schema/p4.fbs. Do not edit.\n")

SCALARS = {"integer": "long", "unsigned": "ulong", "number": "double", "bool": "bool"}
BOXES = {"bool": "BoolValue", "integer": "Int64Value", "unsigned": "Int64Value",
         "number": "Float64Value", "string": "TextValue"}
# History's run-event flattening (history_records.cpp:1022 kMaximumEventFacts).
MAXIMUM_EVENT_FACTS = 29
RUN_EVENT_ADDED = ("program_run_id", "occurred_at_ns", "occurred_at_utc_ns")
CALLER_MOVED = ("request_key", "source_label")
ERRORS_DATA = DATA_DIR / "error_details.yaml"
ERRORS_SCHEMA = "manyforge.error_details.v1"
ERRORS_OUT = SCHEMA_DIR / "error_details.fbs"
ERRORS_INCLUDES = ["common.fbs"]
ERRORS_IN = DATA_DIR / "error_details.fbs.in"  # hand-written, copied verbatim
ERROR_UNION = "ErrorDetails"
ERROR_REASON = "ErrorReason"
MAXIMUM_ERROR_MEMBERS = 64  # OD-511 (b)
# OD-547 (2): a details list of at most this many entries stays whole on the
# carriers; a longer one, or one sized at run time, keeps its first item plus
# a total (lean_cut).
LEAN_WHOLE_ENTRIES = 4
MAXIMUM_UNION_ARMS = 255  # a union's type is a ubyte, 0 = NONE
# The last arm of the first release, 0.5.0. `none` follows it in the union.
LAST_ARM_BEFORE_NONE = "host_event"
MAXIMUM_REASONS = 0xFFFF  # ErrorReason : ushort
CODE = re.compile(r"[a-z][a-z0-9]*(?:_[a-z0-9]+)+")
JOURNAL_SHAPE = "journal_payload"
JOURNAL_OUT = SCHEMA_DIR / "operation_journal.fbs"
JOURNAL_INCLUDES = ["shared.fbs"]


class Unmapped(Exception):
    pass


def camel(text: str) -> str:
    return "".join(p[:1].upper() + p[1:] for p in re.split(r"[^A-Za-z0-9]+", text) if p)


KEYWORDS = set("""bool byte ubyte short ushort int uint long ulong float double string table
struct enum union include namespace attribute root_type file_identifier true false null
and or not default delete new class private public NONE""".split())


def ident(value: str) -> tuple[str, dict[str, str]]:
    """An enum value / field name and its `json` when the text is no identifier."""
    name = re.sub(r"[^A-Za-z0-9_]", "_", value) or "empty"
    if name[0].isdigit() or name in KEYWORDS:
        name = "v_" + name
    return name, ({} if name == value else {"json": value})


@dataclass
class FieldDecl:
    name: str
    type: str
    vector: bool = False
    default: str | None = None
    attrs: dict[str, str] = field(default_factory=dict)
    doc: list[str] = field(default_factory=list)


@dataclass
class TableDecl:
    name: str
    fields: list[FieldDecl]
    doc: list[str]
    attrs: dict[str, str] = field(default_factory=dict)


@dataclass
class UnionDecl:
    name: str
    arms: list[tuple[str, str, dict[str, str]]]
    doc: list[str]


@dataclass
class EnumDecl:
    name: str
    values: list[str]
    doc: list[str]
    underlying: str = "ubyte"
    value_attrs: dict[str, dict[str, str]] = field(default_factory=dict)  # value -> attributes


@dataclass
class Typed:
    """A member's FlatBuffers form."""
    type: str
    vector: bool = False
    kind: str = "table"  # scalar | string | enum | table | union
    attrs: dict[str, str] = field(default_factory=dict)  # json_tag, json_bare, json_map, ...
    null_arm: bool = False  # a variant is JSON null: the field takes nullable


class Generator:
    def __init__(self, existing: Schema, shapes: dict[str, dict]):
        self.existing = existing
        self.shapes = shapes
        self.decls: dict[str, TableDecl | UnionDecl | EnumDecl] = {}
        self.enum_names: dict[tuple[str, ...], str] = {}
        self.shape_types: dict[str, Typed] = {}

    # --- names --------------------------------------------------------------
    def new(self, name: str, where: str) -> str:
        if name in self.existing.tables or name in self.existing.enums:
            raise Unmapped(f"{where}: generated name {name} is declared in schema/")
        if name in self.decls:
            raise Unmapped(f"{where}: generated name {name} twice")
        return name

    def ref(self, name: str, where: str) -> Typed:
        if name in self.existing.tables or isinstance(self.decls.get(name), TableDecl):
            return Typed(name)
        if name in self.existing.enums:
            e = self.existing.enums[name]
            return Typed(name, kind="union" if e.is_union else "enum")
        if isinstance(self.decls.get(name), EnumDecl):  # ErrorReason (a second-level reason, OD-518 C-3)
            return Typed(name, kind="enum")
        raise Unmapped(f"{where}: ref {name} is declared nowhere in schema/")

    def enum(self, values: list[str], name: str, where: str) -> Typed:
        key = tuple(values)
        if key not in self.enum_names:
            self.decls[self.new(name, where)] = EnumDecl(name, list(values), [f"/// {where}."])
            self.enum_names[key] = name
        return Typed(self.enum_names[key], kind="enum")

    # --- members ------------------------------------------------------------
    def typed(self, spec: dict, name: str, where: str) -> Typed:
        if "shape" in spec:
            return self.shape(spec["shape"], where)
        if "types" in spec:
            # A member whose JSON kind varies (one arm per JSON kind, json_bare).
            kinds = list(spec["types"])
            json_kinds = {"bool": "bool", "integer": "number", "unsigned": "number",
                          "number": "number", "string": "string"}
            if any(k not in json_kinds for k in kinds) or \
                    len({json_kinds[k] for k in kinds}) != len(kinds):
                raise Unmapped(f"{where}: types {kinds} (one arm per JSON kind)")
            return self.box_union(kinds, name + "Value", where, spec.get("capacity"))
        if "one_of" in spec:
            return self.one_of(spec["one_of"], name, where)
        if "values" in spec:  # a map: name -> value
            value = self.typed(spec["values"], name + "Value", where + ".values")
            entry = self.new(name + "Entry", where)
            self.decls[entry] = TableDecl(entry, [
                FieldDecl("name", "string", attrs={"key": "true", "required": "true"}),
                self.field("value", value, "required", [])], [f"/// {where} entry."])
            return Typed(entry, vector=True, attrs={"json_map": "true"})
        t = spec.get("type")
        if "ref" in spec:
            r = spec["ref"]
            if isinstance(r, list):
                return self.table_union([self.ref(x, where).type for x in r], name, where)
            m = re.fullmatch(r"(\w+) \(json_map\)", r)
            if m:
                return Typed(self.ref(m.group(1), where).type, vector=True, attrs={"json_map": "true"})
            return self.ref(r, where)
        if t == "string":
            if "enum" in spec:
                return self.enum([str(v) for v in spec["enum"]], name, where)
            return Typed("string", kind="string")
        if t in SCALARS:
            return Typed(SCALARS[t], kind="scalar")
        if t == "array":
            item = self.typed(spec["items"], name + "Item", where + "[]")
            if item.vector or item.kind == "union":
                raise Unmapped(f"{where}: an array of {item.type} (vector or union items)")
            return Typed(item.type, vector=True, kind=item.kind)
        if t == "object" or "members" in spec:
            return self.table(spec.get("members") or {}, name, where)
        raise Unmapped(f"{where}: no mapping for {spec!r}")

    def field(self, json: str, t: Typed, presence: str, doc: list[str],
              bounds: dict[str, str] | None = None) -> FieldDecl:
        """`bounds`: the field's `capacity` / `string_capacity` (bounds())."""
        fname, attrs = ident(json)
        attrs = {**attrs, **t.attrs}
        scalar = t.kind in ("scalar", "enum") and not t.vector
        bounds = bounds or {}
        if presence == "absent_or_null":
            box = self.nullable_box(t, json, bounds.get("capacity"))
            return FieldDecl(fname, box, attrs={**{k: v for k, v in attrs.items() if k == "json"},
                                                "omittable": "true"}, doc=doc)
        if t.null_arm:
            if presence == "required":
                presence = "nullable"
            elif presence == "omittable":
                raise Unmapped(f"{json}: a JSON-null variant on an omittable member")
        default = None
        if presence == "required":
            if not scalar:
                attrs["required"] = "true"
        elif presence in ("nullable", "omittable"):
            attrs[presence] = "true"
            if scalar:
                default = "null"
        else:
            raise Unmapped(f"{json}: presence {presence}")
        return FieldDecl(fname, t.type, t.vector, default, {**attrs, **bounds}, doc)

    @staticmethod
    def bounds(spec: dict, t: Typed, where: str) -> dict[str, str]:
        """A member's `capacity` as field attributes: a string's bytes; an
        array's element count, its string items' bytes as `string_capacity`."""
        out: dict[str, str] = {}
        if "types" in spec:  # the string arm's own box carries it (box_union)
            return out
        if "capacity" in spec:
            if not t.vector and t.kind in ("scalar", "enum", "union", "table"):
                raise Unmapped(f"{where}: capacity on {t.type} (a string or an array only)")
            out["capacity"] = str(spec["capacity"])
        items = spec.get("items") or {}
        if "capacity" in items:
            if not t.vector or t.kind != "string":
                raise Unmapped(f"{where}: items capacity on an array of {t.type} (strings only)")
            out["string_capacity"] = str(items["capacity"])
        return out

    def nullable_box(self, t: Typed, json: str, capacity: str | None = None) -> str:
        if t.vector or t.kind == "union" or t.attrs:
            raise Unmapped(f"{json}: absent_or_null on {t.type}")
        if capacity is not None and t.kind != "string":
            raise Unmapped(f"{json}: capacity on an absent_or_null {t.type}")
        name = "HistNullable" + camel(t.type) + (camel(capacity) if capacity else "")
        if name not in self.decls:
            scalar = t.kind in ("scalar", "enum")
            bound = {"capacity": capacity} if capacity else {}
            self.decls[self.new(name, json)] = TableDecl(
                name, [FieldDecl("value", t.type, False, "null" if scalar else None,
                                 {"nullable": "true", **bound})],
                ["/// Three-state presence (absent, null, value; common.fbs json_bare): the",
                 "/// field omittable, this wrapper's value nullable."], {"json_bare": "true"})
        return name

    def table(self, members: dict, name: str, where: str, drop: str | None = None) -> Typed:
        if name in self.decls:
            raise Unmapped(f"{where}: {name} generated twice")
        self.new(name, where)
        self.decls[name] = TableDecl(name, [], [])  # placeholder (recursion)
        fields = []
        for json, spec in (members or {}).items():
            if json == drop:
                continue
            spec = spec or {}
            t = self.typed(spec, name + camel(json), f"{where}.{json}")
            doc = [f"/// {spec['note']}"] if spec.get("note") else []
            bounds = self.bounds(spec, t, f"{where}.{json}")
            if "reasons" in spec:  # the member's own allowed ErrorReason values (OD-518 C-3)
                if t.type != ERROR_REASON:
                    raise Unmapped(f"{where}.{json}: `reasons` on a member that is no {ERROR_REASON}")
                bounds = {**bounds, "error_reasons": " ".join(str(r) for r in spec["reasons"])}
            fields.append(self.field(json, t, spec.get("presence", "required"), doc, bounds))
        self.decls[name] = TableDecl(name, fields, [f"/// {where}."])
        return Typed(name)

    def shape(self, shape: str, where: str) -> Typed:
        if shape not in self.shape_types:
            spec = self.shapes.get(shape)
            if spec is None:
                raise Unmapped(f"{where}: shape {shape} is in no data file")
            self.shape_types[shape] = Typed("")  # guard against cycles
            name = "Hist" + camel(shape)
            if "one_of" in spec:
                t = self.one_of(spec["one_of"], name, shape)
            elif "members" in spec:
                t = self.table(spec.get("members") or {}, name, shape)
            else:  # a map (`values`), a ref, a scalar or an empty object
                t = self.typed(spec, name, shape)
            self.shape_types[shape] = t
        t = self.shape_types[shape]
        if "arm_only" in t.attrs:
            raise Unmapped(f"{where}: shape {shape} is a tagged arm of {t.attrs['arm_only']} only")
        if not t.type:
            raise Unmapped(f"{where}: shape {shape} is recursive (no `nesting` mapping)")
        return t

    def box(self, spec: dict, where: str) -> tuple[str, bool]:
        """A scalar variant's one-field table (a json_bare union arm)."""
        t = spec.get("type")
        if t == "null":
            return "", True
        if t == "array" and (spec.get("items") or {}).get("type") == "string":
            return "TextListValue", False
        if t in BOXES and t != "string":
            return self.scalar_box(t, where), False
        if t == "string":
            if "capacity" in spec and BOXES[t] not in self.existing.tables:
                return self.text_box(spec["capacity"], where), False
            return BOXES[t], False
        raise Unmapped(f"{where}: scalar variant {spec!r}")

    def box_union(self, kinds: list[str], name: str, where: str,
                  capacity: str | None = None) -> Typed:
        """`capacity`: the string arm's bytes, a bounded TextValue of its own
        (`HistTextValue<Capacity>`; shared.fbs TextValue is the Program value
        text, 1 MiB)."""
        arms = [(k + "_value", self.text_box(capacity, where) if k == "string" and capacity
                 else self.scalar_box(k, where), {"json": k}) for k in kinds]
        self.decls[self.new(name, where)] = UnionDecl(name, arms, [f"/// {where}: by JSON kind."])
        return Typed(name, kind="union", attrs={"json_bare": "true"})

    def scalar_box(self, kind: str, where: str) -> str:
        """The shared one-field table of a JSON kind (shared.fbs); below
        shared.fbs (error_details.fbs includes only common.fbs) an own copy
        `Hist<Box>` of the same shape."""
        name = BOXES[kind]
        if name in self.existing.tables:
            return name
        own = "Hist" + name
        if own not in self.decls:
            value = {"bool": "bool", "integer": "long", "unsigned": "long", "number": "double"}.get(kind)
            if value is None:
                raise Unmapped(f"{where}: a `{kind}` arm below shared.fbs needs a capacity")
            self.decls[self.new(own, where)] = TableDecl(own, [FieldDecl("value", value)], [
                f"/// shared.fbs {name}'s form, for the tables below shared.fbs."])
        return own

    def text_box(self, capacity: str, where: str) -> str:
        name = "HistTextValue" + camel(str(capacity))
        if name not in self.decls:
            self.decls[self.new(name, where)] = TableDecl(name, [FieldDecl(
                "value", "string", attrs={"required": "true", "capacity": str(capacity)})],
                ["/// A text arm of a by-JSON-kind union, bounded (TextValue's form)."])
        return name

    def table_union(self, tables: list[str], name: str, where: str) -> Typed:
        arms = [(camel(t)[:1].lower() + camel(t)[1:], t, {}) for t in tables]
        self.decls[self.new(name, where)] = UnionDecl(name, arms, [f"/// {where}: by members."])
        return Typed(name, kind="union", attrs={"json_bare": "true"})

    def one_of(self, spec: dict, name: str, where: str) -> Typed:
        disc = str(spec.get("discriminator", ""))
        variants: dict[str, dict] = spec["variants"]
        def holds(v: dict) -> bool:
            if "members" in v:
                return disc in v["members"]
            spec = self.shapes.get(v.get("shape", ""), {})
            return "one_of" not in spec and disc in (spec.get("members") or {})

        tagged = all(holds(v or {}) for v in variants.values())
        arms: list[tuple[str, str, dict[str, str]]] = []
        bare = False
        null_arm = False
        for token, v in variants.items():
            v = v or {}
            arm, attrs = ident(str(token))
            attrs = {"json": str(token)}
            if "members" in v:
                table = self.table(v["members"], name + camel(str(token)), f"{where}#{token}",
                                   drop=disc if tagged else None).type
            elif tagged:
                # A shape holding the tag: its table without D, the shape
                # reserved to this arm (shape() refuses it elsewhere).
                shape = v["shape"]
                if shape in self.shape_types:
                    raise Unmapped(f"{where}#{token}: shape {shape} is also used untagged")
                spec = self.shapes[shape]
                table = self.table(spec["members"], "Hist" + camel(shape), shape,
                                   drop=disc).type
                self.shape_types[shape] = Typed("", attrs={"arm_only": where})
            elif "shape" in v and "members" not in self.shapes.get(v["shape"], {}) and \
                    "one_of" not in self.shapes.get(v["shape"], {}) and \
                    self.shapes.get(v["shape"], {}).get("type") not in (None, "object"):
                # A scalar shape (program_value_<kind>): its one-field table.
                table, _ = self.box(self.shapes[v["shape"]], f"{where}#{token}")
                bare = True
            elif "shape" in v:
                t = self.shape(v["shape"], f"{where}#{token}")
                if t.kind != "table" or t.vector:
                    raise Unmapped(f"{where}#{token}: shape {v['shape']} is no table")
                table = t.type
            elif "ref" in v:
                table = self.ref(v["ref"], f"{where}#{token}").type
            else:
                table, is_null = self.box(v, f"{where}#{token}")
                bare = True
                if is_null:
                    null_arm = True
                    continue
            arms.append((arm, table, attrs))
        self.decls[self.new(name, where)] = UnionDecl(name, arms, [f"/// {where}."])
        if tagged:
            return Typed(name, kind="union", attrs={"json_tag": disc})
        member = disc.removeprefix("sibling:")
        if not re.fullmatch(r"[a-z_][a-z0-9_]*", member):  # no member names the arm
            return Typed(name, kind="union", attrs={"json_bare": "true"}, null_arm=null_arm)
        attrs = {"json_tag": "", "json_discriminator": member}
        if bare:
            attrs = {"json_bare": "true", "json_discriminator": member}
        return Typed(name, kind="union", attrs=attrs, null_arm=null_arm)

    # --- run events, flattened (history_records.cpp:1160-1171, 1212-1285) ---
    def run_events(self) -> None:
        union = self.existing.enums["P4RunEventFacts"]
        arms = []
        for v in union.values[1:]:
            members: list[FieldDecl] = []
            self.flatten(v.table, members, f"P4RunEventFacts.{v.name}")
            for f in members:
                if f.name in RUN_EVENT_ADDED:
                    raise Unmapped(f"{v.name}: fact {f.name} clashes with History's own member")
            if len(members) > MAXIMUM_EVENT_FACTS:
                raise Unmapped(f"{v.name}: {len(members)} facts, History keeps {MAXIMUM_EVENT_FACTS}")
            members += [FieldDecl("program_run_id", "ulong"),
                        FieldDecl("occurred_at_ns", "long", doc=[
                            "/// A number up to 2^53-1, decimal text beyond (history_records.cpp:1241-1248)."]),
                        FieldDecl("occurred_at_utc_ns", "long")]
            name = self.new("HistRunEvent" + camel(v.name) + "Facts", v.name)
            self.decls[name] = TableDecl(name, members, [
                f"/// The run event `{v.json}` as History stores it: p4.fbs {v.table}'s facts",
                "/// flattened (structured members as their canonical JSON text cut at 1 KiB,",
                "/// request_key/source_label only when not moved to `caller`), plus the run",
                "/// and its time (history_records.cpp:1212-1285)."])
            arms.append((v.name, name, {"json": v.json}))
        self.decls[self.new("HistRunEventFacts", "run events")] = UnionDecl(
            "HistRunEventFacts", arms, ["/// A run event's stored facts, by members (json_bare; the event",
                                        "/// name is the activity record's `subject`)."])

    def flatten(self, table: str, out: list[FieldDecl], where: str) -> None:
        for f in self.existing.tables[table].fields:
            kind = self.existing.kind(f.type)
            if "json_inline" in f.attrs:
                if kind != "table":
                    raise Unmapped(f"{where}.{f.name}: an inline union in run-event facts")
                self.flatten(f.type, out, f"{where}.{f.name}")
                continue
            attrs = {k: v for k, v in f.attrs.items() if k == "json"}
            presence = ("nullable" if "nullable" in f.attrs else
                        "omittable" if "omittable" in f.attrs else "required")
            if f.json in CALLER_MOVED:  # kept only when empty or not text
                presence = "omittable"
            if kind in ("scalar", "enum") and not f.vector:
                t = Typed(f.type, kind=kind)
            else:  # strings, and structured values as their canonical text
                t = Typed("string", kind="string")
            fd = self.field(f.json, t, presence, [])
            fd.attrs.update(attrs)
            out.append(fd)

    # --- the catalogs' unions ------------------------------------------------
    def keyed_union(self, prefix: str, union: str, doc: list[str], fallback: str | None = None,
                    keyless: str | None = None) -> None:
        """`keyless`: the shape whose rows have no key (a null discriminator):
        it is the fallback arm (json ""), at its declaration position."""
        arms = []
        keys = {s[len(prefix):]: s for s in self.shapes if s.startswith(prefix)}
        for key, shape in keys.items():
            t = self.shape(shape, shape)
            if t.kind != "table" or t.vector:
                raise Unmapped(f"{shape}: a keyed shape must be an object")
            if key == keyless:
                if fallback:
                    raise Unmapped(f"{union}: two fallback arms")
                # At its declaration position: a union value is its position.
                fallback = t.type
                arms.append(("fallback", t.type, {"json": ""}))
                continue
            arms.append((ident(key)[0], t.type, {"json": key}))
        if fallback and not any(arm[0] == "fallback" for arm in arms):
            arms.append(("fallback", fallback, {"json": ""}))
        self.decls[self.new(union, prefix)] = UnionDecl(union, arms, doc)

    def generate_errors(self, model: dict) -> None:
        """The one typed error model (data/error_details.yaml): ErrorReason, the
        arm tables and the union ErrorDetails, for schema/error_details.fbs."""
        where = ERRORS_DATA.name
        if model.get("schema_version") != ERRORS_SCHEMA:
            raise Unmapped(f"{where}: schema_version (expected {ERRORS_SCHEMA})")
        unknown = set(model) - {"schema_version", "reasons", "codes", "arms"}
        if unknown:
            raise Unmapped(f"{where}: unknown top-level keys {sorted(unknown)}")
        reasons = [str(r) for r in model.get("reasons") or []]
        codes: dict[str, dict] = model.get("codes") or {}
        arms: dict[str, dict] = model.get("arms") or {}
        if len(set(reasons)) != len(reasons):
            raise Unmapped(f"{where}: a reason is listed twice")
        if len(reasons) > MAXIMUM_REASONS:
            raise Unmapped(f"{where}: {len(reasons)} reasons, ErrorReason (ushort) holds {MAXIMUM_REASONS}")
        allowed: dict[str, list[str]] = {r: [] for r in reasons}
        arm_codes: dict[str, list[str]] = {a: [] for a in arms}
        for code, spec in codes.items():
            spec = spec or {}
            if not CODE.fullmatch(code):
                raise Unmapped(f"{where}: code {code!r} is not snake_case")
            extra = set(spec) - {"arm", "members", "reasons", "producers", "note"}
            if extra:
                raise Unmapped(f"{where}: code {code}: unknown keys {sorted(extra)}")
            own = [str(r) for r in spec.get("reasons") or []]
            if len(set(own)) != len(own):
                raise Unmapped(f"{where}: code {code} lists a reason twice")
            for r in own:
                if r not in allowed:
                    raise Unmapped(f"{where}: code {code} allows reason {r}, which `reasons` lacks")
                allowed[r].append(code)
            if "arm" in spec:
                if spec["arm"] not in arms:
                    raise Unmapped(f"{where}: code {code} names arm {spec['arm']}, which `arms` lacks")
                arm_codes[spec["arm"]].append(code)
            # OD-520: a code fills only its own members of its concept's arm.
            own_members = [str(m) for m in spec.get("members") or []]
            if own_members and "arm" not in spec:
                raise Unmapped(f"{where}: code {code} lists members but names no arm")
            missing = [m for m in own_members
                       if m not in ((arms.get(spec.get("arm")) or {}).get("members") or {})]
            if missing:
                raise Unmapped(f"{where}: code {code} lists members {missing}, which arm {spec['arm']} lacks")
        # A second-level reason member's own allowed set (OD-518 C-3) names reasons too.
        member_reasons: set[str] = set()

        def walk(members: dict, at: str) -> None:
            for json, m in (members or {}).items():
                m = m or {}
                for r in m.get("reasons") or []:
                    if str(r) not in allowed:
                        raise Unmapped(f"{at}.{json} allows reason {r}, which `reasons` lacks")
                    member_reasons.add(str(r))
                walk(m.get("members") or {}, f"{at}.{json}")
                walk({"[]": m["items"]} if isinstance(m.get("items"), dict) else {}, f"{at}.{json}")

        for arm, spec in arms.items():
            walk((spec or {}).get("members") or {}, f"{where}: arm {arm}")
        for r, users in allowed.items():
            if not users and r in member_reasons:
                continue
            if not users:
                raise Unmapped(f"{where}: reason {r} is allowed by no code")
        signatures: dict[str, str] = {}
        for arm, spec in arms.items():
            spec = spec or {}
            members = spec.get("members") or {}
            if not arm_codes[arm]:
                raise Unmapped(f"{where}: arm {arm} is named by no code")
            if not members:
                raise Unmapped(f"{where}: arm {arm} has no members (a code without members names no arm)")
            if len(members) > MAXIMUM_ERROR_MEMBERS:
                raise Unmapped(f"{where}: arm {arm} has {len(members)} members, at most "
                               f"{MAXIMUM_ERROR_MEMBERS} (OD-511 (b))")
            signature = repr(_without_notes(members))
            if signature in signatures:
                raise Unmapped(f"{where}: arms {signatures[signature]} and {arm} have the same "
                               "members; their codes share one arm")
            signatures[signature] = arm
        if len(arms) + 1 > MAXIMUM_UNION_ARMS:
            raise Unmapped(f"{where}: {len(arms) + 1} arms, a union holds {MAXIMUM_UNION_ARMS}")
        name = self.new(ERROR_REASON, where)
        self.decls[name] = EnumDecl(name, reasons, [
            "/// Why an error happened, within its code (OD-516 (3.3)): one append-only",
            "/// enum of every reason token (new tokens at the end, never re-sorted); each",
            "/// value's `error_codes` are the codes that allow it, checked at encode",
            "/// (error_shape) and by the catalog CI. Each token is a catalog row."],
            "ushort", {r: {"error_codes": " ".join(sorted(users))} for r, users in allowed.items()})
        union_arms: list[tuple[str, str, dict[str, str]]] = []
        for arm, spec in arms.items():
            spec = spec or {}
            table = self.table(spec["members"], "ErrorDetails" + camel(arm), f"error_details.arms.{arm}").type
            if spec.get("note"):
                self.decls[table].doc.append(f"/// {spec['note']}")
            union_arms.append((ident(arm)[0], table, {"json": " ".join(sorted(arm_codes[arm]))}))
        self.lean_cut(where)
        none = self.new("ErrorDetailsNone", where)
        self.decls[none] = TableDecl(none, [], ["/// The details of a code without members."])
        # `none` keeps its released number, so later arms follow it.
        names = [name for name, _, _ in union_arms]
        at = names.index(LAST_ARM_BEFORE_NONE) + 1 if LAST_ARM_BEFORE_NONE in names else len(names)
        union_arms.insert(at, ("none", none, {"json": ""}))
        self.decls[self.new(ERROR_UNION, where)] = UnionDecl(ERROR_UNION, union_arms, [
            "/// A typed error's details by its `code` (json_discriminator): the arm whose",
            "/// json lists the code; `none` (json \"\") for every code without members."])

    def lean_cut(self, where: str) -> None:
        """OD-547 (2): every list of an error's details longer than
        LEAN_WHOLE_ENTRIES or sized at run time (no numeric capacity) carries
        its first item plus a total on every carrier: the list takes
        `capacity: "1"` and `lean_cut` (the encoders and the JSON reader write
        the first item and set the total, generate_link_schema.py), and a
        `<name>_total` member right after it (the list's size before the cut).
        The error stays whole in its writer's record (OD-547 (1))."""
        for decl in self.decls.values():
            if not isinstance(decl, TableDecl):
                continue
            given = {f.name: f for f in decl.fields}
            fields: list[FieldDecl] = []
            for f in decl.fields:
                fields.append(f)
                capacity = f.attrs.get("capacity")
                if not f.vector or (capacity is not None and capacity.isdigit()
                                    and int(capacity) <= LEAN_WHOLE_ENTRIES):
                    continue
                total = f"{f.name}_total"
                f.attrs = {**{k: v for k, v in f.attrs.items() if k != "capacity"},
                           "capacity": "1", "lean_cut": "true"}
                if total in given:
                    # An OD-532 total of the same form: now the cut's total.
                    t = given[total]
                    if t.type != "ulong" or t.vector or t.default != "null" or "omittable" not in t.attrs:
                        raise Unmapped(f"{where}: {decl.name}.{total} is no `ulong = null (omittable)` "
                                       "(the lean cut's total)")
                    continue
                json = f.attrs.get("json", f.name)
                fields.append(FieldDecl(total, "ulong", False, "null",
                                        {**({"json": f"{json}_total"} if json != f.name else {}),
                                         "omittable": "true"},
                                        [f"/// `{json}`'s entries before the lean cut (OD-547 (2))."]))
            decl.fields = fields

    def generate_journal(self) -> None:
        """The operation journal rows (shape `journal_payload` and what it
        reaches): their own file, operation_journal.fbs, which includes only
        shared.fbs, so execution_reply.fbs (OperationEvent.payload) includes it
        too without a cycle."""
        self.shape(JOURNAL_SHAPE, JOURNAL_SHAPE)

    def generate(self) -> None:
        # Every other shape of the data files, in file order (the journal's
        # are already in operation_journal.fbs: shape_types carries them; a
        # tagged arm's shape is only that arm).
        for shape in self.shapes:
            if "arm_only" not in self.shape_types.get(shape, Typed("")).attrs:
                self.shape(shape, shape)
        self.run_events()
        # The acknowledge-all row has no definition (definition_id null): its
        # shape is the fallback arm.
        self.keyed_union("alarm_details.", "HistAlarmDetails",
                         ["/// An alarm row's details by its `definition_id` (the fallback arm,",
                          "/// json \"\": the acknowledge-all row, definition_id null)."],
                         keyless="operator_alarms_acknowledged")
        self.keyed_union("alarm_correlations.", "HistAlarmCorrelations",
                         ["/// An alarm row's correlations by its `definition_id` (fallback as above)."],
                         keyless="operator_alarms_acknowledged")


def _without_notes(value: Any) -> Any:
    """A member spec without its notes and producers (an arm's member set)."""
    if isinstance(value, dict):
        return {k: _without_notes(v) for k, v in sorted(value.items())
                if k not in ("note", "producers")}
    if isinstance(value, list):
        return [_without_notes(v) for v in value]
    return value


def load_shapes() -> dict[str, dict]:
    shapes: dict[str, dict] = {}
    for path in sorted(DATA_DIR.glob("*.yaml")):
        if path == ERRORS_DATA:  # the error model, its own format
            continue
        data = yaml.safe_load(path.read_text(encoding="utf-8"))
        if data.get("schema_version") != "manyforge.history_closed_shapes.v1":
            raise Unmapped(f"{path.name}: schema_version")
        for name, spec in (data.get("shapes") or {}).items():
            if name in shapes:
                raise Unmapped(f"{path.name}: shape {name} twice")
            shapes[name] = spec or {}
    return shapes


def attrs_text(attrs: dict[str, str]) -> str:
    parts = []
    for k, v in attrs.items():
        if v == "true" and k not in ("json", "json_tag", "json_discriminator"):
            parts.append(k)
        else:
            parts.append(f'{k}: "{v}"')
    return f" ({', '.join(parts)})" if parts else ""


def render(gen: Generator, includes: list[str], about: list[str], verbatim: str = "") -> str:
    lines = [HEADER.rstrip("\n"), "//", *about,
             "// Mapping rules and naming: tools/generate_history_schema.py.", ""]
    lines += [f'include "{inc}";' for inc in includes]
    lines += ["", "namespace manyforge.link;", ""]
    for d in gen.decls.values():
        if isinstance(d, EnumDecl):
            vals = []
            for v in d.values:
                n, a = ident(v)
                vals.append(n + attrs_text({**a, **d.value_attrs.get(v, {})}))
            if d.value_attrs:  # one value per line (each lists its codes)
                lines += d.doc + [f"enum {d.name} : {d.underlying} {{",
                                  ",\n".join("  " + v for v in vals), "}", ""]
            else:
                lines += d.doc + [f"enum {d.name} : {d.underlying} {{ {', '.join(vals)} }}", ""]
    # Tables and unions in dependency order (flatc needs a union's arms first).
    done: set[str] = set()

    def emit(name: str) -> None:
        d = gen.decls.get(name)
        if d is None or name in done or isinstance(d, EnumDecl):
            return
        done.add(name)
        deps = [f.type for f in d.fields] if isinstance(d, TableDecl) else [t for _, t, _ in d.arms]
        for dep in deps:
            emit(dep)
        lines.extend(d.doc)
        if isinstance(d, UnionDecl):
            lines.append(f"union {d.name} {{")
            lines.append(",\n".join(f"  {a}:{t}{attrs_text(x)}" for a, t, x in d.arms))
            lines.append("}")
        else:
            lines.append(f"table {d.name}{attrs_text(d.attrs)} {{")
            names = {f.name for f in d.fields}
            for index, f in enumerate(d.fields):
                reserve_fields(lines, d.name, index)
                lines.extend("  " + x for x in f.doc)
                ftype = f"[{f.type}]" if f.vector else f.type
                default = f" = {f.default}" if f.default is not None else ""
                name, attrs = f.name, f.attrs
                # flatc adds `<name>_type` beside a union field: a member of
                # that name keeps it, the union field takes `<name>_value`
                # with its JSON name kept.
                if isinstance(gen.decls.get(f.type), UnionDecl) and f"{f.name}_type" in names:
                    name, attrs = f"{f.name}_value", {"json": f.name, **f.attrs}
                lines.append(f"  {name}:{ftype}{default}{attrs_text(attrs)};")
            lines.append("}")
        lines.append("")

    for name in list(gen.decls):
        emit(name)
    # The hand-written part last: it names generated unions, and flatc takes a
    # name used before its declaration for a table (a union must come first).
    if verbatim:
        lines += ["// --- hand-written (data/error_details.fbs.in) ---", "",
                  verbatim.rstrip("\n"), ""]
    return "\n".join(lines).rstrip("\n") + "\n"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    try:
        shapes = load_shapes()
        errors_in = ERRORS_IN.read_text(encoding="utf-8")
        model = yaml.safe_load(ERRORS_DATA.read_text(encoding="utf-8")) or {}
        with tempfile.TemporaryDirectory() as temp:
            for path in SCHEMA_DIR.glob("*.fbs"):
                shutil.copy(path, temp)
            # Phase 0: the error model with its hand-written tables, against
            # common.fbs alone (shared.fbs includes the result).
            part = Path(temp) / "error_details_part.fbs"
            part.write_text("".join(f'include "{i}";\n' for i in ERRORS_INCLUDES) +
                            "namespace manyforge.link;\n" + errors_in, encoding="utf-8")
            errors = Generator(load([part]), shapes)
            errors.generate_errors(model)
            errors_text = render(errors, ERRORS_INCLUDES, [
                "// The one typed error of every link (OD-516 (3.3)-(3.5)): ErrorReason, the",
                "// details arms by member set and their union, then the hand-written error",
                "// tables. Included by shared.fbs. Includes only common.fbs."], errors_in)
            (Path(temp) / ERRORS_OUT.name).write_text(errors_text, encoding="utf-8")
            # Phase 1: the operation journal, against shared.fbs alone.
            journal = Generator(load([Path(temp) / name for name in JOURNAL_INCLUDES]), shapes)
            journal.generate_journal()
            journal_text = render(journal, JOURNAL_INCLUDES, [
                "// The operation journal rows (OD-470 (bh) 117): History's runtime events",
                "// (manager_history_payloads.fbs journal_payload) and the execution reply's",
                "// OperationEvent.payload (execution_reply.fbs) share them. Includes only",
                "// shared.fbs."])
            (Path(temp) / JOURNAL_OUT.name).write_text(journal_text, encoding="utf-8")
            # Phase 2: everything else, against the schemas as they will be (the
            # temporary copy holds phases 0 and 1, so --check writes nothing).
            closed = Generator(load([Path(temp) / name for name in INCLUDES]), shapes)
            closed.shape_types = dict(journal.shape_types)
            closed.enum_names = dict(journal.enum_names)
            closed.generate()
        closed_text = render(closed, INCLUDES, [
            "// The History payloads' closed shapes (OD-470 (bh) 117; byte identity with the",
            "// stored v10 rows, (be) 107). Included by manager_history_payloads.fbs."])
    except Unmapped as exc:
        print(f"generate_history_schema: {exc}", file=sys.stderr)
        return 2
    stale = []
    for path, text in ((ERRORS_OUT, errors_text), (JOURNAL_OUT, journal_text), (OUT, closed_text)):
        if path.exists() and path.read_text(encoding="utf-8") == text:
            continue
        stale.append(path)
        if not args.check:
            path.write_text(text, encoding="utf-8")
    if args.check and stale:
        for path in stale:
            print(f"generate_history_schema: stale {path.relative_to(PACKAGE.parent)}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
