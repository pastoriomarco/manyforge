"""Dynamic motion-default values (decision Q1.2-b, 2026-11-10).

A velocity or acceleration scale may come from any typed value source; the
Program check accepts it.
"""

from copy import deepcopy
from pathlib import Path

import pytest

from manyforge_behavior.canonical_artifact import compute_content_identity
from manyforge_behavior.catalog import NodeCatalog
from manyforge_behavior.program import Program, ProgramValidationError

_ROOT = Path(__file__).resolve().parents[2]
_PROGRAM = _ROOT / "examples" / "lite6_lite_gripper_pick_and_place.program.yaml"
_CATALOG = Path(__file__).resolve().parents[1] / "resources/node_catalog.yaml"
_MOVE = "move_to_pick_approach"


def _program(source: dict, *, literal: float | None = None) -> Program:
    catalog = NodeCatalog(_CATALOG)
    document = Program(_PROGRAM, catalog).to_dict()
    document["blackboard"] = {
        "namespaces": [{"namespace_id": "cell", "owner": "program"}],
        "keys": [{
            "key": "cell.speed", "type": "float64", "access": "read_write", "persistence": "run",
        }],
    }
    move = next(node for node in document["tree"]["children"] if node["instance_id"] == _MOVE)
    move["value_sources"]["velocity_scale"] = deepcopy(source)
    if literal is not None:
        move["value_sources"].pop("velocity_scale")
        move["parameters"]["velocity_scale"] = literal
    document["program_revision"] = compute_content_identity(
        document,
        own_field="program_revision",
        identity_domain="program-revision",
        api_version="manyforge.program.v5",
    )
    return Program.from_dict(document, catalog)


_KEY_SOURCE = {"kind": "blackboard_key", "reference": "cell.speed"}


def test_a_dynamic_speed_source_passes_the_program_check() -> None:
    _program(_KEY_SOURCE)
    with pytest.raises(ProgramValidationError, match="must not exceed Program velocity_scale"):
        _program(_KEY_SOURCE, literal=0.9)
