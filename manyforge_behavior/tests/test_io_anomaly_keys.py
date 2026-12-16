"""System-owned I/O anomaly keys io_anomaly.<component_id>.<name>: read-only,
declared for the keys a Program names, like the rule state keys."""

from __future__ import annotations

from pathlib import Path
from typing import Any

import pytest

from manyforge_behavior.canonical_artifact import compute_content_identity, load_strict_json_yaml
from manyforge_behavior.catalog import NodeCatalog
from manyforge_behavior.program import (
    Program,
    ProgramValidationError,
    program_value_declarations,
)

_ROOT = Path(__file__).resolve().parents[2]
_CATALOG = NodeCatalog(_ROOT / "manyforge_behavior/resources/node_catalog.yaml")
_COUNTER = "io_anomaly.plc_io.wrong_io_seq_number"
_RETIRED = "io_anomaly.plc_io.last_output"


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


def _append(document: dict[str, Any], node_id: str, instance_id: str, **parameters: Any) -> None:
    document["tree"]["children"].append(
        {"children": [], "node_id": node_id, "instance_id": instance_id, "parameters": parameters}
    )


def test_a_check_on_an_anomaly_counter_validates_as_a_read_only_int64_key() -> None:
    document = _document()
    _append(document, "logic.check_value", "no_rejections", key=_COUNTER, value=0)
    program = _program(document)

    declaration = program.blackboard_keys[_COUNTER]
    assert (declaration.type, declaration.access, declaration.persistence) == ("int64", "read", "run")
    # The authored document declares nothing; only the validation view does.
    assert all(row["key"] != _COUNTER for row in program.to_dict().get("blackboard", {}).get("keys", []))
    # Only the named keys are declared.
    assert [key for key in program.blackboard_keys if key.startswith("io_anomaly.")] == [_COUNTER]


def test_the_retired_last_output_key_is_not_declared() -> None:
    document = _document()
    _append(document, "logic.check_value", "which", key=_RETIRED, value="Q1")
    # Not an anomaly key any more: nothing declares it.
    with pytest.raises(ProgramValidationError):
        _program(document)


def test_a_write_to_an_anomaly_key_is_refused() -> None:
    document = _document()
    _append(document, "logic.set_value", "forge_counter", key=_COUNTER, value=0)
    with pytest.raises(ProgramValidationError, match="system-owned I/O anomaly key"):
        _program(document)


def test_draft_declarations_include_referenced_anomaly_keys() -> None:
    document = _document()
    _append(document, "logic.check_value", "no_rejections", key=_COUNTER, value=0)
    document["forest"] = [document.pop("tree")]
    _parameters, keys = program_value_declarations(document, catalog=_CATALOG)
    assert _COUNTER in keys
