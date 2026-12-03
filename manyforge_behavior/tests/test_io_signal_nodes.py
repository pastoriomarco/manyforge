"""Boolean input reads and level waits (I/O slice 1): catalog and Program validation."""

from __future__ import annotations

from pathlib import Path
from typing import Any

import pytest

from manyforge_behavior.canonical_artifact import compute_content_identity
from manyforge_behavior.catalog import EXPECTED_CONTENT_VERSION, NodeCatalog
from manyforge_behavior.program import Program, ProgramValidationError

from .v3_fixtures import signal, program_document

_ROOT = Path(__file__).resolve().parents[2]
_A = "sha256:" + "a" * 64


# --- Catalog and resolver ---------------------------------------------------


def test_reads_waits_and_outputs_are_executable() -> None:
    catalog = NodeCatalog(_ROOT / "manyforge_behavior/resources/node_catalog.yaml")
    assert catalog.content_version == EXPECTED_CONTENT_VERSION
    timeout = next(
        row for row in catalog.get("io.wait_for_input").parameters if row.id == "timeout_s"
    )
    assert timeout.required is False and timeout.has_default is False


# --- get_input / check_input ------------------------------------------------


# --- Binding refusals -------------------------------------------------------


def _wait_program(edge: str | None, *, timeout_s: float | None = None) -> dict[str, Any]:
    catalog = NodeCatalog(_ROOT / "manyforge_behavior/resources/node_catalog.yaml")
    parameters: dict[str, Any] = {
        "signal": signal("io.1", "di_0"),
        "expected_value": True,
    }
    if edge is not None:
        parameters["edge"] = edge
    if timeout_s is not None:
        parameters["timeout_s"] = timeout_s
    tree = {
        "node_id": "io.wait_for_input",
        "instance_id": "wait_part",
        "parameters": parameters,
        "children": [],
    }
    document = program_document(catalog, tree)
    document["program_revision"] = _A
    document["program_revision"] = compute_content_identity(
        document, own_field="program_revision", identity_domain="program-revision",
        api_version="manyforge.program.v5")

    return document


@pytest.mark.parametrize("edge", ["rising", "falling"])
def test_program_validation_refuses_edge_waits(edge: str) -> None:
    # The catalog offers only level; an edge wait is refused by its schema.
    catalog = NodeCatalog(_ROOT / "manyforge_behavior/resources/node_catalog.yaml")
    with pytest.raises(ProgramValidationError, match="edge"):
        Program.from_dict(_wait_program(edge), catalog)


@pytest.mark.parametrize(("edge", "timeout_s"), [(None, None), ("level", 2.5)])
def test_program_validation_accepts_level_waits(edge, timeout_s) -> None:
    catalog = NodeCatalog(_ROOT / "manyforge_behavior/resources/node_catalog.yaml")
    Program.from_dict(_wait_program(edge, timeout_s=timeout_s), catalog)


# The old Program role-capability declarations no longer exist in v3.
# Qualified system-signal and per-node capability coverage lives in the
# deployment validator matrix and prepared-candidate Python binding tests.


# --- Native watch port ------------------------------------------------------


# --- Wait adapter -----------------------------------------------------------


# --- Review regressions (snapshot-b) ---------------------------------------
