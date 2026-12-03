"""Ask operator and Stop motion groups: Program validation."""

from __future__ import annotations

from copy import deepcopy
from pathlib import Path
from typing import Any

import pytest

from manyforge_behavior.canonical_artifact import compute_content_identity, load_strict_json_yaml
from manyforge_behavior.catalog import NodeCatalog
from manyforge_behavior.program import Program, ProgramValidationError

_ROOT = Path(__file__).resolve().parents[2]
_CATALOG = NodeCatalog(_ROOT / "manyforge_behavior/resources/node_catalog.yaml")
_OPTIONS = [
    {"option_id": "continue", "label": "Bin emptied, continue", "result": "success"},
    {"option_id": "abort", "label": "Abort this cycle", "result": "failure"},
]


def _document(node: dict[str, Any]) -> dict[str, Any]:
    document = load_strict_json_yaml(_ROOT / "examples/pick_and_place_minimal.program.yaml")
    document["catalog"] = {
        "api_version": _CATALOG.api_version,
        "content_version": _CATALOG.content_version,
    }
    document["blackboard"] = {
        "namespaces": [{"namespace_id": "cell", "owner": "program"}],
        "keys": [
            {"key": "cell.answer", "type": "string", "access": "read_write", "persistence": "run"},
            {"key": "cell.count", "type": "int64", "access": "read_write", "persistence": "run"},
        ],
    }
    document["execution_groups"] = {"arm": {}}
    document["tree"]["children"][0]["execution_groups"] = ["arm"]
    document["tree"]["children"].append({"children": [], **node})
    return document


def _program(document: dict[str, Any]) -> Program:
    document["program_revision"] = compute_content_identity(
        document,
        own_field="program_revision",
        identity_domain="program-revision",
        api_version="manyforge.program.v5",
    )
    return Program.from_dict(document, _CATALOG)


def _ask(**parameters: Any) -> dict[str, Any]:
    return {
        "node_id": "operator.request_choice",
        "instance_id": "ask",
        "parameters": {"message": "Bin is full", "options": deepcopy(_OPTIONS), **parameters},
    }


def _stop(groups: list[str]) -> dict[str, Any]:
    return {"node_id": "motion.stop_groups", "instance_id": "stop", "parameters": {"groups": groups}}


@pytest.mark.parametrize(
    "node",
    [
        _ask(),
        _ask(severity="fault", output_key="cell.answer", hold_motion=["arm"]),
        _ask(hold_motion=["all"]),
        _stop(["arm"]),
        _stop(["all"]),
    ],
)
def test_valid_operator_nodes_are_accepted(node) -> None:
    _program(_document(node))


@pytest.mark.parametrize(
    "node, message",
    [
        (_ask(hold_motion=["tools"]), "not a declared execution group"),
        (_ask(hold_motion=["arm", "arm"]), "names a motion group twice"),
        (_ask(hold_motion=["all", "arm"]), "all cannot be combined"),
        (_stop(["tools"]), "not a declared execution group"),
        (_stop([]), "at least 1"),
        (_ask(options=_OPTIONS[:1]), "at least 2"),
        (_ask(options=[{**_OPTIONS[0]}, {**_OPTIONS[1], "option_id": "continue"}]), "repeats another option"),
        (_ask(options=[{**_OPTIONS[0], "option_id": "Continue"}, _OPTIONS[1]]), "must be an identifier"),
        (_ask(options=[{**_OPTIONS[0], "label": " "}, _OPTIONS[1]]), "non-empty text"),
        (_ask(message=" "), "non-empty text"),
        (_ask(output_key="cell.count"), "expected 'string'"),
    ],
)
def test_invalid_operator_nodes_are_refused(node, message) -> None:
    with pytest.raises(ProgramValidationError, match=message):
        _program(_document(node))


@pytest.mark.parametrize("name", ["options", "hold_motion"])
def test_the_answers_and_held_groups_are_literal_only(name) -> None:
    node = _ask()
    node["value_sources"] = {name: {"kind": "parameter", "parameter_id": "anything"}}
    with pytest.raises(ProgramValidationError):
        _program(_document(node))
