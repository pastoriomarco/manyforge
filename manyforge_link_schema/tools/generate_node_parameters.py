#!/usr/bin/env python3
"""Generate the typed node parameters from the node catalog (OD-470 (y), OD-493).

    python3 manyforge_link_schema/tools/generate_node_parameters.py [--check]
    python3 manyforge_link_schema/tools/generate_node_parameters.py --native-out DIR

OD-470 (y): "node parameters are typed tables generated from node_catalog.yaml
(catalog defaults become generated engine constants; a catalog change
regenerates the schema in the same commit, checked by CI)". OD-493: the
engine reads them by field, with native per-kind structs, the catalog
defaults as generated constants, setters for the value-sourced paths and a
canonical-JSON writer for `parameters_digest`.

Reads manyforge_behavior/resources/node_catalog.yaml through the validated
loader (manyforge_behavior.catalog.NodeCatalog: the closed schema language of
spec 440, catalog_schema.py) and writes:

- schema/node_parameters.fbs: one table `<Kind>Parameters` per node kind and
  the union `NodeParameters` (one arm per kind, in catalog order, arm `json`
  = the node_id), plus the tables, unions and enums of the catalog schemas the
  parameters use; and the catalog defaults typed (OD-470 (bb), decision 8):
  `<Kind>Defaults` / `<Type>Defaults` tables (the defaulted fields, same
  types, each nullable) and the unions `NodeCatalogDefaults` (arm json =
  node_id) and `SchemaTypeDefaults` (arm json = schema type name), which
  M3's full catalog carries and its JSON view spreads into the rows'
  `default` members (common.fbs `json_spread`). It includes only shared.fbs:
  every type it reuses lives there. Its header records the catalog's
  catalog_id, content_version and catalog_digest. A generated SCHEMA: kept
  in the repository, regenerated with the catalog in the same commit,
  checked by `--check` in CI (scripts/regen.py).
- with `--native-out DIR`, at build time only (OD-470 (bb): generated code is
  not checked in; CMakeLists.txt runs it), the engine's native parameters
  (node_parameters_native.py, which documents them):
  DIR/manyforge_link_schema/node_parameters_native.generated.hpp and
  DIR/node_parameters_native.generated.cpp. It refuses to run when the
  checked-in node_parameters.fbs is stale.

Mapping (catalog schema -> FlatBuffers, common.fbs conventions):
- A kind's parameters are all omittable (a parameter may be absent because a
  value source supplies it or the catalog default applies): scalars and enums
  `= null (omittable)`, the rest `(omittable)`.
- Inside a schema object: a `required` property is required (scalars always
  present); any other property is omittable.
- string -> string, float -> double, int -> ulong when the catalog's lower
  bound is >= 0, else long; bool -> bool; enum -> enum (value names as the
  catalog's, `name_ (json: ...)` where the text is not an identifier or is a
  C++ keyword). An enum is identified by its value set: ENUMS names a reused
  enum or a generated one several properties share; otherwise its name is
  the owner's name + the property's.
- `nullable` scalar: required -> `nullable`; optional (absent / null / value)
  -> a one-member wrapper table `Nullable<Type> (json_bare) { value
  (nullable) }`, the field omittable.
- array -> vector; `capacity` from the catalog's `length` / `max_items`
  (receiver rules), else from an existing constant (DERIVED_CAPACITIES; a
  list or map with neither has a Deployment bound in RUNTIME_CAPACITIES,
  `capacity: "runtime:<name>"`, else generation fails). `min_items`, `exactly_one`, `mutually_exclusive`,
  constraints and semantic types stay validator rules.
- object with `additional_properties: <schema>` -> `json_map` vector of
  `<Name>Entry { name (key), value }`.
- discriminated object (a required enum property that other properties'
  `required_when` / `allowed_when` name) -> union, one arm per enum value
  (arm table = the properties allowed for it, required where required_when
  names it), the field's `json_tag` = the enum property's name.
- key_value -> shared ProgramValue (`json_bare`; the arm by JSON kind and the
  declared key type, G1).
- component_interrupt_condition -> the recursive grammar of
  interrupt_condition.py (`ComponentInterruptCondition`).
- Reuse: an existing shared.fbs type is used only through REUSE / ENUMS
  below, and only when the shape built from the catalog is field-by-field
  identical to fbs_model's parse of it; any drift fails generation. A
  generated name that is declared anywhere else in schema/ fails generation.
- Names: a kind's table is CamelCase(node_id) + "Parameters", its NodeParameters
  arm the node_id with "." -> "_"; a schema type's table/union is
  CamelCase(type) unless RENAMES names it; an inline object is the owner's
  name + the property's; a discriminated arm table is the union's name + the
  arm's.
- Anything else in the schema language fails generation (no `Value`).

`--check` writes nothing and exits 1 when an output is stale (regen.py).
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Mapping

HERE = Path(__file__).resolve().parent
PACKAGE = HERE.parent
REPO = PACKAGE.parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(REPO / "manyforge_behavior"))

import node_parameters_native  # noqa: E402
from generate_link_schema import ABSENT_OR_NULL_MEMBERS  # noqa: E402
from fbs_model import Enum, Schema, SchemaError, Table, load  # noqa: E402
from retired_fields import reserve_fields  # noqa: E402
from manyforge_behavior import interrupt_condition  # noqa: E402
from manyforge_behavior.catalog import NodeCatalog  # noqa: E402
from manyforge_behavior.catalog_schema import CatalogSchema  # noqa: E402

CATALOG = REPO / "manyforge_behavior" / "resources" / "node_catalog.yaml"
SCHEMA_DIR = PACKAGE / "schema"
FBS_OUT = SCHEMA_DIR / "node_parameters.fbs"
# The files node_parameters.fbs includes; every reused type must be declared
# in them.
INCLUDES = ["shared.fbs"]

# Catalog path -> existing type (asserted identical). Paths:
# `schema_types.<type>[.<property>...]`, `#<arm>` for a discriminated arm.
REUSE = {
    "schema_types.vertical_alignment": "VerticalAlignment",
    "schema_types.target_reference": "TargetReference",
    "schema_types.frame_reference": "FrameReference",
    "schema_types.signal_reference": "SignalReference",
    "schema_types.collision_body_reference": "ComponentBodyRef",
    "schema_types.tcp_selector": "TcpSelector",
    "schema_types.tcp_selector#current": "CurrentTcp",
    "schema_types.tcp_selector#default_of_target": "DefaultTcpOfTarget",
    "schema_types.tcp_selector#entry": "TcpEntrySelector",
    "schema_types.pose_frame_ref": "PoseFrameRef",
    "schema_types.pose_frame_ref#cell_frame": "CellFrameReference",
    "schema_types.pose_frame_ref#target_frame": "ComponentFrameReference",
    "schema_types.pose_frame_ref#scene_resource": "SceneResourceReference",
    "schema_types.stored_pose": "StoredPose",
    "schema_types.stored_pose.orientation": "PoseOrientation",
    "schema_types.motion_pose.orientation": "PoseOrientation",
    "schema_types.cartesian_waypoint.orientation": "PoseOrientation",
    "schema_types.coordinate_effort_limit": "CoordinateEffort",
    "schema_types.coordinate_effort_limit#angular_newton_meter": "AngularEffort",
    "schema_types.coordinate_effort_limit#linear_newton": "LinearEffort",
    "schema_types.coordinate_position#angular_rad": "AngularPosition",
    "schema_types.coordinate_position#linear_m": "LinearPosition",
    "schema_types.planner_override": "PlannerOverride",
    "schema_types.pose_offset_envelope": "PickOffsetEnvelope",
    "schema_types.shape": "ProgramShape",
    "schema_types.shape#box": "ProgramBoxShape",
    "schema_types.shape#sphere": "SphereShape",
    "schema_types.shape#cylinder": "CylinderShape",
    "schema_types.shape#mesh": "ProgramMeshShape",
    "schema_types.motion_reference#cell_frame": "MotionCellFrameReference",
    "schema_types.motion_reference#component_frame": "MotionComponentFrameReference",
    "schema_types.motion_reference#component_body": "ComponentBodyReference",
    "schema_types.motion_reference#scene_resource": "MotionSceneResourceReference",
    "schema_types.motion_reference#runtime_object": "RuntimeObjectReference",
    "schema_types.collision_rule_selection#component": "CollisionRuleComponentSelection",
    "schema_types.collision_rule_selection#collision_body": "CollisionRuleCollisionBodySelection",
    "schema_types.collision_rule_selection#link": "CollisionRuleLinkSelection",
    "schema_types.collision_rule_selection#attached_object":
        "CollisionRuleAttachedObjectSelection",
    "schema_types.collision_rule_selection#scene_objects": "CollisionRuleSceneObjectsSelection",
    "schema_types.collision_rule_selection#active_tcp_contact_bodies":
        "CollisionRuleActiveTcpContactBodiesSelection",
}
# Enum value set -> enum name: an existing enum (asserted identical) or the
# name of a generated enum that several properties share.
ENUMS = {
    ("x", "y"): "ReferenceAxis",
    ("slope_matched", "straight_down"): "AlignmentMode",
    ("absolute", "relative"): "MotionTargetMode",
    ("default", "disable"): "MotionCacheMode",
    ("constant_speed", "time_optimal"): "CartesianSpeedMode",
    ("rrt", "rrt_connect"): "PlannerSearch",
    ("first", "rrt_star", "best_of_n"): "PlannerOptimize",
    ("first_feasible", "best_cost"): "PickSearchStrategy",
    ("signed_penetration", "binary_contact"): "ContactReleaseEvidenceMode",
    ("fail_closed", "allow_joint_space_fallback"): "CartesianFallbackPolicy",
    ("open", "closed", "pressure", "workpiece_grasped"): "PneumaticInputKind",
    ("play", "pause"): "SimulationStateRequest",
    ("inline_data_url", "http_url"): "ImageTransport",
    tuple(interrupt_condition.OPERATORS): "ComparisonOperator",
    # Generated, shared by several parameters.
    ("count", "pause"): "WhileHeldTime",
    ("success", "failure"): "NodeResultChoice",
    ("pause_for_operator", "condition_failure"): "ConditionFailurePolicy",
    ("joint", "linear"): "MoveMotionType",
    ("idle", "moving", "reached", "failed"): "GripperExpectedState",
    ("open", "closed"): "GripperNamedPreset",
    ("record", "alarm", "fail_node"): "IoNodeAnomalyReaction",
    ("record", "alarm"): "IoNodeAnomalyAlarmReaction",
    ("absent", "free", "carried"): "SceneObjectState",
    # Generated, renamed (the derived name is declared elsewhere).
    ("spring_back_hold", "soft_on_path", "hard_deceleration", "spring_back_fast"):
        "SignalStopMode",
    ("retry_motion_from_current_state", "acknowledge_and_continue", "retry_after_scene_repair",
     "replan_from_stopped_state"): "OfferedRecoveryAction",
}
# Generated names that would clash with a different shape elsewhere.
RENAMES = {
    "schema_types.coordinate_position": "CoordinatePositionParameter",
    "schema_types.motion_reference": "MotionReferenceParameter",
    "schema_types.collision_rule_selection": "CollisionRuleSelectionParameter",
    "schema_types.collision_rule": "CollisionRuleParameter",
    "schema_types.collision_rule_contact": "CollisionRuleContactParameter",
    "schema_types.collision_rule_release": "CollisionRuleReleaseParameter",
    "schema_types.joint_dynamics_limit": "JointDynamicsLimitParameter",
    "schema_types.vertical_plane": "VerticalPlaneParameter",
    "schema_types.pick_synthesis": "PickSynthesisParameter",
}
# Lists and maps the catalog does not bound (no `length` / `max_items`): the
# capacity is an existing constant of the code that bounds the same rows
# (L2-DOCUMENTS-042.md §3; OD-493: "capacities from existing constants"). Each
# constant is read from its file at generation and must still hold the value.
# Catalog path -> (constant, file under the repository).
DERIVED_CAPACITIES = {
    "schema_types.per_joint_dynamics_limits":
        ("kMaxOperationParticipants",
         "manyforge_core/include/manyforge_core/types/operation_intent.hpp"),
    "entries.assistant.query_model.template_variables":
        ("kMaximumAssistantRows", "manyforge_deployment/src/assistant_settings_codec.cpp"),
    "entries.operator.request_choice.hold_motion":
        ("kMaxProgramExecutionGroups",
         "manyforge_core/include/manyforge_core/types/program_contract.hpp"),
    "entries.motion.stop_groups.groups":
        ("kMaxProgramExecutionGroups",
         "manyforge_core/include/manyforge_core/types/program_contract.hpp"),
}
# Lists bounded by a Deployment fact (`capacity: "runtime:<RuntimeCapacity>"`,
# common.fbs): OD-496 (18), the Mock input rows name distinct signals of the
# Deployment (duplicates already refused), so its signal count bounds them.
RUNTIME_CAPACITIES = {
    "entries.data.exchange.inputs": "program_value_list_items",
    "entries.data.exchange.outputs": "program_value_list_items",
    "entries.motion.move_until_signal.mock_simulation": "io_signals",
    "entries.motion.probe_search.mock_simulation": "io_signals",
    "entries.io.get_input.mock_simulation": "io_signals",
    "entries.io.check_input.mock_simulation": "io_signals",
    "entries.io.wait_for_input.mock_simulation": "io_signals",
}


def derived_capacity(path: str) -> tuple[int, str] | None:
    """(value, citation) of a DERIVED_CAPACITIES row, read from its file."""
    row = DERIVED_CAPACITIES.get(path)
    if row is None:
        return None
    name, file = row
    text = (REPO / file).read_text(encoding="utf-8")
    m = re.search(rf"\b{name}\s*=\s*(\d+)U?\s*;", text)
    if m is None:
        raise Unmapped(f"{path}: capacity constant {name} not found in {file}")
    return int(m.group(1)), f"{name} ({file})"


# ProgramValue / ComparisonValue arms per Program value type.
VALUE_ARMS = {
    "bool": "bool_value", "int64": "int64_value", "float64": "float64_value",
    "string": "text_value", "string_list": "text_list_value", "stored_pose": "stored_pose_value",
    "tcp_entry": "tcp_entry_value",
}

FBS_HEADER = ("// Generated by manyforge_link_schema/tools/generate_node_parameters.py from\n"
              "// manyforge_behavior/resources/node_catalog.yaml. Do not edit.\n")
CPP_KEYWORDS = set("""alignas alignof and and_eq asm auto bitand bitor bool break case catch char
char8_t char16_t char32_t class compl concept const consteval constexpr constinit const_cast
continue co_await co_return co_yield decltype default delete do double dynamic_cast else enum
explicit export extern false float for friend goto if inline int long mutable namespace new
noexcept not not_eq nullptr operator or or_eq private protected public register
reinterpret_cast requires return short signed sizeof static static_assert static_cast struct
switch template this thread_local throw true try typedef typeid typename union unsigned using
virtual void volatile wchar_t while xor xor_eq NONE""".split())
SCALAR_ALIAS = {"int64": "long", "uint64": "ulong", "float64": "double", "int32": "int",
                "uint32": "uint", "uint8": "ubyte", "int8": "byte"}
CPP_SCALAR = {"bool": "bool", "long": "std::int64_t", "ulong": "std::uint64_t", "double": "double"}


class Unmapped(Exception):
    """A catalog construct this generator has no mapping for (STOP: report it)."""


def camel(text: str) -> str:
    return "".join(part[:1].upper() + part[1:] for part in re.split(r"[._\-]", text) if part)


def ident(value: str) -> tuple[str, dict[str, str]]:
    """An enum value / union arm name for a JSON text, with `json` when it differs."""
    if re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", value) and value not in CPP_KEYWORDS:
        return value, {}
    name = re.sub(r"[^A-Za-z0-9_]", "_", value) + "_"
    return name, {"json": value}


# --- declarations ----------------------------------------------------------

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
    arms: list[tuple[str, str, dict[str, str]]]  # (arm, table, attrs)
    doc: list[str]


@dataclass
class EnumDecl:
    name: str
    values: list[str]  # JSON texts
    doc: list[str]


def _norm_type(t: str) -> str:
    return SCALAR_ALIAS.get(t, t)


def _field_shape(f, union_names: set[str]) -> tuple:
    # Capacities are the schema's rule (OD-491 (160)), not part of the catalog's shape.
    attrs = {k: v for k, v in f.attrs.items() if k not in ("capacity", "string_capacity")}
    if f.type in union_names:
        attrs.setdefault("json_tag", "kind")
    return (_norm_type(f.type), f.vector, f.default, tuple(sorted(attrs.items())))


class Generator:
    def __init__(self, catalog: NodeCatalog, existing: dict[str, Table | Enum],
                 declared: dict[str, str]):
        self.catalog = catalog
        self.registry = catalog.schema_registry
        self.existing = existing  # name -> declaration in INCLUDES
        self.declared = declared  # every name declared in schema/ -> file
        self.decls: dict[str, TableDecl | UnionDecl | EnumDecl] = {}
        self.enum_decls: dict[str, EnumDecl] = {}
        self.enum_users: dict[tuple[str, ...], str] = {}  # values -> name
        self.reused: dict[str, set[str]] = {}  # existing name -> catalog paths
        self.capacities: list[tuple[str, int | str, str]] = []
        self.wrappers: list[str] = []
        # Catalog object tables built (for the defaults): fbs table -> schema.
        self.object_tables: dict[str, CatalogSchema] = {}
        self.union_of: dict[int, str] = {}  # id(discriminated schema) -> union
        self.table_of_path: dict[str, str] = {}  # catalog path -> its table

    # --- names and reuse ---------------------------------------------------

    def _new_name(self, name: str, path: str) -> str:
        where = self.declared.get(name)
        if where is not None:
            raise Unmapped(f"{path}: generated name {name} is declared in {where}; "
                           "add a RENAMES entry or a REUSE entry")
        return name

    def _existing(self, name: str, path: str) -> Table | Enum:
        decl = self.existing.get(name)
        if decl is None:
            where = self.declared.get(name, "nowhere")
            raise Unmapped(f"{path}: reused {name} must be declared in {INCLUDES} "
                           f"(found in {where})")
        self.reused.setdefault(name, set()).add(path)
        return decl

    def _union_names(self) -> set[str]:
        names = {n for n, d in self.existing.items() if isinstance(d, Enum) and d.is_union}
        return names | {n for n, d in self.decls.items() if isinstance(d, UnionDecl)}

    def _assert_table(self, name: str, cand: TableDecl, path: str) -> None:
        old = self._existing(name, path)
        if not isinstance(old, Table):
            raise Unmapped(f"{path}: {name} is not a table")
        unions = self._union_names()
        # C20: the listed 0.4.2 members are `absent_or_null`, not `omittable`.
        for f in cand.fields:
            if (name, f.name) in ABSENT_OR_NULL_MEMBERS and "omittable" in f.attrs:
                del f.attrs["omittable"]
                f.attrs["absent_or_null"] = "true"
        got = {f.name: _field_shape(f, unions) for f in old.fields}
        want = {f.name: _field_shape(f, unions) for f in cand.fields}
        if got != want:
            raise Unmapped(f"{path}: reused table {name} differs from the catalog shape:\n"
                           f"  schema:  {sorted(got.items())}\n  catalog: {sorted(want.items())}")

    def _assert_union(self, name: str, cand: UnionDecl, path: str) -> None:
        old = self._existing(name, path)
        if not isinstance(old, Enum) or not old.is_union:
            raise Unmapped(f"{path}: {name} is not a union")
        got = {v.json: v.table for v in old.values if v.name != "NONE"}
        want = {attrs.get("json", arm): table for arm, table, attrs in cand.arms}
        if got != want:
            raise Unmapped(f"{path}: reused union {name} differs: schema {got}, catalog {want}")

    def _add(self, decl: TableDecl | UnionDecl | EnumDecl) -> None:
        if isinstance(decl, TableDecl):
            names = {f.name for f in decl.fields}
            for f in decl.fields:
                if f.type in self._union_names() and f.name + "_type" in names:
                    raise Unmapped(f"{decl.name}: {f.name}_type clashes with flatc's union "
                                   f"type field of {f.name}")
        prior = self.decls.get(decl.name)
        if prior is not None:
            if prior != decl:
                raise Unmapped(f"{decl.name} generated twice with different shapes")
            return
        self.decls[decl.name] = decl

    # --- enums -------------------------------------------------------------

    def enum(self, values: tuple[str, ...], derived: str, path: str) -> str:
        name = ENUMS.get(values)
        if name is None:
            prior = self.enum_users.get(values)
            if prior is not None and prior != derived:
                raise Unmapped(f"{path}: enum {list(values)} is used as {prior} and {derived}; "
                               "add an ENUMS entry")
            name = derived
        self.enum_users[values] = name
        if name in self.existing and values in ENUMS:
            old = self._existing(name, path)
            if not isinstance(old, Enum) or old.is_union or \
                    {v.json for v in old.values} != set(values):
                raise Unmapped(f"{path}: reused enum {name} differs from {list(values)}")
            return name
        prior_decl = self.enum_decls.get(name)
        if prior_decl is not None:
            if tuple(prior_decl.values) != values:
                raise Unmapped(f"{path}: enum name {name} used for two value sets")
            if f"/// {path}" not in prior_decl.doc:
                prior_decl.doc.append(f"/// {path}")
            return name
        self._new_name(name, path)
        decl = EnumDecl(name, list(values), [f"/// {path}"])
        self.enum_decls[name] = decl
        return name

    def enum_value_name(self, enum: str, json_value: str) -> str:
        old = self.existing.get(enum)
        if isinstance(old, Enum):
            return next(v.name for v in old.values if v.json == json_value)
        return ident(json_value)[0]

    # --- schemas -----------------------------------------------------------

    def field(self, schema: CatalogSchema, name: str, path: str, owner: str,
              presence: str) -> FieldDecl:
        """presence: "required" or "omittable"."""
        ref_name = schema.ref.rsplit("/", 1)[-1] if schema.is_ref() else None
        type_path = f"schema_types.{ref_name}" if ref_name else path
        c = self.registry.resolve(schema)
        t = c.schema_type
        if t in ("string", "float", "int", "bool", "enum"):
            if t == "enum":
                ftype = self.enum(tuple(c.enum_values), owner + camel(name), path)
            elif t == "int":
                lower = [c.constraints.get(k) for k in ("min_inclusive", "min_exclusive")]
                ftype = "ulong" if any(v is not None and v >= 0 for v in lower) else "long"
            else:
                ftype = {"string": "string", "float": "double", "bool": "bool"}[t]
            return self._scalar(ftype, name, presence, c.nullable, path)
        if t == "key_value":
            arms = self._existing("ProgramValue", path)
            have = {v.name for v in arms.values}
            missing = [v for v in c.value_types if VALUE_ARMS.get(v) not in have]
            if missing:
                raise Unmapped(f"{path}: ProgramValue has no arm for {missing}")
            return FieldDecl(name, "ProgramValue", attrs={presence: "true", "json_bare": "true"},
                             doc=[f"/// Program value of type {' | '.join(c.value_types)}"
                                  + (f" (the declared type of `{c.value_type_from_key}`)"
                                     if c.value_type_from_key else "") + "."])
        if t == "component_interrupt_condition":
            return FieldDecl(name, self.interrupt_grammar(), attrs={presence: "true"})
        if t == "array":
            return self._array(c, name, path, owner, presence, ref_name)
        if t == "object":
            if c.additional_property_schema is not None:
                return self._map(c, name, type_path, owner, presence, ref_name)
            if self._discriminator(c, type_path) is not None:
                uname, tag = self.union(c, type_path, ref_name or owner + camel(name))
                return FieldDecl(name, uname, attrs={presence: "true", "json_tag": tag})
            tname = self.table(c, type_path, ref_name and camel(ref_name) or owner + camel(name))
            return FieldDecl(name, tname, attrs={presence: "true"})
        raise Unmapped(f"{path}: schema type {t!r} has no mapping")

    def _scalar(self, ftype: str, name: str, presence: str, nullable: bool,
                path: str) -> FieldDecl:
        is_string = ftype == "string"
        if nullable and presence == "omittable":
            # absent / null / value: a one-member wrapper, its member nullable.
            wrapper = "Nullable" + camel(ftype)
            if wrapper not in self.decls:
                self._new_name(wrapper, path)
            self._add(TableDecl(wrapper, [self._scalar(ftype, "value", "nullable", False, path)],
                                ["/// A member that may be absent, null or a value: the field",
                                 "/// absent = member left out; `value` absent = JSON null",
                                 "/// (`json_bare`: the JSON is `value` alone)."],
                                {"json_bare": "true"}))
            self.wrappers.append(path)
            return FieldDecl(name, wrapper, attrs={"omittable": "true"})
        if nullable:
            presence = "nullable"
        if is_string:
            attrs = {"required": "true"} if presence == "required" else {presence: "true"}
            return FieldDecl(name, "string", attrs=attrs)
        if presence == "required":
            return FieldDecl(name, ftype)
        return FieldDecl(name, ftype, default="null", attrs={presence: "true"})

    def _array(self, c: CatalogSchema, name: str, path: str, owner: str, presence: str,
               ref_name: str | None) -> FieldDecl:
        item = c.items
        assert item is not None
        item_path = f"schema_types.{ref_name}[]" if ref_name else f"{path}[]"
        item_c = self.registry.resolve(item)
        if item_c.schema_type in ("array", "key_value", "component_interrupt_condition",
                                  "interrupt_condition") or item_c.nullable:
            raise Unmapped(f"{item_path}: array of {item_c.schema_type} has no mapping")
        elem = self.field(item, "item", item_path, owner + camel(name), "required")
        attrs = {presence: "true"}
        for key in ("json_tag",):
            if key in elem.attrs:
                attrs[key] = elem.attrs[key]
        bound = c.length if c.length is not None else c.max_items
        doc = []
        if bound is not None:
            attrs["capacity"] = str(bound)
            self.capacities.append((path, bound, "length" if c.length is not None else "max_items"))
        else:
            doc = self._derived(path, attrs)
        return FieldDecl(name, elem.type, vector=True, attrs=attrs, doc=doc)

    def _derived(self, path: str, attrs: dict[str, str]) -> list[str]:
        """The capacity of a list or map the catalog does not bound."""
        derived = derived_capacity(path)
        if derived is not None:
            attrs["capacity"] = str(derived[0])
            self.capacities.append((path, derived[0], derived[1]))
            return [f"/// Capacity {derived[0]}: {derived[1]}."]
        runtime = RUNTIME_CAPACITIES.get(path)
        if runtime is None:
            raise Unmapped(f"{path}: a list or map without a catalog bound; add a "
                           "DERIVED_CAPACITIES row (an existing constant) or report it")
        attrs["capacity"] = f'"runtime:{runtime}"'
        self.capacities.append((path, f"runtime:{runtime}", "OD-496 (18)"))
        if path.startswith("entries.data.exchange."):
            return [f"/// Capacity runtime:{runtime}: fields declared by the selected operation (OD-567)."]
        return [f"/// Capacity runtime:{runtime}: the Deployment's I/O signals (OD-496 (18))."]

    def _map(self, c: CatalogSchema, name: str, path: str, owner: str, presence: str,
             ref_name: str | None) -> FieldDecl:
        if c.properties:
            raise Unmapped(f"{path}: an object with properties and additional_properties")
        base = RENAMES.get(path) or (camel(ref_name) if ref_name else owner + camel(name))
        entry = self._new_name(base + "Entry", path)
        value = self.field(c.additional_property_schema, "value", f"{path}.*", base, "required")
        key = FieldDecl("name", "string", attrs={"key": "true", "required": "true"})
        self._add(TableDecl(entry, [key, value],
                            [f"/// One member of {path} (`json_map`: name -> value)."]))
        attrs = {presence: "true", "json_map": "true"}
        doc = self._derived(path, attrs)
        return FieldDecl(name, entry, vector=True, attrs=attrs, doc=doc)

    def _discriminator(self, c: CatalogSchema, path: str) -> str | None:
        conditioned = {k for p in c.properties.values()
                       for k in (*p.required_when, *p.allowed_when)}
        if not conditioned:
            return None
        if len(conditioned) != 1:
            raise Unmapped(f"{path}: conditions on several members {sorted(conditioned)}")
        (tag,) = conditioned
        sel = c.properties.get(tag)
        if sel is None or tag not in c.required or self.registry.resolve(sel).schema_type != "enum":
            raise Unmapped(f"{path}: condition member {tag} is not a required enum")
        if c.exactly_one or c.mutually_exclusive:
            raise Unmapped(f"{path}: groups on a discriminated object")
        return tag

    def union(self, c: CatalogSchema, path: str, base: str) -> tuple[str, str]:
        tag = self._discriminator(c, path)
        assert tag is not None
        reused = REUSE.get(path)
        uname = reused or RENAMES.get(path) or camel(base)
        values = self.registry.resolve(c.properties[tag]).enum_values

        def listed(cond: Mapping[str, Any], value: str) -> bool | None:
            if tag not in cond:
                return None
            want = cond[tag]
            return value in want if isinstance(want, tuple) else value == want

        arms = []
        for value in values:
            arm_path = f"{path}#{value}"
            fields = []
            for pname, p in c.properties.items():
                if pname == tag:
                    continue
                allowed = listed(p.allowed_when, value)
                if allowed is False:
                    continue
                required = bool(listed(p.required_when, value))
                fields.append(self.field(p, pname, f"{path}.{pname}", uname + camel(value),
                                         "required" if required else "omittable"))
            arm_name, attrs = ident(value)
            cand = TableDecl(REUSE.get(arm_path) or uname + camel(value), fields,
                             [f"/// {arm_path}."])
            if arm_path in REUSE:
                self._assert_table(cand.name, cand, arm_path)
            else:
                self._new_name(cand.name, arm_path)
                self._add(cand)
                self.object_tables[cand.name] = CatalogSchema(
                    schema_type="object",
                    properties={k: c.properties[k] for k in (f.name for f in fields)})
            arms.append((arm_name, cand.name, attrs))
        cand_u = UnionDecl(uname, arms, [f"/// {path}, json_tag \"{tag}\"."])
        if reused:
            self._assert_union(uname, cand_u, path)
        else:
            self._new_name(uname, path)
            self._add(cand_u)
        self.union_of[id(c)] = uname
        return uname, tag

    def table(self, c: CatalogSchema, path: str, base: str) -> str:
        if any(p.required_when or p.allowed_when for p in c.properties.values()):
            raise Unmapped(f"{path}: conditions without a discriminator")
        reused = REUSE.get(path)
        name = reused or RENAMES.get(path) or base
        fields = [self.field(p, pname, f"{path}.{pname}", name,
                             "required" if pname in c.required else "omittable")
                  for pname, p in c.properties.items()]
        doc = [f"/// {path}."]
        for kind, groups in (("exactly one of", c.exactly_one),
                             ("at most one of", c.mutually_exclusive)):
            for g in groups:
                doc.append(f"/// Validator rule: {kind} {', '.join(g)}.")
        cand = TableDecl(name, fields, doc)
        if reused:
            self._assert_table(name, cand, path)
        else:
            self._new_name(name, path)
            self._add(cand)
        self.object_tables[name] = c
        self.table_of_path[path] = name
        return name

    def interrupt_grammar(self) -> str:
        path = "component_interrupt_condition"
        cond, compare, operand = ("ComponentInterruptCondition", "ComponentInterruptCompare",
                                  "ComponentInterruptOperand")
        if cond in self.decls:
            return cond
        if self.enum(tuple(interrupt_condition.OPERATORS), "", path) != "ComparisonOperator":
            raise Unmapped(f"{path}: operators differ from ComparisonOperator")
        literal = self._existing("ComparisonValue", path)
        literal_arms = {v.name for v in literal.values if v.name != "NONE"}
        if literal_arms != {VALUE_ARMS[t] for t in ("bool", "int64", "float64", "string")}:
            raise Unmapped(f"{path}: ComparisonValue arms {literal_arms} differ from the "
                           "literal types bool, int64, float64, string")
        self._existing("SignalReference", path)
        bound = str(interrupt_condition.MAX_CONDITION_NODES)
        for name in (cond, compare, operand):
            self._new_name(name, path)
        self._add(TableDecl(operand, [
            FieldDecl("signal", "SignalReference", attrs={"omittable": "true"}),
            FieldDecl("key", "string", attrs={"omittable": "true"}),
        ], ["/// A compare operand: exactly one of `signal` (a direct signal reference)",
            "/// or `key` (a declared scalar blackboard key) (interrupt_condition.py",
            "/// _check_operand)."]))
        self._add(TableDecl(compare, [
            FieldDecl("operand", operand, attrs={"required": "true"}),
            FieldDecl("op", "ComparisonOperator"),
            FieldDecl("value", "ComparisonValue", attrs={"required": "true", "json_bare": "true"}),
        ], ["/// `{operand, op, value}`: value is a typed literal (bool, int64 within",
            "/// +-(2^53-1), float64, string; interrupt_condition.py literal_type)."]))
        self._add(TableDecl(cond, [
            FieldDecl("all", cond, vector=True, attrs={"omittable": "true", "capacity": bound}),
            FieldDecl("any", cond, vector=True, attrs={"omittable": "true", "capacity": bound}),
            FieldDecl("not", cond, attrs={"omittable": "true"}),
            FieldDecl("compare", compare, attrs={"omittable": "true"}),
        ], ["/// The per-node interrupt condition (interrupt_condition.py, direct references):",
            "/// `{all:[C]} | {any:[C]} | {not:C} | {compare:...}`, exactly one member.",
            f"/// Validator rules: at most {bound} nodes, depth {interrupt_condition.MAX_CONDITION_DEPTH};",
            f"/// capacity {bound}: MAX_CONDITION_NODES (interrupt_condition.py), the list bound;",
            f"/// nesting {interrupt_condition.MAX_CONDITION_DEPTH}: MAX_CONDITION_DEPTH, the verifier's depth (D8)."],
            {"nesting": str(interrupt_condition.MAX_CONDITION_DEPTH)}))
        self.capacities.append((f"{path}.all/any", int(bound), "MAX_CONDITION_NODES"))
        return cond

    # --- kinds -------------------------------------------------------------

    def kinds(self) -> list[tuple[str, str]]:
        out = []
        for entry in self.catalog.entries:
            name = self._new_name(camel(entry.id) + "Parameters", entry.id)
            fields = []
            for p in entry.parameters:
                path = f"entries.{entry.id}.{p.id}"
                f = self.field(p.schema, p.id, path, camel(entry.id), "omittable")
                if p.has_default:
                    f.doc.append(f"/// Catalog default: {json.dumps(_thaw(p.default))}.")
                if p.required:
                    f.doc.append("/// Required: a literal or a value source.")
                fields.append(f)
            self._add(TableDecl(name, fields, [f"/// {entry.id} (entries[{entry.id}])."]))
            out.append((entry.id, name))
        return out

    # --- catalog defaults, typed (M3's full catalog; OD-470 (bb), decision 8) --

    def _defaults_table(self, name: str, source: TableDecl, ids: list[str], path: str) -> str:
        """`<Source>Defaults`: the source table's fields that have a catalog
        default, same types, each `nullable` (a null default is the absent
        field; JSON null)."""
        by_json = {f.attrs.get("json", f.name): f for f in source.fields}
        fields = []
        for pid in ids:
            f = by_json.get(pid)
            if f is None:
                raise Unmapped(f"{path}.{pid}: a default without a generated field")
            attrs = {k: v for k, v in f.attrs.items()
                     if k not in ("omittable", "nullable", "required")}
            attrs["nullable"] = "true"
            is_scalar = _norm_type(f.type) in CPP_SCALAR or f.type in self.enum_decls or (
                isinstance(self.existing.get(f.type), Enum) and not self.existing[f.type].is_union)
            fields.append(FieldDecl(f.name, f.type, f.vector,
                                    "null" if is_scalar and not f.vector else None, attrs,
                                    [f"/// Catalog default of {path}.{pid}."]))
        self._new_name(name, path)
        self._add(TableDecl(name, fields, [f"/// The catalog defaults of {path} (spread into its",
                                           "/// rows' `default` members, common.fbs `json_spread`)."]))
        return name

    def defaults_unions(self, kinds: list[tuple[str, str]]) -> list[UnionDecl]:
        """NodeCatalogDefaults (one arm per node kind with parameter defaults,
        arm json = node_id) and SchemaTypeDefaults (one arm per schema type
        whose properties have defaults, arm json = the type's name)."""
        kind_arms = []
        for entry, (node_id, table) in zip(self.catalog.entries, kinds):
            ids = [p.id for p in entry.parameters if p.has_default]
            if ids:
                name = self._defaults_table(camel(node_id) + "Defaults", self.decls[table], ids,
                                            f"entries.{node_id}")
                kind_arms.append((node_id.replace(".", "_"), name, {"json": node_id}))
        type_arms = []
        for tname, schema in self.registry.types.items():
            c = self.registry.resolve(schema)
            if c.schema_type != "object":
                continue
            ids = [pid for pid, p in c.properties.items() if p.has_default]
            if not ids:
                continue
            path = f"schema_types.{tname}"
            table = self.table_of_path.get(path)
            if table is None or not isinstance(self.decls.get(table), TableDecl):
                raise Unmapped(f"{path}: defaults on a schema type with no generated table")
            name = self._defaults_table(table + "Defaults", self.decls[table], ids, path)
            type_arms.append((tname, name, {"json": tname}))
        out = [UnionDecl("NodeCatalogDefaults", kind_arms,
                         ["/// A catalog entry's parameter defaults (l2.fbs CatalogEntry.defaults)."]),
               UnionDecl("SchemaTypeDefaults", type_arms,
                         ["/// A schema type's member defaults (l2.fbs CatalogSchemaType.defaults)."])]
        for u in out:
            self._new_name(u.name, "defaults")
            self._add(u)
        return out


def _thaw(value: Any) -> Any:
    if isinstance(value, Mapping):
        return {k: _thaw(v) for k, v in value.items()}
    if isinstance(value, tuple):
        return [_thaw(v) for v in value]
    return value


# --- .fbs text ---------------------------------------------------------------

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
    """Dependencies first (flatc needs enums and unions before their use)."""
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
        elif isinstance(decl, UnionDecl):
            for _, table, _ in decl.arms:
                visit(table)
        out.append(decl)

    for name in gen.decls:
        visit(name)
    return out


def render_fbs(gen: Generator, kinds: list[tuple[str, str]]) -> str:
    cat = gen.catalog
    lines = [FBS_HEADER.rstrip("\n"), "//",
             f"// catalog_id: {cat.catalog_id}",
             f"// content_version: {cat.content_version}",
             f"// catalog_digest: {cat.catalog_digest}",
             "//",
             "// The authored parameters of a Program node, per catalog node kind (OD-470 (y)).",
             "// Producer: the Manager's L2 encoder, from the stored Program's node",
             "// `parameters` (authored literals only: program_contract.cpp:486-547 copies them).",
             "// Consumer: the engine, through its native form (generated at build time,",
             "// node_parameters_native.generated.hpp, OD-493): the catalog defaults of the",
             "// build's own catalog, then these literals, then the value sources.",
             "// Mapping rules and the reuse map: tools/generate_node_parameters.py.",
             "// A catalog change regenerates this file in the same commit (regen.py --check).",
             "// Table comments name the catalog path the type is generated from.",
             ""]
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
    kind_names = {name for _, name in kinds}
    body = [d for d in _order(gen) if d.name not in kind_names]
    for decl in body + [gen.decls[name] for _, name in kinds]:
        lines += decl.doc
        if isinstance(decl, UnionDecl):
            arms = [f"  {arm}:{table}{_attrs_text(attrs)}" for arm, table, attrs in decl.arms]
            lines.append(f"union {decl.name} {{")
            lines.append(",\n".join(arms))
            lines.append("}")
        elif not decl.fields:
            lines.append(f"table {decl.name}{_attrs_text(decl.attrs)} {{}}")
        else:
            lines.append(f"table {decl.name}{_attrs_text(decl.attrs)} {{")
            for index, f in enumerate(decl.fields):
                reserve_fields(lines, decl.name, index)
                lines += ["  " + d for d in f.doc]
                ftype = f"[{f.type}]" if f.vector else f.type
                default = f" = {f.default}" if f.default is not None else ""
                lines.append(f"  {f.name}:{ftype}{default}{_attrs_text(f.attrs)};")
            lines.append("}")
        lines.append("")
    lines.append("/// A node's parameters, the arm named by the node's `node_id` (one arm per")
    lines.append("/// catalog entry, in catalog order).")
    lines.append("union NodeParameters {")
    arms = []
    for node_id, name in kinds:
        arms.append(f"  {node_id.replace('.', '_')}:{name} (json: \"{node_id}\")")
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


def generate() -> tuple[str, Generator, list[tuple[str, str]]]:
    catalog = NodeCatalog(CATALOG)
    included: Schema = load([SCHEMA_DIR / name for name in INCLUDES])
    gen = Generator(catalog, {**included.tables, **included.enums}, declared_names(SCHEMA_DIR))
    kinds = gen.kinds()
    gen.defaults_unions(kinds)
    return render_fbs(gen, kinds), gen, kinds


def native(gen: Generator, kinds: list[tuple[str, str]]) -> tuple[str, str]:
    """The engine's native parameters (node_parameters_native.py), from the
    checked-in node_parameters.fbs (what flatc compiles) and the catalog."""
    schema = load([FBS_OUT])
    return node_parameters_native.render(schema, kinds, gen.catalog, gen.object_tables)


def write(path: Path, text: str) -> None:
    # Always written: the build's custom command needs its outputs newer than
    # its inputs.
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--check", action="store_true",
                        help="write nothing; exit 1 when node_parameters.fbs is stale")
    parser.add_argument("--native-out", type=Path,
                        help="build folder: write the engine's native parameters "
                             f"(OUT/manyforge_link_schema/{node_parameters_native.HPP_NAME}, "
                             f"OUT/{node_parameters_native.CPP_NAME}) only (CMake)")
    args = parser.parse_args()
    try:
        fbs, gen, kinds = generate()
        current = FBS_OUT.read_text(encoding="utf-8") if FBS_OUT.exists() else None
        if args.native_out is not None:
            # Build time (OD-470 (bb)): generated code is never checked in. It
            # must match the schema flatc compiles, the checked-in file.
            if current != fbs:
                print(f"generate_node_parameters: stale {FBS_OUT.relative_to(REPO)}; "
                      "regenerate it (scripts/regen.py)", file=sys.stderr)
                return 1
            hpp, cpp = native(gen, kinds)
            write(args.native_out / "manyforge_link_schema" / node_parameters_native.HPP_NAME, hpp)
            write(args.native_out / node_parameters_native.CPP_NAME, cpp)
            return 0
    except (Unmapped, SchemaError, node_parameters_native.NativeError) as exc:
        print(f"generate_node_parameters: {exc}", file=sys.stderr)
        return 2
    # The generated SCHEMA is kept in the repository (OD-470 (y): a catalog
    # change regenerates it in the same commit; CI checks it with --check).
    if current == fbs:
        return 0
    if args.check:
        print(f"generate_node_parameters: stale {FBS_OUT.relative_to(REPO)}", file=sys.stderr)
        return 1
    FBS_OUT.write_text(fbs, encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
