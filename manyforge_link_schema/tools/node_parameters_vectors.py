#!/usr/bin/env python3
"""Test vectors of the engine's native node parameters (OD-493 guard; test
build only, never checked in).

    python3 manyforge_link_schema/tools/node_parameters_vectors.py --out FILE

Writes one JSON file test_node_parameters_native.cpp reads:
- `defaults`: node_id -> {parameter id: catalog default} (what the 0.4.1
  engine spliced from the L2 catalog, attempt_inputs.cpp:113-118);
- `kinds`: node_id -> its node_parameters.fbs table;
- `examples`: every node of every example Program (examples/*.scenario/
  program.yaml, examples/*.program.yaml; each literal checked against its
  catalog schema): its authored `parameters`, the Python
  reference digest (rfc8785 of the catalog defaults updated with the
  literals, the runner's resolution without sources), and its value sources
  with a sample value of the source's declared type;
- `samples`: per kind, structural samples built from node_parameters.fbs
  (every member present but one per exclusive group, each union arm and enum value in turn, every list
  at two or three items, nulls where nullable), and for each sample a list of
  paths to set (`sets`: segments, value, the Program value type when the
  destination is a Program value).
"""

from __future__ import annotations

import argparse
import glob
import json
import sys
from pathlib import Path
from typing import Any

HERE = Path(__file__).resolve().parent
PACKAGE = HERE.parent
REPO = PACKAGE.parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(REPO / "manyforge_behavior"))

import rfc8785  # noqa: E402
import yaml  # noqa: E402

import generate_node_parameters as gnp  # noqa: E402
import node_parameters_native as npn  # noqa: E402
from fbs_model import load  # noqa: E402
from manyforge_behavior.catalog_schema import validate_value  # noqa: E402

# Program value arm table -> ProgramValueType JSON name (the declared type).
ARM_VALUE_TYPE = {"BoolValue": "bool", "Int64Value": "int64", "Float64Value": "float64",
                  "TextValue": "string", "TextListValue": "string_list",
                  "StoredPose": "stored_pose", "TcpEntryReference": "tcp_entry"}
STORED_POSE = {"frame_ref": {"kind": "cell_frame"}, "position_m": [0.125, -0.25, 0.375],
               "orientation": {"rpy_deg": [0.0, 90.0, 45.5]}}
SOURCE_SAMPLES = {
    "bool": True, "int64": 7, "float64": 0.375, "string": "s0d_text", "scene_resource": "s0d_object",
    "string_list": ["s0d_a", "s0d_b"], "stored_pose": STORED_POSE,
    "cartesian_path": [STORED_POSE, {**STORED_POSE, "position_m": [0.5, 0.5, 0.5]}],
    "coordinate_position": {"kind": "linear_m", "value_m": 0.0125},
    "tcp_entry": {"target": {"component_id": "c", "command_target_id": "t"},
                  "frame": {"component_id": "c", "frame_id": "f"}},
}
EXPRESSION_TYPES = {"bool": "bool", "int": "int64", "float": "float64", "string": "string"}


def thaw(value: Any) -> Any:
    return npn.thaw(value)


def digest(value: Any) -> str:
    import hashlib
    return "sha256:" + hashlib.sha256(rfc8785.dumps(value)).hexdigest()


# --- examples --------------------------------------------------------------------

def program_files() -> list[Path]:
    files = glob.glob(str(REPO / "examples" / "*.scenario" / "program.yaml"))
    files += glob.glob(str(REPO / "examples" / "*.program.yaml"))
    return [Path(f) for f in sorted(files)]


def declared_type(document: dict, node: dict, path: str, source: dict, catalog) -> str:
    kind = source["kind"]
    if kind == "program_parameter":
        for p in document.get("parameters", []):
            if p["parameter_id"] == source["reference"]:
                return p["type"]
    elif kind in ("blackboard_key", "blackboard_field"):
        for k in document.get("blackboard", {}).get("keys", []):
            if k["key"] != source["reference"]:
                continue
            if kind == "blackboard_key":
                return k["type"]
            for f in k.get("fields", []):
                if f["field"] == source["field"]:
                    return f["type"]
    elif kind == "expression":
        entry = catalog.get(node["node_id"])
        root = path.split(".")[0].split("[")[0]
        parameter = next(p for p in entry.parameters if p.id == root)
        schema = catalog.schema_registry.resolve(parameter.schema)
        if "." not in path and "[" not in path and schema.schema_type in EXPRESSION_TYPES:
            return EXPRESSION_TYPES[schema.schema_type]
        return "float64"  # a nested expression destination is a number leaf (the vectors' samples)
    raise SystemExit(f"{node['instance_id']}.{path}: no declared type for {source}")


def examples(catalog, defaults: dict[str, dict]) -> list[dict]:
    out = []
    for path in program_files():
        text = path.read_text(encoding="utf-8")
        # JSON text in a .yaml file is read as JSON (YAML 1.1 reads 1e-05 as text).
        document = json.loads(text) if text.lstrip().startswith("{") else yaml.safe_load(text)
        roots = document["forest"] if "forest" in document else [document["tree"]]
        stack = list(roots)
        while stack:
            node = stack.pop(0)
            stack = list(node.get("children", [])) + stack
            literals = node.get("parameters", {})
            # Each literal against its catalog schema (the whole Program's
            # validation needs the expression engine, a separate build).
            entry = catalog.get(node["node_id"])
            by_id = {p.id: p for p in entry.parameters}
            for pid, value in literals.items():
                issues = validate_value(by_id[pid].schema, value, registry=catalog.schema_registry,
                                        path=f"{node['instance_id']}.{pid}")
                if issues:
                    raise SystemExit(f"{path}: {issues[0].path}: {issues[0].message}")
            resolved = {**defaults[node["node_id"]], **literals}
            sources = []
            for spath, source in (node.get("value_sources") or {}).items():
                vtype = declared_type(document, node, spath, source, catalog)
                sources.append({"path": spath, "value_type": vtype,
                                "value": SOURCE_SAMPLES[vtype]})
            out.append({"program": str(path.relative_to(REPO)), "instance_id": node["instance_id"],
                        "node_id": node["node_id"], "parameters": literals,
                        "digest": digest(resolved), "sources": sources})
    return out


# --- structural samples ----------------------------------------------------------

class Samples:
    def __init__(self, native: npn.Native):
        self.n = native

    def value(self, fi: npn.FieldInfo, v: int, depth: int) -> Any:
        if fi.is_map:
            entry = self.n.fields[fi.f.type][1]
            return {f"k{i}_{fi.f.name}": self.single(entry, v + i, depth + 1) for i in range(2)}
        if fi.vector:
            count = min(fi.capacity, 3) if fi.capacity else 2
            return [self.single(fi, v + i, depth + 1) for i in range(count)]
        return self.single(fi, v, depth)

    def single(self, fi: npn.FieldInfo, v: int, depth: int) -> Any:
        t = fi.f.type
        if fi.category == "string":
            return f"s{v}_{fi.f.name}"
        if fi.category == "scalar":
            native = npn.NATIVE_SCALAR[t]
            if native == "bool":
                return v % 2 == 0
            if native == "double":
                return 0.5 + 0.125 * (v % 7)
            if native == "std::int64_t":
                return -3 - (v % 5)
            return 2 + (v % 5)
        if fi.category == "enum":
            values = self.n.s.enums[t].values
            return values[v % len(values)].json
        if fi.category == "table":
            return self.table(t, v, depth + 1)
        return self.union(t, v, depth + 1)

    def table(self, t: str, v: int, depth: int) -> Any:
        fields = self.n.fields[t]
        if self.n.is_bare_table(t):
            (fi,) = fields
            if fi.presence == "nullable" and v % 2 == 0:
                return None
            return self.value(fi, v, depth)
        out = {}
        for k, fi in enumerate(fields):
            if fi.boxed and depth >= 2:
                continue
            if fi.vector and fi.f.type == t and depth >= 2:
                continue  # the recursive grammar: lists of itself only near the root
            if fi.presence == "nullable" and (v + k) % 3 == 0:
                out[fi.json] = None
                continue
            out[fi.json] = self.value(fi, v + k, depth)
        # The catalog's exclusive groups hold (OD-499 P8, the reader refuses
        # two members of one): one present member each, in turn by `v`.
        for group in self.n.groups.get(t, []):
            present = [fi.json for fi in group if fi.json in out]
            for name in present[:v % len(present)] + present[v % len(present) + 1:] if present else []:
                del out[name]
        return out

    def union(self, u: str, v: int, depth: int) -> Any:
        arms = self.n.arms(u)
        _, _, table, arm_json = arms[v % len(arms)]
        if self.n.union_bare[u]:
            if not self.n.object_arm(u, table):
                (fi,) = self.n.fields[table]
                if npn.NATIVE_SCALAR.get(fi.f.type) == "double":
                    return 0.25 + v  # non-integral: the reader keeps the float64 arm
                return self.value(fi, v, depth)
            return self.table(table, v, depth)
        out = self.table(table, v, depth)
        out[self.n.union_tag[u]] = arm_json
        return out

    # --- the paths to set ----------------------------------------------------

    def sets(self, table: str, sample: dict) -> list[dict]:
        out: list[dict] = []
        for fi in self.n.fields[table]:
            if fi.json in sample:
                self.walk_field(fi, sample[fi.json], [fi.json], out, None)
        return out

    def walk_field(self, fi: npn.FieldInfo, value: Any, path: list, out: list, hint: str | None) -> None:
        # The whole value, unchanged.
        if value is not None:
            out.append({"segments": path, "value": value, "value_type": hint})
        if value is None:
            return
        if fi.is_map:
            entry = self.n.fields[fi.f.type][1]
            for key, item in value.items():
                self.walk_single(entry, item, path + [key], out)
            added = path + ["s0d_added"]
            out.append({"segments": added, "value": next(iter(value.values())), "value_type":
                        self.hint_of(entry, next(iter(value.values())))})
            return
        if fi.vector:
            for i, item in enumerate(value):
                self.walk_single(fi, item, path + [i], out)
            return
        self.walk_single(fi, value, path, out, top=True)

    def hint_of(self, fi: npn.FieldInfo, value: Any) -> str | None:
        if fi.category != "union" or not self.n.union_bare[fi.f.type]:
            return None
        u = fi.f.type
        for _, _, table, _ in self.n.arms(u):
            if not self.n.object_arm(u, table):
                (afi,) = self.n.fields[table]
                kind = {"bool": bool, "double": float, "std::int64_t": int}.get(
                    npn.NATIVE_SCALAR.get(afi.f.type, ""), None)
                if afi.vector and isinstance(value, list):
                    return ARM_VALUE_TYPE[table]
                if afi.category == "string" and isinstance(value, str):
                    return ARM_VALUE_TYPE[table]
                if kind is bool and isinstance(value, bool):
                    return ARM_VALUE_TYPE[table]
                if kind is int and isinstance(value, int) and not isinstance(value, bool):
                    return ARM_VALUE_TYPE[table]
                if kind is float and isinstance(value, float):
                    return ARM_VALUE_TYPE[table]
            elif isinstance(value, dict):
                keys = {f.json for f in self.n.fields[table]}
                if set(value) <= keys:
                    return ARM_VALUE_TYPE[table]
        return None

    def walk_single(self, fi: npn.FieldInfo, value: Any, path: list, out: list, top: bool = False) -> None:
        hint = self.hint_of(fi, value)
        if not top:
            out.append({"segments": path, "value": value, "value_type": hint})
        if value is None:
            return
        if fi.category == "scalar":
            native = npn.NATIVE_SCALAR[fi.f.type]
            changed = (not value) if native == "bool" else (value + 0.25 if native == "double" else value + 1)
            out.append({"segments": path, "value": changed, "value_type": hint})
            return
        if fi.category == "string":
            out.append({"segments": path, "value": value + "_set", "value_type": hint})
            return
        if fi.category == "enum":
            return
        if fi.category == "table":
            if self.n.is_bare_table(fi.f.type):
                return
            for sub in self.n.fields[fi.f.type]:
                if sub.json in value:
                    self.walk_field(sub, value[sub.json], path + [sub.json], out, None)
            return
        # union: the held arm's members (a tag member is not a path).
        u = fi.f.type
        if not isinstance(value, dict):
            if self.n.union_bare[u] and isinstance(value, (int, float)) and not isinstance(value, bool):
                out.append({"segments": path, "value": value + 1, "value_type": hint})
            return
        for _, _, table, arm_json in self.n.arms(u):
            if self.n.union_bare[u]:
                if not self.n.object_arm(u, table) or self.hint_of(fi, value) != ARM_VALUE_TYPE.get(table):
                    continue
            elif value.get(self.n.union_tag[u]) != arm_json:
                continue
            for sub in self.n.fields[table]:
                if sub.json in value:
                    self.walk_field(sub, value[sub.json], path + [sub.json], out, None)
            return


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    fbs, gen, kinds = gnp.generate()
    native = npn.Native(load([gnp.FBS_OUT]), kinds, gen.catalog, gen.object_tables)
    catalog = gen.catalog
    defaults = {e.id: {p.id: thaw(p.default) for p in e.parameters if p.has_default}
                for e in catalog.entries}
    samples = Samples(native)
    sample_rows = []
    for node_id, table in kinds:
        variants = max([1] + [len(native.arms(fi.f.type)) for t in native.tables
                              for fi in native.fields[t] if fi.category == "union"])
        for v in range(variants):
            sample = samples.table(table, v, 0)
            sample_rows.append({"node_id": node_id, "variant": v, "parameters": sample,
                                "sets": samples.sets(table, sample)})
    out = {"catalog_digest": catalog.catalog_digest, "defaults": defaults,
           "kinds": {node_id: table for node_id, table in kinds},
           "examples": examples(catalog, defaults), "samples": sample_rows}
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(out, indent=1, sort_keys=True) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
