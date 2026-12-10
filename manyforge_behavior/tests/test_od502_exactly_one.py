"""OD-502 (68) P8-b: Apply's Program validator refuses a catalog `exactly_one`
group with none of its members given (C23); "at most one" stays refused too.

The check is the catalog value validator's `exactly_one` rule
(`catalog_schema.validate_value`), run on every literal parameter by
`program.py` `_validate_program_node`. A value source cannot stand in for an
absent member: a nested source must name an authored value.
"""

from __future__ import annotations

from copy import deepcopy
from pathlib import Path
from typing import Any

import pytest

from manyforge_behavior.canonical_artifact import (
    compute_content_identity,
    load_strict_json_yaml,
)
from manyforge_behavior.catalog import NodeCatalog
from manyforge_behavior.program import Program, ProgramNodeValidationError

_ROOT = Path(__file__).resolve().parents[2]
_PROGRAM = "examples/pick_and_place.program.yaml"


def _catalog() -> NodeCatalog:
    return NodeCatalog(_ROOT / "manyforge_behavior/resources/node_catalog.yaml")


def _identified(document: dict[str, Any]) -> dict[str, Any]:
    result = deepcopy(document)
    result["program_revision"] = compute_content_identity(
        result,
        own_field="program_revision",
        identity_domain="program-revision",
        api_version="manyforge.program.v5",
    )
    return result


def _pose_move(document: dict[str, Any]) -> tuple[int, dict[str, Any]]:
    """The first top-level move whose literal goal is an absolute pose."""

    for index, node in enumerate(document["tree"]["children"]):
        goal = node["parameters"].get("goal")
        if (
            node["node_id"] == "motion.move_to_pose"
            and isinstance(goal, dict)
            and "orientation" in goal
        ):
            return index, node
    raise AssertionError(f"{_PROGRAM} has no absolute move_to_pose goal")


@pytest.mark.parametrize(
    "orientation",
    ({"xyzw": [0.0, 0.0, 0.0, 1.0]}, {"rpy_deg": [180.0, 0.0, -90.0]}),
)
def test_one_member_of_an_exactly_one_group_is_accepted(
    orientation: dict[str, Any],
) -> None:
    document = load_strict_json_yaml(_ROOT / _PROGRAM)
    _index, move = _pose_move(document)
    move["parameters"]["goal"]["orientation"] = orientation

    Program.from_dict(_identified(document), _catalog())


@pytest.mark.parametrize(
    "orientation",
    (
        pytest.param({}, id="none_given"),
        pytest.param(
            {"xyzw": [0.0, 0.0, 0.0, 1.0], "rpy_deg": [0.0, 0.0, 0.0]},
            id="both_given",
        ),
    ),
)
def test_an_exactly_one_group_without_exactly_one_member_is_refused(
    orientation: dict[str, Any],
) -> None:
    document = load_strict_json_yaml(_ROOT / _PROGRAM)
    index, move = _pose_move(document)
    move["parameters"]["goal"]["orientation"] = orientation

    with pytest.raises(
        ProgramNodeValidationError,
        match=r"tree\.children\[%d\]\.parameters\.goal\.orientation: "
        r"must contain exactly one of: xyzw, rpy_deg" % index,
    ) as raised:
        Program.from_dict(_identified(document), _catalog())

    assert raised.value.code == "program_node_invalid"
    assert raised.value.instance_id == move["instance_id"]
    assert raised.value.node_id == "motion.move_to_pose"


def test_a_value_source_does_not_supply_an_absent_group_member() -> None:
    document = load_strict_json_yaml(_ROOT / _PROGRAM)
    _index, move = _pose_move(document)
    move["parameters"]["goal"]["orientation"] = {}
    sources = dict(move.get("value_sources", {}))
    sources["goal.orientation.rpy_deg[0]"] = {
        "kind": "program_parameter",
        "reference": "velocity_scale",
    }
    move["value_sources"] = dict(sorted(sources.items()))

    with pytest.raises(
        ProgramNodeValidationError, match="must contain exactly one of: xyzw, rpy_deg"
    ) as raised:
        Program.from_dict(_identified(document), _catalog())

    assert raised.value.code == "program_node_invalid"
    assert raised.value.node_id == "motion.move_to_pose"
