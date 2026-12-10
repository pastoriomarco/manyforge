"""OD-505 (73) R3: the simulator-capability rule is checked where the catalog
is built (NodeCatalog, the build gate run at configure), over synthetic
entries. The variants of ref8 H03 `ASimulatorDependencyUses…` that a catalog
must refuse are here; the engine's dependency derivation over the rest is
test_od505_catalog_sim.cpp."""

from __future__ import annotations

import copy
import hashlib
import json
from pathlib import Path

import pytest
import rfc8785

from manyforge_behavior.catalog import (
    SIMULATOR_CELL_CAPABILITIES,
    CatalogValidationError,
    NodeCatalog,
)


CATALOG_PATH = Path(__file__).parent.parent / "resources" / "node_catalog.yaml"


def _write_recomputed(tmp_path: Path, mutation) -> Path:
    data = copy.deepcopy(NodeCatalog(CATALOG_PATH).raw_data)
    mutation(data)
    payload = dict(data)
    payload.pop("catalog_digest", None)
    data["catalog_digest"] = "sha256:" + hashlib.sha256(rfc8785.dumps(payload)).hexdigest()
    path = tmp_path / "catalog.yaml"
    path.write_text(json.dumps(data, ensure_ascii=False, allow_nan=False), encoding="utf-8")
    return path


def _reset(data: dict[str, object]) -> dict[str, object]:
    return next(entry for entry in data["entries"] if entry["id"] == "simulation.reset")


def test_the_build_catalog_names_only_simulator_capabilities_for_the_simulator_owner() -> None:
    catalog = NodeCatalog(CATALOG_PATH)
    simulator_entries = [entry for entry in catalog.entries if entry.execution.owner_api == "simulator.control"]
    assert simulator_entries
    for entry in simulator_entries:
        for requirement in entry.required_capabilities:
            if requirement.scope == "cell_global":
                assert requirement.capability_id in SIMULATOR_CELL_CAPABILITIES


def test_a_registered_cell_global_capability_the_simulator_does_not_declare_is_refused(
    tmp_path: Path,
) -> None:
    # Was H03 "cell_global capability unrelated…": refused at Describe, now
    # where the catalog is built.
    def mutate(data: dict[str, object]) -> None:
        _reset(data)["required_capabilities"] = [{"capability_id": "scene.edit.add", "scope": "cell_global"}]

    with pytest.raises(CatalogValidationError, match="simulator owner declares no cell-global capability 'scene.edit.add'"):
        NodeCatalog(_write_recomputed(tmp_path, mutate))


@pytest.mark.parametrize("capability", ["unrelated.global.capability", "simulator.control.future"])
def test_an_unregistered_capability_is_refused(tmp_path: Path, capability: str) -> None:
    # Was H03 "unrelated.global.capability" / "simulator.control.future".
    def mutate(data: dict[str, object]) -> None:
        _reset(data)["required_capabilities"] = [{"capability_id": capability, "scope": "cell_global"}]

    with pytest.raises(CatalogValidationError, match="capability_id is not registered"):
        NodeCatalog(_write_recomputed(tmp_path, mutate))


def test_another_owner_may_require_a_non_simulator_cell_capability(tmp_path: Path) -> None:
    # The rule binds the simulator owner only: the same requirement under
    # another owner passes every entry check and stops only at the frozen
    # built-in packet check, which any edited catalog meets.
    def mutate(data: dict[str, object]) -> None:
        entry = _reset(data)
        entry["execution"]["owner_api"] = "scene.transaction"
        entry["required_capabilities"] = [{"capability_id": "scene.edit.add", "scope": "cell_global"}]

    with pytest.raises(CatalogValidationError, match="does not match the frozen built-in"):
        NodeCatalog(_write_recomputed(tmp_path, mutate))


def test_a_simulator_capability_bound_to_a_target_is_refused(tmp_path: Path) -> None:
    # Was H03 "target_binding simulator.control.reset on parameter `target`":
    # a simulator capability is cell-global by its registration.
    def mutate(data: dict[str, object]) -> None:
        move = next(entry for entry in data["entries"] if entry["id"] == "motion.move_to_joint_target")
        move["execution"]["owner_api"] = "simulator.control"
        move["required_capabilities"] = [
            {"capability_id": "simulator.control.reset", "scope": "target_binding", "target_parameter": "target"}
        ]

    with pytest.raises(CatalogValidationError, match="scope must be 'cell_global'"):
        NodeCatalog(_write_recomputed(tmp_path, mutate))
