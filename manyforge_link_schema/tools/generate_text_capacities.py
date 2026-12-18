#!/usr/bin/env python3
"""Generate the Python mirror of common.fbs `TextCapacity`.

    python3 manyforge_link_schema/tools/generate_text_capacities.py [--check]

The link schemas own the named text bounds (common.fbs `TextCapacity`; C++
reads them as `link::catalog::k<Name>Bytes`). Python code that must refuse
as the engine refuses (the model receiver's Program value check, OD-642)
reads the same numbers from the checked-in module this writes:
`manyforge_behavior/manyforge_behavior/text_capacities.py`, one
`<NAME>_BYTES` constant per value. `--check` writes nothing and fails when
the module is stale (scripts/regen.py, step link-generators).
"""

from __future__ import annotations

import argparse
from pathlib import Path

from fbs_model import load

SCHEMA_DIR = Path(__file__).resolve().parents[1] / "schema"
OUTPUT = SCHEMA_DIR.parents[1] / "manyforge_behavior/manyforge_behavior/text_capacities.py"


def render() -> str:
    capacity = load([SCHEMA_DIR / "common.fbs"]).enums["TextCapacity"]
    lines = [
        '"""Generated from manyforge_link_schema/schema/common.fbs (TextCapacity) by',
        'manyforge_link_schema/tools/generate_text_capacities.py; do not edit.',
        "",
        "The named UTF-8 byte bounds of the link schemas (C++:",
        "``link::catalog::k<Name>Bytes``).",
        '"""',
        "",
        "from __future__ import annotations",
        "",
        "from typing import Final",
        "",
    ]
    lines += [f"{value.name.upper()}_BYTES: Final = {value.value}" for value in capacity.values]
    lines += [
        "",
        "__all__ = [",
        *[f'    "{value.name.upper()}_BYTES",' for value in capacity.values],
        "]",
        "",
    ]
    return "\n".join(lines)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    text = render()
    if args.check:
        if not OUTPUT.exists() or OUTPUT.read_text(encoding="utf-8") != text:
            parser.error(f"{OUTPUT} needs regeneration")
    else:
        OUTPUT.write_text(text, encoding="utf-8")


if __name__ == "__main__":
    main()
