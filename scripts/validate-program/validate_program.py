#!/usr/bin/env python3
"""Validate a ManyForge Program file the way ManyForge itself loads it.

  scripts/validate-program/validate.sh <file.program.yaml> [--write-revision] [--json]

Checks, in order (each stage stops on the first error and prints it):
  1. strict YAML/JSON load (no anchors, no duplicate keys, JSON-compatible scalars)
  2. program_revision content identity (skippable with --write-revision, which computes
     the correct revision, rewrites the file without YAML anchors and re-checks)
  3. Program.from_dict against the real node catalog, authoring mode (the composer's first pass)
  4. Program.from_dict on the normalized document, strict mode (the composer's second pass)
  5. lint warnings: declared parameters no node binds, blackboard keys no node uses

Exit code 0 = valid (warnings allowed), 1 = invalid, 2 = usage/environment problem.
Expressions are checked by ManyForge's C++ expression engine through its binding
(manyforge_headless_py, built by scripts/build-expression-binding.sh); the directory
named by MANYFORGE_EXPRESSION_BINDING_DIR goes on the import path. A Program with
expressions in an environment without the binding fails with stage 'environment',
code 'expression_engine_unavailable'.
A dev tool for authors and coding agents: it imports ManyForge's own code read-only and
never edits the repo unless --write-revision targets a file inside it.
"""

from __future__ import annotations

import argparse
import json
import os
import sys
from pathlib import Path

MANYFORGE = Path(os.environ.get("MANYFORGE_SRC") or Path(__file__).resolve().parents[2])
sys.path.insert(0, str(MANYFORGE / "manyforge_behavior"))
if os.environ.get("MANYFORGE_EXPRESSION_BINDING_DIR"):
    sys.path.insert(0, os.environ["MANYFORGE_EXPRESSION_BINDING_DIR"])

API = "manyforge.program.v5"
DOMAIN = "program-revision"
ZERO = "sha256:" + "0" * 64
MOTION_DEFAULTS = {"velocity_scale", "acceleration_scale", "translation_tol_m", "blend_radius_m"}


def _walk(node):
    yield node
    for child in node.get("children") or []:
        yield from _walk(child)


def _roots(doc):
    if isinstance(doc.get("tree"), dict):
        yield doc["tree"]
    for tree in (doc.get("forest") or {}).get("trees", []) if isinstance(doc.get("forest"), dict) else []:
        if isinstance(tree, dict):
            yield tree.get("root", tree)


def _lint(doc) -> list[str]:
    warnings = []
    text_refs = json.dumps(doc.get("tree", doc.get("forest")))
    declared = [p.get("parameter_id") for p in doc.get("parameters") or [] if isinstance(p, dict)]
    # Motion defaults inherit the Program parameter of the same name, unbound (CHANGELOG
    # "Motion defaults inherit by name"): those four are used by every motion node.
    has_motion = '"node_id": "motion.' in text_refs
    for pid in declared:
        if has_motion and pid in MOTION_DEFAULTS:
            continue
        bound = (f'"reference": "{pid}"' in text_refs) or (f"param.{pid}" in text_refs)
        if not bound:
            warnings.append(f"parameter '{pid}' is declared but no node binds it "
                            f"(value_sources program_parameter reference or an expression param.{pid})")
    keys = [k.get("key") for k in (doc.get("blackboard") or {}).get("keys") or [] if isinstance(k, dict)]
    for key in keys:
        if f'"{key}"' not in text_refs:
            warnings.append(f"blackboard key '{key}' is declared but no node reads or writes it")
    return warnings


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("path")
    ap.add_argument("--write-revision", action="store_true",
                    help="compute the correct program_revision and rewrite the file (no YAML anchors)")
    ap.add_argument("--json", action="store_true", help="machine-readable result")
    args = ap.parse_args()
    out = {"file": args.path, "valid": False, "stage": None, "code": None, "error": None,
           "warnings": []}

    def done(code: int) -> int:
        if args.json:
            print(json.dumps(out, indent=2))
        else:
            if out["valid"]:
                print(f"VALID: {args.path}")
            else:
                typed = f" [{out['code']}]" if out["code"] else ""
                print(f"INVALID at stage '{out['stage']}'{typed}: {out['error']}")
            for w in out["warnings"]:
                print(f"WARNING: {w}")
        return code

    try:
        from manyforge_behavior.canonical_artifact import (
            compute_content_identity, load_strict_json_yaml, verify_content_identity)
        from manyforge_behavior.node_environment import build_node_environment
        from manyforge_behavior.program import Program
        from manyforge_behavior.program_expressions import ExpressionEngineUnavailable
    except Exception as exc:  # noqa: BLE001
        out.update(stage="environment", error=f"cannot import ManyForge from {MANYFORGE}: {exc!r} "
                   "(needs pyyaml + rfc8785; set MANYFORGE_SRC if the repo is elsewhere)")
        return done(2)

    path = Path(args.path)
    try:
        doc = load_strict_json_yaml(path)
    except Exception as exc:  # noqa: BLE001
        out.update(stage="strict-yaml", error=str(exc))
        return done(1)

    if args.write_revision:
        import yaml
        doc.pop("program_revision", None)
        doc = json.loads(json.dumps(doc))  # fresh objects: no shared references, so no YAML anchors
        doc["program_revision"] = ZERO
        doc["program_revision"] = compute_content_identity(
            doc, own_field="program_revision", identity_domain=DOMAIN, api_version=API)
        order = ["api_version", "program_revision"]
        ordered = {k: doc[k] for k in order if k in doc}
        ordered.update({k: v for k, v in doc.items() if k not in ordered})
        path.write_text(yaml.safe_dump(ordered, sort_keys=False, default_flow_style=False, width=10000))
        doc = load_strict_json_yaml(path)

    try:
        verify_content_identity(doc, own_field="program_revision", identity_domain=DOMAIN,
                                api_version=API, label=str(path))
    except Exception as exc:  # noqa: BLE001
        out.update(stage="content-identity",
                   error=f"{exc} (fix: rerun with --write-revision; do not hand-compute it)")
        return done(1)

    try:
        catalog = build_node_environment().catalog
    except Exception as env_exc:  # noqa: BLE001
        # A working tree ahead of its build manifest refuses the full environment; the
        # catalog file alone is enough to validate a Program's nodes and parameters.
        try:
            from manyforge_behavior.catalog import NodeCatalog
            from manyforge_behavior.node_environment import BUILTIN_CATALOG_PATH
            catalog = NodeCatalog.from_data(load_strict_json_yaml(BUILTIN_CATALOG_PATH),
                                            source=str(BUILTIN_CATALOG_PATH))
            out["warnings"].append(f"node catalog read from {BUILTIN_CATALOG_PATH} "
                                   f"(node environment unavailable: {env_exc})")
        except Exception as exc:  # noqa: BLE001
            out.update(stage="environment", error=f"cannot build the node catalog: {exc!r}")
            return done(2)

    def engine_unavailable() -> int:
        out.update(stage="environment", code="expression_engine_unavailable",
                   error="this environment lacks ManyForge's expression engine, so the Program's "
                   "expressions cannot be validated here. Do not build, install or download "
                   "anything to get it: say in your answer that the expressions were not validated.")
        return done(2)

    try:
        loaded = Program.from_dict(doc, catalog, path=str(path), authoring_load=True)
    except ExpressionEngineUnavailable:
        return engine_unavailable()
    except Exception as exc:  # noqa: BLE001
        out.update(stage="program (authoring)", error=f"{type(exc).__name__}: {exc}")
        return done(1)
    try:
        Program.from_dict(loaded.to_dict(), catalog, path=str(path))
    except ExpressionEngineUnavailable:
        return engine_unavailable()
    except Exception as exc:  # noqa: BLE001
        out.update(stage="program (strict)", error=f"{type(exc).__name__}: {exc}")
        return done(1)

    out["warnings"] += _lint(doc)
    out.update(valid=True, stage="done")
    return done(0)


if __name__ == "__main__":
    sys.exit(main())
