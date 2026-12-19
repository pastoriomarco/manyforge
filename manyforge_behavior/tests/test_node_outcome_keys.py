"""System-owned node outcome keys."""

from __future__ import annotations

import re
from pathlib import Path
from typing import Any

import pytest

from manyforge_behavior.canonical_artifact import compute_content_identity, load_strict_json_yaml
from manyforge_behavior.catalog import NodeCatalog
from manyforge_behavior.program import (
    NODE_ENDED_OUTCOMES,
    NODE_OUTCOME_NONE,
    Program,
    ProgramValidationError,
    node_outcome_key,
    program_value_declarations,
)

_ROOT = Path(__file__).resolve().parents[2]
_CATALOG = NodeCatalog(_ROOT / "manyforge_behavior/resources/node_catalog.yaml")
_KEY = "node_outcome.move_to_pick"


def _document() -> dict[str, Any]:
    document = load_strict_json_yaml(_ROOT / "examples/pick_and_place_minimal.program.yaml")
    document["catalog"] = {
        "api_version": _CATALOG.api_version,
        "content_version": _CATALOG.content_version,
    }
    return document


def _program(document: dict[str, Any]) -> Program:
    document["program_revision"] = compute_content_identity(
        document,
        own_field="program_revision",
        identity_domain="program-revision",
        api_version="manyforge.program.v5",
    )
    return Program.from_dict(document, _CATALOG)


def _append(document: dict[str, Any], node: dict[str, Any]) -> None:
    document["tree"]["children"].append({"children": [], **node})


def test_every_motion_node_has_an_implicit_read_only_run_outcome_key() -> None:
    program = _program(_document())

    declaration = program.blackboard_keys[_KEY]
    assert node_outcome_key("move_to_pick") == _KEY
    assert (declaration.type, declaration.access, declaration.persistence) == (
        "string",
        "read",
        "run",
    )
    # The system defines the start value `none`.
    assert (declaration.has_initial, declaration.initial) == (True, "none")
    assert declaration.expression is None
    # Only motion nodes get one, and the authored document stays unchanged.
    assert [key for key in program.blackboard_keys if key.startswith("node_outcome.")] == [_KEY]
    assert _KEY not in str(program.to_dict())


def test_other_nodes_read_an_outcome_key_like_any_declared_key() -> None:
    document = _document()
    _append(
        document,
        {
            "node_id": "logic.check_value",
            "instance_id": "check_move",
            "parameters": {"key": _KEY, "value": "completed"},
        },
    )
    assert _KEY in _program(document).blackboard_keys


@pytest.mark.parametrize(
    "mutate, message",
    [
        (
            lambda bb: bb["namespaces"].append({"namespace_id": "node_outcome", "owner": "program"}),
            "node_outcome is reserved",
        ),
        (
            lambda bb: bb["keys"].append(
                {"key": _KEY, "type": "string", "access": "read_write", "persistence": "run"}
            ),
            "reserved node_outcome namespace",
        ),
    ],
)
def test_an_authored_declaration_in_the_reserved_namespace_is_refused(mutate, message) -> None:
    document = _document()
    blackboard = document.setdefault("blackboard", {"namespaces": [], "keys": []})
    mutate(blackboard)
    with pytest.raises(ProgramValidationError, match=message):
        _program(document)


def test_an_authored_write_to_an_outcome_key_is_refused() -> None:
    document = _document()
    _append(
        document,
        {
            "node_id": "logic.set_value",
            "instance_id": "forge_outcome",
            "parameters": {"key": _KEY, "value": "completed"},
        },
    )
    with pytest.raises(ProgramValidationError, match="system-owned node outcome key"):
        _program(document)


def test_draft_declarations_include_the_forest_motion_nodes() -> None:
    document = _document()
    tree = document.pop("tree")
    document["forest"] = [tree]
    _parameters, keys = program_value_declarations(document, catalog=_CATALOG)
    assert _KEY in keys


@pytest.mark.parametrize("name", ["node_outcome", "interrupt_state", "node_outcome.pick", "interrupt_state.guard"])
def test_program_parameters_cannot_use_a_system_name(name) -> None:
    document = _document()
    document.setdefault("parameters", []).append({"parameter_id": name, "type": "bool", "default": False})
    document["parameters"].sort(key=lambda row: row["parameter_id"])
    with pytest.raises(ProgramValidationError, match="reserved system name"):
        _program(document)


@pytest.mark.parametrize("name", ["node_outcome", "interrupt_state"])
def test_a_root_key_named_like_a_system_namespace_is_refused(name) -> None:
    document = _document()
    blackboard = document.setdefault("blackboard", {"namespaces": [], "keys": []})
    blackboard["keys"].append({"key": name, "type": "bool", "access": "read_write", "persistence": "run"})
    blackboard["keys"].sort(key=lambda row: row["key"])
    with pytest.raises(ProgramValidationError, match=f"reserved {name} namespace"):
        _program(document)


def _quoted(text: str) -> set[str]:
    return set(re.findall(r"""["']([a-z_]+)["']""", text))


def _block(path: str, pattern: str) -> str:
    match = re.search(pattern, (_ROOT / path).read_text(encoding="utf-8"), re.DOTALL)
    assert match is not None, f"{path}: {pattern}"
    return match.group(1)


def test_every_copy_of_the_ended_outcomes_lists_the_same_values() -> None:
    # The engine admits these values into `node_outcome.<id>`
    # (value_store.cpp PrepareResultWrite); the Program validator, the
    # Composer pickers and the authoring guide list them for authors.
    ended = set(NODE_ENDED_OUTCOMES)
    assert len(ended) == len(NODE_ENDED_OUTCOMES)
    engine = _quoted(
        _block(
            "manyforge_program_engine/include/manyforge_program_engine/program_values.hpp",
            r"kNodeEndedOutcomes\{(.*?)\};",
        )
    )
    namespaces = "manyforge_composer/frontend/src/utils/blackboardNamespaces.ts"
    composer = _quoted(_block(namespaces, r"const ENDED_OUTCOMES = \[(.*?)\]")) | _quoted(
        _block(namespaces, r"INTERRUPT_NODE_OUTCOME_VALUES = \[(.*?)\]")
    )
    table = _block("docs/authoring/INTERRUPTS.md", r"### `node_outcome\.<node>`(.*?)\n### ")
    guide = set(re.findall(r"^\| `([a-z_]+)` \|", table, re.MULTILINE)) - {NODE_OUTCOME_NONE}
    assert engine == ended
    assert composer == ended
    assert guide == ended
