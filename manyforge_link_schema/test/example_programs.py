"""The example Programs as the Manager holds them (test input of
test_document_converter.cpp, OD-493 G-cat2): every examples/*.program.yaml and
examples/*.scenario/program.yaml (an authoring forest: the candidate Apply
derives, authoring_forest.derive_candidate), validated and normalized by the
Program loader against the installed node catalog (the stored Program the
Manager reads at run start, Program.to_dict), written as RFC 8785 canonical JSON, one
file each, plus programs.txt naming them. An example the loader refuses is
listed with its reason, and the test fails on it."""

from __future__ import annotations

import argparse
import sys
from pathlib import Path


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, required=True, help="the source tree")
    parser.add_argument("--out", type=Path, required=True, help="the output folder")
    args = parser.parse_args()
    sys.path.insert(0, str(args.root / "manyforge_behavior"))
    from manyforge_behavior.canonical_artifact import canonical_json_bytes, load_strict_json_yaml
    from manyforge_behavior.authoring_forest import derive_candidate
    from manyforge_behavior.catalog import NodeCatalog
    from manyforge_behavior.program import Program
    from manyforge_behavior.program_expressions import ExpressionEngineUnavailable

    catalog = NodeCatalog(args.root / "manyforge_behavior/resources/node_catalog.yaml")
    examples = args.root / "examples"
    sources = sorted(examples.glob("*.program.yaml")) + sorted(examples.glob("*.scenario/program.yaml"))
    args.out.mkdir(parents=True, exist_ok=True)
    rows = []
    for source in sources:
        name = source.parent.name if source.name == "program.yaml" else source.name
        name = name.removesuffix(".program.yaml")
        try:
            document = load_strict_json_yaml(source)
            if "forest" in document:
                # A Scenario's authoring forest: its Program is the candidate Apply derives.
                program, diagnostics = derive_candidate(document, catalog)
                if program is None:
                    raise ValueError(f"no candidate: {diagnostics}")
            else:
                program = Program.from_dict(document, catalog, source)
        except ExpressionEngineUnavailable as exc:
            # Programs with expressions need the built manyforge_headless_py
            # module on PYTHONPATH; without it the row says so and the test
            # names the example as not run.
            rows.append(f"unavailable\t{name}\t{exc}".replace("\n", " "))
            continue
        except Exception as exc:  # the row says why; the test fails on it
            rows.append(f"refused\t{name}\t{type(exc).__name__}: {exc}".replace("\n", " "))
            continue
        (args.out / f"{name}.json").write_bytes(canonical_json_bytes(program.to_dict()))
        rows.append(f"program\t{name}\t{name}.json")
    (args.out / "programs.txt").write_text("\n".join(rows) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
