"""Set outputs (`io.set_outputs`, OD-432): several outputs of one I/O device
in one request; the Program validator refuses outputs on more than one device
and an output named twice, and binds each row's signal as a target."""

from __future__ import annotations

from pathlib import Path
from typing import Any

import pytest

from manyforge_behavior.canonical_artifact import compute_content_identity
from manyforge_behavior.catalog import NodeCatalog
from manyforge_behavior.program import (
    IO_OUTPUT_NAMED_TWICE,
    IO_OUTPUTS_SEVERAL_DEVICES,
    Program,
    ProgramValidationError,
)
from .v3_fixtures import program_document, signal

_CATALOG = Path(__file__).resolve().parents[1] / "resources/node_catalog.yaml"


def _program(*rows: tuple[str, str, bool], value_sources: dict[str, Any] | None = None):
    catalog = NodeCatalog(_CATALOG)
    tree: dict[str, Any] = {
        "node_id": "io.set_outputs",
        "instance_id": "clamp_and_lamp",
        "parameters": {"outputs": [
            {"signal": signal(component, name), "value": value}
            for component, name, value in rows
        ]},
        "children": [],
    }
    if value_sources is not None:
        tree["value_sources"] = value_sources
    document = program_document(catalog, tree)
    document["program_revision"] = "sha256:" + "a" * 64
    document["program_revision"] = compute_content_identity(
        document, own_field="program_revision", identity_domain="program-revision",
        api_version="manyforge.program.v5")
    return Program.from_dict(document, catalog)


def test_outputs_of_one_device_are_accepted() -> None:
    program = _program(("bank", "clamp", True), ("bank", "lamp", False))
    assert [row["signal"]["signal_name"] for row in program.tree.parameters["outputs"]] == [
        "clamp", "lamp",
    ]


def test_outputs_on_more_than_one_device_are_refused_typed() -> None:
    with pytest.raises(ProgramValidationError, match=IO_OUTPUTS_SEVERAL_DEVICES) as refused:
        _program(("bank", "clamp", True), ("cell_io", "lamp", False))
    assert "outputs[1].signal" in str(refused.value)


def test_an_output_named_twice_is_refused_typed() -> None:
    with pytest.raises(ProgramValidationError, match=IO_OUTPUT_NAMED_TWICE) as refused:
        _program(("bank", "clamp", True), ("bank", "clamp", False))
    assert "outputs[1].signal" in str(refused.value)


def test_no_output_is_refused_by_the_schema() -> None:
    with pytest.raises(ProgramValidationError):
        _program()


def test_the_outputs_are_literal_target_bindings() -> None:
    with pytest.raises(ProgramValidationError, match="binding semantics"):
        _program(
            ("bank", "clamp", True),
            value_sources={"outputs[0].value": {"kind": "blackboard_key", "reference": "x"}},
        )
