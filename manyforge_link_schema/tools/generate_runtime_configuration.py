#!/usr/bin/env python3
"""Generate the typed runtime-unit configuration from the closed value schemas (OD-470 (bb)).

    python3 manyforge_link_schema/tools/generate_runtime_configuration.py [--check]

OD-470 (bb): "M3 full forms with author metadata as opaque text, catalog
defaults generated, runtime-unit configuration and History records typed from
their schemas".

Reads the build-qualified closed value schemas a runtime profile can select
for a runtime unit's `configuration` (SCHEMAS below; the build qualifies them
in manyforge_deployment/src/closed_schema.cpp:1957-1973, and the cell-graph
codec normalizes every configuration against the schema its runtime profile
names, cell_graph_codec.cpp:1752-1785) and writes schema/runtime_configuration.fbs:
one table per object shape, the unions and enums they use, and the union
`RuntimeConfiguration` (one arm per value schema).

The tables describe the NORMALIZED value (what travels: the codec replaces the
configuration with its normalized form, cell_graph_codec.cpp:1783-1784), so the
generator follows the closed-schema compiler's canonical form:
- object fields are sorted by `field_id` (closed_schema.cpp:642-645), enum
  values by their canonical bytes (:436-439), tagged-union alternatives by
  `tag_value` (:720); authoring order never shapes
  the tables, so a definition shared by two schemas yields one table.

Mapping (closed-schema language manyforge.closed_schema.v1 -> FlatBuffers,
common.fbs conventions):
- object -> table (no fields: an empty table).
- field presence: `required` -> required (scalars: always present);
  `optional` with default `absent` -> omittable (scalars and enums `= null`);
  `optional` with default `materialized` -> always present (the normalizer
  writes the default when the member is absent, closed_schema.cpp:1387-1401),
  so it is declared like a required field; the default is named in a comment.
- scalar string -> string; with an `enum` constraint -> enum (value names as
  the schema's, `name_ (json: ...)` where the text is not an identifier, is a
  C++ keyword or is empty). `max_length`/`min_length` count code points
  (closed_schema.cpp:892-905), not bytes: no `capacity` on strings (common.fbs:
  `capacity` is "the most ... bytes of a string"; a code-point bound is not
  that rule).
- scalar integer -> ulong when `minimum`/`exclusive_minimum` >= 0, else long
  (the rule of generate_node_parameters.py); number -> double; boolean -> bool;
  scalar `null`, and `enum` on a non-string scalar -> Unmapped (none today).
- array (`ordered`, `scalar_set`, `keyed_record_set`) -> vector, `capacity` =
  `max_items` (the receiver's rule: require_array refuses more items,
  closed_schema.cpp:138, called from normalize_instance). `min_items`, set
  uniqueness and the key identity stay validator rules (comment). A keyed
  record set with one single-segment key path whose field is a required
  `portable_id` string marks that field `key` (the normalizer sorts records by
  the key's canonical JSON, which for portable ids is the byte order flatc's
  key lookup uses); any other key identity is only a comment.
- tagged_union -> union, `json_tag` = `tag_field`, one arm per alternative
  (arm table = the alternative's object without the tag member).
- local_ref -> the definition's table / union; a definition that is a scalar
  or an array is inlined at each use.
- `Value`/`Member` are never emitted; strings that hold canonical JSON by the
  schema's design (`sensors[].adapter_row`, `settings`) stay strings.
- Names: a schema's root table is "RuntimeConfig" + CamelCase(schema id
  without `manyforge.value_schema.runtime.`) (e.g. RuntimeConfigRos2Control
  ExecutionV1); another definition's is "RuntimeConfig" + CamelCase(definition
  id); an inline object, union or enum is the owner's name + CamelCase(field
  id); an array item is the owner's name + CamelCase(field id) + "Item"; a
  union arm table is the union's name + CamelCase(tag value). A definition id
  in two schemas must have the same shape (one table), else generation fails.
  A generated name declared in any other schema/*.fbs fails generation.
- Reuse (one owner per shape): an enum listed in ENUMS is the existing
  shared.fbs enum (asserted identical by value set); none is reused
  implicitly.
- Anything else in the schema language fails generation (Unmapped).

`--check` writes nothing and exits 1 when the output is stale (regen.py).
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import yaml

HERE = Path(__file__).resolve().parent
PACKAGE = HERE.parent
REPO = PACKAGE.parent
sys.path.insert(0, str(HERE))

from fbs_model import Enum, SchemaError, load  # noqa: E402
from retired_fields import RETIRED_RUNTIME_TYPES, reserve_fields  # noqa: E402

VALUE_DIR = REPO / "manyforge_deployment" / "resources" / "closed_schema" / "value"
SCHEMA_PREFIX = "manyforge.value_schema.runtime."
# The value schemas a runtime profile can select for a runtime unit's
# configuration (the `runtime.*` schemas the build qualifies,
# closed_schema.cpp:1957-1973), in arm order.
SCHEMAS = (
    "manyforge.value_schema.runtime.empty.v1",
    "manyforge.value_schema.runtime.ros2_control_execution.v1",
    "manyforge.value_schema.runtime.io_provider_execution.v1",
    "manyforge.value_schema.runtime.pose_source.v2",
)
SCHEMA_DIR = PACKAGE / "schema"
FBS_OUT = SCHEMA_DIR / "runtime_configuration.fbs"
INCLUDES = ["shared.fbs"]
NAME_PREFIX = "RuntimeConfig"
UNION = "RuntimeConfiguration"
# Value set (canonical order) -> enum name: an existing shared.fbs enum
# (asserted identical by value set), or the name of a generated enum several
# fields share.
ENUMS: dict[tuple[str, ...], str] = {
    ("rrt", "rrt_connect"): "PlannerSearch",
    ("best_of_n", "first", "rrt_star"): "PlannerOptimize",
    ("constant_speed", "time_optimal"): "CartesianSpeedMode",
    ("binary_contact", "signed_penetration"): "ContactReleaseEvidenceMode",
    ("bool",): "IoValueType",
    ("alarm", "fail_node", "record"): "IoAnomalyReactionKind",
    ("alarm", "record"): "IoAnomalyAlarmReactionKind",
    ("captured", "sampled_only"): "IoTransitionCapability",
    ("pneumatic", "position_commanded"): "GripperActuationKind",
    ("commanded", "none"): "GripperOutputMode",
    ("cell_frame",): "ObservedPoseFrameKind",
    ("hard_deceleration", "soft_on_path", "spring_back_fast", "spring_back_hold"): "SignalStopMode",
}
# Schema path -> existing shared.fbs table of the same meaning (asserted
# field-by-field identical). Paths: `<definition_id>#<tag_value>` for a union
# arm, `<definition_id>.<field>[]...` for an inline object.
REUSE = {
    "collision_rule_selection#component": "CollisionRuleComponentSelection",
    "collision_rule_selection#collision_body": "CollisionRuleCollisionBodySelection",
    "collision_rule_selection#link": "CollisionRuleLinkSelection",
    "collision_rule_selection#model_group": "CollisionRuleModelGroupSelection",
    "collision_rule_selection#scene_objects": "CollisionRuleSceneObjectsSelection",
    "geometric_contact_selection#component": "CollisionRuleComponentSelection",
    "geometric_contact_selection#collision_body": "CollisionRuleCollisionBodySelection",
    "geometric_contact_selection#link": "CollisionRuleLinkSelection",
    "geometric_contact_selection#attached_object": "CollisionRuleAttachedObjectSelection",
    "geometric_contact_selection#scene_object": "CollisionRuleSceneObjectSelection",
    "geometric_contact_selection#scene_objects": "CollisionRuleSceneObjectsSelection",
}
# Schema path -> generated name, for one table several paths share (the same
# shape, asserted identical).
RENAMES = {
    "ros2_control_execution_runtime_configuration.controller_profiles[]"
    ".max_deceleration_on_cancel_rad_s2[]": "RuntimeConfigJointDeceleration",
    "ros2_control_execution_runtime_configuration.default_fault_stop_profiles[]"
    ".per_joint_max_deceleration_rad_s2[]": "RuntimeConfigJointDeceleration",
    "ros2_control_execution_runtime_configuration.io_provider_devices[]":
        "RuntimeConfigIoProviderDevice",
    "io_provider_component_configuration.io_provider_devices[]": "RuntimeConfigIoProviderDevice",
}

CPP_KEYWORDS = set("""alignas alignof and and_eq asm auto bitand bitor bool break case catch char
char8_t char16_t char32_t class compl concept const consteval constexpr constinit const_cast
continue co_await co_return co_yield decltype default delete do double dynamic_cast else enum
explicit export extern false float for friend goto if inline int long mutable namespace new
noexcept not not_eq nullptr operator or or_eq private protected public register
reinterpret_cast requires return short signed sizeof static static_assert static_cast struct
switch template this thread_local throw true try typedef typeid typename union unsigned using
virtual void volatile wchar_t while xor xor_eq NONE""".split())

NODE_KINDS = {"array", "local_ref", "object", "scalar", "tagged_union"}
SCALAR_TYPES = {"string": "string", "number": "double", "boolean": "bool"}
COLLECTIONS = {"ordered", "scalar_set", "keyed_record_set"}
VALIDATOR_CONSTRAINTS = {"minimum", "maximum", "exclusive_minimum", "exclusive_maximum",
                         "min_length", "max_length", "string_format"}


class Unmapped(Exception):
    """A schema construct this generator has no mapping for (STOP: report it)."""


def camel(text: str) -> str:
    return "".join(part[:1].upper() + part[1:] for part in re.split(r"[._\-]", text) if part)


def ident(value: str) -> tuple[str, dict[str, str]]:
    """An enum value / union arm name for a JSON text, with `json` when it differs."""
    if re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", value) and value not in CPP_KEYWORDS:
        return value, {}
    if value == "":
        return "empty_", {"json": ""}
    return re.sub(r"[^A-Za-z0-9_]", "_", value) + "_", {"json": value}


def canonical_key(value: Any) -> bytes:
    """The closed-schema compiler's sort key (canonical JSON bytes)."""
    return json.dumps(value, ensure_ascii=False, separators=(",", ":")).encode("utf-8")


# --- declarations ------------------------------------------------------------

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


@dataclass
class UnionDecl:
    name: str
    arms: list[tuple[str, str, dict[str, str]]]  # (arm, table, attrs)
    doc: list[str]


@dataclass
class EnumDecl:
    name: str
    values: list[str]
    doc: list[str]


@dataclass
class ValueSchema:
    schema_id: str
    schema_revision: str
    root: str
    definitions: dict[str, dict]
    file: Path


def load_value_schema(schema_id: str) -> ValueSchema:
    path = VALUE_DIR / f"{schema_id}.yaml"
    doc = yaml.safe_load(path.read_text(encoding="utf-8"))
    if doc.get("api_version") != "manyforge.closed_schema.v1" or doc.get("schema_id") != schema_id \
            or doc.get("schema_purpose") != "value":
        raise Unmapped(f"{path.name}: not a manyforge.closed_schema.v1 value schema {schema_id}")
    defs = {d["definition_id"]: d["value_schema"] for d in doc["definitions"]}
    return ValueSchema(schema_id, doc["schema_revision"], doc["root_definition_id"], defs, path)


class Generator:
    def __init__(self, existing: dict[str, Any], declared: dict[str, str]):
        self.existing = existing  # name -> declaration in INCLUDES
        self.declared = declared  # every name declared in schema/ (other files) -> file
        self.decls: dict[str, TableDecl | UnionDecl] = {}
        self.enum_decls: dict[str, EnumDecl] = {}
        self.enum_names: dict[tuple[str, ...], str] = {}
        self.capacities: list[tuple[str, int]] = []
        self.keys: list[str] = []
        self.unkeyed: list[str] = []
        self.materialized: list[str] = []
        self.reused: dict[str, list[str]] = {}
        self.schema: ValueSchema | None = None
        self.def_names: dict[str, str] = {}  # definition id -> generated name
        self.def_shapes: dict[str, str] = {}  # definition id -> canonical shape text

    # --- names -------------------------------------------------------------

    def _new_name(self, name: str, path: str) -> str:
        where = self.declared.get(name)
        if where is not None:
            raise Unmapped(f"{path}: generated name {name} is declared in {where}")
        return name

    def _add(self, decl: TableDecl | UnionDecl) -> None:
        if isinstance(decl, TableDecl):
            names = {f.name for f in decl.fields}
            for f in decl.fields:
                if f.type in self.decls and isinstance(self.decls[f.type], UnionDecl) \
                        and f.name + "_type" in names:
                    raise Unmapped(f"{decl.name}: {f.name}_type clashes with flatc's union "
                                   f"type field of {f.name}")
        prior = self.decls.get(decl.name)
        if prior is not None:
            if _shape(prior) != _shape(decl):
                raise Unmapped(f"{decl.name} generated twice with different shapes")
            prior.doc += [d for d in decl.doc if d not in prior.doc]
            return
        self._new_name(decl.name, decl.name)
        self.decls[decl.name] = decl

    def _assert_reuse(self, name: str, cand: TableDecl, path: str) -> None:
        old = self.existing.get(name)
        if old is None or isinstance(old, Enum):
            raise Unmapped(f"{path}: reused table {name} must be declared in {INCLUDES}")
        unions = {n for n, d in self.existing.items() if isinstance(d, Enum) and d.is_union}
        unions |= {n for n, d in self.decls.items() if isinstance(d, UnionDecl)}

        def shape(f) -> tuple:
            attrs = dict(f.attrs)
            if f.type in unions:
                attrs.setdefault("json_tag", "kind")
            return (f.type, f.vector, f.default, tuple(sorted(attrs.items())))

        got = {f.name: shape(f) for f in old.fields}
        want = {f.name: shape(f) for f in cand.fields}
        if got != want:
            raise Unmapped(f"{path}: reused table {name} differs:\n  schema: {sorted(got.items())}"
                           f"\n  value schema: {sorted(want.items())}")
        self.reused.setdefault(name, []).append(path)

    # --- nodes -------------------------------------------------------------

    def resolve(self, node: dict, path: str) -> dict:
        if node.get("kind") not in NODE_KINDS:
            raise Unmapped(f"{path}: node kind {node.get('kind')!r} has no mapping")
        if node["kind"] == "local_ref":
            assert self.schema is not None
            target = self.schema.definitions.get(node["definition_id"])
            if target is None:
                raise Unmapped(f"{path}: unknown definition {node['definition_id']}")
            return target
        return node

    def definition(self, def_id: str, path: str) -> str:
        """The generated name of an object / tagged_union definition."""
        assert self.schema is not None
        node = self.schema.definitions[def_id]
        shape = json.dumps(_canonical_shape(node, self.schema.definitions), sort_keys=True)
        prior = self.def_shapes.get(def_id)
        if prior is not None:
            if prior != shape:
                raise Unmapped(f"definition {def_id} differs between schemas; give one of them "
                               "its own name")
            return self.def_names[def_id]
        name = NAME_PREFIX + (camel(self.schema.schema_id[len(SCHEMA_PREFIX):])
                              if def_id == self.schema.root else camel(def_id))
        self.def_shapes[def_id] = shape
        self.def_names[def_id] = name
        doc = [f"/// {self.schema.schema_id} definition `{def_id}`."]
        if node["kind"] == "object":
            self.table(node, def_id, name, doc)
        elif node["kind"] == "tagged_union":
            self.union(node, def_id, name, doc)
        else:
            raise Unmapped(f"{path}: definition {def_id} of kind {node['kind']} named as a type")
        return name

    def field(self, node: dict, name: str, path: str, owner: str, presence: str) -> FieldDecl:
        """presence: "required" or "omittable"."""
        if node.get("kind") == "local_ref":
            target = self.resolve(node, path)
            if target["kind"] in ("object", "tagged_union"):
                tname = self.definition(node["definition_id"], path)
                attrs = {presence: "true"}
                if target["kind"] == "tagged_union":
                    attrs["json_tag"] = target["tag_field"]
                return FieldDecl(name, tname, attrs=attrs)
            node = target  # a scalar or array definition: inlined
        kind = node.get("kind")
        if kind not in NODE_KINDS:
            raise Unmapped(f"{path}: node kind {kind!r} has no mapping")
        if kind == "scalar":
            return self.scalar(node, name, path, owner, presence)
        if kind == "array":
            return self.array(node, name, path, owner, presence)
        if kind == "object":
            tname = self.table(node, path, owner + camel(name), [f"/// {path}."])
            return FieldDecl(name, tname, attrs={presence: "true"})
        if kind == "tagged_union":
            uname = self.union(node, path, owner + camel(name), [f"/// {path}."])
            return FieldDecl(name, uname, attrs={presence: "true", "json_tag": node["tag_field"]})
        raise Unmapped(f"{path}: node kind {kind!r} has no mapping")

    def scalar(self, node: dict, name: str, path: str, owner: str, presence: str) -> FieldDecl:
        stype = node.get("scalar_type")
        constraints = {c["kind"]: c for c in node.get("constraints", [])}
        unknown = set(constraints) - VALIDATOR_CONSTRAINTS - {"enum"}
        if unknown:
            raise Unmapped(f"{path}: constraint {sorted(unknown)} has no mapping")
        if "enum" in constraints:
            if stype != "string":
                raise Unmapped(f"{path}: enum on a {stype} scalar has no mapping")
            values = tuple(sorted(constraints["enum"]["values"], key=canonical_key))
            ftype = self.enum(values, owner + camel(name), path)
            if presence == "required":
                return FieldDecl(name, ftype)
            return FieldDecl(name, ftype, default="null", attrs={presence: "true"})
        if stype == "integer":
            lower = [constraints[k]["value"] for k in ("minimum", "exclusive_minimum")
                     if k in constraints]
            ftype = "ulong" if any(v >= 0 for v in lower) else "long"
        elif stype in SCALAR_TYPES:
            ftype = SCALAR_TYPES[stype]
        else:
            raise Unmapped(f"{path}: scalar_type {stype!r} has no mapping")
        if ftype == "string":
            return FieldDecl(name, "string",
                             attrs={"required": "true"} if presence == "required"
                             else {presence: "true"})
        if presence == "required":
            return FieldDecl(name, ftype)
        return FieldDecl(name, ftype, default="null", attrs={presence: "true"})

    def array(self, node: dict, name: str, path: str, owner: str, presence: str) -> FieldDecl:
        collection = node.get("collection", {}).get("kind")
        if collection not in COLLECTIONS:
            raise Unmapped(f"{path}: collection {collection!r} has no mapping")
        item = node["item_schema"]
        item_target = self.resolve(item, path + "[]")
        if item_target["kind"] == "array":
            raise Unmapped(f"{path}: array of arrays has no mapping")
        elem = self.field(item, "item", f"{path}[]", owner + camel(name), "required")
        attrs = {presence: "true"}
        if "json_tag" in elem.attrs:
            attrs["json_tag"] = elem.attrs["json_tag"]
        attrs["capacity"] = str(node["max_items"])
        self.capacities.append((path, node["max_items"]))
        doc = []
        rules = []
        if node.get("min_items"):
            rules.append(f"at least {node['min_items']} items")
        if collection == "scalar_set":
            rules.append("unique, sorted")
        if collection == "keyed_record_set":
            paths = [".".join(p) for p in node["collection"]["key_paths"]]
            rules.append(f"keyed by ({', '.join(paths)}), sorted")
            self.mark_key(node, item_target, elem.type, path)
        if rules:
            doc.append(f"/// Validator rules: {'; '.join(rules)}.")
        return FieldDecl(name, elem.type, vector=True, attrs=attrs, doc=doc)

    def mark_key(self, node: dict, item: dict, table: str, path: str) -> None:
        key_paths = node["collection"]["key_paths"]
        decl = self.decls.get(table)
        if len(key_paths) != 1 or len(key_paths[0]) != 1 or item["kind"] != "object" \
                or not isinstance(decl, TableDecl):
            self.unkeyed.append(path)
            return
        (key,) = key_paths[0]
        spec = next((f for f in item["fields"] if f["field_id"] == key), None)
        value = self.resolve(spec["value_schema"], path) if spec else None
        formats = [c.get("value") for c in (value or {}).get("constraints", [])
                   if c["kind"] == "string_format"]
        target = next((f for f in decl.fields if f.name == key), None)
        others = [f for f in decl.fields if "key" in f.attrs and f.name != key]
        if spec is None or spec["presence"] != "required" or value["kind"] != "scalar" \
                or value["scalar_type"] != "string" or formats != ["portable_id"] \
                or target is None or others:
            self.unkeyed.append(path)
            return
        target.attrs = {"key": "true", **target.attrs}
        self.keys.append(f"{path}: {table}.{key}")

    def enum(self, values: tuple[str, ...], derived: str, path: str) -> str:
        name = ENUMS.get(values)
        if name is not None and name in self.existing:
            old = self.existing[name]
            if not isinstance(old, Enum) or old.is_union or \
                    sorted(v.json for v in old.values) != sorted(values):
                raise Unmapped(f"{path}: reused enum {name} differs from {list(values)}")
            self.reused.setdefault(name, []).append(path)
            return name
        if name is not None:
            derived = name
        name = self.enum_names.get(values)
        if name is not None and name != derived:
            raise Unmapped(f"{path}: enum {list(values)} is used as {name} and {derived}; "
                           "add an ENUMS entry")
        prior = self.enum_decls.get(derived)
        if prior is not None:
            if tuple(prior.values) != values:
                raise Unmapped(f"{path}: enum name {derived} used for two value sets")
            if f"/// {path}." not in prior.doc:
                prior.doc.append(f"/// {path}.")
            return derived
        self._new_name(derived, path)
        self.enum_names[values] = derived
        self.enum_decls[derived] = EnumDecl(derived, list(values), [f"/// {path}."])
        return derived

    def table(self, node: dict, path: str, name: str, doc: list[str]) -> str:
        if node.get("kind") != "object":
            raise Unmapped(f"{path}: expected an object")
        name = REUSE.get(path) or RENAMES.get(path) or name
        fields = []
        for spec in sorted(node["fields"], key=lambda f: f["field_id"].encode("utf-8")):
            fpath = f"{path}.{spec['field_id']}"
            default = spec["default"]["kind"]
            if default not in ("absent", "materialized"):
                raise Unmapped(f"{fpath}: default kind {default!r} has no mapping")
            if spec["presence"] == "required" or default == "materialized":
                presence = "required"
            elif spec["presence"] == "optional":
                presence = "omittable"
            else:
                raise Unmapped(f"{fpath}: presence {spec['presence']!r} has no mapping")
            f = self.field(spec["value_schema"], spec["field_id"], fpath, name, presence)
            if default == "materialized":
                text = json.dumps(spec["default"]["value"], sort_keys=True)
                f.doc.append(f"/// Optional; the normalizer writes the default {text} when absent.")
                self.materialized.append(f"{fpath} = {text}")
            fields.append(f)
        if path in REUSE:
            self._assert_reuse(name, TableDecl(name, fields, doc), path)
        else:
            self._add(TableDecl(name, fields, doc))
        return name

    def union(self, node: dict, path: str, name: str, doc: list[str]) -> str:
        tag = node["tag_field"]
        arms = []
        for alt in sorted(node["alternatives"], key=lambda a: a["tag_value"].encode("utf-8")):
            value = alt["tag_value"]
            body = alt["value_schema"]
            if body.get("kind") != "object":
                raise Unmapped(f"{path}#{value}: alternative of kind {body.get('kind')} "
                               "has no mapping")
            tag_spec = next((f for f in body["fields"] if f["field_id"] == tag), None)
            enum = [c for c in (tag_spec or {}).get("value_schema", {}).get("constraints", [])
                    if c["kind"] == "enum"]
            if tag_spec is None or tag_spec["presence"] != "required" or len(enum) != 1 \
                    or enum[0]["values"] != [value]:
                raise Unmapped(f"{path}#{value}: tag member {tag} is not the arm's constant")
            stripped = {"kind": "object", "fields": [f for f in body["fields"]
                                                     if f["field_id"] != tag]}
            table = self.table(stripped, f"{path}#{value}", name + camel(value),
                               [f"/// {path}#{value}."])
            arm, attrs = ident(value)
            arms.append((arm, table, attrs))
        self._add(UnionDecl(name, arms, doc + [f"/// json_tag \"{tag}\"."]))
        return name

    def schema_root(self, schema: ValueSchema) -> str:
        self.schema = schema
        root = schema.definitions[schema.root]
        if root.get("kind") != "object":
            raise Unmapped(f"{schema.schema_id}: root of kind {root.get('kind')} cannot be a "
                           "union arm (a FlatBuffers union arm is a table)")
        return self.definition(schema.root, schema.schema_id)


def _shape(decl: TableDecl | UnionDecl) -> Any:
    """A declaration without its comments."""
    if isinstance(decl, UnionDecl):
        return ("union", decl.arms)
    return ("table", [(f.name, f.type, f.vector, f.default,
                       sorted((k, v) for k, v in f.attrs.items() if k != "key"))
                      for f in decl.fields])


def _canonical_shape(node: Any, defs: dict[str, dict]) -> Any:
    """A schema node in the compiler's canonical form (refs kept by id)."""
    if isinstance(node, list):
        return [_canonical_shape(v, defs) for v in node]
    if not isinstance(node, dict):
        return node
    out = {k: _canonical_shape(v, defs) for k, v in node.items()}
    if out.get("kind") == "object" and "fields" in out:
        out["fields"] = sorted(out["fields"], key=lambda f: f["field_id"])
    if out.get("kind") == "tagged_union":
        out["alternatives"] = sorted(out["alternatives"], key=lambda a: a["tag_value"])
    if "constraints" in out:
        out["constraints"] = sorted(out["constraints"], key=lambda c: c["kind"])
    if out.get("kind") == "enum" and "values" in out:
        out["values"] = sorted(out["values"], key=canonical_key)
    if out.get("kind") == "local_ref":
        out["target"] = _canonical_shape(defs[out["definition_id"]], defs)
    return out


# --- .fbs text -----------------------------------------------------------------

def _attrs_text(attrs: dict[str, str]) -> str:
    if not attrs:
        return ""
    parts = []
    for k, v in attrs.items():
        if v == "true" and k not in ("json", "json_tag"):
            parts.append(k)
        elif k == "capacity":
            parts.append(f"{k}: {v}")
        else:
            parts.append(f'{k}: "{v}"')
    return " (" + ", ".join(parts) + ")"


def _order(gen: Generator) -> list:
    """Dependencies first (flatc needs unions before their use)."""
    out: list = []
    seen: set[str] = set()

    def visit(name: str) -> None:
        if name in seen or name not in gen.decls:
            return
        seen.add(name)
        decl = gen.decls[name]
        if isinstance(decl, TableDecl):
            for f in decl.fields:
                visit(f.type)
        else:
            for _, table, _ in decl.arms:
                visit(table)
        out.append(decl)

    for name in gen.decls:
        visit(name)
    return out


def render_fbs(gen: Generator, schemas: list[ValueSchema], roots: list[str]) -> str:
    lines = ["// Generated by manyforge_link_schema/tools/generate_runtime_configuration.py",
             "// from the closed value schemas below. Do not edit.", "//"]
    for s in schemas:
        rel = s.file.relative_to(REPO)
        lines.append(f"// {rel}")
        lines.append(f"//   schema_revision: {s.schema_revision}")
    lines += [
        "//",
        "// A runtime unit's `configuration` in the full cell graph (OD-470 (bb)), typed",
        "// from the value schema its runtime profile selects. Producer: the Manager's",
        "// encoder of the full cell graph (manager_source.fbs RuntimeUnit), from the",
        "// configuration the cell-graph codec normalized against that schema",
        "// (manyforge_deployment cell_graph_codec.cpp:1752-1785). Consumers: Headless and",
        "// Composer (M3 `manager_graph` / `manager_status`, the Manager status stream).",
        "// The tables describe the normalized form: fields sorted by field_id, enum",
        "// values and union arms by their canonical bytes (the closed-schema compiler's",
        "// order, closed_schema.cpp:436-439, 642-645, 720). Mapping rules:",
        "// tools/generate_runtime_configuration.py. A value-schema change regenerates",
        "// this file in the same commit (regen.py --check).",
        "",
    ]
    lines += [f'include "{inc}";' for inc in INCLUDES]
    lines += ["", "namespace manyforge.link;", ""]
    for decl in gen.enum_decls.values():
        lines += decl.doc
        vals = []
        for v in decl.values:
            name, attrs = ident(v)
            vals.append(name + _attrs_text(attrs))
        lines.append(f"enum {decl.name} : ubyte {{ {', '.join(vals)} }}")
        lines.append("")
    lines.extend([RETIRED_RUNTIME_TYPES, ""])
    for decl in _order(gen):
        lines += decl.doc
        if isinstance(decl, UnionDecl):
            arms = [f"  {arm}:{table}{_attrs_text(attrs)}" for arm, table, attrs in decl.arms]
            lines.append(f"union {decl.name} {{")
            lines.append(",\n".join(arms))
            lines.append("}")
        elif not decl.fields:
            lines.append(f"table {decl.name} {{}}")
        else:
            lines.append(f"table {decl.name} {{")
            for index, f in enumerate(decl.fields):
                reserve_fields(lines, decl.name, index)
                lines += ["  " + d for d in f.doc]
                ftype = f"[{f.type}]" if f.vector else f.type
                default = f" = {f.default}" if f.default is not None else ""
                lines.append(f"  {f.name}:{ftype}{default}{_attrs_text(f.attrs)};")
            lines.append("}")
        lines.append("")
    lines.append("/// A runtime unit's configuration: one arm per value schema a runtime profile")
    lines.append("/// can select (the profile record's `configuration_schema_ref`; arm `json` =")
    lines.append("/// the schema id).")
    lines.append(f"union {UNION} {{")
    arms = []
    for s, root in zip(schemas, roots):
        arm = s.schema_id[len(SCHEMA_PREFIX):].replace(".", "_")
        arms.append(f"  {arm}:{root} (json: \"{s.schema_id}\")")
    lines.append(",\n".join(arms))
    lines.append("}")
    return "\n".join(lines) + "\n"


# --- main ----------------------------------------------------------------------

def declared_names(schema_dir: Path) -> dict[str, str]:
    names: dict[str, str] = {}
    for path in sorted(schema_dir.glob("*.fbs")):
        if path.name == FBS_OUT.name:
            continue
        for m in re.finditer(r"^\s*(?:table|struct|union|enum)\s+([A-Za-z_][A-Za-z0-9_]*)",
                             path.read_text(encoding="utf-8"), re.M):
            names.setdefault(m.group(1), path.name)
    return names


def generate() -> tuple[str, Generator]:
    included = load([SCHEMA_DIR / name for name in INCLUDES])
    declared = declared_names(SCHEMA_DIR)
    gen = Generator({**included.tables, **included.enums}, declared)
    if UNION in declared:
        raise Unmapped(f"{UNION} is declared in {declared[UNION]}")
    schemas = [load_value_schema(sid) for sid in SCHEMAS]
    roots = [gen.schema_root(s) for s in schemas]
    return render_fbs(gen, schemas, roots), gen


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--check", action="store_true",
                        help="write nothing; exit 1 when the output is stale")
    args = parser.parse_args()
    try:
        fbs, _ = generate()
    except (Unmapped, SchemaError) as exc:
        print(f"generate_runtime_configuration: {exc}", file=sys.stderr)
        return 2
    current = FBS_OUT.read_text(encoding="utf-8") if FBS_OUT.exists() else None
    if current == fbs:
        return 0
    if args.check:
        print(f"generate_runtime_configuration: stale {FBS_OUT.relative_to(REPO)}",
              file=sys.stderr)
        return 1
    FBS_OUT.write_text(fbs, encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
