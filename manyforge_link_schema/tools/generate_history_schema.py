#!/usr/bin/env python3
"""Generate the History payloads' closed shapes (OD-470 (bh) 117).

    python3 manyforge_link_schema/tools/generate_history_schema.py [--check]

Writes schema/manager_history_closed.fbs, a generated SCHEMA kept in the
repository (like node_parameters.fbs; regen.py --check fails CI when stale),
from:

- data/*.yaml (format `manyforge.history_closed_shapes.v1`): the closed shapes
  built from today's producers (per-code error details, per-definition alarm
  details and correlations, the activity facts, the operation journal rows,
  the node-attempt triggers, the model template arguments);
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

Generated names: `Hist` + CamelCase(shape name), nested parts appended.
Run-event facts: one table `HistRunEvent<Event>Facts` per P4RunEventFacts arm,
union `HistRunEventFacts` (json_bare, arm json = the event name). Error
details: union `HistErrorDetails` (json_discriminator on the error's `code`,
arm json = the code) with the fallback arm (json "") from the shape
`_fallback`: the owners' ErrorDTO string->string details (manyforge_core
error_code.hpp:15) as `rest: string`, beside the typed members the engine
appends to an owner's code. `rest: string` on a shape: every member not
listed is text (common.fbs json_rest). The operation journal shapes
(`journal_payload` and what it reaches) go to operation_journal.fbs, which
includes only shared.fbs (execution_reply.fbs includes it).
Alarm details and correlations: unions `HistAlarmDetails` and
`HistAlarmCorrelations` (json_discriminator on `definition_id`, arm json = the
definition id; the acknowledge-all row has no definition: its arm json "").

ExecutionError details (OD-491 (157)): data/execution_error_details.yaml
keys its shapes by the error code like error_details.yaml; they go to
schema/execution_error_details.fbs (includes only common.fbs; shared.fbs
includes it), named CamelCase(shape name) without `Hist`, union
`ExecutionErrorDetails` (json_discriminator on `code`, the fallback arm json
""). Its top-level `rest_entry` names the bounded entry table of every shape's
`rest` and its count (`{name, key_capacity, value_capacity, count}`).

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
RUN_EVENT_ADDED = ("program_run_id", "occurred_at_ns", "occurred_at_wall")
CALLER_MOVED = ("request_key", "source_label")
FALLBACK_KEY = "_fallback"  # error_details.yaml: the shape of every other code
REST_FIELD = "rest_members"  # json_rest: never a JSON member of its own
ERRORS_OUT = SCHEMA_DIR / "error_details.fbs"
ERRORS_INCLUDES = ["shared.fbs"]
RECOVERY_OFFER_IN = DATA_DIR / "recovery_offer.fbs.in"  # hand-written, copied verbatim
JOURNAL_SHAPE = "journal_payload"
JOURNAL_OUT = SCHEMA_DIR / "operation_journal.fbs"
JOURNAL_INCLUDES = ["shared.fbs"]
EXEC_PREFIX = "execution_error_details."
EXEC_DATA = DATA_DIR / "execution_error_details.yaml"
EXEC_OUT = SCHEMA_DIR / "execution_error_details.fbs"
EXEC_INCLUDES = ["common.fbs"]
EXEC_UNION = "ExecutionErrorDetails"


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


@dataclass
class Typed:
    """A member's FlatBuffers form."""
    type: str
    vector: bool = False
    kind: str = "table"  # scalar | string | enum | table | union
    attrs: dict[str, str] = field(default_factory=dict)  # json_tag, json_bare, json_map, ...
    null_arm: bool = False  # a variant is JSON null: the field takes nullable


class Generator:
    def __init__(self, existing: Schema, shapes: dict[str, dict], rest_entry: str = "TextEntry",
                 rest_count: str | None = None):
        self.existing = existing
        self.shapes = shapes
        # A shape's `rest`: the entry table and the most entries (None: unbounded).
        self.rest_entry = rest_entry
        self.rest_count = rest_count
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
        if t == "object" or "members" in spec or "rest" in spec:
            return self.table(spec.get("members") or {}, name, where, rest=spec.get("rest"))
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

    def table(self, members: dict, name: str, where: str, drop: str | None = None,
              rest: str | None = None) -> Typed:
        """`rest: string`: every member not listed is text (the owners'
        string -> string details carried flat; common.fbs `json_rest`)."""
        if name in self.decls:
            raise Unmapped(f"{where}: {name} generated twice")
        self.new(name, where)
        self.decls[name] = TableDecl(name, [], [])  # placeholder (recursion)
        fields = []
        for json, spec in sorted((members or {}).items()):
            if json == drop:
                continue
            spec = spec or {}
            t = self.typed(spec, name + camel(json), f"{where}.{json}")
            doc = [f"/// {spec['note']}"] if spec.get("note") else []
            fields.append(self.field(json, t, spec.get("presence", "required"), doc,
                                     self.bounds(spec, t, f"{where}.{json}")))
        if rest is not None:
            if rest != "string":
                raise Unmapped(f"{where}: rest {rest!r} (only string)")
            if REST_FIELD in (members or {}):
                raise Unmapped(f"{where}: a member is named {REST_FIELD}")
            count = {"capacity": self.rest_count} if self.rest_count else {}
            fields.append(FieldDecl(REST_FIELD, self.rest_entry, True, None, {
                "omittable": "true", "json_map": "true", "json_rest": "true", **count}, [
                "/// Every other member, each text: the owner's string -> string details",
                "/// carried flat beside these members (common.fbs json_rest)."]))
        self.decls[name] = TableDecl(name, fields, [f"/// {where}."])
        return Typed(name)

    def shape(self, shape: str, where: str) -> Typed:
        if shape not in self.shape_types:
            spec = self.shapes.get(shape)
            if spec is None:
                raise Unmapped(f"{where}: shape {shape} is in no data file")
            self.shape_types[shape] = Typed("")  # guard against cycles
            name = ("" if shape.startswith(EXEC_PREFIX) else "Hist") + camel(shape)
            if "one_of" in spec:
                t = self.one_of(spec["one_of"], name, shape)
            elif "members" in spec or "rest" in spec:
                t = self.table(spec.get("members") or {}, name, shape, rest=spec.get("rest"))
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
        if t in BOXES:
            return BOXES[t], False
        raise Unmapped(f"{where}: scalar variant {spec!r}")

    def box_union(self, kinds: list[str], name: str, where: str,
                  capacity: str | None = None) -> Typed:
        """`capacity`: the string arm's bytes, a bounded TextValue of its own
        (`HistTextValue<Capacity>`; shared.fbs TextValue is the Program value
        text, 1 MiB)."""
        arms = [(k + "_value", self.text_box(capacity, where) if k == "string" and capacity
                 else BOXES[k], {"json": k}) for k in kinds]
        self.decls[self.new(name, where)] = UnionDecl(name, arms, [f"/// {where}: by JSON kind."])
        return Typed(name, kind="union", attrs={"json_bare": "true"})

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
                                   drop=disc if tagged else None, rest=v.get("rest")).type
            elif tagged:
                # A shape holding the tag: its table without D, the shape
                # reserved to this arm (shape() refuses it elsewhere).
                shape = v["shape"]
                if shape in self.shape_types:
                    raise Unmapped(f"{where}#{token}: shape {shape} is also used untagged")
                spec = self.shapes[shape]
                table = self.table(spec["members"], ("" if shape.startswith(EXEC_PREFIX) else "Hist")
                                   + camel(shape), shape, drop=disc, rest=spec.get("rest")).type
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
                        FieldDecl("occurred_at_wall", "string", attrs={"required": "true"})]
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
        it is the fallback arm (json "")."""
        arms = []
        for shape in sorted(s for s in self.shapes if s.startswith(prefix)):
            key = shape[len(prefix):]
            t = self.shape(shape, shape)
            if t.kind != "table" or t.vector:
                raise Unmapped(f"{shape}: a keyed shape must be an object")
            if key == keyless:
                if fallback:
                    raise Unmapped(f"{union}: two fallback arms")
                fallback = t.type
                continue
            arms.append((ident(key)[0], t.type, {"json": key}))
        if fallback:
            arms.append(("fallback", fallback, {"json": ""}))
        self.decls[self.new(union, prefix)] = UnionDecl(union, arms, doc)

    def generate_errors(self) -> None:
        """The typed error details (every `error_details.*` shape and the union
        HistErrorDetails): their own file, error_details.fbs, together with the
        hand-written recovery offer (data/recovery_offer.fbs.in) they refer to
        both ways. p2.fbs includes it."""
        for shape in self.shapes:
            if shape.startswith("error_details."):
                self.shape(shape, shape)
        self.keyed_union("error_details.", "HistErrorDetails",
                         ["/// A typed error's details by its `code` (json_discriminator; the",
                          "/// fallback arm, json \"\", for every other code)."],
                         keyless=FALLBACK_KEY)

    def generate_execution_errors(self, entry: dict) -> None:
        """ExecutionError's typed details (OD-491 (157); every `execution_error_details.*`
        shape, the bounded rest entry and the union ExecutionErrorDetails): their
        own file, execution_error_details.fbs, which includes only common.fbs
        (shared.fbs includes it)."""
        name = self.new(str(entry["name"]), "rest_entry")
        self.decls[name] = TableDecl(name, [
            FieldDecl("key", "string", attrs={"key": "true", "required": "true",
                                              "capacity": str(entry["key_capacity"])}),
            FieldDecl("value", "string", attrs={"required": "true",
                                                "capacity": str(entry["value_capacity"])})],
            ["/// One member of an ExecutionError's details that no typed field names",
             "/// (core::ErrorDTO::details is std::map<string,string>): JSON key -> string,",
             f"/// bounded (OD-491 (157)); at most {entry['count']} per error (data/execution_error_details.yaml)."])
        for shape in self.shapes:
            if shape.startswith(EXEC_PREFIX):
                self.shape(shape, shape)
        self.keyed_union(EXEC_PREFIX, EXEC_UNION,
                         ["/// ExecutionError's details by its `code` (json_discriminator; the",
                          "/// fallback arm, json \"\", for every other code)."],
                         keyless=FALLBACK_KEY)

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


def load_shapes() -> dict[str, dict]:
    shapes: dict[str, dict] = {}
    for path in sorted(DATA_DIR.glob("*.yaml")):
        data = yaml.safe_load(path.read_text(encoding="utf-8"))
        if data.get("schema_version") != "manyforge.history_closed_shapes.v1":
            raise Unmapped(f"{path.name}: schema_version")
        for name, spec in (data.get("shapes") or {}).items():
            # error_details.yaml keys its shapes by the bare error code.
            key = f"error_details.{name}" if path.name == "error_details.yaml" else \
                f"{EXEC_PREFIX}{name}" if path == EXEC_DATA else name
            if key in shapes:
                raise Unmapped(f"{path.name}: shape {key} twice")
            shapes[key] = spec or {}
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
                vals.append(n + attrs_text(a))
            lines += d.doc + [f"enum {d.name} : ubyte {{ {', '.join(vals)} }}", ""]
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
            for f in d.fields:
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
        lines += ["// --- hand-written (data/recovery_offer.fbs.in) ---", "",
                  verbatim.rstrip("\n"), ""]
    return "\n".join(lines).rstrip("\n") + "\n"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    try:
        shapes = load_shapes()
        offer_text = RECOVERY_OFFER_IN.read_text(encoding="utf-8")
        entry = yaml.safe_load(EXEC_DATA.read_text(encoding="utf-8"))["rest_entry"]
        with tempfile.TemporaryDirectory() as temp:
            for path in SCHEMA_DIR.glob("*.fbs"):
                shutil.copy(path, temp)
            # Phase E: ExecutionError's details, against common.fbs alone
            # (shared.fbs includes the result, so it comes first).
            execution = Generator(load([Path(temp) / name for name in EXEC_INCLUDES]), shapes,
                                  rest_entry=str(entry["name"]), rest_count=str(entry["count"]))
            execution.generate_execution_errors(entry)
            execution_text = render(execution, EXEC_INCLUDES, [
                "// ExecutionError's typed details (OD-491 (157)): one arm per error code a",
                "// reader decides on, the fallback for every other code; every field bounded.",
                "// Included by shared.fbs. Includes only common.fbs."])
            (Path(temp) / EXEC_OUT.name).write_text(execution_text, encoding="utf-8")
            # Phase 0: the error details with the recovery offer, against
            # shared.fbs and the offer's hand-written declarations.
            part = Path(temp) / "recovery_offer_part.fbs"
            part.write_text("".join(f'include "{i}";\n' for i in ERRORS_INCLUDES) +
                            "namespace manyforge.link;\n" + offer_text, encoding="utf-8")
            # Their `rest` as ExecutionError's (OD-491 (157)): the same bounded
            # entries (execution_error_details.fbs, through shared.fbs).
            errors = Generator(load([part]), shapes, rest_entry=str(entry["name"]),
                               rest_count=str(entry["count"]))
            errors.generate_errors()
            errors_text = render(errors, ERRORS_INCLUDES, [
                "// The typed error details (OD-470 (bh) 117, decision 8) and the recovery",
                "// offer they refer to both ways (P2RecoveryOffer.details; an error's",
                "// recovery_offer). Included by p2.fbs. Includes only shared.fbs."], offer_text)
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
            closed.shape_types = {**execution.shape_types, **errors.shape_types, **journal.shape_types}
            closed.enum_names = {**errors.enum_names, **journal.enum_names}
            closed.generate()
        closed_text = render(closed, INCLUDES, [
            "// The History payloads' closed shapes (OD-470 (bh) 117; byte identity with the",
            "// stored v10 rows, (be) 107). Included by manager_history_payloads.fbs."])
    except Unmapped as exc:
        print(f"generate_history_schema: {exc}", file=sys.stderr)
        return 2
    stale = []
    for path, text in ((EXEC_OUT, execution_text), (ERRORS_OUT, errors_text), (JOURNAL_OUT, journal_text), (OUT, closed_text)):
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
