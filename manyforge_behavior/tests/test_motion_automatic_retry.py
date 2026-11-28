"""Automatic motion retry: Program validation of the literal-only motion settings."""

from __future__ import annotations

from pathlib import Path

import pytest

from manyforge_behavior.canonical_artifact import compute_content_identity, load_strict_json_yaml
from manyforge_behavior.catalog import NodeCatalog
from manyforge_behavior.program import Program, ProgramValidationError

_ROOT = Path(__file__).resolve().parents[2]


def test_program_refuses_a_value_source_on_the_literal_only_motion_settings() -> None:
    catalog = NodeCatalog(_ROOT / "manyforge_behavior/resources/node_catalog.yaml")
    for name in (
        "automatic_retries",
        "automatic_retry_delay_s",
        "preemption_priority",
        "preempted_result",
    ):
        document = load_strict_json_yaml(_ROOT / "examples/pick_and_place_minimal.program.yaml")
        # The historical source keeps its own selector; select the current catalog.
        document["catalog"] = {
            "api_version": catalog.api_version,
            "content_version": catalog.content_version,
        }
        move = document["tree"]["children"][0]
        move["value_sources"][name] = {"kind": "program_parameter", "reference": "pick_velocity_scale"}
        move["value_sources"] = dict(sorted(move["value_sources"].items()))
        document["program_revision"] = compute_content_identity(
            document,
            own_field="program_revision",
            identity_domain="program-revision",
            api_version="manyforge.program.v5",
        )
        with pytest.raises(ProgramValidationError, match=name):
            Program.from_dict(document, catalog)


# --- Close reader -------------------------------------------------------------


# --- Preemption goes straight to the tree (maintainer decision) ------------------


# Interrupt motion nodes: the adapter maps the typed rule result -------------


# A rule that holds its scope refuses new motion; no "Motion waits"
