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


def _program(
    *rows: tuple[str, str, bool],
    value_sources: dict[str, Any] | None = None,
    extra: dict[str, Any] | None = None,
    document_extra: dict[str, Any] | None = None,
):
    catalog = NodeCatalog(_CATALOG)
    tree: dict[str, Any] = {
        "node_id": "io.set_outputs",
        "instance_id": "clamp_and_lamp",
        "parameters": {"outputs": [
            {"signal": signal(component, name), "value": value}
            for component, name, value in rows
        ], **(extra or {})},
        "children": [],
    }
    if value_sources is not None:
        tree["value_sources"] = value_sources
    document = program_document(catalog, tree)
    document.update(document_extra or {})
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


def test_a_write_has_no_automatic_retries_unless_the_node_asks_for_them() -> None:
    entry = NodeCatalog(_CATALOG).get("io.set_outputs")
    retries = {parameter.id: parameter for parameter in entry.parameters}["automatic_retries"]
    assert retries.default == 0
    program = _program(("bank", "clamp", True), extra={"automatic_retries": 2})
    assert program.tree.parameters["automatic_retries"] == 2


@pytest.mark.parametrize("retries", [-1, 11])
def test_automatic_retries_are_zero_to_ten(retries: int) -> None:
    with pytest.raises(ProgramValidationError):
        _program(("bank", "clamp", True), extra={"automatic_retries": retries})


def test_the_reaction_override_names_the_three_anomalies() -> None:
    reactions = {
        "output_overwritten": "fail_node",
        "output_externally_set": "alarm",
        "wrong_io_seq_number": "record",
    }
    program = _program(("bank", "clamp", True), extra={"anomaly_reactions": reactions})
    assert program.tree.parameters["anomaly_reactions"] == reactions


@pytest.mark.parametrize(
    "reactions",
    [
        # A rejection's writes fail anyway: record or alarm only.
        {"wrong_io_seq_number": "fail_node"},
        {"output_overwritten": "stop"},
        {"unknown_anomaly": "record"},
    ],
)
def test_an_unknown_reaction_or_anomaly_is_refused(reactions: dict[str, str]) -> None:
    with pytest.raises(ProgramValidationError):
        _program(("bank", "clamp", True), extra={"anomaly_reactions": reactions})


def test_the_retries_and_reactions_are_literal_values() -> None:
    for parameter in ("automatic_retries", "anomaly_reactions"):
        with pytest.raises(ProgramValidationError, match="binding semantics"):
            _program(
                ("bank", "clamp", True),
                value_sources={parameter: {"kind": "blackboard_key", "reference": "x"}},
            )


def test_the_node_enums_list_the_wire_enums_in_the_same_order() -> None:
    """The engine casts the node's reaction enums to the link's by value."""
    import re

    schema = Path(__file__).resolve().parents[2] / "manyforge_link_schema/schema"
    node = (schema / "node_parameters.fbs").read_text(encoding="utf-8")
    wire = (schema / "execution_command.fbs").read_text(encoding="utf-8")

    def values(text: str, name: str) -> list[str]:
        found = re.search(rf"enum {name} : ubyte \{{([^}}]*)\}}", text)
        assert found, name
        return [item.strip() for item in found.group(1).split(",")]

    assert values(node, "IoNodeAnomalyReaction") == values(wire, "IoOutputReaction")
    assert values(node, "IoNodeAnomalyAlarmReaction") == values(wire, "IoOutputReaction")[:2]


def test_io_anomaly_is_a_reserved_namespace() -> None:
    document = {
        "blackboard": {
            "namespaces": [{"namespace_id": "io_anomaly", "owner": "program"}],
            "keys": [],
        }
    }
    with pytest.raises(ProgramValidationError, match="io_anomaly is reserved"):
        _program(("bank", "clamp", True), document_extra=document)
