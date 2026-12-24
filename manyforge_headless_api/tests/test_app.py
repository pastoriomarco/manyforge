from __future__ import annotations

import asyncio
import copy
from functools import lru_cache
import hashlib
import json
import threading
from threading import Event
import time
from pathlib import Path
from typing import Any, Sequence

import httpx
import pytest
import rfc8785
from fastapi.testclient import TestClient

from manyforge_behavior.canonical_artifact import compute_content_identity
from manyforge_behavior.node_environment import build_node_environment
from manyforge_behavior.program import Program

from manyforge_headless_api.app import (
    TrustedPrincipal,
    _error_status,
    _execution_observation_cursor,
    create_app,
)
from manyforge_headless_api.cell_admission import CellAdmissionError
from manyforge_headless_api.component_model import RUN_REFUSAL_CODES
from manyforge_headless_api.control_state import HeadlessControlStateSource
from manyforge_headless_api.execution import ExecutionCommandClient
from manyforge_headless_api.error_render import render_error, typed_error
from manyforge_headless_api.models import (
    ManagerApplyRequest,
    ManagerApplyAcknowledgementContext,
    ProgramCycleResetRequest,
    ProgramHaltDiscardRequest,
    SceneResourcePoseQuery,
    SceneTransactionRequest,
)
from manyforge_headless_api.native import HeadlessApiError, ViewerModelAsset, program_run_details
from manyforge_headless_api.program_runner_client import ProgramRunnerClientError
from manyforge_headless_api.service import (
    HeadlessService,
    TrustedAttribution,
    _assistant_mode,
)


def test_scene_clear_unknown_preserves_typed_cause() -> None:
    response = {
        "schema_version": "manyforge.program_scene_preparation.v1",
        "status": "prepared", "applied_record_digest": None,
        "program_revision": None,
        "prepared_scene": {
            "schema_version": "manyforge.empty_scene_clear.v1", "state": "unknown",
            "last_observed_remaining": ["ground"], "resource_id": "ground",
            "reason": "scene_outcome_unknown", "refused": [],
            "cause": {"code": "manager_command_unavailable", "reason": "connect", "details": {}, "producer": "manager"},
        },
    }
    result = HeadlessService._scene_clear_result(response, None)
    assert result["state"] == "unknown"
    assert result["reason"]["code"] == "scene_clear_unknown"
    assert result["reason"]["details"]["reason"] == "scene_outcome_unknown"
    assert result["reason"]["details"]["cause"] == response["prepared_scene"]["cause"]
    # No runner text (C19): the headline is rendered from the catalog.
    assert "cause: " in result["reason"]["message"]


def test_scene_clear_refuses_retired_text_rows() -> None:
    response = {
        "schema_version": "manyforge.program_scene_preparation.v1",
        "status": "prepared", "applied_record_digest": None, "program_revision": None,
        "prepared_scene": {
            "schema_version": "manyforge.empty_scene_clear.v1", "state": "partial",
            "last_observed_remaining": ["part"],
            "refused": [{"resource_id": "part", "code": "missing_reference", "message": "unavailable"}],
        },
    }
    with pytest.raises(ValueError):
        HeadlessService._scene_clear_result(response, None)
    response["prepared_scene"]["refused"] = [{"resource_id": "part", "error": {"code": "missing_reference", "details": {}, "producer": "scene"}}]
    assert HeadlessService._scene_clear_result(response, None)["reason"]["details"]["refused"] == [{"resource_id": "part", "error": {"code": "missing_reference", "details": {}, "producer": "scene"}}]


def test_cell_admission_error_keeps_owner_details_and_producer() -> None:
    owner_error = CellAdmissionError(
        "stale_generation", "claim changed", {"reason": "expected_generation_stale"},
        producer="kernel",
    )
    forwarded = HeadlessService._admission_error(owner_error)
    assert forwarded.code == "stale_generation"
    assert forwarded.details == {"reason": "expected_generation_stale"}
    assert forwarded.producer == "kernel"


_ROOT = Path(__file__).resolve().parents[2]
_BINDING_FIXTURE = (
    _ROOT / "manyforge_deployment/resources/program_binding_lite6_native.fixture.json"
)
_ADMISSION_GENERATION = 7
# This start's ``A`` (contract 1.1) and one of another start.
_APPLICATION_START_ID = "3f9a0000000000a1"
_OTHER_START_ID = "0bad0000000000b2"
_AUTHORING_DIGEST = "sha256:" + "e" * 64


class FakeCellAdmission:
    """Strict replay-only admission owner for thin Headless fixtures."""

    def get(self) -> dict[str, Any]:
        return {
            "admission_generation": _ADMISSION_GENERATION,
            "authoring_allowed": True,
        }

    def acquire(self, intent: dict[str, Any]) -> dict[str, Any]:
        if set(intent) != {
            "claim_kind",
            "expected_admission_generation",
            "intervention_evidence",
            "owner_role",
            "owner_transaction_id",
            "program_cycle_evidence",
            "request_key",
            "scope",
        } or intent["owner_transaction_id"] is not None:
            raise CellAdmissionError(
                "authoring_claim_invalid",
                "fixture admission intent is not exact",
            )
        if (
            intent["claim_kind"] != "authoring_mutation"
            or intent["owner_role"] != "authoring_owner"
            or intent["expected_admission_generation"] != _ADMISSION_GENERATION
        ):
            raise CellAdmissionError(
                "stale_generation",
                "fixture admission generation is stale",
            )
        return {
            "intent": copy.deepcopy(intent),
            "claim_generation": 11,
            "acquired_admission_generation": _ADMISSION_GENERATION,
            "accepted_at_ns": 1,
        }

    def release(self, release: dict[str, Any]) -> dict[str, Any]:
        self.releases = [*getattr(self, "releases", []), copy.deepcopy(release)]
        return self.get()


def _authoring_claim(
    *,
    request_key: str = "a1" * 16,
) -> dict[str, Any]:
    return FakeCellAdmission().acquire(
        {
            "claim_kind": "authoring_mutation",
            "owner_role": "authoring_owner",
            "owner_transaction_id": None,
            "request_key": request_key,
            "expected_admission_generation": _ADMISSION_GENERATION,
            "scope": {"resources": [], "configurations": []},
            "program_cycle_evidence": None,
            "intervention_evidence": None,
        }
    )


@lru_cache(maxsize=1)
def _program_document() -> dict[str, Any]:
    environment = build_node_environment()
    return Program(
        _ROOT / "examples" / "pick_and_place_minimal.program.yaml",
        environment.catalog,
    ).to_dict()


def _program_binding(
    program: dict[str, Any],
    *,
    retained_bundle_id: str = "sha256:" + "8" * 64,
    graph_revision: str = "sha256:" + "9" * 64,
) -> dict[str, Any]:
    binding = json.loads(_BINDING_FIXTURE.read_text(encoding="utf-8"))
    binding["program_binding_id"] = "sha256:" + "0" * 64
    binding["node_environment"][
        "environment_digest"
    ] = build_node_environment().manifest.environment_digest
    binding["program_revision"] = program["program_revision"]
    binding["retained_bundle_id"] = retained_bundle_id
    binding["graph_revision"] = graph_revision
    binding["program_binding_id"] = compute_content_identity(
        binding,
        own_field="program_binding_id",
        identity_domain="program-binding-id",
        api_version="manyforge.program_binding.v4",
    )
    return binding


def _applied_projection(
    program: dict[str, Any],
    *,
    scenario_id: str = "cell-pick",
    source_document_digest: str = "sha256:" + "6" * 64,
    record_digest: str = "sha256:" + "5" * 64,
    retained_bundle_id: str = "sha256:" + "8" * 64,
    graph_revision: str = "sha256:" + "9" * 64,
) -> dict[str, Any]:
    binding = _program_binding(
        program,
        retained_bundle_id=retained_bundle_id,
        graph_revision=graph_revision,
    )
    return {
        "assistant_mode": "optional",
        "assistant_projection": None,
        "baseline_program_binding_id": "sha256:" + "3" * 64,
        "deployment_revision": "sha256:" + "1" * 64,
        "graph_revision": binding["graph_revision"],
        "node_environment_digest": binding["node_environment"]["environment_digest"],
        "owner_identities": [{
            "role": "headless_projection",
            "application_start_id": _APPLICATION_START_ID,
        }],
        "preparation_digest": "sha256:" + "4" * 64,
        "program": copy.deepcopy(program),
        "program_binding": binding,
        "program_binding_id": binding["program_binding_id"],
        "program_revision": program["program_revision"],
        "retained_bundle_id": binding["retained_bundle_id"],
        "source_document_digest": source_document_digest,
        "scenario_id": scenario_id,
        "project_path": f"/projects/{scenario_id}.scenario",
        "schema_version": "manyforge.applied_program_selection.v5",
        "simulation_scene": None,
        "program_frame_facts": {
            "applied_record_digest": record_digest,
            "program_binding_id": binding["program_binding_id"],
            "program_revision": program["program_revision"],
            "retained_bundle_id": binding["retained_bundle_id"],
            "graph_revision": binding["graph_revision"],
            "components": [],
            "frames": [],
        },
        "source": {
            "record_digest": record_digest,
            "semantic_content_digest": "sha256:" + "7" * 64,
            "source_generation": 1,
            "source_owner_id": "program-owner.cell-a",
        },
    }


def _set_applied_record_digest(applied: dict[str, Any], record_digest: str) -> None:
    """Move an Applied selection to another record; its frame facts follow."""
    applied["source"]["record_digest"] = record_digest
    applied["program_frame_facts"]["applied_record_digest"] = record_digest


def _malform_binding_frame_with_valid_identity(value: dict[str, Any]) -> None:
    binding = value["program_binding"]
    binding["frame_bindings"][0]["unknown"] = True
    binding["program_binding_id"] = compute_content_identity(
        binding,
        own_field="program_binding_id",
        identity_domain="program-binding-id",
        api_version="manyforge.program_binding.v4",
    )
    value["program_binding_id"] = binding["program_binding_id"]


def test_closed_core_invalid_request_maps_to_a_client_error() -> None:
    assert _error_status("invalid_request") == 400
    assert _error_status("scene_too_large") == 400
    assert _error_status("assistant_ai_model_absent") == 503
    assert _error_status("assistant_component_absent") == 409
    assert _error_status("operator_alarm_interlock_active") == 409
    # Preparation refuses the input before any claim or effect.
    assert _error_status("activation_preparation_failed") == 409
    assert _error_status("manual_handover_required") == 409
    assert _error_status("deployment_candidate_cell_mismatch") == 409
    assert _error_status("activation_preparer_busy") == 409
    # D6: typed refusals before any effect are client errors, not 500.
    assert _error_status("manual_operation_scope_stale") == 409
    # RunReadiness reasons are typed refusals, not 500.
    for code in ("run_in_progress", "component_not_enabled", "component_unhealthy",
                 "input_not_fresh", "program_motion_running",
                 "manual_operation_in_progress", "program_not_executable",
                 "cell_admission_pending"):
        assert _error_status(code) == 409


def test_run_refusals_are_409_and_unknown_runner_stays_503() -> None:
    # Every readiness reason and runner run refusal is a known refusal before
    # any effect; only an unreachable runner leaves the outcome unknown.
    for code in RUN_REFUSAL_CODES:
        assert _error_status(code) == 409, code
    assert _error_status("program_runner_unavailable") == 503


@pytest.mark.parametrize(
    ("code", "expected_status"),
    [
        ("execution_owner_not_ready", 503),
        ("execution_command_response_invalid", 502),
        ("headless_api_internal_failure", 500),
    ],
)
@pytest.mark.parametrize(
    "projection", ["identity", "targets", "control_state", "diagnostics"]
)
@pytest.mark.parametrize("raise_error", [False, True])
def test_execution_projection_refusal_preserves_http_class_and_owner_details(
    code: str,
    expected_status: int,
    projection: str,
    raise_error: bool,
) -> None:
    execution = FakeExecution()
    details = {"application_start_id": "3f9a0000000000a1"}

    envelope = {
        "api_version": "manyforge.execution_command_response.v8",
        "ok": False,
        "error": {"code": code, "details": details},
    }

    def refuse() -> dict[str, Any]:
        # Projection reads return the owner envelope; typed callers can raise it.
        if raise_error:
            return ExecutionCommandClient.require_success(envelope)
        return envelope

    setattr(execution, projection, refuse)
    app = create_app(service=_service(FakeCore(), FakeManager(), execution))
    with TestClient(app) as client:
        response = client.get(
            "/api/execution/" + projection.replace("_", "-"),
            headers={"X-Request-ID": "empty-runtime-check"},
        )
    assert response.status_code == expected_status
    if raise_error:
        assert response.json()["detail"] == {
            "code": code,
            "message": render_error(typed_error({
                "code": code, "details": details, "producer": "kernel"})),
            "details": details,
            "producer": "kernel",
            "request_id": "empty-runtime-check",
        }
    else:
        assert response.json() == envelope
    assert response.headers["X-Request-ID"] == "empty-runtime-check"
    assert execution.requests == []


def test_full_native_applied_program_projection_is_accepted() -> None:
    core = FakeCore()
    projection = _applied_projection(_program_document())
    core.applied_program = copy.deepcopy(projection)
    client = TestClient(create_app(service=_service(core, FakeManager())))

    response = client.get("/api/program/applied")

    assert response.status_code == 200
    assert response.json() == projection


def _applied_program_status_projection() -> dict[str, Any]:
    return {
        "deployment_revision": "sha256:" + "1" * 64,
        "executable": True,
        "graph_revision": "sha256:" + "9" * 64,
        "message": None,
        "non_executable": None,
        "program": None,
        "program_binding_id": "sha256:" + "0" * 64,
        "program_revision": "sha256:" + "4" * 64,
        "record_digest": "sha256:" + "5" * 64,
        "retained_bundle_id": "sha256:" + "8" * 64,
        "origin": {"kind": "scenario", "scenario_id": "cell-pick",
                   "source_document_digest": "sha256:" + "6" * 64,
                   "project_path": "/projects/cell-pick.scenario"},
        "schema_version": "manyforge.applied_program_status.v2",
    }


def test_applied_program_status_preserves_deployment_identity() -> None:
    core = FakeCore()
    status = _applied_program_status_projection()
    core.applied_program_status_projection = copy.deepcopy(status)
    client = TestClient(create_app(service=_service(core, FakeManager())))

    response = client.get("/api/program/applied/status")

    assert response.status_code == 200
    assert response.json() == status


def test_applied_status_accepts_explicit_no_program_and_rejects_mixed_identity() -> None:
    core = FakeCore()
    status = _applied_program_status_projection()
    status.update(executable=False, program_revision=None,
                  program_binding_id=None, program=None, non_executable=None,
                  message="No Program is selected")
    core.applied_program_status_projection = status
    client = TestClient(create_app(service=_service(core, FakeManager())))
    assert client.get("/api/program/applied/status").json() == status
    status["program_binding_id"] = "sha256:" + "a" * 64
    response = client.get("/api/program/applied/status")
    assert response.status_code != 200
    assert response.json()["detail"]["code"] == "program_applied_selection_invalid"


@pytest.mark.parametrize(
    "malformation",
    [
        lambda value: value.pop("deployment_revision"),
        lambda value: value.__setitem__("deployment_revision", "not-a-digest"),
        lambda value: value.__setitem__("unexpected", True),
    ],
)
def test_applied_program_status_rejects_invalid_deployment_identity(
    malformation,
) -> None:
    core = FakeCore()
    status = _applied_program_status_projection()
    malformation(status)
    core.applied_program_status_projection = status
    client = TestClient(create_app(service=_service(core, FakeManager())))

    response = client.get("/api/program/applied/status")

    assert response.status_code != 200
    assert response.json()["detail"]["code"] == "program_applied_selection_invalid"


@pytest.mark.parametrize(
    "break_projection",
    [
        lambda value: value.__setitem__("unknown", True),
        lambda value: value.pop("program"),
        lambda value: value["program"].__setitem__(
            "program_revision", "sha256:" + "f" * 64
        ),
        lambda value: value.pop("program_binding"),
        lambda value: value["program_binding"].__setitem__(
            "program_revision", "sha256:" + "f" * 64
        ),
        lambda value: value["program_binding"].__setitem__("unknown", True),
        lambda value: value["program_binding"]["node_environment"].__setitem__(
            "environment_digest", "sha256:" + "f" * 64
        ),
        lambda value: value["program_binding"].__setitem__(
            "component_bindings", [False]
        ),
        _malform_binding_frame_with_valid_identity,
        lambda value: value["source"].pop("semantic_content_digest"),
        lambda value: value["source"].__setitem__("record_digest", "invalid"),
    ],
)
def test_applied_program_projection_rejects_missing_or_divergent_closure(
    break_projection,
) -> None:
    core = FakeCore()
    projection = _applied_projection(_program_document())
    break_projection(projection)
    core.applied_program = projection
    client = TestClient(create_app(service=_service(core, FakeManager())))

    response = client.get("/api/program/applied")

    assert response.status_code != 200
    assert response.json()["detail"]["code"] == "program_applied_selection_invalid"


@pytest.mark.parametrize(
    ("path", "invalid_value"),
    [
        (("baseline_program_binding_id",), "baseline.1"),
        (("deployment_revision",), "deployment.1"),
        (("graph_revision",), "graph.1"),
        (("node_environment_digest",), "environment.1"),
        (("preparation_digest",), "preparation.1"),
        (("program_revision",), "program.1"),
        (("program_binding_id",), "binding.1"),
        (("retained_bundle_id",), "bundle.1"),
        (("source_document_digest",), "catalog.1"),
        (("source", "record_digest"), "record.1"),
        (("source", "semantic_content_digest"), "semantic.1"),
    ],
)
def test_applied_program_projection_rejects_malformed_exact_identity(
    path: tuple[str, ...],
    invalid_value: object,
) -> None:
    core = FakeCore()
    projection = _applied_projection(_program_document())
    target = projection
    for field in path[:-1]:
        target = target[field]
    target[path[-1]] = invalid_value
    core.applied_program = projection
    client = TestClient(create_app(service=_service(core, FakeManager())))

    response = client.get("/api/program/applied")

    assert response.status_code != 200
    assert response.json()["detail"]["code"] == "program_applied_selection_invalid"


@pytest.mark.parametrize("source_generation", [True, False, 0])
def test_applied_program_projection_rejects_invalid_source_generation(
    source_generation: object,
) -> None:
    core = FakeCore()
    projection = _applied_projection(_program_document())
    projection["source"]["source_generation"] = source_generation
    core.applied_program = projection
    client = TestClient(create_app(service=_service(core, FakeManager())))

    response = client.get("/api/program/applied")

    assert response.status_code != 200
    assert response.json()["detail"]["code"] == "program_applied_selection_invalid"


def _manager_payload() -> dict[str, Any]:
    offer_digest = "sha256:" + "c" * 64
    return {
        "api_version": "manyforge.manager_source.v3",
        "active": {
            "alarm_resources": {"resource_ids": []},
            "canonical_empty": False,
            "cell_graph": {"cell_id": "cell-a", "components": []},
            "graph_revision": "graph.1",
            "retained_bundle_id": "bundle.1",
            "publication": {},
        },
        "apply": {
            "mutation_available": False,
            "records": [],
            "unavailable_reason_code": "kernel_owner_unavailable",
        },
        "cell_id": "cell-a",
        "manager_ready": True,
        "runtime": {
            "converged": True,
            "desired_units": [
                {
                    "runtime_unit_id": "runtime.fake",
                    "selected_runtime_contract_offer_digest": offer_digest,
                }
            ],
            "observed_units": [
                {
                    "runtime_unit_id": "runtime.fake",
                    "observed_runtime_contract_offer_digest": offer_digest,
                }
            ],
        },
    }


def _section(owner: str, payload: dict[str, Any]) -> dict[str, Any]:
    return {
        "available": True,
        "freshness": "fresh",
        "known_gaps": [],
        "payload": payload,
        "projection_generation": 4,
        "receiver_age_ns": 10,
        "source_content_digest": "sha256:" + "a" * 64,
        "source_generation": 2,
        "source_observed_at_ns": 1,
        "source_owner_id": owner,
        "source_owner_kind": "test",
    }


class FakeCore:
    def __init__(self) -> None:
        self.acknowledgements: list[dict[str, Any]] = []
        self.manager_payload = _manager_payload()
        self.program_preparations: list[dict[str, Any]] = []
        self.program_commits: list[tuple[dict[str, Any], str | None]] = []
        self.program_replays: dict[
            tuple[str, str], tuple[tuple[object, ...], dict[str, Any]]
        ] = {}
        self.applied_program: dict[str, Any] | None = None
        self.applied_program_status_projection: dict[str, Any] | None = None
        self.program_target_bundle = "bundle.1"
        self.program_target_graph = "graph.1"
        self.model_attempts: list[dict[str, Any]] = []
        self.source_model_context_override: dict[str, Any] | None = None
        self.node_environment_digest = (
            build_node_environment().manifest.environment_digest
        )

    def logical_scene_active_projection(self) -> dict[str, Any] | None:
        return self.runtime_snapshot()["sections"]["logical_scene"]["payload"][
            "access"
        ]["active_projection"]

    def runtime_snapshot(self) -> dict[str, Any]:
        return {
            "schema_version": "manyforge.headless_runtime_snapshot.v3",
            "complete": True,
            "projection_generation": 4,
            "application_start_id": "3f9a00000000ffff",
            "reasons": [],
            "sections": {
                "manager": _section("component-manager.cell-a", self.manager_payload),
                "logical_scene": _section(
                    "logical-scene.cell-a",
                    {
                        "api_version": "manyforge.logical_scene_source.v1",
                        # FakeManager's committed revision: a scene commit
                        # answers once the mirror shows it (OD-293).
                        "access": {
                            "active_projection": {
                                "retained_bundle_id": "sha256:" + "b" * 64,
                                "graph_revision": "sha256:" + "c" * 64,
                                "scene_revision": {
                                    "scene_id": "sha256:" + "d" * 64,
                                    "revision_id": 2,
                                    "content_hash": "sha256:" + "c" * 64,
                                },
                            },
                        },
                    },
                ),
                "scene_runtime": _section(
                    "scene-runtime.cell-a",
                    {"api_version": "manyforge.scene_runtime_source.v1"},
                ),
            },
        }

    capability_offers: list[str] = []

    def node_environment_projection(self) -> dict[str, Any]:
        return {
            "availability": {"implementations": [], "manager_runtime_converged": True},
            "capability_offers": list(self.capability_offers),
            "schema_version": "manyforge.node_environment_projection.v4",
            "retained_bundle_id": "bundle.1",
            "graph_revision": "graph.1",
            "environment_digest": self.node_environment_digest,
            "source": {
                "available": True,
                "freshness": "fresh",
                "known_gaps": [],
                "projection_generation": 1,
                "receiver_age_ns": 10,
                "source_content_digest": "sha256:" + "b" * 64,
                "source_generation": 1,
                "source_owner_id": "headless-api.node-environment",
            },
        }

    def source_model_projection(self) -> dict[str, Any]:
        return {
            "schema_version": "manyforge.source_model_projection.v4",
            "retained_bundle_id": "bundle.1",
            "graph_revision": "graph.1",
            "components": [],
            "occurrences": [],
            "targets": [],
            "source": {
                "available": True,
                "freshness": "fresh",
                "known_gaps": [],
                "source_content_digest": "sha256:" + "d" * 64,
                "source_owner_id": "headless-api.source-model",
            },
        }

    def source_model_context(self) -> dict[str, Any]:
        if self.source_model_context_override is not None:
            return copy.deepcopy(self.source_model_context_override)
        return {
            "schema_version": "manyforge.source_model_context.v1",
            "node_environment": self.node_environment_projection(),
            "source_model": self.source_model_projection(),
        }

    def assistant_mode_context(self, mode_id: str) -> dict[str, Any]:
        return {
            "assistant_mode": self.assistant_mode_projection(mode_id),
            "node_environment": self.node_environment_projection(),
            "schema_version": "manyforge.assistant_mode_context.v1",
            "source_model": self.source_model_projection(),
        }

        return copy.deepcopy(self.applied_program)

    def applied_program_selection(self) -> dict[str, Any]:
        if self.applied_program is None:
            raise HeadlessApiError(
                "program_applied_selection_not_found",
                "no Program has been authoritatively Applied",
            )
        return copy.deepcopy(self.applied_program)

    def committed_scenario_activation(self) -> dict[str, Any]:
        activation = getattr(self, "committed_activation", None)
        if activation is None:
            raise HeadlessApiError(
                "program_applied_selection_not_found",
                "no Program has been authoritatively Applied",
            )
        return copy.deepcopy(activation)

    def applied_program_status(self) -> dict[str, Any]:
        if self.applied_program_status_projection is None:
            raise HeadlessApiError(
                "program_applied_selection_not_found",
                "no Program has been authoritatively Applied",
            )
        return copy.deepcopy(self.applied_program_status_projection)

    def commit_program_model_attempt(
        self,
        record: dict[str, Any],
    ) -> dict[str, Any]:
        self.model_attempts.append(copy.deepcopy(record))
        return {
            "schema_version": "manyforge.program_model_receiver_commit.v1",
            "record_id": record["model_attempt_id"],
            "event_id": "event.1",
            "status": "stored",
        }

    def viewer_model_urdf(self) -> ViewerModelAsset:
        return ViewerModelAsset(
            asset_kind="urdf",
            cell_id="cell-a",
            graph_revision="graph.1",
            retained_bundle_id="sha256:" + "1" * 64,
            product_id="cell_viewer_model",
            product_contract_id="manyforge.viewer_model",
            product_contract_revision="sha256:" + "2" * 64,
            viewer_model_revision="sha256:" + "3" * 64,
            logical_uri=None,
            media_type="application/xml",
            byte_size=23,
            content_digest="sha256:" + "4" * 64,
            bytes=b"<robot name='fixture'/>",
        )

    def viewer_model_resource(
        self,
        expected_retained_bundle_id: str,
        logical_uri: str,
    ) -> ViewerModelAsset:
        return ViewerModelAsset(
            asset_kind="resource",
            cell_id="cell-a",
            graph_revision="graph.1",
            retained_bundle_id=expected_retained_bundle_id,
            product_id="cell_viewer_model",
            product_contract_id="manyforge.viewer_model",
            product_contract_revision="sha256:" + "2" * 64,
            viewer_model_revision="sha256:" + "3" * 64,
            logical_uri=logical_uri,
            media_type="model/stl",
            byte_size=5,
            content_digest="sha256:" + "5" * 64,
            bytes=b"solid",
        )

    def assistant_mode_projection(self, mode_id: str) -> dict[str, Any]:
        return {
            "schema_version": "manyforge.assistant_mode_projection.v3",
            "mode": mode_id,
            "assistant_component_id": "assistant",
            "runs_in": ["no_program_active"],
            "retained_bundle_id": "bundle.1",
            "graph_revision": "graph.1",
            "grant_policy": {
                "approval_mode": None,
                "review_policy": "required",
                "session_kind": None,
            },
            "skills": [],
            "compact_history": False,
            "constrained_regeneration": False,
            "stuck_loop_recovery": True,
            "tools": [
                {"effect": "read_only", "tool_id": "catalog_read"},
                {"effect": "composer_draft_mutating", "tool_id": "tree_draft_insert_node"},
            ],
            "source": {
                "available": True,
                "freshness": "fresh",
                "known_gaps": [],
                "source_content_digest": "sha256:" + "c" * 64,
                "source_owner_id": "headless-api.assistant-mode",
            },
        }

    def assistant_mode_index(self) -> dict[str, Any]:
        return {
            "schema_version": "manyforge.assistant_mode_index.v3",
            "retained_bundle_id": "bundle.1",
            "graph_revision": "graph.1",
            "ai_model_component_id": "assistant_model",
            "assistant_component_id": "assistant",
            "modes": [
                {
                    "mode": "composer-assistant",
                    "description": "Draft authoring",
                    "grant_policy": {},
                    "runs_in": ["no_program_active"],
                }
            ],
            "source": {
                "available": True,
                "freshness": "fresh",
                "known_gaps": [],
                "source_owner_id": "headless-api.assistant-mode-index",
            },
        }

    def alarm_snapshot(
        self,
        limit: int | None = None,
        states: Sequence[str] = (),
        ordering: str = "default",
    ) -> dict[str, Any]:
        return {
            "schema_version": "manyforge.operator_alarm_snapshot.v3",
            "generation": 3,
            "reconciled": True,
            "health": {"state": "available", "details": {}},
            "alarms": [],
            "requested_limit": limit,
            "requested_states": list(states),
            "requested_ordering": ordering,
        }

    def alarm_metrics(self) -> dict[str, Any]:
        return {"schema_version": "manyforge.operator_alarm_metrics.v2"}

    def acknowledge_alarm(self, **kwargs: Any) -> dict[str, Any]:
        self.acknowledgements.append(kwargs)
        return {"schema_version": "manyforge.headless_api_mutation_response.v1"}

    def acknowledge_all(self, **kwargs: Any) -> dict[str, Any]:
        self.acknowledgements.append(kwargs)
        return {"schema_version": "manyforge.headless_api_mutation_response.v1"}

    def history(self, **kwargs: Any) -> dict[str, Any]:
        del kwargs
        return {
            "schema_version": "manyforge.historian_summary_page.v3",
            "events": [],
            "next_before_sequence": None,
            "truncated": False,
        }

    def history_detail(self, sequence: int) -> dict[str, Any]:
        return {
            "schema_version": "manyforge.historian_detail.v3",
            "sequence": sequence,
            "event": {
                "schema_version": "manyforge.historian_event.v3",
                "event_id": "event-1",
                "component": "manyforge.execution",
                "event_type": "operation_updated",
                "severity": "INFO",
                "occurred_at_ns": "1",
                "occurred_at_utc_ns": "1787875200000000000",
                "payload": {},
            },
            "sections": {
                name: {"available": False, "reason": "not published", "value": None}
                for name in ("incident", "execution_digest", "blackboard", "latency")
            },
        }

    def history_event(self, event_id: str) -> dict[str, Any]:
        detail = self.history_detail(3)
        return {**detail, "event": {**detail["event"], "event_id": event_id}}

    def historian_health(self) -> dict[str, Any]:
        return {
            "schema_version": "manyforge.historian_health.v1",
            "available": True,
        }

    def shutdown(self) -> None:
        raise AssertionError("injected service must not be shut down by the app")


class FakeManager:
    """The Manager's surface. Its run-start reads (S1.10, M3) answer from the
    test's FakeCore (the values the Manager computes from its own state) and
    the test's execution host; `_service` wires both."""

    core: Any = None
    execution: Any = None
    # The Manager's relayed cycle facts for its readiness read: none yet.
    readiness_cycle: Any = None
    # The Kernel's cell admission, as FakeCellAdmission answers it.
    authoring_allowed: bool = True

    def run_start_read(
        self, kind: str, members: dict[str, Any] | None = None
    ) -> dict[str, Any]:
        core = self.core
        if kind == "applied_selection":
            return core.applied_program_selection()
        if kind == "applied_status":
            return core.applied_program_status()
        if kind == "committed_activation":
            return core.committed_scenario_activation()
        if kind in {"manager_status", "manager_graph"}:
            return _fake_manager_status_read(core.runtime_snapshot(), kind)
        if kind == "run_readiness":
            from manyforge_headless_api.component_model import (
                CycleUnknown,
                manual_operation_resident,
                parse_component_model,
                run_readiness,
            )

            response = self.execution.component_model()
            if response.get("ok") is not True:
                error = response.get("error") or {}
                raise HeadlessApiError(
                    str(error.get("code") or "execution_command_response_invalid"),
                    str(error.get("message") or "component model is unavailable"),
                )
            try:
                status = core.applied_program_status()
            except HeadlessApiError:
                status = None
            return dict(run_readiness(
                parse_component_model(response),
                self.readiness_cycle or CycleUnknown("program_control_state_synchronizing"),
                program_status=status,
                manual_operation_in_progress=manual_operation_resident(
                    self.execution.control_state()
                ),
                authoring_allowed=self.authoring_allowed,
            ))
        raise AssertionError(f"unexpected run-start read {kind}")

    def __init__(self) -> None:
        self.requests: list[ManagerApplyRequest] = []
        self.scene_requests: list[tuple[SceneTransactionRequest, str | None]] = []
        self.scene_mesh_digests: list[str | None] = []
        self.scene_pose_requests: list[SceneResourcePoseQuery] = []
        self.apply_observations: list[tuple[str, int]] = []
        self.apply_acknowledgements: list[tuple[str, int]] = []
        self.apply_acknowledgement_contexts: list[ManagerApplyAcknowledgementContext] = []

    def apply(
        self, request: ManagerApplyRequest, *, trusted_principal_id: str | None = None
    ) -> dict[str, Any]:
        self.requests.append(request)
        return {
            "api_version": "manyforge.manager_command_response.v3",
            "ok": False,
            "error": {
                "code": "kernel_owner_unavailable",
                "message": "operational Apply is unavailable",
            },
            "request_key": request.request_key,
        }

    def observe_apply(self, apply_id: int, apply_generation: int) -> dict[str, Any]:
        self.apply_observations.append((apply_id, apply_generation))
        return {
            "api_version": "manyforge.manager_command_response.v3",
            "apply_generation": apply_generation,
            "apply_id": apply_id,
            "candidate_projection_revision": None,
            "error": None,
            "last_progress": {
                "phase": "accepted",
                "record_digest": "sha256:" + "f" * 64,
            },
            "ok": True,
            "phase": "accepted",
            "prepared_activation": {
                "schema_version": "manyforge.prepared_activation_input.v8",
                "origin": {"kind": "scenario", "scenario_id": "scenario.1",
                           "source_document_digest": "sha256:" + "1" * 64,
                           "project_path": "/projects/scenario.1.scenario"},
                "captured_input_digest": "sha256:" + "d" * 64,
                "deployment_revision": "sha256:" + "b" * 64,
                "retained_bundle_id": "sha256:" + "2" * 64,
                "graph_revision": "sha256:" + "3" * 64,
                "program_revision": "sha256:" + "4" * 64,
                "program_outcome": {"kind": "bound", "program_binding_id": "sha256:" + "9" * 64},
                "node_environment_digest": "sha256:" + "5" * 64,
                "assistant_mode": "optional",
                "prepared_activation_id": "sha256:" + "e" * 64,
                "scene_meshes": [],
            },
            "request_key": "b1" * 16,
            "state": "pending",
            "failure_acknowledgement": "unavailable",
        }

    def acknowledge_apply(
        self,
        apply_id: int,
        apply_generation: int,
        request_context: ManagerApplyAcknowledgementContext,
    ) -> dict[str, Any]:
        self.apply_acknowledgements.append((apply_id, apply_generation))
        self.apply_acknowledgement_contexts.append(request_context)
        status = self.observe_apply(apply_id, apply_generation)
        status.update(
            {
                "state": "failed",
                "failure_acknowledgement": "acknowledged",
                "failure": {
                    "effect_boundary": "before_effect",
                    "effect_disposition": "known",
                    "error": {
                        "code": "apply_admission_failed",
                        "details": {},
                        "producer": "component_manager",
                    },
                    "phase": "accepted",
                },
            }
        )
        return status

    def scene_projection_revision(self) -> dict[str, Any]:
        # The revision FakeCore's mirror shows (OD-293).
        return {
            "retained_bundle_id": "sha256:" + "b" * 64,
            "graph_revision": "sha256:" + "c" * 64,
            "scene_revision": {
                "scene_id": "sha256:" + "d" * 64,
                "revision_id": 2,
                "content_hash": "sha256:" + "c" * 64,
            },
        }

    def commit_scene_transaction(
        self,
        request: SceneTransactionRequest,
        *,
        trusted_principal_id: str | None,
        mesh_content_digest: str | None,
    ) -> dict[str, Any]:
        self.scene_requests.append((request, trusted_principal_id))
        self.scene_mesh_digests.append(mesh_content_digest)
        context = request.request_context
        return {
            "api_version": "manyforge.manager_command_response.v3",
            "committed_projection_revision": {
                "retained_bundle_id": "sha256:" + "b" * 64,
                "graph_revision": "sha256:" + "c" * 64,
                "scene_revision": {
                    "scene_id": "sha256:" + "d" * 64,
                    "revision_id": 2,
                    "content_hash": "sha256:" + "c" * 64,
                },
            },
            "error": None,
            "ok": True,
            "projection_status": "committed",
            "replay_status": "accepted_new",
            "request_key": context.request_key,
            "transaction_sequence": 1,
            "update_status": "geometry_changed",
        }

    def resolve_scene_resources(
        self,
        request: SceneResourcePoseQuery,
    ) -> dict[str, Any]:
        self.scene_pose_requests.append(request)
        return {
            "api_version": "manyforge.scene_resource_pose_response.v1",
            "poses": [
                {
                    "scene_resource_id": resource_id,
                    "pose_in_cell": {
                        "position_m": {"x": 0.1, "y": 0.2, "z": 0.3},
                        "orientation_xyzw": [0.0, 0.0, 0.0, 1.0],
                    },
                }
                for resource_id in request.scene_resource_ids
            ],
            "projection_revision": (request.expected_projection_revision.model_dump()),
        }


class FakeExecution:
    def __init__(self) -> None:
        self.requests: list[tuple[str, object]] = []
        self.principals: list[tuple[str, str | None]] = []

    def diagnostics(self) -> dict[str, Any]:
        return {"ok": True, "command": "status", "status": {}}

    def identity(self) -> dict[str, Any]:
        return {"ok": True, "command": "identity", "identity": {}}

    def targets(self) -> dict[str, Any]:
        return {"ok": True, "command": "targets", "targets": {}}

    def control_state(self) -> dict[str, Any]:
        return {"ok": True, "command": "control_state", "control_state": {}}

    def observation(self) -> dict[str, Any]:
        return {
            "api_version": "manyforge.execution_command_response.v8",
            "ok": True,
            "command": "observation",
            "observation": {"schema_version": "manyforge.execution_observation.v5"},
        }

    def submit(
        self,
        request: object,
        *,
        trusted_principal_id: str | None,
    ) -> dict[str, Any]:
        self.requests.append(("submit", request))
        self.principals.append(("submit", trusted_principal_id))
        return {"ok": True, "command": "submit", "accepted": {}}

    def read_manual_handover(self, request, *, trusted_principal_id):
        self.requests.append(("read_manual_handover", request))
        self.principals.append(("read_manual_handover", trusted_principal_id))
        return {
            "ok": True,
            "command": "read_manual_handover",
            "handover": getattr(self, "manual_handover", None),
            "availability": {
                "available": True,
                "cleanup_required": False,
                "unavailable_reason": None,
            },
        }

    def preview_motion(
        self,
        request: object,
        *,
        trusted_principal_id: str | None,
    ) -> dict[str, Any]:
        self.requests.append(("preview_motion", request))
        self.principals.append(("preview_motion", trusted_principal_id))
        return {
            "ok": True,
            "command": "preview_motion",
            "preview_receipt": {},
        }

    def preview_capability_command(
        self,
        request: object,
        *,
        trusted_principal_id: str | None,
    ) -> dict[str, Any]:
        self.requests.append(("preview_capability_command", request))
        self.principals.append(("preview_capability_command", trusted_principal_id))
        return {
            "ok": True,
            "command": "preview_capability_command",
            "preview_receipt": {},
        }

    def read(self, operation_id: int) -> dict[str, Any]:
        return {
            "ok": True,
            "command": "read",
            "operation": {"operation_id": operation_id},
            "resident": True,
        }

    def plan_pick(
        self,
        request: object,
        *,
        trusted_principal_id: str | None,
    ) -> dict[str, Any]:
        self.requests.append(("plan_pick", request))
        self.principals.append(("plan_pick", trusted_principal_id))
        return {"ok": True, "command": "plan_pick", "planning_job": {"state": "accepted"}}

    def plan_place(
        self,
        request: object,
        *,
        trusted_principal_id: str | None,
    ) -> dict[str, Any]:
        self.requests.append(("plan_place", request))
        self.principals.append(("plan_place", trusted_principal_id))
        return {"ok": True, "command": "plan_place", "planning_job": {"state": "accepted"}}

    def _planning_job(self, command: str, job_id: str) -> dict[str, Any]:
        self.requests.append((command, job_id))
        if job_id == "unknown":
            return {
                "ok": False,
                "error": {"code": "planning_job_unknown", "message": "no such job"},
            }
        if job_id == "unfinished":
            return {
                "ok": False,
                "error": {"code": "planning_job_unfinished", "message": "planning"},
            }
        if command == "release_planning_job":
            return {"ok": True, "command": command}
        return {
            "ok": True,
            "command": command,
            "planning_job": {"job_id": job_id, "state": "planning"},
        }

    def read_planning_job(self, job_id: str) -> dict[str, Any]:
        return self._planning_job("read_planning_job", job_id)

    def cancel_planning_job(self, job_id: str) -> dict[str, Any]:
        return self._planning_job("cancel_planning_job", job_id)

    def release_planning_job(self, job_id: str) -> dict[str, Any]:
        return self._planning_job("release_planning_job", job_id)

    def _control(
        self,
        kind: str,
        request: object,
        trusted_principal_id: str | None,
    ) -> dict[str, Any]:
        self.requests.append((kind, request))
        self.principals.append((kind, trusted_principal_id))
        return {"ok": True, "command": kind, "accepted": {"control": kind}}

    def reset(
        self, request: object, *, trusted_principal_id: str | None
    ) -> dict[str, Any]:
        return self._control("reset", request, trusted_principal_id)

    def stop(
        self, request: object, *, trusted_principal_id: str | None
    ) -> dict[str, Any]:
        self.requests.append(("stop", request))
        self.principals.append(("stop", trusted_principal_id))
        return {"ok": True, "command": "stop", "accepted": {}}

    def stop_all(
        self, request: object, *, trusted_principal_id: str | None
    ) -> dict[str, Any]:
        self.requests.append(("stop_all", request))
        self.principals.append(("stop_all", trusted_principal_id))
        return {"ok": True, "command": "stop_all", "accepted": {"event_id": 1}}

    def halt(
        self, request: object, *, trusted_principal_id: str | None
    ) -> dict[str, Any]:
        self.requests.append(("halt", request))
        self.principals.append(("halt", trusted_principal_id))
        return {"ok": True, "command": "halt", "accepted": {"event_id": 2}}

    def recognized_stop(
        self,
        *,
        request_key: str,
        recognized_route: str,
        reason: str,
        source_label: str | None,
        trusted_principal_id: str | None,
    ) -> dict[str, Any]:
        self.requests.append(
            (
                "recognized_stop",
                {
                    "request_key": request_key,
                    "recognized_route": recognized_route,
                    "reason": reason,
                    "source_label": source_label,
                },
            )
        )
        self.principals.append(("recognized_stop", trusted_principal_id))
        applied = "halt" if recognized_route == "/api/execution/halt" else "stop_all"
        requested = {"/api/execution/stops": "operation"}.get(recognized_route, applied)
        return {
            "ok": True,
            "command": "recognized_stop",
            "accepted": {
                "request_key": request_key,
                "requested": requested,
                "applied": applied,
                # The Kernel's reason by the ingress reason (OD-244).
                "widen_reason": (
                    "stale_start"
                    if reason == "recognized_stop_start_not_current"
                    else "malformed"
                ),
            },
        }

    def set_runtime_scale_control(
        self, request: object, *, trusted_principal_id: str | None
    ) -> dict[str, Any]:
        self.requests.append(("set_runtime_scale_control", request))
        self.principals.append(("set_runtime_scale_control", trusted_principal_id))
        return {
            "ok": True,
            "command": "set_runtime_scale_control",
            "accepted": {},
        }

    def get_runtime_scale_control(self, selector: object) -> dict[str, Any]:
        self.requests.append(("get_runtime_scale_control", selector))
        return {
            "ok": True,
            "command": "get_runtime_scale_control",
            "runtime_scale_control": {},
        }


class FakeTrustedAdapter:
    def resolve(self, _request) -> TrustedPrincipal:
        return TrustedPrincipal("operator.7", "authenticated:test")


def _program_run_snapshot(*, state: str = "running") -> dict[str, Any]:
    digest_a = "sha256:" + "a" * 64
    digest_c = "sha256:" + "c" * 64
    program = _program_document()
    binding = _program_binding(
        program,
        retained_bundle_id=digest_c,
        graph_revision=digest_a,
    )
    return {
        "schema_version": "manyforge.program_run_status.v11",
        "node_io_write_details": {},
        "owner_id": "program-runner.cell-a",
        "run_revision": 1,
        "state": state,
        "capture": {
            "schema_version": "manyforge.program_run_capture.v3",
            "program_run_id": 1,
            "applied_record_digest": "sha256:" + "5" * 64,
            "scenario_id": "cell-pick",
            "source_document_digest": "sha256:" + "6" * 64,
            "program_revision": program["program_revision"],
            "program_binding_id": binding["program_binding_id"],
            "retained_bundle_id": digest_c,
            "graph_revision": digest_a,
            "node_environment_digest": binding["node_environment"][
                "environment_digest"
            ],
            "node_policy_digest": "sha256:4f53cda18c2baa0c0354bb5f9a3ecbe5ed12ab4d8e11ba873c2f11161202b945",
            "node_policies": [],
            "owner_identities": [
                {
                    "role": "program_runner",
                    "application_start_id": _APPLICATION_START_ID,
                }
            ],
        },
        "tree_status": "running",
        "halt": None,
        "node_status_revision": 1,
        # The Program values store revision (p2.fbs RunStatus.values_revision).
        "values_revision": 0,
        "node_statuses": {"root": "running"},
        # OD-443: UTC ns above 2^53 go out as exact text.
        "node_running_since_utc_ns": {"root": "1795000000000000000"},
        "node_wait_values": {
            "root": {"kind": "key", "key": "count", "value": 1, "observed_at_utc_ns": "1795000000000000500"}
        },
        "look_ahead": [],
        "motion_marks": {},
        "active_operation_count": 1,
        "reason_code": None,
        "error": None,
        "origin": None,
        "operation_failures": [],
    }


def _applied_for_program_run() -> dict[str, Any]:
    snapshot = _program_run_snapshot()
    capture = snapshot["capture"]
    return _applied_projection(
        _program_document(),
        retained_bundle_id=capture["retained_bundle_id"],
        graph_revision=capture["graph_revision"],
    )


def _command_reply(
    kind: str,
    request_key: str,
    *,
    step: str | None = "admitting",
    end: dict[str, Any] | None = None,
) -> dict[str, Any]:
    """The runner's reply at acceptance, `program_command_reply.v1` (OD-214)."""

    return {
        "schema_version": "manyforge.program_command_reply.v1",
        "command": {
            "kind": kind,
            "request_key": request_key,
            "step": step,
            "accepted_at_ns": "1763112345678901234",
            "end": end,
        },
    }


def _command_end(outcome: str, code: str | None = None) -> dict[str, Any]:
    return {
        "outcome": outcome,
        "error": None if code is None else {
            "code": code, "details": {}, "producer": "program_runner",
        },
        "finished_at_ns": "1763112345678909999",
    }


class FakeProgramRunner:
    def __init__(
        self,
        *,
        active: bool = True,
        node_environment_digest: str | None = None,
    ) -> None:
        self.active = active
        self.node_environment_digest = node_environment_digest
        self.calls: list[tuple[str, Any]] = []

    def cycle_status(self, *, before_command: bool = False) -> dict[str, Any]:
        command_kinds = (
            "program_run",
            "program_motion_stop",
            "program_reset",
            "program_resume_halt",
            "program_discard_halt",
            "program_runtime_blackboard_write",
            "program_manual_result_stage",
            "program_manual_handover",
            "operation_start",
            "operation_stop",
            "operation_reset",
            "stop_all",
            "halt",
            "execution_recovery",
            "runtime_scale",
        )
        return {
            "execution_control_revision": 1,
            "cycle_generation": 1,
            "state": "idle_after_reset",
            "program_run_id": None,
            "allowed_commands": [
                {
                    "command_kind": kind,
                    "semantic_target": {},
                    "allowed": True,
                    "disabled_reason": None,
                }
                for kind in command_kinds
            ],
        }

    def node_availability(self, body: dict[str, Any]) -> dict[str, Any]:
        raise ProgramRunnerClientError(
            "program_node_availability_unavailable",
            "fixture does not publish node availability",
        )

    def _snapshot(self, *, state: str = "running") -> dict[str, Any]:
        snapshot = _program_run_snapshot(state=state)
        if self.node_environment_digest is not None:
            snapshot["capture"][
                "node_environment_digest"
            ] = self.node_environment_digest
        return snapshot

    def runs(self, *, active_only: bool, limit: int) -> dict[str, Any]:
        self.calls.append(("runs", (active_only, limit)))
        return {
            "schema_version": "manyforge.program_run_index.v4",
            "owner_id": "program-runner.cell-a",
            "application_start_id": _APPLICATION_START_ID,
            "active_only": active_only,
            "truncated": False,
            "runs": [self._snapshot()] if self.active else [],
        }

    def start_run(self, body: dict[str, Any]) -> dict[str, Any]:
        self.calls.append(("start", copy.deepcopy(body)))
        return _command_reply("start", body["request_key"])

    def prepare_applied_scene(self, body: dict[str, Any]) -> dict[str, Any]:
        self.calls.append(("prepare_scene", copy.deepcopy(body)))
        return {
            "schema_version": "manyforge.program_scene_preparation.v1",
            "status": "prepared",
            "applied_record_digest": body["expected_applied_record_digest"],
            "program_revision": self._snapshot()["capture"]["program_revision"],
            "admission_generation": body["expected_admission_generation"],
            "prepared_scene": {"schema_version": "manyforge.prepared_program_scene.v1"},
        }

    def read_run(self, program_run_id: int) -> dict[str, Any]:
        self.calls.append(("read", program_run_id))
        return self._snapshot()

    def runtime_blackboard_values(self, program_run_id: int) -> dict[str, Any]:
        self.calls.append(("blackboard_values", program_run_id))
        return {
            "schema_version": "manyforge.program_runtime_blackboard_values.v1",
            "program_run_id": program_run_id,
            "keys": [{"key": "count", "type": "int64", "value_state": "value", "value": 2}],
        }

    def prepare_manual_handover(
        self, program_run_id: int, body: dict[str, Any]
    ) -> dict[str, Any]:
        self.calls.append(("manual_handover", (program_run_id, copy.deepcopy(body))))
        return _command_reply("prepare_manual_handover", body["request_key"])

    def resume_halt(
        self,
        program_run_id: int,
        body: dict[str, Any],
    ) -> dict[str, Any]:
        self.calls.append(("resume_halt", (program_run_id, copy.deepcopy(body))))
        return _command_reply("resume_halt", body["request_key"])

    def close(self) -> None:
        self.calls.append(("close", None))


class _NodeAvailabilityRunner(FakeProgramRunner):
    def __init__(self, projection: dict[str, Any]) -> None:
        super().__init__()
        self.projection = projection

    def node_availability(self, body: dict[str, Any]) -> dict[str, Any]:
        self.calls.append(("node_availability", copy.deepcopy(body)))
        return copy.deepcopy(self.projection)


def _node_availability_fixture(
    applied: dict[str, Any],
) -> tuple[dict[str, Any], dict[str, Any]]:
    environment = build_node_environment()
    required: set[str] = set()

    def collect(node: dict[str, Any]) -> None:
        required.add(node["node_id"])
        for child in node.get("children", []):
            collect(child)

    collect(applied["program"]["tree"])
    # The engine's offer (manyforge.node_execution_availability.v2) with every
    # adapter qualified and every binding and owner available.
    availability = {
        "schema_version": "manyforge.node_execution_availability.v2",
        "environment_digest": environment.manifest.environment_digest,
        "program_binding_id": applied["program_binding_id"],
        "required_node_ids": sorted(required),
        "portable_authoring_available": True,
        "execution_available": True,
        "reason_codes": [],
        "implementations": [
            {
                **row.to_dict(),
                "authoring_available": True,
                "adapter_build_qualified": True,
                "binding_available": True,
                "owner_port_name": None,
                "owner_health_available": True,
                "execution_available": True,
                "implementation_identity_resolved": True,
                "reason_codes": [],
            }
            for row in sorted(environment.manifest.executable_registry)
        ],
    }
    core_implementations = []
    for row in availability["implementations"]:
        core = {
            key: copy.deepcopy(value)
            for key, value in row.items()
            if key != "owner_port_name"
        }
        core["binding_available"] = False
        core["execution_available"] = False
        core["reason_codes"] = ["program_binding_unselected"]
        core_implementations.append(core)
    core_projection = {
        "capability_offers": sorted({
            requirement.capability_id
            for entry in environment.catalog.entries
            for requirement in entry.required_capabilities
        }),
        "schema_version": "manyforge.node_environment_projection.v4",
        "retained_bundle_id": applied["retained_bundle_id"],
        "graph_revision": applied["graph_revision"],
        "environment_digest": environment.manifest.environment_digest,
        "availability": {
            "binding_context": "unselected",
            "execution_available": False,
            "implementations": core_implementations,
            "manager_runtime_converged": True,
            "portable_authoring_available": True,
            "reason_codes": ["program_binding_unselected"],
        },
        "source": {
            "available": True,
            "freshness": "fresh",
            "known_gaps": [],
        },
    }
    source = {
        "admission_generation": 7,
        "applied_record_digest": applied["source"]["record_digest"],
        "cycle_generation": 11,
        "graph_revision": applied["graph_revision"],
        "node_environment_digest": environment.manifest.environment_digest,
        "owner_id": "program-runner",
        "program_binding_id": applied["program_binding_id"],
        "program_revision": applied["program_revision"],
        "retained_bundle_id": applied["retained_bundle_id"],
        "scenario_id": applied["scenario_id"],
    }
    runner_projection = {
        "schema_version": "manyforge.program_node_availability.v2",
        "availability": availability,
        "source": {
            **source,
            "content_digest": "sha256:"
            + hashlib.sha256(
                rfc8785.dumps({"availability": availability, **source})
            ).hexdigest(),
        },
    }
    return core_projection, runner_projection


class _ResetProgramRunner(FakeProgramRunner):
    def __init__(self) -> None:
        super().__init__()
        self.cycle = {
            "cycle_generation": 4,
            "state": "terminal_awaiting_reset",
            "program_run_id": 1,
            "cycle_claim_generation": 22,
            "terminal_or_settlement_reference": "sha256:" + "a" * 64,
        }

    def cycle_status(self, *, before_command: bool = False) -> dict[str, Any]:
        self.calls.append(("cycle_status", None))
        return copy.deepcopy(self.cycle)

    def reset_cycle(self, body: dict[str, Any]) -> dict[str, Any]:
        self.calls.append(("reset_cycle", copy.deepcopy(body)))
        if (
            self.cycle["state"] not in {"running", "terminal_awaiting_reset"}
            or self.cycle["cycle_generation"] != body["expected_cycle_generation"]
        ):
            raise ProgramRunnerClientError(
                "program_cycle_reset_stale",
                "Reset does not identify the current Program cycle",
            )
        return _command_reply("reset", body["request_key"])


def _cycle_reset_request() -> ProgramCycleResetRequest:
    return ProgramCycleResetRequest.model_validate(
        {
            "request_key": "c1" * 16,
            "source_label": "composer",
            "program_run_id": 1,
            "expected_cycle_generation": 4,
            "expected_claim_generation": 22,
            "terminal_reference": "sha256:" + "a" * 64,
            "settlement_evidence_digest": "sha256:" + "a" * 64,
        }
    )


def test_program_cycle_reset_is_one_thin_owner_command() -> None:
    execution = FakeExecution()
    runner = _ResetProgramRunner()
    service = _service(
        FakeCore(), FakeManager(), execution=execution, program_runner=runner
    )

    result = service.program_cycle_reset(_cycle_reset_request())

    # The runner's row at acceptance is the reply; its end is published in
    # the cycle status (OD-214).
    assert result == _command_reply("reset", "c1" * 16)
    assert execution.requests == []
    assert [kind for kind, _request in runner.calls] == ["reset_cycle"]


def test_stale_program_cycle_reset_has_no_stop_recovery_effect() -> None:
    execution = FakeExecution()
    runner = _ResetProgramRunner()
    runner.cycle["cycle_generation"] = 5
    service = _service(
        FakeCore(), FakeManager(), execution=execution, program_runner=runner
    )

    with pytest.raises(HeadlessApiError) as stale:
        service.program_cycle_reset(_cycle_reset_request())

    assert stale.value.code == "program_cycle_reset_stale"
    assert execution.requests == []
    assert [kind for kind, _request in runner.calls] == ["reset_cycle"]


def test_successor_idle_reset_is_rejected_without_replaying_effects() -> None:
    execution = FakeExecution()
    runner = _ResetProgramRunner()
    runner.cycle.update(
        {
            "cycle_generation": 5,
            "state": "idle_after_reset",
            "program_run_id": None,
            "cycle_claim_generation": None,
            "terminal_or_settlement_reference": None,
        }
    )
    service = _service(
        FakeCore(), FakeManager(), execution=execution, program_runner=runner
    )

    with pytest.raises(HeadlessApiError) as stale:
        service.program_cycle_reset(_cycle_reset_request())

    assert stale.value.code == "program_cycle_reset_stale"
    assert execution.requests == []
    assert [kind for kind, _request in runner.calls] == ["reset_cycle"]


def test_halted_discard_is_one_public_command_with_exact_inner_settlement() -> None:
    execution = FakeExecution()
    runner = _ResetProgramRunner()
    runner.cycle.update(
        {
            "state": "running",
            "terminal_or_settlement_reference": None,
        }
    )
    service = _service(
        FakeCore(), FakeManager(), execution=execution, program_runner=runner
    )
    request = ProgramHaltDiscardRequest.model_validate(
        {
            "request_key": "c2" * 16,
            "source_label": "composer",
            "program_run_id": 1,
            "expected_run_revision": 1,
            "expected_cycle_generation": 4,
            "expected_claim_generation": 22,
            "reason": "operator Reset discarded the halted run",
        }
    )

    result = service.program_run_discard_halt(1, request)

    assert result == _command_reply("reset", request.request_key)
    assert [kind for kind, _value in runner.calls] == ["reset_cycle"]
    reset_body = runner.calls[-1][1]
    assert reset_body["terminal_reference"] is None
    assert reset_body["settlement_evidence_digest"] is None
    assert reset_body["request_key"] == request.request_key
    # The runner gets the key only; session and sequence are inside it.
    assert "control_session_number" not in reset_body
    assert execution.requests == []


def _fake_manager_status_read(runtime: dict[str, Any], kind: str) -> dict[str, Any]:
    """The Manager's `manager_status` / `manager_graph` reads (S1.10), from a
    fake runtime snapshot, as the Manager composes them."""

    section = runtime.get("sections", {}).get("manager")
    payload = section.get("payload") if isinstance(section, dict) else None
    if not isinstance(payload, dict):
        raise HeadlessApiError(
            "manager_source_unavailable",
            "manager source has no current or last-valid payload",
        )
    if payload.get("api_version") != "manyforge.manager_source.v3":
        raise HeadlessApiError(
            "manager_source_invalid", "Manager source payload version is unsupported"
        )
    active = payload.get("active")
    if not isinstance(active, dict) or not isinstance(active.get("canonical_empty"), bool):
        raise HeadlessApiError(
            "manager_source_invalid",
            "Manager source active.canonical_empty must be a boolean",
        )
    source = {
        name: section.get(name)
        for name in (
            "available", "freshness", "known_gaps", "projection_generation",
            "receiver_age_ns", "source_content_digest", "source_generation",
            "source_owner_id",
        )
    }
    status = {
        "schema_version": "manyforge.manager_status_projection.v2",
        "source": source,
        "status": payload,
    }
    if kind == "manager_status":
        return status
    graph = active.get("cell_graph")
    if not isinstance(graph, dict):
        raise HeadlessApiError("manager_source_invalid", "Manager source has no active graph")
    projection = {
        "cell_graph": graph,
        "graph_revision": active.get("graph_revision"),
        "retained_bundle_id": active.get("retained_bundle_id"),
        "schema_version": "manyforge.manager_graph_projection.v2",
        "source": source,
    }
    if "component_simulator_dependencies" in active:
        projection["component_simulator_dependencies"] = active[
            "component_simulator_dependencies"
        ]
    return projection


def _service(
    core: FakeCore,
    manager: FakeManager,
    execution: object | None = None,
    program_runner: object | None = None,
    activation_preparer: object | None = None,
) -> HeadlessService:
    if isinstance(manager, FakeManager):
        manager.core = core
        manager.execution = execution
    return HeadlessService(
        core,
        manager,
        execution=execution,  # type: ignore[arg-type]
        program_runner=program_runner,  # type: ignore[arg-type]
        cell_admission=FakeCellAdmission(),
        activation_preparer=activation_preparer,  # type: ignore[arg-type]
        application_start_id=_APPLICATION_START_ID,
    )


def _client(*, trusted: bool = False) -> tuple[TestClient, FakeCore, FakeManager]:
    core = FakeCore()
    manager = FakeManager()
    app = create_app(
        service=_service(core, manager),
        trusted_principal_adapter=FakeTrustedAdapter() if trusted else None,
    )
    return TestClient(app), core, manager


def test_site_settings_reads_manager_snapshot(monkeypatch) -> None:
    client, _, manager = _client()
    snapshot = {
        "schema": "manyforge.site.v3",
        "device_addresses": {"arm": "192.168.1.3"},
        "disk_machine_minimum_bytes": 0,
    }

    def read(kind: str) -> dict[str, Any]:
        assert kind == "site_settings"
        return snapshot

    monkeypatch.setattr(manager, "run_start_read", read)
    response = client.get("/api/site-settings")
    assert response.status_code == 200
    assert response.json() == snapshot


def test_site_settings_without_configuration(monkeypatch) -> None:
    client, _, manager = _client()

    def read(kind: str) -> dict[str, Any]:
        assert kind == "site_settings"
        raise HeadlessApiError("site_settings_unavailable", "No site settings file")

    monkeypatch.setattr(manager, "run_start_read", read)
    response = client.get("/api/site-settings")
    assert response.status_code == 503
    assert response.json()["detail"]["code"] == "site_settings_unavailable"


class FakeActivationPreparer:
    def __init__(self) -> None:
        self.calls: list[dict[str, Any]] = []

    def prepare(self, **kwargs: Any) -> dict[str, Any]:
        self.calls.append(copy.deepcopy(kwargs))
        return {
            "schema_version": "manyforge.prepared_activation_input.v8",
            "origin": {"kind": "scenario", "scenario_id": kwargs["scenario_id"],
                       "source_document_digest": kwargs["source_document_digest"],
                       "project_path": kwargs["project_path"]},
            "captured_input_digest": kwargs["captured_input_digest"],
            "prepared_activation_id": "sha256:" + "6" * 64,
            "deployment_revision": "sha256:" + "1" * 64,
            "retained_bundle_id": "sha256:" + "2" * 64,
            "graph_revision": "sha256:" + "3" * 64,
            "program_revision": "sha256:" + "4" * 64,
            "program_outcome": {"kind": "bound", "program_binding_id": "sha256:" + "5" * 64},
            "node_environment_digest": "sha256:" + "7" * 64,
            "assistant_mode": "optional",
            "scene_meshes": [],
        }


def _preparation_ended(service: HeadlessService, request_key: str) -> dict[str, Any]:
    """The preparation's row once it ended (the preparing thread ends it)."""

    deadline = time.monotonic() + 5.0
    while True:
        row = service.activation_preparations.find(request_key)
        if row is not None and row["end"] is not None:
            return row
        assert time.monotonic() < deadline, row
        time.sleep(0.01)


def _preparation_request_body(key: str = "a5" * 16) -> dict[str, Any]:
    return {
        "application_start_id": _APPLICATION_START_ID,
        "request_key": key,
        "scenario_id": "scenario_a",
        "project_path": "/projects/scenario_a.scenario",
        "source_document_digest": "sha256:" + "6" * 64,
        "captured_input_digest": "sha256:" + "8" * 64,
        "deployment": {"api_version": "manyforge.deployment.v1"},
        "model_source_closure": {
            "schema_version": "manyforge.activation_model_source_closure.v1",
            "components": [],
        },
        "scene_mesh_closure": {
            "schema_version": "manyforge.activation_scene_mesh_closure.v1",
            "meshes": [],
        },
        "program": {"api_version": "manyforge.program.v5"},
        "expected_admission_generation": _ADMISSION_GENERATION,
    }


def test_activation_preparation_accepts_any_generation_while_idle() -> None:
    core = FakeCore()
    manager = FakeManager()
    preparer = FakeActivationPreparer()
    service = _service(core, manager, program_runner=FakeProgramRunner(),
                       activation_preparer=preparer)
    client = TestClient(create_app(service=service))
    body = _preparation_request_body()

    response = client.post("/api/activation-preparations", json=body)

    # OD-214: answered at acceptance with the row; the key Headless formed
    # (class 3) names it.
    assert response.status_code == 200, response.text
    reply = response.json()
    assert reply["schema_version"] == "manyforge.activation_preparation_reply.v1"
    row = reply["command"]
    key = "c0" + "a5" * 15
    assert row["kind"] == "activation_preparation"
    assert row["request_key"] == key
    assert row["captured_input_digest"] == "sha256:" + "8" * 64
    assert row["accepted_at_ns"].isdigit()
    assert row["step"] in {"awaiting_admission", "preparing"} or row["end"] is not None
    ended = _preparation_ended(service, key)
    assert ended["step"] == "preparing"
    assert ended["end"]["outcome"] == "succeeded"
    assert ended["end"]["error"] is None
    # Published beside `scene_clear` in the cycle status.
    status = client.get("/api/cycle/status").json()
    assert status["activation_preparation"] == {"in_progress": None, "ended": [ended]}
    prepared = client.get("/api/activation-preparations/" + "sha256:" + "8" * 64)
    assert prepared.status_code == 200, prepared.text
    assert prepared.json()["prepared_activation"]["prepared_activation_id"]
    assert preparer.calls == [
        {
            "scenario_id": "scenario_a",
            "project_path": "/projects/scenario_a.scenario",
            "source_document_digest": "sha256:" + "6" * 64,
            "captured_input_digest": "sha256:" + "8" * 64,
            "deployment": {"api_version": "manyforge.deployment.v1"},
            "model_source_closure": {
                "schema_version": "manyforge.activation_model_source_closure.v1",
                "components": [],
            },
            "scene_mesh_closure": {
                "schema_version": "manyforge.activation_scene_mesh_closure.v1",
                "meshes": [],
            },
            "program": {"api_version": "manyforge.program.v5"},
            }
    ]

    # The request's generation is evidence only: a different one is prepared.
    body = _preparation_request_body("a6" * 16)
    body["expected_admission_generation"] = _ADMISSION_GENERATION - 1
    again = client.post("/api/activation-preparations", json=body)
    assert again.status_code == 200, again.text
    assert _preparation_ended(service, "c0" + "a6" * 15)["end"]["outcome"] == "succeeded"
    assert len(preparer.calls) == 2


def test_activation_preparation_replays_a_kept_key_without_preparing_again() -> None:
    preparer = FakeActivationPreparer()
    service = _service(FakeCore(), FakeManager(), activation_preparer=preparer)
    client = TestClient(create_app(service=service))

    first = client.post("/api/activation-preparations", json=_preparation_request_body())
    key = first.json()["command"]["request_key"]
    ended = _preparation_ended(service, key)
    replay = client.post("/api/activation-preparations", json=_preparation_request_body())

    assert replay.status_code == 200, replay.text
    assert replay.json() == {
        "schema_version": "manyforge.activation_preparation_reply.v1",
        "command": ended,
    }
    assert len(preparer.calls) == 1


@pytest.mark.parametrize(
    ("code", "outcome"),
    [
        # A definite refusal of the input (HTTP 409 before): no effect.
        ("activation_preparation_failed", "refused"),
        ("authoring_not_ready", "refused"),
        # Every other typed failure, the subprocess bound included.
        ("activation_preparation_timeout", "failed"),
        ("activation_preparation_request_oversized", "failed"),
    ],
)
def test_activation_preparation_ends_its_row_with_the_typed_code(
    code: str, outcome: str
) -> None:
    class FailingPreparer(FakeActivationPreparer):
        def prepare(self, **kwargs: Any) -> dict[str, Any]:
            super().prepare(**kwargs)
            raise HeadlessApiError(code, "preparer text", details={"preparer_detail": "x"})

    preparer = FailingPreparer()
    service = _service(FakeCore(), FakeManager(), activation_preparer=preparer)
    client = TestClient(create_app(service=service))

    response = client.post("/api/activation-preparations", json=_preparation_request_body())

    assert response.status_code == 200, response.text
    ended = _preparation_ended(service, response.json()["command"]["request_key"])
    assert ended["step"] == "preparing"
    assert ended["end"]["outcome"] == outcome
    # The typed error whole; no message text.
    assert ended["end"]["error"] == {
        "code": code, "details": {"preparer_detail": "x"}, "producer": "headless_api"}
    # Nothing prepared to read.
    missing = client.get("/api/activation-preparations/" + "sha256:" + "8" * 64)
    assert missing.status_code == 404
    assert missing.json()["detail"]["code"] == "activation_preparation_result_not_found"


def test_activation_preparation_row_keeps_the_preparers_typed_cause_whole() -> None:
    cause = {"code": "invalid_request", "details": {"path": "/deployment/components/0"},
             "producer": "deployment"}

    class RefusingPreparer(FakeActivationPreparer):
        def prepare(self, **kwargs: Any) -> dict[str, Any]:
            raise HeadlessApiError(
                "activation_preparation_failed", "preparer text",
                details={"preparer_detail": "x"},
                cause=cause,
            )

    service = _service(FakeCore(), FakeManager(), activation_preparer=RefusingPreparer())
    client = TestClient(create_app(service=service))

    response = client.post("/api/activation-preparations", json=_preparation_request_body())

    ended = _preparation_ended(service, response.json()["command"]["request_key"])
    error = ended["end"]["error"]
    assert error["code"] == "activation_preparation_failed"
    assert error["cause"] == cause
    assert "message" not in error and "message" not in error["cause"]


def test_activation_preparation_refusals_at_once_are_replies_not_rows() -> None:
    service = _service(FakeCore(), FakeManager())
    client = TestClient(create_app(service=service))

    unconfigured = client.post("/api/activation-preparations", json=_preparation_request_body())
    body = _preparation_request_body()
    del body["request_key"]
    keyless = TestClient(
        create_app(service=_service(
            FakeCore(), FakeManager(), activation_preparer=FakeActivationPreparer()
        ))
    ).post("/api/activation-preparations", json=body)

    assert unconfigured.status_code == 503
    assert unconfigured.json()["detail"]["code"] == "activation_preparer_unavailable"
    assert keyless.status_code == 422
    assert service.activation_preparations.snapshot() == {"in_progress": None, "ended": []}


def test_activation_preparation_status_survives_a_runner_read_failure() -> None:
    class OfflineRunner(FakeProgramRunner):
        def cycle_status(self, *, before_command: bool = False) -> dict[str, Any]:
            raise ProgramRunnerClientError("program_runner_unavailable", "offline")

    service = _service(FakeCore(), FakeManager(), program_runner=OfflineRunner(),
                       activation_preparer=FakeActivationPreparer())
    client = TestClient(create_app(service=service))
    key = client.post(
        "/api/activation-preparations", json=_preparation_request_body()
    ).json()["command"]["request_key"]
    ended = _preparation_ended(service, key)

    status = client.get("/api/cycle/status")

    assert status.status_code == 503
    assert status.json()["detail"]["details"]["activation_preparation"] == {
        "in_progress": None, "ended": [ended],
    }


def test_activation_preparation_refuses_removed_parameter_overrides() -> None:
    preparer = FakeActivationPreparer()
    client = TestClient(
        create_app(
            service=_service(FakeCore(), FakeManager(), activation_preparer=preparer)
        )
    )
    body = {
        "scenario_id": "scenario_a",
        "project_path": "/projects/scenario_a.scenario",
        "source_document_digest": "sha256:" + "6" * 64,
        "captured_input_digest": "sha256:" + "8" * 64,
        "deployment": {"api_version": "manyforge.deployment.v1"},
        "model_source_closure": {
            "schema_version": "manyforge.activation_model_source_closure.v1",
            "components": [],
        },
        "scene_mesh_closure": {
            "schema_version": "manyforge.activation_scene_mesh_closure.v1",
            "meshes": [],
        },
        "program": {"api_version": "manyforge.program.v5"},
        "typed_parameter_overrides": {},
        "expected_admission_generation": _ADMISSION_GENERATION,
    }

    response = client.post("/api/activation-preparations", json=body)

    assert response.status_code == 422
    assert "typed_parameter_overrides was removed" in response.text
    assert preparer.calls == []


@pytest.mark.parametrize(
    "mutation",
    [
        lambda context: context.update(
            {"schema_version": "manyforge.source_model_context.v0"}
        ),
        lambda context: context.update({"extra": True}),
        lambda context: context.pop("source_model"),
        lambda context: context.update({"source_model": []}),
    ],
)
def test_source_model_context_rejects_closed_or_malformed_envelopes(mutation) -> None:
    client, core, _manager = _client()
    context = core.source_model_context()
    mutation(context)
    core.source_model_context_override = context

    with client:
        response = client.get("/api/source-model-context")

    assert response.status_code == 502
    assert response.json()["detail"]["code"] == "source_model_context_invalid"


_CALLER_KEY = "d1" * 16
# The key Headless forms from the client's: class 3 (HTTP), part 0.
_FORMED_CALLER_KEY = "c0" + "d1" * 15


def _headless_key(sequence: int) -> str:
    """The ``sequence``-th class 1 key Headless (minter 5) mints this start."""

    return "40" + "00" * 6 + "05" + f"{sequence:016x}"


def _caller() -> dict[str, Any]:
    return {
        "request_key": _CALLER_KEY,
        "application_start_id": _APPLICATION_START_ID,
        "source_label": "operator_ui",
    }


def test_authoring_settle_carries_the_causing_request_key() -> None:
    """The settle body carries the key of the request that causes the release
    (contract 1.15.2); Headless forms it like every HTTP key and names the
    claim by the claim's own identity."""

    service = _service(FakeCore(), FakeManager())
    claim = _authoring_claim(request_key="a1" * 16)
    body = {
        "request_key": "b7" * 16,
        "application_start_id": _APPLICATION_START_ID,
        "claim": claim,
        "settlement_kind": "owner_commit",
        "evidence_digest": _AUTHORING_DIGEST,
    }
    with TestClient(create_app(service=service)) as client:
        response = client.post("/api/program/authoring-transactions/settle", json=body)
        assert response.status_code == 200, response.text
        missing = client.post(
            "/api/program/authoring-transactions/settle",
            json={key: value for key, value in body.items() if key != "request_key"},
        )
    assert response.json()["admission"]["authoring_allowed"] is True
    (release,) = service.cell_admission.releases
    # Class 3, part 0, of the client's key; not the claim's key.
    assert release["request_key"] == "c0" + "b7" * 15
    assert release["request_key"] != claim["intent"]["request_key"]
    assert release["owner_transaction_id"] is None
    assert release["claim_generation"] == claim["claim_generation"]
    assert release["acquired_admission_generation"] == claim["acquired_admission_generation"]
    assert "request_payload_digest" not in release
    assert missing.json()["detail"]["code"] == "request_key_required"
    assert len(service.cell_admission.releases) == 1


def test_authoring_acquire_claims_without_digest_or_transaction_number() -> None:
    """An authoring claim carries no request digest and a null owner
    transaction id; a body still naming either is refused at ingress."""

    service = _service(FakeCore(), FakeManager())
    body = {**_caller(), "expected_admission_generation": _ADMISSION_GENERATION}
    with TestClient(create_app(service=service)) as client:
        response = client.post("/api/program/authoring-transactions", json=body)
        old_digest = client.post(
            "/api/program/authoring-transactions",
            json={**body, "request_payload_digest": _AUTHORING_DIGEST},
        )
        old_transaction = client.post(
            "/api/program/authoring-transactions",
            json={**body, "owner_transaction_id": "authoring-transaction.1"},
        )
    assert response.status_code == 200, response.text
    intent = response.json()["claim"]["intent"]
    assert intent["owner_transaction_id"] is None
    assert intent["request_key"] == _FORMED_CALLER_KEY
    assert "request_payload_digest" not in intent
    assert old_digest.status_code == 422
    assert old_transaction.status_code == 422


@pytest.mark.parametrize("outcome_unknown", [True, False])
def test_authoring_acquire_passes_on_a_lost_kernel_answer(outcome_unknown: bool) -> None:
    """OD-196: when Headless lost the Kernel's answer to a claim request, its
    refusal says so (``details.outcome_unknown``), so the Composer keeps the
    exact request for replay; a definite refusal of the same code does not."""

    from manyforge_headless_api.client import HeadlessHttpClient

    class LostAnswerAdmission(FakeCellAdmission):
        def acquire(self, intent: dict[str, Any]) -> dict[str, Any]:
            raise CellAdmissionError(
                "execution_owner_unavailable",
                "native execution transport failed: timed out",
                outcome_unknown=outcome_unknown,
            )

    service = _service(FakeCore(), FakeManager())
    service.cell_admission = LostAnswerAdmission()
    body = {**_caller(), "expected_admission_generation": _ADMISSION_GENERATION}
    with TestClient(create_app(service=service)) as client:
        response = client.post("/api/program/authoring-transactions", json=body)

    detail = response.json()["detail"]
    assert detail["code"] == "execution_owner_unavailable"
    assert detail["details"] == ({"outcome_unknown": True} if outcome_unknown else {})
    # The Composer's client carries it as a typed detail, not as text.
    error = HeadlessHttpClient._error_from_response(response.json(), response.status_code)
    assert error.code == "execution_owner_unavailable"
    assert error.details.get("outcome_unknown") is (True if outcome_unknown else None)


def test_section_reads_are_one_native_snapshot_without_the_committed_activation() -> None:
    core = FakeCore()
    service = _service(core, FakeManager())
    snapshot = core.runtime_snapshot()
    reads: list[None] = []

    def counted() -> dict[str, Any]:
        reads.append(None)
        return copy.deepcopy(snapshot)

    def unread() -> dict[str, Any]:
        raise AssertionError("a section read never reads the committed activation")

    core.runtime_snapshot = counted  # type: ignore[method-assign]
    core.committed_scenario_activation = unread  # type: ignore[method-assign]
    assert service.scene() == {
        "schema_version": "manyforge.scene_projection.v2",
        "projection_generation": snapshot["projection_generation"],
        "logical_scene": snapshot["sections"]["logical_scene"],
        "scene_runtime": snapshot["sections"]["scene_runtime"],
    }
    assert len(reads) == 1
    manager = snapshot["sections"]["manager"]
    status = service.manager_status()
    assert status["status"] == manager["payload"]
    assert status["source"]["projection_generation"] == snapshot["projection_generation"]
    assert status["source"]["source_content_digest"] == manager.get("source_content_digest")
    assert len(reads) == 2
    assert service.manager_graph()["source"] == status["source"]
    assert service.manager_diff()["source"] == status["source"]
    assert len(reads) == 4
    runtime_health = service.health()["components"]["runtime_projection"]
    assert runtime_health == {"complete": snapshot["complete"], "reasons": snapshot["reasons"]}
    assert len(reads) == 5
    core.runtime_snapshot = lambda: {**snapshot, "schema_version": "v0"}  # type: ignore[method-assign]
    # Headless's own snapshot reads refuse an unknown version; the Manager
    # status is the Manager's own read (S1.10, M3), which Headless does not
    # take from its snapshot.
    for read in (service.scene, service.health):
        with pytest.raises(HeadlessApiError) as refused:
            read()
        assert refused.value.code == "headless_runtime_projection_invalid"


def test_runtime_manager_scene_alarm_history_and_health_are_thin_reads() -> None:
    client, _core, _manager = _client()
    with client:
        assert client.get("/api/runtime").json()["complete"] is True
        assert client.get("/api/manager/graph").json()["graph_revision"] == "graph.1"
        assert client.get("/api/manager/status").json()["status"]["manager_ready"]
        assert client.get("/api/manager/diff").json()["converged"]
        environment = client.get("/api/node-environment").json()
        assert environment["retained_bundle_id"] == "bundle.1"
        assert environment["source"]["source_owner_id"] == (
            "headless-api.node-environment"
        )
        source_model = client.get("/api/source-model").json()
        assert source_model["retained_bundle_id"] == "bundle.1"
        assert source_model["occurrences"] == []
        assert source_model["source"]["source_owner_id"] == (
            "headless-api.source-model"
        )
        context = client.get("/api/source-model-context").json()
        assert context["schema_version"] == "manyforge.source_model_context.v1"
        assert context["node_environment"]["schema_version"] == (
            "manyforge.node_environment_projection.v4"
        )
        assert context["source_model"]["schema_version"] == (
            "manyforge.source_model_projection.v4"
        )
        urdf = client.get("/api/viewer-model/urdf")
        assert urdf.status_code == 200
        assert urdf.content == b"<robot name='fixture'/>"
        assert urdf.headers["content-type"] == "application/xml"
        assert urdf.headers["cache-control"] == "no-store"
        assert urdf.headers["x-manyforge-product-id"] == "cell_viewer_model"

        bundle_id = "sha256:" + "1" * 64
        logical_uri = "asset://fixture/revision/model.stl"
        resource = client.get(
            "/api/viewer-model/resource",
            params={
                "retained_bundle_id": bundle_id,
                "logical_uri": logical_uri,
            },
        )
        assert resource.status_code == 200
        assert resource.headers["cache-control"] == (
            "public, max-age=31536000, immutable"
        )
        assert resource.content == b"solid"
        assert resource.headers["content-type"] == "model/stl"
        assert resource.headers["x-manyforge-retained-bundle-id"] == bundle_id
        assistant_modes = client.get("/api/assistant/modes").json()
        assert [row["mode"] for row in assistant_modes["modes"]] == [
            "composer-assistant"
        ]
        # Index and projection v2 carry the assistant component and each
        # mode's cell states unchanged from the native core; no provider.
        assert assistant_modes["assistant_component_id"] == "assistant"
        assert assistant_modes["modes"][0]["runs_in"] == ["no_program_active"]
        assistant_mode = client.get("/api/assistant/modes/composer-assistant").json()
        assert assistant_mode["mode"] == "composer-assistant"
        assert assistant_mode["retained_bundle_id"] == "bundle.1"
        assert assistant_mode["assistant_component_id"] == "assistant"
        assert assistant_mode["runs_in"] == ["no_program_active"]
        assert "provider" not in assistant_mode
        assistant_context = client.get(
            "/api/assistant/modes/composer-assistant/context"
        ).json()
        assert assistant_context["schema_version"] == (
            "manyforge.assistant_mode_context.v1"
        )
        assert assistant_context["assistant_mode"]["mode"] == ("composer-assistant")
        assert assistant_context["assistant_mode"] == assistant_mode | {
            "source": assistant_context["assistant_mode"]["source"]
        }
        assert "capability_offers" not in assistant_context["node_environment"]
        assert assistant_modes["instrument_registry_digest"] == (
            assistant_mode["instrument_registry_digest"]
        )
        assert client.get("/api/scene").status_code == 200
        assert client.get("/api/execution/alarms").json()["requested_limit"] == 32
        alarms = client.get(
            "/api/execution/alarms",
            params=[
                ("limit", "2"),
                ("states", "active_unacknowledged"),
                ("ordering", "attention_newest"),
            ],
        ).json()
        assert alarms["requested_states"] == ["active_unacknowledged"]
        assert alarms["requested_ordering"] == "attention_newest"
        # Without the Kernel publisher no Kernel-held copy is known.
        assert alarms["kernel_attention"] is None
        assert client.get("/api/execution/history?limit=3").status_code == 200
        health = client.get("/api/health").json()
        assert health["status_scope"] == "headless_projection"
        assert health["application_start_id"] == _APPLICATION_START_ID
        assert health["headless_projection_ready"] is True
        assert "ready" not in health
        assert "robot_readiness" not in health


def test_alarm_snapshot_names_the_kernel_held_attention_copy() -> None:
    # The Kernel admits by its held copy, which lags the owner.
    service = _service(FakeCore(), FakeManager())
    held = {
        "active_configuration": {
            "graph_revision": "graph.1",
            "retained_bundle_id": "bundle.1",
        },
        "generation": 2,
        "reconciled": True,
    }
    service.kernel_attention_source = lambda: held
    snapshot = service.alarms()
    assert snapshot["kernel_attention"] == held
    assert snapshot["reconciled"] is True

    def unavailable() -> dict[str, object] | None:
        raise RuntimeError("publisher closed")

    # A failing source names no held copy rather than failing the read.
    service.kernel_attention_source = unavailable
    assert service.alarms()["kernel_attention"] is None


def test_component_overview_fact_capture_reads_each_source_once() -> None:
    class CountingFactService:
        def __init__(self) -> None:
            self.calls: list[str] = []

        def value(self, name: str) -> dict[str, Any]:
            self.calls.append(name)
            return {"source": name}

        def runtime(self) -> dict[str, Any]:
            return self.value("runtime")

        def alarms(self, **kwargs: Any) -> dict[str, Any]:
            assert kwargs == {"limit": 32, "ordering": "attention_newest"}
            return self.value("alarms")

        def authoring_admission(self) -> dict[str, Any]:
            return self.value("authoring_admission")

        def program_cycle_status(self, **_kwargs: Any) -> dict[str, Any]:
            return self.value("program_cycle")

        def program_applied(self) -> dict[str, Any]:
            return self.value("applied_program")

        def program_applied_status(self) -> dict[str, Any]:
            return self.value("applied_program_status")

        def source_model(self) -> dict[str, Any]:
            return self.value("source_model")

        def execution_identity(self) -> dict[str, Any]:
            return self.value("execution_identity")

        def execution_targets(self) -> dict[str, Any]:
            return self.value("execution_targets")

        def execution_control_state(self) -> dict[str, Any]:
            return self.value("execution_control")

        def component_model(self) -> None:
            self.calls.append("component_model")
            return None

    service = CountingFactService()
    exact_cycle = {"source": "program_stream"}
    facts = HeadlessService.component_overview_facts(  # type: ignore[arg-type]
        service,
        program_cycle=exact_cycle,
    )

    assert facts.program_cycle is exact_cycle
    assert service.calls == [
        "runtime",
        "alarms",
        "authoring_admission",
        "applied_program",
        "applied_program_status",
        "source_model",
        "execution_identity",
        "execution_targets",
        "execution_control",
        "component_model",
    ]
    assert len(service.calls) == len(set(service.calls)) == 10


def test_node_environment_joins_only_the_exact_applied_runner_offer() -> None:
    core = FakeCore()
    applied = _applied_projection(_program_document())
    core.applied_program = copy.deepcopy(applied)
    core_projection, runner_projection = _node_availability_fixture(applied)
    core.node_environment_projection = lambda: copy.deepcopy(core_projection)  # type: ignore[method-assign]
    runner = _NodeAvailabilityRunner(runner_projection)
    service = _service(core, FakeManager(), program_runner=runner)

    projected = service.node_environment()

    assert projected["availability"]["binding_context"] == "applied"
    assert projected["availability"]["execution_available"] is True
    required = set(runner_projection["availability"]["required_node_ids"])
    used = {
        row["node_id"]: row
        for row in projected["availability"]["implementations"]
        if row["node_id"] in required
    }
    assert set(used) == required
    assert all(row["execution_available"] for row in used.values())
    # The applied selection's identities only (S1.10).
    identities = {
        name: applied.get(name)
        for name in (
            "graph_revision", "node_environment_digest", "program_binding_id",
            "program_revision", "retained_bundle_id", "scenario_id",
        )
    }
    identities["source"] = {"record_digest": applied["source"]["record_digest"]}
    assert runner.calls == [("node_availability", {"applied": identities})]


def _palette_projection(applied: dict[str, Any], offers: list[str] | None = None) -> dict[str, Any]:
    core = FakeCore()
    core.applied_program = copy.deepcopy(applied)
    core_projection, runner_projection = _node_availability_fixture(applied)
    if offers is not None:
        core_projection["capability_offers"] = sorted(offers)
    core.node_environment_projection = lambda: copy.deepcopy(core_projection)  # type: ignore[method-assign]
    return _service(core, FakeManager(), program_runner=_NodeAvailabilityRunner(runner_projection)).node_environment()


def _palette_row(projection: dict[str, Any], node_id: str) -> dict[str, Any]:
    return next(row for row in projection["availability"]["implementations"]
                if row["node_id"] == node_id)


_ASSISTANT_NODE_IDS = (
    "assistant.build_scene_selection",
    "assistant.query_model",
    "assistant.validate_scene_selection",
)


def test_palette_assistant_nodes_need_the_model_query_offer() -> None:
    applied = _applied_projection(_program_document())
    all_offers = _node_availability_fixture(applied)[0]["capability_offers"]
    assert "assistant.model.query" in all_offers
    without = [offer for offer in all_offers if offer != "assistant.model.query"]
    for offers, available in ((without, False), (all_offers, True)):
        palette = _palette_projection(applied, offers)
        # The palette and the assistant node set read the same offers.
        assistant_nodes = {
            row["node_id"]
            for row in _assistant_mode(
                {
                    "grant_policy": {},
                    "mode": "composer-assistant",
                    "schema_version": "manyforge.assistant_mode_projection.v3",
                    "skills": [],
                    "tools": [],
                    "source": {"available": True},
                },
                offers,
            )["nodes"]
        }
        for node_id in _ASSISTANT_NODE_IDS:
            row = _palette_row(palette, node_id)
            assert row["authoring_available"] is True
            assert row["binding_available"] is available
            assert row["execution_available"] is available
            assert (node_id in assistant_nodes) is available
            assert row["reasons"] == ([] if available else [{
                "code": "capability_not_offered",
                "message": "No component offers assistant.model.query",
                "details": {"capability": "assistant.model.query"},
            }])


def test_palette_gripper_and_multiple_capability_requirements() -> None:
    applied = _applied_projection(_program_document())
    all_offers = _node_availability_fixture(applied)[0]["capability_offers"]
    no_gripper = [offer for offer in all_offers if not offer.startswith("tool.gripper.")]
    row = _palette_row(_palette_projection(applied, no_gripper), "gripper.command_position")
    assert row["authoring_available"] is True
    assert row["binding_available"] is False
    assert row["execution_available"] is False
    assert row["reasons"] == [{"code": "capability_not_offered",
                                "message": "No component offers tool.gripper.command",
                                "details": {"capability": "tool.gripper.command"}}]
    assert _palette_row(_palette_projection(applied, all_offers), "gripper.command_position")["binding_available"] is True
    missing_scene = [offer for offer in all_offers if offer != "scene.shape.sphere"]
    row = _palette_row(_palette_projection(applied, missing_scene), "scene.add_object")
    assert row["reasons"][0]["details"] == {"capability": "scene.shape.sphere"}


def test_palette_conditional_requirements_allow_one_complete_alternative() -> None:
    applied = _applied_projection(_program_document())
    all_offers = _node_availability_fixture(applied)[0]["capability_offers"]
    # gripper.check_status requires tool.gripper.feedback under each
    # `expected_state` alternative.
    row = _palette_row(_palette_projection(applied, all_offers), "gripper.check_status")
    assert row["binding_available"] is True
    none = [offer for offer in all_offers if offer != "tool.gripper.feedback"]
    row = _palette_row(_palette_projection(applied, none), "gripper.check_status")
    assert row["binding_available"] is False
    assert row["reasons"][0]["details"] == {"capability": "tool.gripper.feedback"}


def test_palette_without_selected_binding_keeps_unselected_reason() -> None:
    applied = _applied_projection(_program_document())
    core_projection, runner_projection = _node_availability_fixture(applied)
    core = FakeCore()
    core.node_environment_projection = lambda: copy.deepcopy(core_projection)  # type: ignore[method-assign]
    runner = _NodeAvailabilityRunner(runner_projection)
    result = _service(core, FakeManager(), program_runner=runner).node_environment()
    row = _palette_row(result, "assistant.query_model")
    assert row["reason_codes"] == ["program_binding_unselected"]
    assert row["reasons"] == []
    assert runner.calls == []
    assert "capability_offers" not in result


class _RefusingNodeAvailabilityRunner(FakeProgramRunner):
    def __init__(self, error: ProgramRunnerClientError) -> None:
        super().__init__()
        self.error = error

    def node_availability(self, body: dict[str, Any]) -> dict[str, Any]:
        self.calls.append(("node_availability", copy.deepcopy(body)))
        raise self.error


@pytest.mark.parametrize(
    ("error", "logged"),
    [
        # The Runner refused: its typed code is shown and logged once.
        (ProgramRunnerClientError("program_runner_response_invalid"), True),
        # The Runner is unreachable: shown, not logged as a refusal.
        (ProgramRunnerClientError("program_runner_unavailable", reason="connect_failed"), False),
    ],
)
def test_palette_names_the_runner_refusal_and_keeps_authoring(
    error: ProgramRunnerClientError, logged: bool, caplog: pytest.LogCaptureFixture
) -> None:
    applied = _applied_projection(_program_document())
    core = FakeCore()
    core.applied_program = copy.deepcopy(applied)
    core_projection = _node_availability_fixture(applied)[0]
    core.node_environment_projection = lambda: copy.deepcopy(core_projection)  # type: ignore[method-assign]
    runner = _RefusingNodeAvailabilityRunner(error)
    service = _service(core, FakeManager(), program_runner=runner)

    with caplog.at_level("WARNING", logger="manyforge_headless_api.service"):
        first = service.node_environment()
        second = service.node_environment()

    for result in (first, second):
        availability = result["availability"]
        assert availability["binding_context"] == "unselected"
        assert availability["execution_available"] is False
        assert availability["portable_authoring_available"] is True
        assert availability["reason_codes"] == sorted(
            set(core_projection["availability"]["reason_codes"]) | {error.code}
        )
        # Rows stay the core's: authorable, not executable.
        row = _palette_row(result, "assistant.query_model")
        assert row["authoring_available"] is True
        assert row["execution_available"] is False
    assert len(runner.calls) == 2
    refusals = [record for record in caplog.records if error.code in record.getMessage()]
    assert len(refusals) == (1 if logged else 0)


def test_palette_keeps_owner_failure_and_joins_required_node_reason() -> None:
    applied = _applied_projection(_program_document())
    core = FakeCore()
    core.applied_program = copy.deepcopy(applied)
    core_projection, runner_projection = _node_availability_fixture(applied)
    node = next(row for row in runner_projection["availability"]["implementations"]
                if row["node_id"] == "gripper.command_position")
    node["owner_health_available"] = False
    node["execution_available"] = False
    node["reason_codes"] = ["program_runtime_owner_unavailable"]
    core_projection["capability_offers"] = [
        offer for offer in core_projection["capability_offers"]
        if offer != "tool.gripper.command"
    ]
    availability = runner_projection["availability"]
    availability["required_node_ids"] = ["gripper.command_position"]
    availability["execution_available"] = False
    availability["reason_codes"] = ["program_runtime_owner_unavailable"]
    source = runner_projection["source"]
    source["content_digest"] = "sha256:" + hashlib.sha256(rfc8785.dumps({
        "availability": availability,
        **{key: value for key, value in source.items() if key != "content_digest"},
    })).hexdigest()
    core.node_environment_projection = lambda: copy.deepcopy(core_projection)  # type: ignore[method-assign]
    result = _service(core, FakeManager(), program_runner=_NodeAvailabilityRunner(runner_projection)).node_environment()
    row = _palette_row(result, "gripper.command_position")
    assert row["owner_health_available"] is False
    assert row["reason_codes"] == ["capability_not_offered", "program_runtime_owner_unavailable"]
    assert result["availability"]["execution_available"] is False
    assert result["availability"]["reason_codes"] == ["capability_not_offered", "program_runtime_owner_unavailable"]


def test_node_environment_rejects_a_stale_runner_applied_identity() -> None:
    core = FakeCore()
    applied = _applied_projection(_program_document())
    core.applied_program = copy.deepcopy(applied)
    core_projection, runner_projection = _node_availability_fixture(applied)
    core.node_environment_projection = lambda: copy.deepcopy(core_projection)  # type: ignore[method-assign]
    runner_projection["source"]["program_revision"] = "sha256:" + "f" * 64
    source = {
        key: value
        for key, value in runner_projection["source"].items()
        if key != "content_digest"
    }
    runner_projection["source"]["content_digest"] = (
        "sha256:"
        + hashlib.sha256(
            rfc8785.dumps(
                {
                    "availability": runner_projection["availability"],
                    **source,
                }
            )
        ).hexdigest()
    )
    service = _service(
        core,
        FakeManager(),
        program_runner=_NodeAvailabilityRunner(runner_projection),
    )

    with pytest.raises(HeadlessApiError) as stale:
        service.node_environment()

    assert stale.value.code == "program_node_availability_stale"


# The Manager's manager_status / manager_graph reads (their source version,
# canonical_empty, simulator dependencies) are tested where they are composed,
# test_manager_status_projection.cpp (S1.10); Headless serves them unchanged.


def test_manager_status_and_diff_preserve_offer_digest_fields() -> None:
    client, _core, _manager = _client()
    with client:
        status = client.get("/api/manager/status").json()
        diff = client.get("/api/manager/diff").json()

    desired = status["status"]["runtime"]["desired_units"]
    observed = status["status"]["runtime"]["observed_units"]
    assert desired[0]["selected_runtime_contract_offer_digest"] == (
        "sha256:" + "c" * 64
    )
    assert observed[0]["observed_runtime_contract_offer_digest"] == (
        "sha256:" + "c" * 64
    )
    assert diff["desired_units"] == desired
    assert diff["observed_units"] == observed


@pytest.mark.parametrize("code,status", [
    ("program_run_started_then_failed", 422),
    ("authoring_not_ready", 409),
    ("program_cycle_reconciliation_required", 503),
    ("program_runner_internal_error", 500),
])
def test_program_started_then_failed_preserves_owner_status_and_details(
    code: str, status: int,
) -> None:
    details = {
        "program_run_id": 2,
        "claim_generation": 9,
        "needs_reset": True,
        "cause_code": "component_lifecycle_facts_stale",
        "admission_changed": True,
        "expected_admission_generation": 36,
        "observed_admission_generation": 37,
    }

    class FailedStartRunner(FakeProgramRunner):
        def start_run(self, body: dict[str, Any]) -> dict[str, Any]:
            raise ProgramRunnerClientError(
                code,
                "Owner outcome",
                details=details,
            )

    core = FakeCore()
    core.applied_program = _applied_for_program_run()
    client = TestClient(
        create_app(
            service=_service(core, FakeManager(), program_runner=FailedStartRunner())
        )
    )
    with client:
        response = client.post(
            "/api/program/runs",
            json={
                **_caller(),
                "scenario_id": "cell-pick",
                "source_document_digest": "sha256:" + "6" * 64,
                "expected_applied_record_digest": "sha256:" + "5" * 64,
                "draft_program_revision": core.applied_program["program_revision"],
            },
        )
    assert response.status_code == status
    error = response.json()["detail"]
    assert error == {
        "code": code,
        "message": "Owner outcome",
        "details": details,
        "producer": "program_runner",
        "request_id": response.headers["X-Request-ID"],
    }


def test_run_key_values_are_a_read_of_the_current_start_only() -> None:
    runner = FakeProgramRunner()
    client = TestClient(
        create_app(service=_service(FakeCore(), FakeManager(), program_runner=runner))
    )
    with client:
        read = client.get(
            "/api/program/runs/1/blackboard-values",
            params={"application_start_id": _APPLICATION_START_ID},
        )
        foreign = client.get(
            "/api/program/runs/1/blackboard-values",
            params={"application_start_id": "f" * 16},
        )

    assert read.status_code == 200, read.text
    assert read.json()["keys"] == [
        {"key": "count", "type": "int64", "value_state": "value", "value": 2}
    ]
    # The reply names a run, so it carries ``A`` and the display form (1.5).
    assert read.json()["application_start_id"] == _APPLICATION_START_ID
    assert "display" in read.json()
    assert foreign.json()["detail"]["code"] == "program_run_not_found"
    _assert_link_error({k: v for k, v in foreign.json()["detail"].items() if k not in ("message", "request_id")})
    # A read: the runner sees one query and no command.
    assert runner.calls == [("blackboard_values", 1)]


def test_program_runner_surface_is_a_strict_thin_owner_projection() -> None:
    runner = FakeProgramRunner()
    core = FakeCore()
    core.applied_program = _applied_for_program_run()
    app = create_app(
        service=_service(
            core,
            FakeManager(),
            program_runner=runner,
        )
    )
    client = TestClient(app)
    start_body = {
        **_caller(),
        "scenario_id": "cell-pick",
        "source_document_digest": "sha256:" + "6" * 64,
        "expected_applied_record_digest": "sha256:" + "5" * 64,
        "draft_program_revision": core.applied_program["program_revision"],
    }

    with client:
        index = client.get(
            "/api/program/runs",
            params={"active_only": "true", "limit": 1},
        )
        started = client.post("/api/program/runs", json=start_body)
        prepared = client.post(
            "/api/program/scene-preparations",
            json={
                **_caller(),
                "request_key": "d3" * 16,
                "expected_applied_record_digest": "sha256:" + "5" * 64,
                "expected_admission_generation": _ADMISSION_GENERATION,
            },
        )
        read = client.get(
            "/api/program/runs/1",
            params={"application_start_id": _APPLICATION_START_ID},
        )
        # The public Program Full Stop is gone; Halt names no run and goes
        # to the Kernel. Execute after Halt reaches the runner.
        removed = client.post(
            "/api/program/runs/1/full-stop",
            json={**_caller(), "request_key": "d2" * 16, "program_run_id": 1},
        )
        resumed = client.post(
            "/api/program/runs/1/resume-halt",
            json={
                **_caller(),
                "request_key": "d4" * 16,
                "program_run_id": 1,
                "expected_run_revision": 1,
                "reason": "operator Execute after Halt",
            },
        )

        assert index.status_code == 200
        assert index.json()["active_only"] is True
        assert started.status_code == 200, started.text
        # The reply is the runner's row; it names the formed key, so it
        # carries ``A`` and the key's display form (1.5).
        assert started.json()["schema_version"] == "manyforge.program_command_reply.v1"
        assert started.json()["command"]["kind"] == "start"
        assert started.json()["command"]["request_key"] == runner.calls[1][1]["request_key"]
        assert started.json()["application_start_id"] == _APPLICATION_START_ID
    assert prepared.json()["status"] == "prepared"
    assert read.json()["capture"]["program_run_id"] == 1
    # A reply naming a run carries ``A`` and the display form (1.5).
    assert read.json()["application_start_id"] == _APPLICATION_START_ID
    assert read.json()["display"] == "3f9a/run1"
    assert removed.status_code in (404, 405)
    assert resumed.json()["command"] == {
        "kind": "resume_halt",
        "request_key": "c0" + "d4" * 15,
        "step": "admitting",
        "accepted_at_ns": "1763112345678901234",
        "end": None,
    }
    assert [call[0] for call in runner.calls] == [
        "runs",
        "start",
        "prepare_scene",
        "read",
        "resume_halt",
    ]
    # The runner receives the formed key and no ``A`` (1.15.1).
    resume_call = runner.calls[4][1][1]
    assert resume_call["request_key"] == "c0" + "d4" * 15
    assert "application_start_id" not in resume_call


def test_rest_command_owner_projection_does_not_block_asgi_event_loop() -> None:
    projection_entered = threading.Event()
    release_projection = threading.Event()

    class BlockingProjectionRunner(FakeProgramRunner):
        def __init__(self) -> None:
            super().__init__()
            self._first_projection_lock = threading.Lock()
            self._blocked_first_projection = False

        def cycle_status(self, *, before_command: bool = False) -> dict[str, Any]:
            with self._first_projection_lock:
                block = not self._blocked_first_projection
                self._blocked_first_projection = True
            if block:
                projection_entered.set()
                if not release_projection.wait(timeout=5.0):
                    raise RuntimeError("test projection release timed out")
            return super().cycle_status()

    core = FakeCore()
    core.applied_program = _applied_for_program_run()
    runner = BlockingProjectionRunner()
    app = create_app(
        service=_service(core, FakeManager(), program_runner=runner)
    )
    body = {
        **_caller(),
        "scenario_id": "cell-pick",
        "source_document_digest": "sha256:" + "6" * 64,
        "expected_applied_record_digest": "sha256:" + "5" * 64,
        "draft_program_revision": core.applied_program["program_revision"],
    }
    probe_result: dict[str, Any] = {}

    async def exercise() -> None:
        async with app.router.lifespan_context(app):
            async with httpx.AsyncClient(
                transport=httpx.ASGITransport(app=app),
                base_url="http://test",
            ) as client:
                loop = asyncio.get_running_loop()

                def probe_event_loop() -> None:
                    if not projection_entered.wait(timeout=3.0):
                        probe_result["error"] = "owner projection did not start"
                        release_projection.set()
                        return
                    request = asyncio.run_coroutine_threadsafe(
                        client.get("/api/control/diagnostics"), loop
                    )
                    try:
                        response = request.result(timeout=1.0)
                        probe_result["status"] = response.status_code
                        probe_result["completed_while_projection_waited"] = (
                            not release_projection.is_set()
                        )
                    except TimeoutError:
                        probe_result["error"] = "event loop was blocked by projection"
                        request.cancel()
                    finally:
                        release_projection.set()

                probe_thread = threading.Thread(
                    target=probe_event_loop,
                    name="rest-owner-projection-loop-probe",
                    daemon=True,
                )
                probe_thread.start()
                try:
                    response = await asyncio.wait_for(
                        client.post("/api/program/runs", json=body),
                        timeout=5.0,
                    )
                    assert response.status_code == 200, response.text
                finally:
                    release_projection.set()
                    probe_thread.join(timeout=2.0)
                assert not probe_thread.is_alive()

    asyncio.run(exercise())
    assert probe_result == {
        "status": 200,
        "completed_while_projection_waited": True,
    }


def test_a_named_rest_route_records_a_runner_unavailable_status_read() -> None:
    """Decision 129 (OD-470 (bj)): a named REST route's command makes its one
    Program status read in its lane job, so a runner-unavailable read gets a
    command History row, as on the WebSocket path (0.4.1: the route's own
    read failed before the command, with no row)."""

    class OfflineRunner(FakeProgramRunner):
        def cycle_status(self, *, before_command: bool = False) -> dict[str, Any]:
            raise ProgramRunnerClientError("program_runner_unavailable", "offline")

    core = FakeCore()
    core.applied_program = _applied_for_program_run()
    service = _service(core, FakeManager(), program_runner=OfflineRunner())
    recorded: list[tuple[str, Any]] = []
    control_command = service.command_history.control_command

    def recording(request: Any, **known: Any) -> bool:
        recorded.append((request.command_envelope.command_kind, known.get("error")))
        return control_command(request, **known)

    service.command_history.control_command = recording  # type: ignore[method-assign]
    body = {
        **_caller(),
        "scenario_id": "cell-pick",
        "source_document_digest": "sha256:" + "6" * 64,
        "expected_applied_record_digest": "sha256:" + "5" * 64,
        "draft_program_revision": core.applied_program["program_revision"],
    }
    with TestClient(create_app(service=service)) as client:
        response = client.post("/api/program/runs", json=body)
    assert response.status_code != 200
    assert response.json()["detail"]["code"] == "program_runner_unavailable"
    assert [kind for kind, _error in recorded] == ["program_run"]
    assert getattr(recorded[0][1], "code", None) == "program_runner_unavailable"


def test_a_named_rest_route_refuses_a_full_lane_typed_with_its_history_row() -> None:
    """A named REST route's command that meets a full ordinary lane is
    refused `execution_control_ingress_busy` and recorded as any refusal."""

    entered = threading.Semaphore(0)
    release = threading.Event()

    class HeldRunner(FakeProgramRunner):
        def cycle_status(self, *, before_command: bool = False) -> dict[str, Any]:
            if before_command:
                entered.release()
                if not release.wait(timeout=5.0):
                    raise RuntimeError("test status release timed out")
            return super().cycle_status()

    core = FakeCore()
    core.applied_program = _applied_for_program_run()
    service = _service(core, FakeManager(), program_runner=HeldRunner())
    recorded: list[tuple[str, str | None]] = []
    control_command = service.command_history.control_command

    def recording(request: Any, **known: Any) -> bool:
        recorded.append((
            request.command_envelope.command_kind, getattr(known.get("error"), "code", None)))
        return control_command(request, **known)

    service.command_history.control_command = recording  # type: ignore[method-assign]
    app = create_app(service=service)
    body = {
        **_caller(),
        "scenario_id": "cell-pick",
        "source_document_digest": "sha256:" + "6" * 64,
        "expected_applied_record_digest": "sha256:" + "5" * 64,
        "draft_program_revision": core.applied_program["program_revision"],
    }

    async def exercise() -> tuple[Any, list[tuple[str, str | None]]]:
        async with app.router.lifespan_context(app):
            async with httpx.AsyncClient(
                transport=httpx.ASGITransport(app=app), base_url="http://test"
            ) as client:
                # The ordinary lane admits two; both wait in their status read.
                held = [
                    asyncio.create_task(client.post("/api/program/runs", json=body))
                    for _ in range(2)
                ]
                try:
                    for _ in range(2):
                        assert await asyncio.to_thread(entered.acquire, True, 5.0)
                    busy = await client.post("/api/program/runs", json=body)
                    rows_at_busy = list(recorded)
                finally:
                    release.set()
                    await asyncio.gather(*held, return_exceptions=True)
                return busy, rows_at_busy

    busy, rows_at_busy = asyncio.run(exercise())
    assert busy.json()["detail"]["code"] == "execution_control_ingress_busy"
    assert busy.status_code == _error_status("execution_control_ingress_busy")
    assert rows_at_busy == [("program_run", "execution_control_ingress_busy")]


def test_non_executable_program_refuses_execute_but_not_manual_control() -> None:
    """Program Execute depends only on its own binding outcome.

    A Program whose referenced target was removed is refused by name for
    Execute, while manual control of an installed component is unaffected.
    The Manager refuses the run start (S1.10, its run-start check); Headless
    answers with its code, message and producer.
    """

    class NonExecutableRelay(FakeProgramRunner):
        def start_run(self, body: dict[str, Any]) -> dict[str, Any]:
            self.calls.append(("refused_start", copy.deepcopy(body)))
            raise ProgramRunnerClientError(
                "program_applied_non_executable",
                "Applied Program is not executable in the active Deployment: "
                "target role 'gripper' (component 'lite6_gripper', target "
                "'gripper') is component_absent",
                producer="manager",
            )

    core = FakeCore()
    runner = NonExecutableRelay()
    execution = FakeExecution()
    service = _service(
        core, FakeManager(), execution=execution, program_runner=runner
    )
    client = TestClient(create_app(service=service))
    start_body = {
        **_caller(),
        "scenario_id": "cell-pick",
        "source_document_digest": "sha256:" + "6" * 64,
        "expected_applied_record_digest": "sha256:" + "5" * 64,
        "draft_program_revision": "sha256:" + "7" * 64,
    }

    with client:
        refused = client.post("/api/program/runs", json=start_body)

    assert refused.status_code == 409, refused.text
    assert refused.json()["detail"]["code"] == "program_applied_non_executable"
    assert "'gripper'" in refused.json()["detail"]["message"]
    assert refused.json()["detail"]["producer"] == "manager"
    assert [call[0] for call in runner.calls if call[0] == "start"] == []

    # Manual control never consults the Applied Program outcome.
    manual_request = object()
    accepted = service.execution_submit(
        manual_request,  # type: ignore[arg-type]
        TrustedAttribution(principal_id="operator.1"),
    )
    assert accepted["ok"] is True
    assert execution.requests == [("submit", manual_request)]


def test_program_run_captures_current_environment_not_package_provenance() -> None:
    current_environment = "sha256:" + "e" * 64
    core = FakeCore()
    core.applied_program = _applied_for_program_run()
    core.node_environment_digest = current_environment
    runner = FakeProgramRunner(node_environment_digest=current_environment)
    client = TestClient(
        create_app(service=_service(core, FakeManager(), program_runner=runner))
    )
    source = core.applied_program["source"]
    request = {
        **_caller(),
        "scenario_id": "cell-pick",
        "source_document_digest": "sha256:" + "6" * 64,
        "expected_applied_record_digest": source["record_digest"],
        "draft_program_revision": core.applied_program["program_revision"],
    }

    response = client.post("/api/program/runs", json=request)

    # OD-214: the reply is the runner's row; the capture (and its current
    # environment) is read from the run in the cycle status.
    assert response.status_code == 200
    assert response.json()["command"]["kind"] == "start"
    assert [call[0] for call in runner.calls] == ["start"]
    assert current_environment != core.applied_program["node_environment_digest"]


def test_program_run_status_carries_its_halt_unchanged() -> None:
    """``halt``: null, or ``{kind, source_label}`` while halting or halted."""

    for halt in (
        None,
        {"kind": "halt", "source_label": "operator_ui"},
        {"kind": "runner_loss", "source_label": None},
    ):
        snapshot = {**_program_run_snapshot(state="halted"), "halt": halt}
        expected = copy.deepcopy(snapshot)
        assert HeadlessService._validate_program_run_snapshot(snapshot) == expected
    without = _program_run_snapshot()
    del without["halt"]
    invalid_halts = (
        {"kind": "", "source_label": None},
        {"kind": "halt"},
        {"kind": "halt", "source_label": None, "event_id": 1},
        {"kind": 1, "source_label": None},
        {"kind": "halt", "source_label": 1},
        "halt",
    )
    for snapshot in (
        without,
        *({**_program_run_snapshot(), "halt": halt} for halt in invalid_halts),
    ):
        with pytest.raises(HeadlessApiError) as invalid:
            HeadlessService._validate_program_run_snapshot(snapshot)
        assert invalid.value.code == "program_runner_response_invalid"


def test_program_run_status_node_statuses_include_stopping() -> None:
    """OD-447: a node a Stop is ending is ``stopping``; an unknown status is refused."""

    snapshot = {**_program_run_snapshot(), "node_statuses": {"root": "stopping"}}
    expected = copy.deepcopy(snapshot)
    assert HeadlessService._validate_program_run_snapshot(snapshot) == expected
    with pytest.raises(HeadlessApiError) as invalid:
        HeadlessService._validate_program_run_snapshot(
            {**_program_run_snapshot(), "node_statuses": {"root": "halting"}}
        )
    assert invalid.value.code == "program_runner_response_invalid"


def test_program_run_status_carries_the_outstanding_data_exchange() -> None:
    wait = {
        "kind": "data_exchange",
        "component_id": "camera",
        "operation": "inspect",
        "observed_at_utc_ns": "1795000000000000500",
    }
    snapshot = {
        **_program_run_snapshot(state="stopping"),
        "node_wait_values": {"root": wait},
    }
    assert HeadlessService._validate_program_run_snapshot(snapshot) == snapshot
    missing_operation = {name: value for name, value in wait.items() if name != "operation"}
    for invalid in (missing_operation, {**wait, "observed_at_utc_ns": "-1"}, {**wait, "value": 1}):
        with pytest.raises(HeadlessApiError) as failure:
            HeadlessService._validate_program_run_snapshot({
                **snapshot, "node_wait_values": {"root": invalid},
            })
        assert failure.value.code == "program_runner_response_invalid"


def test_program_run_status_v10_carries_look_ahead_and_motion_marks() -> None:
    """Run status v10 carries the look-ahead, marks and suspended nodes."""

    snapshot = {
        **_program_run_snapshot(),
        "node_statuses": {"approach": "suspended", "write": "success"},
        "node_io_write_details": {"write": ["superseded", "effect_not_observed"]},
        "look_ahead": [
            {
                "robot": {"component_id": "arm", "command_target_id": "arm.main"},
                "branch": "root",
                "stops_at": "close_gripper",
                "reason": {
                    "code": "reaction_scope",
                    "node_kind": None,
                    "other_timings": None,
                    "depends_on": None,
                },
            }
        ],
        "motion_marks": {
            "approach": {
                "prepared": True,
                "blend": {
                    "status": "will_stop_exactly",
                    "reason": {"code": "look_ahead_stopped", "node_instance_id": "close_gripper"},
                },
                "last_blend": None,
            }
        },
    }
    expected = copy.deepcopy(snapshot)
    assert HeadlessService._validate_program_run_snapshot(snapshot) == expected

    def with_blend(blend: dict[str, Any]) -> dict[str, Any]:
        return {**snapshot, "motion_marks": {
            "approach": {**snapshot["motion_marks"]["approach"], "blend": blend}
        }}

    ready = with_blend({"status": "ready", "reason": None})
    assert HeadlessService._validate_program_run_snapshot(ready) == ready
    # OD-652: the send-time refusal classes, and a last result joined or not.
    for code in ("joined_path_unavailable", "controller_rejected", "scene_changed_before_send",
                 "send_window_missed", "send_refused", "preparation_not_started",
                 "goal_moved_before_send"):
        reason = {"code": code, "node_instance_id": None}
        missed = {"joined": False, "reason": reason, "prepared": True, "misses": 2,
                  "error_reason": None, "error": None}
        for blend, last in (
            ({"status": "will_stop_exactly", "reason": reason}, None),
            (None, missed),
        ):
            marked = {**snapshot, "motion_marks": {"approach": {
                "prepared": False, "blend": blend, "last_blend": last,
            }}}
            assert HeadlessService._validate_program_run_snapshot(marked) == marked
    joined = {**snapshot, "motion_marks": {"approach": {
        "prepared": False, "blend": None,
        "last_blend": {"joined": True, "reason": None, "prepared": True, "misses": 1,
                       "error_reason": None, "error": None},
    }}}
    assert HeadlessService._validate_program_run_snapshot(joined) == joined
    # OD-652: the original typed refusal behind a miss's class.
    refused_send = {**snapshot, "motion_marks": {"approach": {
        "prepared": False, "blend": None,
        "last_blend": {"joined": False, "reason": {"code": "send_refused", "node_instance_id": "approach"},
                       "prepared": True, "misses": 1,
                       "error_reason": "motion_replacement_delivery_lead_expired", "error": None},
    }}}
    assert HeadlessService._validate_program_run_snapshot(refused_send) == refused_send
    # The joined path's typed refusal whole, with the failing check's numbers.
    join_error = {"code": "planning_failed", "reason": "native_moving_connector_unqualified",
                  "producer": "candidate_worker",
                  "details": {"join_failure": "limit", "join_part": "approach",
                              "join_check": "tcp_linear_speed", "join_measured": 0.29,
                              "join_allowed": 0.196}}
    refused_join = {**snapshot, "motion_marks": {"approach": {
        "prepared": False, "blend": None,
        "last_blend": {"joined": False,
                       "reason": {"code": "joined_path_unavailable", "node_instance_id": None},
                       "prepared": True, "misses": 1,
                       "error_reason": "tcp_linear_speed_limit_exceeded", "error": join_error},
    }}}
    assert HeadlessService._validate_program_run_snapshot(refused_join) == refused_join
    for invalid_error in ({"reason": "x"}, "planning_failed"):
        invalid_join = copy.deepcopy(refused_join)
        invalid_join["motion_marks"]["approach"]["last_blend"]["error"] = invalid_error
        with pytest.raises(HeadlessApiError):
            HeadlessService._validate_program_run_snapshot(invalid_join)
    joined_with_error = copy.deepcopy(refused_join)
    joined_with_error["motion_marks"]["approach"]["last_blend"].update(
        joined=True, reason=None, error_reason=None)
    with pytest.raises(HeadlessApiError):
        HeadlessService._validate_program_run_snapshot(joined_with_error)
    reason = {"code": "send_refused", "node_instance_id": None}
    without_marks = {key: value for key, value in snapshot.items() if key != "motion_marks"}
    for invalid in (
        {**snapshot, "schema_version": "manyforge.program_run_status.v10"},
        {**snapshot, "schema_version": "manyforge.program_run_status.v8"},
        {**snapshot, "node_io_write_details": {"missing": ["superseded"]}},
        {**snapshot, "node_io_write_details": {"write": ["effect_not_observed", "superseded"]}},
        {**snapshot, "schema_version": "manyforge.program_run_status.v6"},
        without_marks,
        {**snapshot, "look_ahead": {}},
        {**snapshot, "look_ahead": [{**snapshot["look_ahead"][0], "stops_at": ""}]},
        with_blend({"status": "ready"}),
        with_blend({
            "status": "ready",
            "reason": {"code": "look_ahead_stopped", "node_instance_id": None},
        }),
        with_blend({"status": "will_stop_exactly", "reason": None}),
        {**snapshot, "motion_marks": {"approach": {
            "prepared": False, "blend": None, "last_blend": None}}},
        {**snapshot, "motion_marks": {"approach": {
            **snapshot["motion_marks"]["approach"], "prepared": 0}}},
        {**snapshot, "motion_marks": {"approach": {
            **snapshot["motion_marks"]["approach"],
            "last_blend": {"joined": False, "reason": {"code": "unknown", "node_instance_id": None},
                           "prepared": True, "misses": 1, "error_reason": None, "error": None}}}},
        {**snapshot, "motion_marks": {"approach": {
            **snapshot["motion_marks"]["approach"],
            "last_blend": {"joined": True, "reason": reason, "prepared": True, "misses": 1,
                           "error_reason": None, "error": None}}}},
        {**snapshot, "motion_marks": {"approach": {
            **snapshot["motion_marks"]["approach"],
            "last_blend": {"joined": False, "reason": reason, "prepared": True, "misses": 0,
                           "error_reason": None, "error": None}}}},
        {**snapshot, "motion_marks": {"approach": {
            **snapshot["motion_marks"]["approach"],
            "last_blend": {"joined": True, "reason": None, "prepared": True, "misses": 1,
                           "error_reason": "confirm_value_changed", "error": None}}}},
        {**snapshot, "motion_marks": {"approach": {
            **snapshot["motion_marks"]["approach"],
            "last_blend": {"joined": False, "reason": reason, "prepared": True, "misses": 1}}}},
        {**snapshot, "motion_marks": {"approach": {
            **snapshot["motion_marks"]["approach"],
            "last_blend": {"joined": False, "reason": reason, "prepared": True, "misses": 1,
                           "error_reason": "Not A Token", "error": None}}}},
        {**snapshot, "motion_marks": {"approach": {
            **snapshot["motion_marks"]["approach"],
            "last_blend_not_possible": None}}},
    ):
        with pytest.raises(HeadlessApiError) as refused:
            HeadlessService._validate_program_run_snapshot(invalid)
        assert refused.value.code == "program_runner_response_invalid"


def test_program_run_status_carries_failure_details_and_origin_unchanged() -> None:
    # OD-517 E-4: the run's failure is its typed error whole (no `message`,
    # no run-level `details`); `reason_code` only when there is no error.
    failed = {
        **_program_run_snapshot(state="failed"),
        "reason_code": None,
        "error": {
            "code": "execution_rejected",
            "reason": "target_not_ready",
            "details": {"reference_type": "frame", "reference_id": "r" * 256},
            "producer": "kernel",
        },
        "origin": {
            "kind": "owner",
            "node_instance_id": "move",
            "owner_api": "kernel.operation",
        },
    }
    expected = copy.deepcopy(failed)
    assert HeadlessService._validate_program_run_snapshot(failed) == expected
    for kind, node, owner_api in (
        ("program_node", "wait", None),
        ("owner", "move", None),
        ("program_runner", None, None),
        ("program_runner", "move", None),
    ):
        HeadlessService._validate_program_run_snapshot(
            {
                **failed,
                "origin": {
                    "kind": kind,
                    "node_instance_id": node,
                    "owner_api": owner_api,
                },
            }
        )
    # A held failure's cause names no origin.
    HeadlessService._validate_program_run_snapshot({**failed, "origin": None})
    # A hold's outcome code alone: `reason_code` without an error.
    HeadlessService._validate_program_run_snapshot(
        {**failed, "error": None, "reason_code": "owner_refused"}
    )

    def origin(kind: Any, node: Any, owner_api: Any) -> dict[str, Any]:
        return {"kind": kind, "node_instance_id": node, "owner_api": owner_api}

    for field, value in (
        ("schema_version", "manyforge.program_run_status.v2"),
        ("reason_code", "owner_refused"),
        ("error", "execution_rejected"),
        ("error", {"details": {}, "producer": "kernel"}),
        ("origin", "owner"),
        ("origin", origin("kernel", "move", None)),
        ("origin", origin("program_node", None, None)),
        ("origin", origin("program_node", "move", "kernel.operation")),
        ("origin", origin("owner", None, "kernel.operation")),
        ("origin", origin("program_runner", None, "kernel.operation")),
        ("origin", origin("owner", "n" * 257, None)),
        ("origin", origin("owner", "move", "")),
        ("origin", {"kind": "program_runner", "node_instance_id": None}),
    ):
        with pytest.raises(HeadlessApiError) as error:
            HeadlessService._validate_program_run_snapshot({**failed, field: value})
        assert error.value.code == "program_runner_response_invalid"
    without_origin = {key: value for key, value in failed.items() if key != "origin"}
    with pytest.raises(HeadlessApiError):
        HeadlessService._validate_program_run_snapshot(without_origin)
    with pytest.raises(HeadlessApiError):
        HeadlessService._validate_program_run_snapshot({**failed, "state": "succeeded"})


def test_program_run_start_is_checked_by_the_manager_and_forwards_the_runner_row() -> None:
    """S1.10 (OD-416): Headless no longer checks the applied selection; the
    Manager does before it relays the run start (test_manager_run_relay.cpp),
    so a stale request reaches the relay and its refusal comes back."""

    core = FakeCore()
    core.applied_program = _applied_for_program_run()
    runner = FakeProgramRunner()
    client = TestClient(
        create_app(
            service=_service(
                core,
                FakeManager(),
                program_runner=runner,
            )
        )
    )
    body = {
        **_caller(),
        "scenario_id": "cell-pick",
        "source_document_digest": "sha256:" + "6" * 64,
        "expected_applied_record_digest": "sha256:" + "f" * 64,
        "draft_program_revision": core.applied_program["program_revision"],
    }

    with client:
        # OD-214: the runner answers at acceptance; the run it starts (and
        # its capture) is read from the cycle status, so the reply carries
        # no capture to compare. The row is forwarded unchanged.
        accepted = client.post("/api/program/runs", json=body)

    assert [call[0] for call in runner.calls] == ["start"]
    assert accepted.status_code == 200
    assert accepted.json()["command"] == _command_reply(
        "start", runner.calls[0][1]["request_key"]
    )["command"]


def test_program_model_attempt_is_validated_before_native_commit() -> None:
    core = FakeCore()
    app = create_app(service=_service(core, FakeManager()))
    client = TestClient(app)
    digest = "sha256:" + "a" * 64
    body = {
        "application_start_id": _APPLICATION_START_ID,
        "schema_version": "manyforge.program_model_attempt.v2",
        # A class 2 key (run, attempt, phase) (1.15.12).
        "model_attempt_id": "80" + "00" * 6 + "01" + "00" * 5 + "01" + "0001",
        "program_run_id": 1,
        "node_instance_id": "query.1",
        "node_attempt_id": 1,
        "external_attempt_index": 1,
        "assistant_projection_digest": digest,
        "model_endpoint_alias": "selection",
        "external_resource_alias": "site_llm",
        "model_id": "model-a",
        "prompt_template_id": "select-object",
        "prompt_template_version": "v1",
        "prompt_template_digest": digest,
        "prompt_digest": digest,
        "argument_digests": {"objects": digest},
        "attachment_digest": None,
        "audit_policy": {
            "redact_argument_values": True,
            "store_full_prompts": False,
            "store_full_responses": False,
        },
        "prompt_text": None,
        "argument_values": None,
        "outcome": "timeout",
        "error_code": "model_timeout",
        "error_message": "deadline reached",
        "response_digest": None,
        "validated_output_digest": None,
        "model_version": "",
        "occurred_at_ns": 123,
        "occurred_at_utc_ns": 456,
        "latency_ms": 30_000.0,
        "usage": None,
        "response_value": None,
    }

    with client:
        accepted = client.post("/api/program/model-attempts", json=body)
        invalid = client.post(
            "/api/program/model-attempts",
            json={
                **body,
                "audit_policy": {
                    **body["audit_policy"],
                    "invented": True,
                },
            },
        )

    assert accepted.status_code == 200
    assert accepted.json()["status"] == "stored"
    assert invalid.status_code == 422
    # ``A`` is checked at the edge and kept inside the record (1.15.12).
    assert core.model_attempts == [body]


def test_acknowledgement_stamps_open_transport_and_rejects_principal_body() -> None:
    client, core, _manager = _client()
    body = {
        **_caller(),
        "activation_id": "activation.1",
        "expected_record_revision": 2,
        "reason": None,
        "confirmed": True,
    }
    with client:
        response = client.post(
            "/api/execution/alarms/condition-aaaaaaaaaaaaaaaaaaaaaaaa/acknowledge",
            json=body,
        )
        assert response.status_code == 200
        assert core.acknowledgements[-1]["transport"] == "http"
        assert core.acknowledgements[-1]["assurance"] == "unverified"
        assert core.acknowledgements[-1]["principal_id"] is None
        assert core.acknowledgements[-1]["client_address"] is None  # a non-address peer is no client address
        assert "adapter_id" not in core.acknowledgements[-1]

        response = client.post(
            "/api/execution/alarms/condition-aaaaaaaaaaaaaaaaaaaaaaaa/acknowledge",
            json={**body, "trusted_principal_id": "forged"},
        )
        assert response.status_code == 422


def test_configured_auth_adapter_alone_can_stamp_trusted_principal() -> None:
    client, core, _manager = _client(trusted=True)
    with client:
        response = client.post(
            "/api/execution/alarms/condition-aaaaaaaaaaaaaaaaaaaaaaaa/acknowledge",
            json={
                **_caller(),
                "activation_id": "activation.1",
                "expected_record_revision": 2,
                "reason": None,
                "confirmed": True,
            },
        )
    assert response.status_code == 200
    assert core.acknowledgements[-1]["principal_id"] == "operator.7"
    assert core.acknowledgements[-1]["assurance"] == "externally_authenticated"


def test_bulk_acknowledgement_carries_the_formed_key_and_no_epoch() -> None:
    client, core, _manager = _client()
    with client:
        response = client.post(
            "/api/execution/alarms/acknowledge-all",
            json={
                **_caller(),
                "members": [],
                "expected_generation": 3,
                "reason": None,
                "confirmed": True,
            },
        )
    assert response.status_code == 200
    mutation = core.acknowledgements[-1]
    # ``A`` was checked once at the edge; nothing inside compares it (BS 0).
    assert mutation["request_key"] == _FORMED_CALLER_KEY
    assert mutation["expected_generation"] == 3
    assert "request_owner_epoch" not in mutation
    assert "expected_owner_epoch" not in mutation


def test_alarm_acknowledgements_wake_the_control_projection(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    wakes: list[None] = []
    monkeypatch.setattr(
        HeadlessControlStateSource,
        "notify_cold",
        lambda _source: wakes.append(None),
    )
    client, _core, _manager = _client()
    exact = {
        **_caller(),
        "activation_id": "activation.1",
        "expected_record_revision": 2,
        "reason": None,
        "confirmed": True,
    }
    bulk = {
        **_caller(),
        "members": [],
        "expected_generation": 3,
        "reason": None,
        "confirmed": True,
    }
    with client:
        wake_count = len(wakes)
        exact_response = client.post(
            "/api/execution/alarms/condition-aaaaaaaaaaaaaaaaaaaaaaaa/acknowledge",
            json=exact,
        )
        bulk_response = client.post(
            "/api/execution/alarms/acknowledge-all",
            json=bulk,
        )

    assert exact_response.status_code == 200
    assert bulk_response.status_code == 200
    assert len(wakes) == wake_count + 2


def test_history_has_no_reconcile_route_and_its_health_stays_readable() -> None:
    # History drops and counts what it cannot write and clears its own alarm;
    # there is nothing to reconcile, so the mutation is gone.
    client, _core, _manager = _client(trusted=True)
    with client:
        response = client.post(
            "/api/execution/history/reconcile",
            json={**_caller(), "expected_health_generation": 1},
        )
        health = client.get("/api/execution/history/health")
    assert response.status_code in {404, 405}
    assert health.status_code == 200
    assert health.json()["available"] is True


def test_apply_is_forwarded_and_unavailable_owner_error_stays_typed() -> None:
    client, _core, manager = _client()
    with client:
        response = client.post(
            "/api/manager/apply",
            json={
                **_caller(),
                "deployment_revision": "sha256:" + "b" * 64,
                "expected_current": {
                    "graph_revision": "graph.1",
                    "retained_bundle_id": "bundle.1",
                },
                "reject_if_affected_busy": True,
                "apply_kind": "apply",
                "prepared_activation": {
                    "schema_version": "manyforge.prepared_activation_input.v8",
                    "origin": {"kind": "scenario", "scenario_id": "scenario.1",
                               "source_document_digest": "sha256:" + "1" * 64,
                               "project_path": "/projects/scenario.1.scenario"},
                    "captured_input_digest": "sha256:" + "d" * 64,
                    "deployment_revision": "sha256:" + "b" * 64,
                    "retained_bundle_id": "sha256:" + "2" * 64,
                    "graph_revision": "sha256:" + "3" * 64,
                    "program_revision": "sha256:" + "4" * 64,
                    "program_outcome": {"kind": "bound", "program_binding_id": "sha256:" + "9" * 64},
                    "node_environment_digest": "sha256:" + "5" * 64,
                    "assistant_mode": "optional",
                    "prepared_activation_id": "sha256:" + "e" * 64,
                    "scene_meshes": [],
                },
                "expected_admission_generation": 7,
                "candidate_receipt": {
                    "schema_version": "manyforge.manager_deployment_candidate_receipt.v3",
                    "deployment_revision": "sha256:" + "b" * 64,
                    "prepared_activation_id": "sha256:" + "e" * 64,
                    "candidate_retained_bundle_id": "bundle.2",
                    "candidate_graph_revision": "graph.2",
                    "expected_current": {
                        "graph_revision": "graph.1",
                        "retained_bundle_id": "bundle.1",
                    },
                    "expected_admission_generation": 7,
                    "impact_digest": "sha256:" + "c" * 64,
                    "destructive_impact": False,
                    "receipt_digest": "sha256:" + "d" * 64,
                },
            },
        )
    assert response.status_code == 503
    assert response.json()["error"]["code"] == "kernel_owner_unavailable"
    forwarded = manager.requests[0]
    assert forwarded.source_label == "operator_ui"
    assert forwarded.prepared_activation.prepared_activation_id == "sha256:" + "e" * 64


def test_apply_status_is_a_read_only_durable_identity_observation() -> None:
    client, _core, manager = _client()
    with client:
        response = client.get(
            "/api/manager/apply/status",
            params={
                "apply_id": 7,
                "apply_generation": 7,
                "application_start_id": _APPLICATION_START_ID,
            },
        )

    assert response.status_code == 200
    body = response.json()
    assert body["state"] == "pending"
    # One bounded lifecycle: the phase and the last real progress agree, and
    # neither is derived from responsiveness or a heartbeat.
    assert body["phase"] == body["last_progress"]["phase"] == "accepted"
    assert body["request_key"] == "b1" * 16
    assert body["prepared_activation"]["program_outcome"] == {
        "kind": "bound",
        "program_binding_id": "sha256:" + "9" * 64,
    }
    assert manager.apply_observations == [(7, 7)]


def test_apply_acknowledgement_is_a_post_for_the_exact_durable_identity() -> None:
    client, _core, manager = _client()
    with client:
        response = client.post(
            "/api/manager/apply/acknowledge",
            params={"apply_id": 7, "apply_generation": 7},
            json={
                "application_start_id": _APPLICATION_START_ID,
                "request_context": {
                    "request_key": "e7" * 16,
                    "source_label": "manyforge_composer",
                },
            },
        )

    assert response.status_code == 200
    body = response.json()
    assert body["state"] == "failed"
    assert body["failure_acknowledgement"] == "acknowledged"
    assert body["failure"]["error"]["code"] == "apply_admission_failed"
    assert manager.apply_acknowledgements == [(7, 7)]
    assert manager.apply_acknowledgement_contexts[0].model_dump(
        mode="json", exclude_none=True
    ) == {
        "request_key": "c0" + "e7" * 15,
        "source_label": "manyforge_composer",
    }


class _CommittingManager(FakeManager):
    def __init__(self, state: str) -> None:
        super().__init__()
        self.state = state

    def observe_apply(self, apply_id: int, apply_generation: int) -> dict[str, Any]:
        return {**super().observe_apply(apply_id, apply_generation), "state": self.state}


class _NotifiedRunner(FakeProgramRunner):
    def __init__(self, error: ProgramRunnerClientError | None = None) -> None:
        super().__init__(active=False)
        self.error = error
        self.reconciliations = 0
        self.observed_activations: list[Any] = []
        self.core: FakeCore | None = None
        self.woken = threading.Condition()

    def reconcile_persistent_values(self) -> dict[str, Any]:
        with self.woken:
            self.reconciliations += 1
            if self.core is not None:
                # What a real runner reads on wake: the committed activation.
                self.observed_activations.append(
                    getattr(self.core, "committed_activation", None)
                )
            self.woken.notify_all()
        if self.error is not None:
            raise self.error
        return {"outcome": "reconciled"}

    def wait_for(self, count: int, timeout: float = 5.0) -> bool:
        with self.woken:
            return self.woken.wait_for(
                lambda: self.reconciliations >= count, timeout
            )

    def close(self) -> None:
        return None


def _status_reading_service(
    core: FakeCore, manager: FakeManager, runner: _NotifiedRunner
) -> HeadlessService:
    service = _service(core, manager, program_runner=runner)
    assert service.apply_follower is not None
    return service


@pytest.mark.parametrize(
    ("state", "notified"),
    [("succeeded", 1), ("pending", 0), ("failed", 0), ("unknown_effect", 0)],
)
def test_only_an_observed_committed_apply_notifies_the_program_runner(
    state: str, notified: int
) -> None:
    runner = _NotifiedRunner()
    manager = _CommittingManager(state)
    core = FakeCore()
    core.committed_activation = _committed_activation(1)  # type: ignore[attr-defined]
    service = _status_reading_service(core, manager, runner)
    with TestClient(create_app(service=service)) as client:
        response = client.get(
            "/api/manager/apply/status",
            params={"apply_id": 1, "apply_generation": 1,
                    "application_start_id": _APPLICATION_START_ID},
        )
        assert response.status_code == 200
        assert response.json()["state"] == state
        if notified:
            assert runner.wait_for(notified)
        else:
            # Only a committed Apply is followed at all.
            assert not service.apply_follower._followed  # noqa: SLF001
    assert runner.reconciliations == notified


def test_a_status_read_wakes_the_runner_only_once_manager_source_names_it() -> None:
    """Manager answers status from its journal and publishes its source just
    after: a runner woken in between would read a refusal (the live symptom
    program_applied_selection_not_active / program_activation_history_incomplete).
    The wake waits until the committed activation names the Apply."""

    runner = _NotifiedRunner()
    manager = _CommittingManager("succeeded")
    core = FakeCore()
    runner.core = core
    projected = Event()
    lagging_reads = 0

    def lagging_activation() -> dict[str, Any]:
        nonlocal lagging_reads
        if not projected.is_set():
            lagging_reads += 1
            raise HeadlessApiError(
                "program_applied_selection_not_active",
                "Applied Program requires one converged active configuration",
            )
        return _committed_activation(1)

    core.committed_scenario_activation = lagging_activation  # type: ignore[method-assign]
    service = _status_reading_service(core, manager, runner)
    with TestClient(create_app(service=service)) as client:
        response = client.get(
            "/api/manager/apply/status",
            params={"apply_id": 1, "apply_generation": 1,
                    "application_start_id": _APPLICATION_START_ID},
        )
        assert response.json()["state"] == "succeeded"
        # Each change of the Manager's pushed status wakes one read (W2).
        deadline = time.monotonic() + 5
        while lagging_reads < 3 and time.monotonic() < deadline:
            service.manager_status_changed()
            time.sleep(0.001)
        assert lagging_reads >= 3
        assert runner.reconciliations == 0  # never woken into the refusal
        core.committed_activation = _committed_activation(1)  # type: ignore[attr-defined]
        projected.set()
        service.manager_status_changed()
        assert runner.wait_for(1)
    assert runner.reconciliations == 1
    assert runner.observed_activations == [_committed_activation(1)]


def test_a_failed_cleanup_never_changes_the_committed_apply_outcome() -> None:
    runner = _NotifiedRunner(
        ProgramRunnerClientError(
            "persistent_key_storage_unavailable", "read-only file system"
        )
    )
    manager = _CommittingManager("succeeded")
    core = FakeCore()
    core.committed_activation = _committed_activation(1)  # type: ignore[attr-defined]
    service = _status_reading_service(core, manager, runner)
    observed = []
    with TestClient(create_app(service=service)) as client:
        for count in (1, 2):
            observed.append(
                client.get(
                    "/api/manager/apply/status",
                    params={"apply_id": 1, "apply_generation": 1,
                    "application_start_id": _APPLICATION_START_ID},
                )
            )
            assert runner.wait_for(count)
            # The finished follow is released, so a later read follows again.
            deadline = time.monotonic() + 5
            while service.apply_follower._followed and time.monotonic() < deadline:  # noqa: SLF001
                time.sleep(0.001)
    # The Apply stays succeeded, unchanged, however often it is observed; the
    # storage fault is the runner's to report.
    assert [response.status_code for response in observed] == [200, 200]
    assert observed[0].json() == observed[1].json()
    assert observed[0].json()["state"] == "succeeded"
    assert runner.reconciliations == 2



def _scene_completion_service(runner: _NotifiedRunner):
    core = FakeCore()
    core.committed_activation = _committed_activation(2)
    status = _applied_program_status_projection()
    status["record_digest"] = core.committed_activation["record_digest"]
    core.applied_program_status_projection = status
    core.applied_program = _applied_for_program_run()
    _set_applied_record_digest(core.applied_program, status["record_digest"])
    core.activity = []
    core.record_activity = lambda record: core.activity.append(record) or {"recorded": True}
    service = _status_reading_service(core, _CommittingManager("succeeded"), runner)
    return service, core


def _scene_preparation_rows(core) -> list[tuple[str, str, str | None]]:
    return [(row["outcome"], row["error"]["code"], row["error"].get("reason"))
            for row in core.activity if row["subject"] == "scene_preparation"]


def test_committed_apply_prepares_scene_even_if_values_already_reconciled():
    runner = _NotifiedRunner()
    runner.reconcile_persistent_values = lambda: {"outcome": "duplicate"}
    service, core = _scene_completion_service(runner)
    service.notify_committed_apply()
    preparations = [body for kind, body in runner.calls if kind == "prepare_scene"]
    assert len(preparations) == 1
    assert preparations[0]["expected_applied_record_digest"] == core.committed_activation["record_digest"]
    assert preparations[0]["expected_admission_generation"] == _ADMISSION_GENERATION
    # Each attempt carries its own Headless key (class 1, minter 5; BS 11.6).
    assert preparations[0]["request_key"].startswith("40" + "00" * 6 + "05")
    assert "request_owner_epoch" not in preparations[0]



def test_supported_apply_completion_places_scene_without_browser_callback():
    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    with TestClient(create_app(service=service)) as client:
        response = client.get("/api/manager/apply/status", params={
            "apply_id": 2, "apply_generation": 1,
            "application_start_id": _APPLICATION_START_ID,
        })
        assert response.status_code == 200
        assert response.json()["state"] == "succeeded"
        assert runner.wait_for(1)
    assert len([row for row in runner.calls if row[0] == "prepare_scene"]) == 1



def test_apply_completion_releases_its_bookkeeping_lock_before_runner_rpc():
    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    original = runner.prepare_applied_scene
    def prepare(body):
        assert service._apply_scene_completion_lock.acquire(blocking=False)
        service._apply_scene_completion_lock.release()
        return original(body)
    runner.prepare_applied_scene = prepare
    service.notify_committed_apply()
    assert len([row for row in runner.calls if row[0] == "prepare_scene"]) == 1


def test_apply_completion_rechecks_current_selection_before_scene_effect():
    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    original = service.authoring_admission
    def changed_selection():
        _set_applied_record_digest(core.applied_program, "sha256:" + "a" * 64)
        return original()
    service.authoring_admission = changed_selection
    service.notify_committed_apply()
    assert not runner.calls
    [(_outcome, code, _reason)] = _scene_preparation_rows(core)
    assert code == "program_run_applied_selection_stale"


def test_duplicate_apply_notification_does_not_replace_deliberate_scene_edits():
    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    service.notify_committed_apply()
    service.notify_committed_apply()
    assert len([row for row in runner.calls if row[0] == "prepare_scene"]) == 1
    core.committed_activation["apply_id"] = 3
    core.committed_activation["apply_generation"] = 2
    service.notify_committed_apply()
    assert len([row for row in runner.calls if row[0] == "prepare_scene"]) == 2


@pytest.mark.parametrize("kind", ["no_program", "superseded"])
def test_committed_apply_without_current_scenario_program_does_not_prepare_scene(kind):
    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    status = core.applied_program_status_projection
    if kind == "superseded":
        status["record_digest"] = "sha256:" + "a" * 64
    else:
        status.update(executable=False, program_revision=None,
                      program_binding_id=None, program=None, non_executable=None)
    service.notify_committed_apply()
    assert not runner.calls


def test_failed_apply_scene_placement_is_not_retried_by_status_notification():
    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    attempts = []
    def failed(body):
        attempts.append(body)
        raise ProgramRunnerClientError(
            "program_scene_preparation_failed", "scene unavailable", details=program_run_details())
    runner.prepare_applied_scene = failed
    service.notify_committed_apply()
    service.notify_committed_apply()
    assert len(attempts) == 1
    assert _scene_preparation_rows(core) == [("unknown", "program_scene_preparation_failed", None)]


@pytest.mark.parametrize("state", ["succeeded", "partial", "unknown"])
def test_empty_apply_clear_publishes_one_correlated_transient_result(state):
    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    status = core.applied_program_status_projection
    status.update(executable=False, program_revision=None,
                  program_binding_id=None, program=None, non_executable=None)
    calls = []
    def clear(body):
        calls.append(body)
        return {"schema_version": "manyforge.program_scene_preparation.v1", "status": "prepared",
                "program_revision": None, "applied_record_digest": core.committed_activation["record_digest"],
                "prepared_scene": {"schema_version": "manyforge.empty_scene_clear.v1",
                                   "state": state, "last_observed_remaining": ["part"] if state != "succeeded" else [],
                                   **({"reason": "scene_outcome_unknown", "resource_id": "part",
                                        "cause": {"code": "manager_command_unavailable", "reason": "connect", "details": {}, "producer": "manager"}} if state == "unknown" else {}),
                                   "refused": [{"resource_id": "part", "error": {"code": "missing_reference", "details": {}, "producer": "scene"}}] if state == "partial" else []}}
    runner.prepare_applied_scene = clear
    service._empty_scene_applies.add((2, 1))
    service.notify_committed_apply()
    service.notify_committed_apply()
    observed = service.program_cycle_status(include_scene_clear=True)["scene_clear"]
    assert observed["apply_id"] == 2
    assert observed["apply_generation"] == 1
    assert observed["state"] == state
    assert len(calls) == 1 and calls[0]["clear_empty_scene"] is True
    if state == "partial":
        assert observed["reason"]["details"]["refused"][0]["resource_id"] == "part"


def test_empty_apply_old_status_after_headless_restart_does_not_retry():
    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    core.applied_program_status_projection.update(
        executable=False, program_revision=None,
        program_binding_id=None, program=None, non_executable=None,
    )
    service.notify_committed_apply()
    assert not [body for kind, body in runner.calls if kind == "prepare_scene"]
    assert service.program_cycle_status(include_scene_clear=True)["scene_clear"] is None


def test_empty_apply_owner_unavailable_reports_failure_without_submission():
    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    core.applied_program_status_projection.update(
        executable=False, program_revision=None,
        program_binding_id=None, program=None, non_executable=None,
    )
    service._empty_scene_applies.add((2, 1))
    def unavailable():
        raise CellAdmissionError("execution_owner_unavailable", "owner unavailable")
    def runner_unavailable(**_kwargs):
        raise ProgramRunnerClientError("program_runner_unavailable", "owner unavailable")
    service.cell_admission.get = unavailable
    runner.cycle_status = runner_unavailable
    service.notify_committed_apply()
    assert service._scene_clear["state"] == "failed"
    assert service._scene_clear["reason"]["code"] == "scene_clear_failed"
    assert service._scene_clear["reason"]["details"]["reason"] == "execution_owner_unavailable"
    assert not [body for kind, body in runner.calls if kind == "prepare_scene"]
    with pytest.raises(HeadlessApiError) as caught:
        service.program_cycle_status(include_scene_clear=True)
    assert caught.value.details["scene_clear"]["apply_id"] == 2
    assert caught.value.details["scene_clear"]["state"] == "failed"


def test_empty_apply_lost_runner_response_is_unknown_and_not_retried():
    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    core.applied_program_status_projection.update(
        executable=False, program_revision=None,
        program_binding_id=None, program=None, non_executable=None,
    )
    service._empty_scene_applies.add((2, 1))
    calls = []
    def lost(body):
        calls.append(body)
        raise ProgramRunnerClientError("program_runner_unavailable", "response lost")
    runner.prepare_applied_scene = lost
    service.notify_committed_apply()
    service.notify_committed_apply()
    status = service.program_cycle_status(include_scene_clear=True)["scene_clear"]
    assert status["state"] == "unknown" and status["remaining"] is None
    assert status["reason"]["code"] == "scene_clear_unknown"
    assert len(calls) == 1


def test_empty_apply_malformed_success_is_unknown():
    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    core.applied_program_status_projection.update(
        executable=False, program_revision=None,
        program_binding_id=None, program=None, non_executable=None,
    )
    service._empty_scene_applies.add((2, 1))
    runner.prepare_applied_scene = lambda body: {
        "schema_version": "manyforge.program_scene_preparation.v1", "status": "prepared",
        "program_revision": None, "applied_record_digest": core.committed_activation["record_digest"],
        "prepared_scene": {"schema_version": "manyforge.empty_scene_clear.v1", "state": "succeeded",
                           "last_observed_remaining": ["part"], "refused": []},
    }
    service.notify_committed_apply()
    status = service.program_cycle_status(include_scene_clear=True)["scene_clear"]
    assert status["state"] == "unknown" and status["remaining"] is None


def test_new_apply_does_not_mark_an_in_flight_clear_settled():
    from threading import Event, Thread

    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    core.applied_program_status_projection.update(
        executable=False, program_revision=None,
        program_binding_id=None, program=None, non_executable=None,
    )
    old_digest = core.committed_activation["record_digest"]
    entered, release = Event(), Event()
    def delayed(body):
        entered.set()
        assert release.wait(5)
        return {"schema_version": "manyforge.program_scene_preparation.v1", "status": "prepared",
                "program_revision": None, "applied_record_digest": old_digest,
                "prepared_scene": {"schema_version": "manyforge.empty_scene_clear.v1",
                                   "state": "unknown", "reason": "scene_outcome_unknown", "resource_id": "part",
                                   "cause": {"code": "manager_command_unavailable", "reason": "connect", "details": {}, "producer": "manager"}, "refused": [], "last_observed_remaining": ["part"]}}
    runner.prepare_applied_scene = delayed
    service._empty_scene_applies.add((2, 1))
    worker = Thread(target=service.notify_committed_apply)
    worker.start()
    try:
        assert entered.wait(5)
        current = core.committed_activation
        current["apply_id"] = 3
        current["apply_generation"] = 2
        current["scene_initialization"] = "preserve"
        service.notify_committed_apply()
        assert service.program_cycle_status(include_scene_clear=True)["scene_clear"]["state"] == "pending"
    finally:
        release.set()
        worker.join(5)
    assert not worker.is_alive()
    status = service.program_cycle_status(include_scene_clear=True)["scene_clear"]
    assert status["apply_id"] == 2 and status["state"] == "unknown"


# Each wait below ends on its event (the thread reaching the latch, or ending);
# the bound only stops a hung test, so it is generous enough that a slow or
# loaded machine never reaches it.
_THREAD_BOUND_S = 120.0


def test_superseded_empty_apply_cannot_cancel_new_scenario_preparation():
    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    normal_status = copy.deepcopy(core.applied_program_status_projection)
    core.applied_program_status_projection.update(
        executable=False, program_revision=None,
        program_binding_id=None, program=None, non_executable=None,
    )
    service._empty_scene_applies.add((2, 1))
    old_selected, release_old = Event(), Event()
    new_latched, release_new = Event(), Event()
    clear = service._clear_empty_applied
    admission = service.authoring_admission

    def delayed_clear(identity):
        old_selected.set()
        assert release_old.wait(_THREAD_BOUND_S)
        clear(identity)

    def delayed_admission():
        new_latched.set()
        assert release_new.wait(_THREAD_BOUND_S)
        return admission()

    service._clear_empty_applied = delayed_clear
    old = threading.Thread(target=service.notify_committed_apply)
    new = threading.Thread(target=service.notify_committed_apply)
    old.start()
    try:
        assert old_selected.wait(_THREAD_BOUND_S)
        current = core.committed_activation
        current.update(apply_id=3, apply_generation=2,
                       record_digest="sha256:" + "f" * 64)
        normal_status["record_digest"] = current["record_digest"]
        core.applied_program_status_projection = normal_status
        _set_applied_record_digest(core.applied_program, current["record_digest"])
        service.authoring_admission = delayed_admission
        new.start()
        assert new_latched.wait(_THREAD_BOUND_S)
        release_old.set()
        old.join(_THREAD_BOUND_S)
        assert not old.is_alive()
        assert service._apply_scene_attempted == (3, 2, current["record_digest"])
        assert service._scene_clear == {"apply_id": 2, "apply_generation": 1,
                                       "state": "superseded", "remaining": None, "reason": None}
    finally:
        release_old.set()
        release_new.set()
        old.join(_THREAD_BOUND_S)
        if new.ident is not None:
            new.join(_THREAD_BOUND_S)
    assert not new.is_alive()
    preparations = [body for kind, body in runner.calls if kind == "prepare_scene"]
    assert len(preparations) == 1
    assert preparations[0]["expected_applied_record_digest"] == current["record_digest"]


def test_empty_apply_identity_read_failure_ends_it_and_preserves_newer_attempt():
    # OD-239: the clear could not confirm its Apply; it ends `failed`.
    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    old = (2, 1, "sha256:" + "a" * 64)
    new = (3, 2, "sha256:" + "b" * 64)
    service._empty_scene_applies.add(old[:2])
    service._apply_scene_attempted = new

    def unavailable():
        raise RuntimeError("activation unavailable")

    service.committed_scenario_activation = unavailable
    service._clear_empty_applied(old)
    assert service._apply_scene_attempted == new
    assert service._scene_clear == {"apply_id": 2, "apply_generation": 1, "state": "failed",
                                   "remaining": None,
                                   "reason": {"code": "scene_clear_failed",
                                              "message": "activation unavailable",
                                              "details": {"reason": "scene_owner_unavailable"}}}
    assert old[:2] not in service._empty_scene_applies
    [row] = [row for row in core.activity if row["subject"] == "scene_preparation"]
    assert row["error"] == {"code": "scene_clear_failed", "cause": {
        "code": "scene_owner_unavailable", "producer": "headless_api"}}
    assert (row["command"]["apply_id"], row["command"]["apply_generation"]) == old[:2]
    assert not runner.calls


@pytest.mark.parametrize("condition", ["superseded", "identity_unavailable"])
@pytest.mark.parametrize("status_owner", ["apply", "direct"])
def test_unstarted_empty_apply_ends_without_hiding_a_later_apply_status(condition, status_owner):
    # OD-239: the unstarted Apply ends (superseded or failed) and leaves the
    # pending set; a later Apply's status stays (its waiter ends on it), a
    # direct clear's status (answered in its reply) is replaced.
    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    old = (2, 1, "sha256:" + "a" * 64)
    new = (3, 2, "sha256:" + "b" * 64)
    service._empty_scene_applies.add(old[:2])
    service._apply_scene_attempted = new
    status = ({"apply_id": new[0], "apply_generation": new[1]} if status_owner == "apply"
              else {"request_key": "c3" * 16})
    status.update(state="unknown", remaining=None,
                  reason={"code": "scene_clear_unknown", "message": "response unavailable",
                          "details": {"reason": "scene_outcome_unknown"}})
    service._scene_clear = copy.deepcopy(status)

    def current():
        if condition == "identity_unavailable":
            raise RuntimeError("activation unavailable")
        return {"apply_id": new[0], "apply_generation": new[1], "record_digest": new[2]}

    service.committed_scenario_activation = current
    service._clear_empty_applied(old)
    if status_owner == "apply":
        assert service._scene_clear == status
    elif condition == "superseded":
        assert service._scene_clear == {"apply_id": 2, "apply_generation": 1, "state": "superseded",
                                        "remaining": None, "reason": None}
    else:
        assert service._scene_clear == {"apply_id": 2, "apply_generation": 1, "state": "failed",
                                   "remaining": None,
                                   "reason": {"code": "scene_clear_failed",
                                              "message": "activation unavailable",
                                              "details": {"reason": "scene_owner_unavailable"}}}
    assert service._apply_scene_attempted == new
    assert old[:2] not in service._empty_scene_applies
    assert not runner.calls


def test_empty_apply_identity_read_failure_ends_it_failed_without_retry():
    # OD-239: a read failure before the clear began publishes `failed`; a
    # later notification does not clear for that Apply again.
    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    core.applied_program_status_projection.update(
        executable=False, program_revision=None,
        program_binding_id=None, program=None, non_executable=None,
    )
    identity = (2, 1, core.committed_activation["record_digest"])
    service._empty_scene_applies.add(identity[:2])
    read_activation = service.committed_scenario_activation
    reads = 0

    def transient_failure():
        nonlocal reads
        reads += 1
        if reads == 2:
            raise RuntimeError("activation unavailable")
        return read_activation()

    service.committed_scenario_activation = transient_failure
    service.notify_committed_apply()
    assert identity[:2] not in service._empty_scene_applies
    assert service._apply_scene_attempted is None
    assert service._scene_clear == {"apply_id": 2, "apply_generation": 1, "state": "failed",
                                   "remaining": None,
                                   "reason": {"code": "scene_clear_failed",
                                              "message": "activation unavailable",
                                              "details": {"reason": "scene_owner_unavailable"}}}
    service.notify_committed_apply()
    assert not [body for kind, body in runner.calls if kind == "prepare_scene"]


def _empty_applied(core: FakeCore) -> None:
    core.applied_program_status_projection.update(
        executable=False, program_revision=None,
        program_binding_id=None, program=None, non_executable=None,
    )


def test_empty_apply_ends_failed_when_the_committed_apply_cannot_be_read(caplog):
    # OD-239 path (b): the notification's own read of the committed Apply fails.
    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    _empty_applied(core)
    service._empty_scene_applies.add((2, 1))

    def unavailable():
        raise HeadlessApiError("manager_command_unavailable", "Manager did not answer")

    service.committed_scenario_activation = unavailable
    service.notify_committed_apply()
    assert (2, 1) not in service._empty_scene_applies
    assert service._scene_clear == {
        "apply_id": 2, "apply_generation": 1, "state": "failed", "remaining": None,
        "reason": {"code": "scene_clear_failed", "message": "Manager did not answer",
                   "details": {"reason": "manager_command_unavailable"}},
    }
    assert not [body for kind, body in runner.calls if kind == "prepare_scene"]


def test_empty_apply_replaced_before_its_clear_began_ends_superseded():
    # OD-239 path (b): a later Apply (here with a Program) is the committed one.
    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    service._empty_scene_applies.add((1, 1))
    service.notify_committed_apply()  # committed: Apply 2, a Program
    assert (1, 1) not in service._empty_scene_applies
    assert service._scene_clear == {"apply_id": 1, "apply_generation": 1, "state": "superseded",
                                    "remaining": None, "reason": None}


def test_empty_apply_whose_applied_program_does_not_match_ends_failed():
    # OD-239 path (b): the digest of the Applied Program differs.
    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    _empty_applied(core)
    core.applied_program_status_projection["record_digest"] = "sha256:" + "a" * 64
    service._empty_scene_applies.add((2, 1))
    service.notify_committed_apply()
    assert (2, 1) not in service._empty_scene_applies
    status = service._scene_clear
    assert status["apply_id"] == 2 and status["state"] == "failed"
    assert status["reason"]["code"] == "scene_clear_failed"
    assert status["reason"]["details"] == {"reason": "program_run_applied_selection_stale"}
    assert not [body for kind, body in runner.calls if kind == "prepare_scene"]


def test_empty_apply_without_a_program_runner_ends_failed_at_once():
    # OD-239 path (c): no runner, so no follower clears the Scene.
    from types import SimpleNamespace

    class _AcceptingManager(FakeManager):
        def apply(self, request, *, trusted_principal_id=None):
            return {"api_version": "manyforge.manager_command_response.v3", "ok": True,
                    "apply_id": 4, "apply_generation": 1, "replay_status": "accepted_new"}

    core = FakeCore()
    service = _service(core, _AcceptingManager(), program_runner=None)
    assert service.apply_follower is None
    request = SimpleNamespace(
        scene_initialization="initialize",
        prepared_activation=SimpleNamespace(program_outcome={"kind": "no_program"}),
    )
    service.manager_apply(request, TrustedAttribution())
    assert service._empty_scene_applies == set()
    status = service._scene_clear
    assert status["apply_id"] == 4 and status["apply_generation"] == 1
    assert status["state"] == "failed"
    assert status["reason"]["details"] == {"reason": "program_runner_unavailable"}


def test_an_unstarted_empty_apply_never_hides_a_later_apply_status():
    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    later = {"apply_id": 5, "apply_generation": 1, "state": "succeeded",
             "remaining": [], "reason": None}
    service._scene_clear = dict(later)
    with service._empty_scene_execution_lock, service._apply_scene_completion_lock:
        service._end_empty_apply((3, 1), {"state": "superseded", "remaining": None, "reason": None})
    assert service._scene_clear == later


def test_newer_queued_clear_replaces_old_status_and_preserves_unknown():
    from threading import Event, Thread

    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    first = (2, 1, "sha256:" + "a" * 64)
    second = (3, 2, "sha256:" + "b" * 64)
    current = {"apply_id": first[0], "apply_generation": first[1], "record_digest": first[2]}
    service.committed_scenario_activation = lambda: dict(current)
    service._empty_scene_applies.update({first[:2], second[:2]})
    entered, release = Event(), Event()
    calls = []
    def clear(body):
        calls.append(body["expected_applied_record_digest"])
        if len(calls) == 1:
            entered.set()
            assert release.wait(5)
        return {"schema_version": "manyforge.program_scene_preparation.v1", "status": "prepared",
                "program_revision": None, "applied_record_digest": body["expected_applied_record_digest"],
                "prepared_scene": {"schema_version": "manyforge.empty_scene_clear.v1", "state": "unknown",
                                   "reason": "scene_outcome_unknown", "resource_id": "part", "cause": {"code": "manager_command_unavailable", "reason": "connect", "details": {}, "producer": "manager"},
                                   "refused": [], "last_observed_remaining": ["part"]}}
    runner.prepare_applied_scene = clear
    a = Thread(target=service._clear_empty_applied, args=(first,))
    b = Thread(target=service._clear_empty_applied, args=(second,))
    a.start()
    try:
        assert entered.wait(5)
        current.update(apply_id=second[0], apply_generation=second[1], record_digest=second[2])
        b.start()
        assert service.program_cycle_status(include_scene_clear=True)["scene_clear"]["apply_id"] == first[0]
    finally:
        release.set()
        a.join(5)
        if b.ident is not None:
            b.join(5)
    assert not a.is_alive() and not b.is_alive()
    status = service.program_cycle_status(include_scene_clear=True)["scene_clear"]
    assert calls == [first[2], second[2]]
    assert status["apply_id"] == second[0] and status["state"] == "unknown"


def test_direct_clear_handles_bootstrap_and_does_not_repeat_request():
    from manyforge_headless_api.models import ProgramScenePreparationRequest
    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    service.manager_status = lambda: {
        "source": {"available": True, "freshness": "fresh"},
        "status": {"manager_ready": True, "runtime": {"converged": True},
                   "active": {"canonical_empty": True, "publication": {"publication_generation": 1}}},
    }
    calls = []
    def clear(body):
        calls.append(body)
        return {"schema_version": "manyforge.program_scene_preparation.v1", "status": "prepared",
                "program_revision": None, "applied_record_digest": None,
                "prepared_scene": {"schema_version": "manyforge.empty_scene_clear.v1", "state": "partial",
                                   "last_observed_remaining": ["part"],
                                   "refused": [{"resource_id": "part", "error": {"code": "missing_reference", "details": {}, "producer": "scene"}}]}}
    runner.prepare_applied_scene = clear
    request = ProgramScenePreparationRequest.model_validate({
        "request_key": "c4" * 16,
        "source_label": "composer_ui", "expected_admission_generation": _ADMISSION_GENERATION,
        "clear_empty_scene": True, "expected_applied_record_digest": None,
        "expected_publication_generation": 1,
    })
    response = service.program_scene_prepare(request)
    assert response["scene_clear"]["request_key"] == "c4" * 16
    assert response["scene_clear"]["state"] == "partial"
    assert service.program_cycle_status(include_scene_clear=True)["scene_clear"] == response["scene_clear"]
    with pytest.raises(HeadlessApiError):
        service.program_scene_prepare(request)
    assert len(calls) == 1


def test_direct_clear_busy_runner_is_failed_before_effect_not_unknown():
    from manyforge_headless_api.models import ProgramScenePreparationRequest
    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    service.manager_status = lambda: {
        "source": {"available": True, "freshness": "fresh"},
        "status": {"manager_ready": True, "runtime": {"converged": True},
                   "active": {"canonical_empty": True, "publication": {"publication_generation": 1}}},
    }

    def busy(_body):
        raise ProgramRunnerClientError(
            "execution_control_ingress_busy", "another Program command is in progress",
            details={"command_in_progress": "start"},
        )

    runner.prepare_applied_scene = busy
    request = ProgramScenePreparationRequest.model_validate({
        "request_key": "c6" * 16,
        "source_label": "composer_ui", "expected_admission_generation": _ADMISSION_GENERATION,
        "clear_empty_scene": True, "expected_applied_record_digest": None,
        "expected_publication_generation": 1,
    })
    result = service.program_scene_prepare(request)["scene_clear"]
    assert result["state"] == "failed"
    assert result["reason"]["code"] == "scene_clear_failed"
    assert result["reason"]["details"]["reason"] == "execution_control_ingress_busy"


def test_direct_clear_rejects_nonempty_or_changed_publication_before_runner_call():
    from manyforge_headless_api.models import ProgramScenePreparationRequest
    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    service.manager_status = lambda: {
        "source": {"available": True, "freshness": "fresh"},
        "status": {"manager_ready": True, "runtime": {"converged": True},
                   "active": {"canonical_empty": False, "publication": {"publication_generation": 2}}},
    }
    request = ProgramScenePreparationRequest.model_validate({
        "request_key": "c5" * 16,
        "source_label": "composer_ui", "expected_admission_generation": _ADMISSION_GENERATION,
        "clear_empty_scene": True, "expected_applied_record_digest": None,
        "expected_publication_generation": 1,
    })
    result = service.program_scene_prepare(request)["scene_clear"]
    assert result["state"] == "failed"
    assert result["reason"]["details"]["reason"] == "program_run_applied_selection_stale"
    assert not [body for kind, body in runner.calls if kind == "prepare_scene"]


def _committed_activation(apply_id: int = 2) -> dict[str, Any]:
    return {
        "schema_version": "manyforge.committed_scenario_activation.v6",
        "scene_initialization": "initialize",
        "apply_id": apply_id,
        "apply_generation": 1,
        "publication_generation": 3,
        "record_digest": "sha256:" + "d" * 64,
        "origin": {"kind": "scenario", "scenario_id": "scenario.1", "source_document_digest": "sha256:" + "e" * 64,
                   "project_path": "/projects/scenario.1.scenario"},
        "program": None,
        "program_frame_facts": None,
        "program_binding_id": None,
        "retained_bundle_id": "sha256:" + "1" * 64,
        "graph_revision": "sha256:" + "2" * 64,
    }


def test_committed_activation_projects_the_current_apply() -> None:
    core = FakeCore()
    core.committed_activation = _committed_activation()  # type: ignore[attr-defined]
    with TestClient(create_app(service=_service(core, FakeManager()))) as client:
        response = client.get("/api/program/committed-activation")
        assert response.status_code == 200
        assert response.json() == _committed_activation()

        # The current Apply is named by its Apply identity, and the record
        # is closed: the former Apply history is refused.
        anonymous = _committed_activation()
        del anonymous["apply_id"]
        with_history = {**_committed_activation(), "committed_applies": []}
        for invalid in (anonymous, with_history):
            core.committed_activation = invalid  # type: ignore[attr-defined]
            refused = client.get("/api/program/committed-activation")
            assert refused.json()["detail"]["code"] == "program_activation_invalid"


def _scene_body() -> dict[str, Any]:
    scene_id = "sha256:" + "d" * 64
    return {
        "application_start_id": _APPLICATION_START_ID,
        "request_context": {
            "request_key": _CALLER_KEY,
            "source_label": "operator_ui",
        },
        "expected_projection_revision": {
            "retained_bundle_id": "sha256:" + "b" * 64,
            "graph_revision": "sha256:" + "c" * 64,
            "scene_revision": {
                "scene_id": scene_id,
                "revision_id": 1,
                "content_hash": "sha256:" + "a" * 64,
            },
        },
        "expected_admission_generation": _ADMISSION_GENERATION,
        "operation": {
            "kind": "remove_object",
            "scene_resource_id": "part.1",
        },
    }


def test_scene_transaction_is_forwarded_with_adapter_only_attribution() -> None:
    client, _core, manager = _client(trusted=True)
    with client:
        response = client.post("/api/scene/transactions", json=_scene_body())
        forged = client.post(
            "/api/scene/transactions",
            json={
                **_scene_body(),
                "attribution": {
                    "transport": "http",
                    "assurance": "externally_authenticated",
                    "principal_id": "forged",
                },
            },
        )
    assert response.status_code == 200
    assert response.json()["projection_status"] == "committed"
    assert manager.scene_requests[0][0].operation.scene_resource_id == "part.1"
    assert manager.scene_requests[0][1] == "operator.7"
    assert forged.status_code == 422


def test_scene_pose_query_is_read_only_revision_fenced_and_canonical() -> None:
    client, _core, manager = _client()
    projection = _scene_body()["expected_projection_revision"]
    body = {
        "api_version": "manyforge.scene_resource_pose_query.v1",
        "expected_projection_revision": projection,
        "scene_resource_ids": ["part.1", "part.2"],
    }
    with client:
        response = client.post("/api/scene/resource-poses/query", json=body)
        noncanonical = client.post(
            "/api/scene/resource-poses/query",
            json={**body, "scene_resource_ids": ["part.2", "part.1"]},
        )

    assert response.status_code == 200
    assert [row["scene_resource_id"] for row in response.json()["poses"]] == [
        "part.1",
        "part.2",
    ]
    assert manager.scene_pose_requests[0].expected_projection_revision.model_dump() == (
        projection
    )
    assert noncanonical.status_code == 422


def test_scene_pose_error_preserves_structured_owner_details() -> None:
    client, _core, manager = _client()
    projection = _scene_body()["expected_projection_revision"]

    def reject(_request: SceneResourcePoseQuery) -> dict[str, Any]:
        raise HeadlessApiError(
            "missing_reference",
            "active native projections disagree",
            details={"reason": "scene_frame_resolution_ambiguous"},
        )

    manager.resolve_scene_resources = reject  # type: ignore[method-assign]
    with client:
        response = client.post(
            "/api/scene/resource-poses/query",
            json={
                "api_version": "manyforge.scene_resource_pose_query.v1",
                "expected_projection_revision": projection,
                "scene_resource_ids": ["part.1"],
            },
        )

    assert response.status_code == 404
    assert response.json()["detail"]["details"] == {
        "reason": "scene_frame_resolution_ambiguous"
    }


def test_scene_object_crosses_http_without_contact_data() -> None:
    client, _core, manager = _client(trusted=True)
    body = _scene_body()
    body["operation"] = {
        "kind": "add_object",
        "scene_resource_id": "part.1",
        "shape": {
            "type": "box",
            "box_dimensions_m": {"x_m": 0.1, "y_m": 0.2, "z_m": 0.3},
        },
        "pose": {
            "position_m": {"x_m": 0.0, "y_m": 0.0, "z_m": 0.15},
            "orientation": {"x": 0.0, "y": 0.0, "z": 0.0, "w": 1.0},
        },
        "frame_ref": {"kind": "cell_frame", "cell_id": "cell-a"},
    }
    with client:
        response = client.post("/api/scene/transactions", json=body)
        openapi = client.get("/openapi.json").json()

    assert response.status_code == 200
    operation = manager.scene_requests[0][0].operation
    assert operation.scene_resource_id == "part.1"
    # Scene objects carry no contact data: contact is a collision rule of a move.
    assert (
        "support_contacts"
        not in openapi["components"]["schemas"]["AddSceneObjectRequest"]["properties"]
    )
    assert "SceneSupportContactRequest" not in openapi["components"]["schemas"]


def test_request_body_bound_is_enforced_before_model_decode() -> None:
    client, _core, _manager = _client()
    with client:
        response = client.post(
            "/api/manager/apply",
            content=b"x" * (1024 * 1024 + 1),
            headers={"content-type": "application/json"},
        )
    assert response.status_code == 413, response.text
    assert response.json()["detail"]["code"] == "headless_request_body_oversized"


def test_reference_validation_takes_candidate_sized_bodies() -> None:
    # The Deployment's model sources make this body larger than a standard one.
    client, _core, _manager = _client()
    with client:
        response = client.post(
            "/api/program/reference-validation",
            content=b"x" * (1024 * 1024 + 1),
            headers={"content-type": "application/json"},
        )
    assert response.status_code != 413, response.text


def test_streamed_request_body_bound_is_enforced_without_content_length() -> None:
    client, _core, _manager = _client()

    def oversized_chunks():
        yield b"x" * (512 * 1024)
        yield b"y" * (512 * 1024)
        yield b"z"

    with client:
        response = client.post(
            "/api/manager/apply",
            content=oversized_chunks(),
            headers={"content-type": "application/json"},
        )
    assert response.status_code == 413, response.text
    assert response.json()["detail"]["code"] == "headless_request_body_oversized"


def test_recognized_malformed_stop_promotes_instead_of_returning_validation_error() -> (
    None
):
    execution = FakeExecution()
    app = create_app(service=_service(FakeCore(), FakeManager(), execution))
    with TestClient(app) as client:
        response = client.post(
            "/api/execution/stops",
            content=b'{"request_context":',
            headers={"content-type": "application/json", "x-request-id": "http.stop.1"},
        )
        oversized = client.post(
            "/api/execution/stops",
            content=b"x" * (1024 * 1024 + 1),
            headers={"content-type": "application/json", "x-request-id": "http.stop.2"},
        )
        malformed_stop_all = client.post(
            "/api/execution/stop-all",
            json={},
            headers={"x-request-id": "http.stop.3"},
        )
        malformed_halt = client.post(
            "/api/execution/halt",
            content=b'{"request_context":',
            headers={"content-type": "application/json", "x-request-id": "http.stop.4"},
        )

    assert response.status_code == 200, response.text
    assert oversized.status_code == 200, oversized.text
    assert malformed_stop_all.status_code == 200, malformed_stop_all.text
    assert malformed_halt.status_code == 200, malformed_halt.text
    # The Kernel widens by route (PD-1): Halt stays Halt.
    assert malformed_halt.json()["accepted"]["applied"] == "halt"
    assert malformed_stop_all.json()["accepted"]["applied"] == "stop_all"
    assert oversized.headers["connection"] == "close"
    assert execution.requests == [
        (
            "recognized_stop",
            {
                "request_key": _headless_key(1),
                "recognized_route": "/api/execution/stops",
                "reason": "recognized_stop_payload_invalid",
                "source_label": None,
            },
        ),
        (
            "recognized_stop",
            {
                "request_key": _headless_key(2),
                "recognized_route": "/api/execution/stops",
                "reason": "recognized_stop_body_oversized",
                "source_label": None,
            },
        ),
        (
            "recognized_stop",
            {
                "request_key": _headless_key(3),
                "recognized_route": "/api/execution/stop-all",
                "reason": "recognized_stop_payload_invalid",
                "source_label": None,
            },
        ),
        (
            "recognized_stop",
            {
                "request_key": _headless_key(4),
                "recognized_route": "/api/execution/halt",
                "reason": "recognized_stop_payload_invalid",
                "source_label": None,
            },
        ),
    ]


def test_program_stop_with_invalid_body_promotes_instead_of_validation_error() -> None:
    """A Program motion Stop with an invalid body is still a Stop, as on the
    execution Stop routes; other Program routes keep their validation error.
    (The Program Full Stop route is deleted.)"""
    execution = FakeExecution()
    app = create_app(service=_service(FakeCore(), FakeManager(), execution))
    with TestClient(app) as client:
        motion_truncated = client.post(
            "/api/program/runs/1/motion-stop",
            content=b'{"request_key":',
            headers={"content-type": "application/json", "x-request-id": "program.stop.1"},
        )
        motion = client.post(
            "/api/program/runs/1/motion-stop",
            json={"request_key": "f1" * 16},
            headers={"x-request-id": "program.stop.2"},
        )
        removed = client.post(
            "/api/program/runs/1/full-stop",
            json={},
            headers={"x-request-id": "program.stop.3"},
        )
        resume = client.post(
            "/api/program/runs/1/resume-motion",
            json={},
            headers={"x-request-id": "program.resume.1"},
        )

    assert motion_truncated.status_code == 200, motion_truncated.text
    assert motion.status_code == 200, motion.text
    assert removed.status_code in (404, 405), removed.text
    assert resume.status_code == 422, resume.text
    assert execution.requests == [
        (
            "recognized_stop",
            {
                "request_key": _headless_key(1),
                "recognized_route": "/api/execution/stops",
                "reason": "recognized_stop_payload_invalid",
                "source_label": None,
            },
        ),
        (
            "recognized_stop",
            {
                "request_key": _headless_key(2),
                "recognized_route": "/api/execution/stops",
                "reason": "recognized_stop_payload_invalid",
                "source_label": None,
            },
        ),
    ]


def test_query_cardinality_and_safe_integer_bounds_precede_native_conversion() -> None:
    client, _core, _manager = _client()
    with client:
        oversized_integer = client.get(
            "/api/execution/history",
            params={"before_sequence": 9_007_199_254_740_992},
        )
        excessive_states = client.get(
            "/api/execution/alarms",
            params=[("states", "active_unacknowledged")] * 5,
        )
        invalid_ordering = client.get(
            "/api/execution/alarms",
            params={"ordering": "priority_oldest"},
        )
        excessive_alarm_page = client.get(
            "/api/execution/alarms",
            params={"limit": 129},
        )
        excessive_history_page = client.get(
            "/api/execution/history",
            params={"limit": 33},
        )
    assert oversized_integer.status_code == 422
    assert excessive_states.status_code == 422
    assert invalid_ordering.status_code == 422
    assert excessive_alarm_page.status_code == 422
    assert excessive_history_page.status_code == 422


def test_node_attempt_inputs_read_follows_history_cursors_and_matches_exact_ids(monkeypatch) -> None:
    client, core, _ = _client()
    start = "c158000000000003"
    inputs = {
        "parameters": {},
        "blackboard": {"started_at_utc_ns": {"program_run_id": 88}},
        "origins": [],
    }
    visits = []

    def history(**query: Any) -> dict[str, Any]:
        assert query["application_start_id"] == start
        assert query["correlations"] == {"program_run_id": "5", "node_attempt_id": "8"}
        assert query["event_types"] == ["program_node_attempt_finished"]
        visits.append(query["before_sequence"])
        rows, cursor = {
            None: ([12], 12),
            12: ([], 9),
            9: ([7], None),
        }[query["before_sequence"]]
        return {
            "schema_version": "manyforge.historian_summary_page.v3",
            "events": [
                {"sequence": sequence, "application_start_id": start} for sequence in rows
            ],
            "next_before_sequence": cursor,
            "truncated": cursor is not None,
        }

    def detail(sequence: int) -> dict[str, Any]:
        return {"event": {
            "event_type": "program_node_attempt_finished",
            "payload": {"attempt": {
                "program_run_id": 5,
                "node_attempt_id": 9 if sequence == 12 else 8,
                "caused_by": {"node_attempt_id": 8},
                "resolved_inputs": inputs,
            }},
        }}

    monkeypatch.setattr(core, "history", history)
    monkeypatch.setattr(core, "history_detail", detail)
    response = client.get(
        "/api/program/runs/5/node-attempts/8/inputs", params={"application_start_id": start}
    )
    assert response.status_code == 200
    assert response.json() == {
        "application_start_id": start, "program_run_id": 5, "node_attempt_id": 8,
        "resolved_inputs": inputs,
    }
    assert visits == [None, 12, 9]


@pytest.mark.parametrize("finished", [False, True])
def test_node_attempt_inputs_read_is_typed_when_no_inputs_were_recorded(monkeypatch, finished) -> None:
    client, core, _ = _client()

    def history(**query: Any) -> dict[str, Any]:
        assert query["application_start_id"] == _APPLICATION_START_ID
        return {
            "schema_version": "manyforge.historian_summary_page.v3",
            "events": (
                [{"sequence": 7, "application_start_id": _APPLICATION_START_ID}]
                if finished else []
            ),
            "next_before_sequence": None,
            "truncated": False,
        }

    def detail(sequence: int) -> dict[str, Any]:
        assert sequence == 7
        return {"event": {"event_type": "program_node_attempt_finished", "payload": {
            "attempt": {"program_run_id": 5, "node_attempt_id": 8},
        }}}

    monkeypatch.setattr(core, "history", history)
    monkeypatch.setattr(core, "history_detail", detail)
    response = client.get("/api/program/runs/5/node-attempts/8/inputs")
    assert response.status_code == 404
    assert response.json()["detail"]["code"] == "node_attempt_inputs_not_recorded"


def test_history_reads_committed_attempts_after_a_cursor(monkeypatch) -> None:
    client, core, _ = _client()
    calls = []

    def history(**query: Any) -> dict[str, Any]:
        calls.append(query["after_sequence"])
        assert query["event_types"] == ["program_node_attempt_finished"]
        after = query["after_sequence"]
        return {
            "schema_version": "manyforge.historian_summary_page.v3",
            "events": [{
                "sequence": sequence,
                "event": {"occurred_at_utc_ns": "1787875200000000000"},
            } for sequence in ([9, 12] if after != 0 else [])],
            "next_before_sequence": None,
            "oldest_kept_sequence": 9,
            "next_after_sequence": 17,
            "gap": "history_cursor_expired" if after == 3 else None,
            "truncated": True,
        }

    monkeypatch.setattr(core, "history", history)
    for after, expected, gap in ((3, [9, 12], "history_cursor_expired"), (0, [], None)):
        response = client.get("/api/execution/history", params={
            "after_sequence": after,
            "event_types": "program_node_attempt_finished",
            "limit": 2,
        })
        assert response.status_code == 200, response.text
        page = response.json()
        assert [row["sequence"] for row in page["events"]] == expected
        assert page["oldest_kept_sequence"] == 9
        assert page["next_after_sequence"] == 17
        assert page["gap"] == gap

    assert calls == [3, 0]
    assert client.get("/api/execution/history?before_sequence=5&after_sequence=0").status_code == 422
    assert client.get("/api/execution/history/export?after_sequence=0").status_code == 422
    assert calls == [3, 0]


def test_history_detail_is_an_exact_bounded_read() -> None:
    client, _core, _manager = _client()
    with client:
        response = client.get("/api/execution/history/7")
        invalid = client.get("/api/execution/history/0")

    assert response.status_code == 200, response.text
    assert response.json()["sequence"] == 7
    assert set(response.json()["sections"]) == {
        "blackboard",
        "execution_digest",
        "incident",
        "latency",
    }
    assert invalid.status_code == 422


def test_history_event_is_read_by_its_event_id() -> None:
    """OD-547 (1): the record an error's History id names, whole."""
    client, _core, _manager = _client()
    event_id = "event-" + "0123456789abcdef" * 2
    with client:
        response = client.get(f"/api/execution/history/events/{event_id}")
        malformed = client.get("/api/execution/history/events/event-7")

    assert response.status_code == 200, response.text
    assert response.json()["event"]["event_id"] == event_id
    assert malformed.status_code == 422


def test_history_query_takes_an_error_reference() -> None:
    """OD-547 (4): an error's reference is a History filter."""
    from manyforge_headless_api.history_query import HistorianQueryRequest

    query = HistorianQueryRequest(error_reference="f00dcafe12345678-42")
    assert query.native_arguments(now_utc_ns=1)["correlations"] == {
        "error_reference": "f00dcafe12345678-42"
    }
    for malformed in ("f00dcafe12345678-0", "F00DCAFE12345678-42", "f00d-42"):
        try:
            HistorianQueryRequest(error_reference=malformed)
        except ValueError:
            continue
        raise AssertionError(malformed)


def test_skills_routes_use_exact_selected_environment_and_never_execute():
    client, core, manager = _client()
    with client:
        discovery = client.get("/api/skills")
        assert discovery.status_code == 200, discovery.text
        offered = discovery.json()
        assert offered["schema_version"] == "manyforge.skill_catalog.v1"
        assert offered["skills"][0]["body"]["node_id"] == "motion.move_to_joint_target"
        body = {
            "schema_version": "manyforge.skill_expansion_request.v2",
            "expected_environment_digest": offered["environment_digest"],
            "skill_id": "move_to_named_config",
            "instance_prefix": "skills.home",
            "arguments": {
                "configuration_name": "home",
                "goal": [{"joint_name": "joint1", "position_rad": 0.0}],
                "velocity_scale": 0.2,
                "acceleration_scale": 0.3,
                "max_tcp_linear_speed_mps": 0.1,
                "arm_target": {"component_id": "robot", "command_target_id": "arm"},
                "base_frame": {"component_id": "robot", "frame_id": "base"},
            },
            "program_context": {
                "api_version": "manyforge.program.v5", "program_profile": "manyforge-cell-v1",
                "catalog": {"api_version": "manyforge.node_catalog.v4", "content_version": "5.2.0"},
            },
        }
        result = client.post("/api/skills/expand", json=body)
        assert result.status_code == 200, result.text
        assert result.json()["tree"]["instance_id"] == "skills.home.move"
        assert result.json()["environment_digest"] == offered["environment_digest"]
        assert (
            client.post(
                "/api/skills/expand", json={**body, "python_import": "os"}
            ).status_code
            == 422
        )
        assert (
            client.post(
                "/api/skills/expand",
                json={**body, "expected_environment_digest": "sha256:" + "0" * 64},
            ).status_code
            == 409
        )
        invalid = {**body, "arguments": {**body["arguments"], "arm_target": "gripper"}}
        assert client.post("/api/skills/expand", json=invalid).status_code == 400
        selected = core.node_environment_projection()
        selected["environment_digest"] = "sha256:" + "0" * 64
        core.node_environment_projection = lambda: selected
        assert client.get("/api/skills").status_code == 503
        assert manager.requests == []
        assert manager.scene_requests == []


def test_capture_page_is_a_bounded_validated_read() -> None:
    client, core, _manager = _client()
    calls: list[dict[str, Any]] = []

    def history_captures(**kwargs: Any) -> dict[str, Any]:
        calls.append(kwargs)
        return {
            "schema_version": "manyforge.historian_capture_page.v1",
            "captures": [],
            "truncated": False,
            "next_before_capture_id": None,
            "retention": {},
        }

    core.history_captures = history_captures  # type: ignore[attr-defined]
    with client:
        response = client.get("/api/execution/history/captures?before_capture_id=7&limit=5")
        assert response.status_code == 200, response.text
        assert calls == [{"before_capture_id": 7, "limit": 5}]
        assert client.get("/api/execution/history/captures?limit=0").status_code == 422
        core.history_captures = lambda **_kwargs: {  # type: ignore[attr-defined]
            "schema_version": "manyforge.historian_capture_page.v1",
            "captures": [{}] * 6,
            "truncated": False,
        }
        invalid = client.get("/api/execution/history/captures?limit=5")
    # Same mapping as every historian page read: the typed code, not 200.
    assert invalid.status_code == 400
    assert "historian_response_invalid" in invalid.text


def test_history_list_is_summary_only_and_keeps_exact_detail_on_demand() -> None:
    client, core, _manager = _client()
    large_payload = {
        "program_run_id": 7,
        "nested": {
            "operation_id": 9,
            "diagnostic_blob": "x" * 32_000,
        },
    }

    def history(**_kwargs: Any) -> dict[str, Any]:
        return {
            "schema_version": "manyforge.historian_summary_page.v3",
            "events": [
                {
                    "sequence": 7,
                    "event": {
                        "schema_version": "manyforge.historian_event_summary.v4",
                        "event_id": "event-7",
                        "component": "manyforge.runtime",
                        "event_type": "operation_failed",
                        "severity": "ERROR",
                        "occurred_at_ns": "9007199254740992",
                        "occurred_at_utc_ns": "1788516000000000000",
                        "clock_owner": "headless:owner.1",
                        "wall_clock_regressed": False,
                        "condition_severity": "ERROR",
                        "code": "planning_failed",
                        "reason": "no_solution",
                        "program_run_id": "7",
                        "operation_id": "9",
                        "condition_id": None,
                    },
                }
            ],
            "next_before_sequence": 7,
            "truncated": True,
        }

    def history_detail(sequence: int) -> dict[str, Any]:
        return {
            "schema_version": "manyforge.historian_detail.v3",
            "sequence": sequence,
            "event": {
                "schema_version": "manyforge.historian_event.v3",
                "event_id": "event-7",
                "component": "manyforge.runtime",
                "event_type": "operation_failed",
                "severity": "ERROR",
                "occurred_at_ns": "9007199254740992",
                "occurred_at_utc_ns": "1788516000000000000",
                "payload": large_payload,
            },
            "sections": {
                name: {"available": False, "reason": "not published", "value": None}
                for name in ("incident", "execution_digest", "blackboard", "latency")
            },
        }

    core.history = history  # type: ignore[method-assign]
    core.history_detail = history_detail  # type: ignore[method-assign]
    with client:
        response = client.get("/api/execution/history?limit=32")
        detail = client.get("/api/execution/history/7")

    assert response.status_code == 200, response.text
    page = response.json()
    assert page["schema_version"] == "manyforge.historian_summary_page.v3"
    assert len(response.content) < 2_048
    assert "payload" not in page["events"][0]["event"]
    assert page["events"][0]["event"] == {
        "schema_version": "manyforge.historian_event_summary.v4",
        "event_id": "event-7",
        "component": "manyforge.runtime",
        "event_type": "operation_failed",
        "severity": "ERROR",
        "occurred_at_ns": "9007199254740992",
        "occurred_at_wall": "2026-09-04T10:00:00.000000000Z",
        "occurred_at_utc_ns": "1788516000000000000",
        "clock_owner": "headless:owner.1",
        "wall_clock_regressed": False,
        "condition_severity": "ERROR",
        "code": "planning_failed",
        "reason": "no_solution",
        "program_run_id": "7",
        "operation_id": "9",
        "condition_id": None,
    }
    assert detail.status_code == 200
    assert detail.json()["event"]["payload"] == large_payload
    # The event keeps the member REST has always published, as ISO text.
    assert detail.json()["event"]["occurred_at_wall"] == "2026-09-04T10:00:00.000000000Z"
    assert "occurred_at_utc_ns" not in detail.json()["event"]


def test_openapi_contains_no_condition_mutation_route() -> None:
    client, _core, _manager = _client()
    with client:
        paths = client.get("/openapi.json").json()["paths"]
    assert "/api/execution/alarms/{condition_id}/acknowledge" in paths
    assert "/api/node-environment" in paths
    assert "/api/source-model" in paths
    assert "/api/source-model-context" in paths
    assert "/api/scenarios" not in paths
    assert "/api/viewer-model/urdf" in paths
    assert "/api/viewer-model/resource" in paths
    assert "/api/assistant/modes" in paths
    assert "/api/assistant/modes/{mode_id}" in paths
    assert "/api/assistant/modes/{mode_id}/context" in paths
    assert {
        "/api/control/diagnostics",
        "/api/execution/diagnostics",
        "/api/execution/identity",
        "/api/execution/targets",
        "/api/execution/control-state",
    }.issubset(paths)
    assert "/api/execution/observation" not in paths
    # The runtime-override workflow is removed; runtime keys stay writable.
    assert not any("runtime-overrides" in path for path in paths)
    assert "/api/program/runs/{program_run_id}/blackboard-values" in paths
    assert set(paths["/api/program/runs/{program_run_id}/blackboard-values"]) == {
        "get", "post",
    }
    assert {
        "/api/execution/operations/{operation_id}/reset",
        "/api/execution/runtime-scale-control",
        "/api/execution/motion-previews",
        "/api/execution/capability-command-previews",
        "/api/execution/stops",
        "/api/execution/stop-all",
        "/api/execution/halt",
        "/api/execution/pick-place/plans/pick",
        "/api/execution/pick-place/plans/place",
        "/api/execution/pick-place/plans/{job_id}",
        "/api/execution/pick-place/plans/{job_id}/cancel",
        "/api/execution/pick-place/plans/{job_id}/release",
    }.issubset(paths)
    assert all("pick-place/sequences" not in path for path in paths)
    assert "/api/kernel/stop" not in paths
    # OD-450: the Kernel retires completed operations itself.
    assert (
        "/api/execution/operations/{operation_id}/acknowledge-completed"
        not in paths
    )
    # Stop state model: the Full Stop routes are gone, no aliases.
    assert "/api/execution/full-stop" not in paths
    assert "/api/program/runs/{program_run_id}/full-stop" not in paths
    assert "/api/program/runs/{program_run_id}/resume-full-stop" not in paths
    assert "/api/program/runs/{program_run_id}/resume-halt" in paths
    # Component model v2: the stop-fault latch, Recover cell and CCLC routes
    # are gone; components are read and acted on through /api/components.
    assert not any(path.startswith(("/api/execution/stop-fault", "/api/execution/cell-recover",
                                     "/api/cclc/")) for path in paths)
    assert {
        "/api/components",
        "/api/components/actions",
        "/api/components/{component_id}/actions",
        "/api/cell/latch",
        "/api/io",
        "/api/io/{signal_id}/set",
        "/api/program/readiness",
    }.issubset(paths)
    assert "/api/cycle/stop" not in paths
    assert all("condition" not in path or "acknowledge" in path for path in paths)


def test_execution_diagnostics_is_explicit_and_status_alias_is_retired() -> None:
    # The deprecated motion-centred status alias is gone.
    execution = FakeExecution()
    app = create_app(service=_service(FakeCore(), FakeManager(), execution))
    with TestClient(app) as client:
        diagnostics = client.get("/api/execution/diagnostics")
        retired = client.get("/api/execution/status")

    assert diagnostics.status_code == 200
    assert diagnostics.json() == {"ok": True, "command": "status", "status": {}}
    assert retired.status_code == 404


def test_the_retired_apply_outcomes_route_is_gone() -> None:
    # The Manager records each Apply's outcome itself; Composer no longer posts it.
    app = create_app(service=_service(FakeCore(), FakeManager(), FakeExecution()))
    path = "/api/execution/history/apply-outcomes"
    assert path not in {route.path for route in app.routes}
    with TestClient(app) as client:
        retired = client.post(path, json={})

    # The GET-only History detail route matches the path before validating sequence.
    assert retired.status_code == 405
    assert retired.headers["allow"] == "GET"


# OD-217: the host's v4 status reply, with one collision-check row per robot.
_STATUS_V4_REPLY: dict[str, Any] = {
    "api_version": "manyforge.execution_command_response.v8",
    "command": "status",
    "ok": True,
    "status": {
        "control_state": {},
        "identity": {},
        "runtime_collision_checks": [
            {
                "check_period_ns": 10_000_000,
                "checks_late": 3,
                "checks_run": 4,
                "controllable_component_id": "lite6_robot",
                "periods_skipped": 4,
            },
            {
                "check_period_ns": 50_000_000,
                "checks_late": 0,
                "checks_run": 0,
                "controllable_component_id": "ur5e_robot",
                "periods_skipped": 0,
            },
        ],
        "schema_version": "manyforge.execution_status.v4",
        "targets": {},
    },
}


def test_execution_diagnostics_pass_the_v4_check_counts_unchanged() -> None:
    # The native client reads `status` and passes the reply as it came.
    sent: list[dict[str, Any]] = []

    def exchange(command: dict[str, Any]) -> dict[str, Any]:
        sent.append(command)
        return copy.deepcopy(_STATUS_V4_REPLY)

    from manyforge_headless_api.tests.fake_gateway import FakeGateway

    native = ExecutionCommandClient(FakeGateway(exchange))
    assert native.diagnostics() == _STATUS_V4_REPLY
    assert [command["command"] for command in sent] == ["status"]

    execution = FakeExecution()
    execution.diagnostics = lambda: copy.deepcopy(_STATUS_V4_REPLY)  # type: ignore[method-assign]
    app = create_app(service=_service(FakeCore(), FakeManager(), execution))
    with TestClient(app) as client:
        diagnostics = client.get("/api/execution/diagnostics")
    assert diagnostics.status_code == 200
    assert diagnostics.json() == _STATUS_V4_REPLY


def test_control_diagnostics_are_bounded_and_do_not_start_source_work() -> None:
    client, _core, _manager = _client()
    with client:
        diagnostics = client.get("/api/control/diagnostics")

    assert diagnostics.status_code == 200
    value = diagnostics.json()
    assert value["schema_version"] == "manyforge.control_plane_diagnostics.v1"
    assert value["active_clients"] == 0
    assert value["owner_reads"] == 0
    assert value["reductions"] == 0
    assert value["messages_sent"] == {
        "server_hello": 0,
        "heartbeat_challenge": 0,
        "snapshot": 0,
        "delta": 0,
        "command_receipt": 0,
    }


def test_execution_observation_websocket_proxies_one_persistent_credited_session() -> (
    None
):
    class ObservationSession:
        def __init__(self) -> None:
            self.cursors: list[dict[str, Any] | None] = []
            self.entered = 0
            self.closed = False

        def __enter__(self) -> "ObservationSession":
            self.entered += 1
            return self

        def next(
            self,
            cursor: dict[str, Any] | None,
            _cancelled: object,
        ) -> dict[str, Any]:
            self.cursors.append(copy.deepcopy(cursor))
            return {
                "api_version": "manyforge.execution_command_response.v8",
                "command": "observation",
                "observation": {
                    "schema_version": "manyforge.execution_observation.v5",
                    "source_sequence": len(self.cursors),
                },
                "ok": True,
            }

        def close(self) -> None:
            self.closed = True

    session = ObservationSession()
    execution = FakeExecution()
    execution.open_observation_session = lambda: session  # type: ignore[attr-defined]
    app = create_app(service=_service(FakeCore(), FakeManager(), execution))
    first_credit = {
        "last_applied": None,
        "schema_version": "manyforge.execution_observation_credit.v2",
    }
    applied_cursor = {
        "application_start_id": "3f9a0000000000a1",
        "source_epoch": "source-1",
        "source_sequence": 1,
    }

    with TestClient(app) as client:
        with client.websocket_connect("/ws/execution/observations") as socket:
            socket.send_json(first_credit)
            assert socket.receive_json()["observation"]["source_sequence"] == 1
            socket.send_json(
                {
                    "last_applied": applied_cursor,
                    "schema_version": ("manyforge.execution_observation_credit.v2"),
                }
            )
            assert socket.receive_json()["observation"]["source_sequence"] == 2

    assert session.entered == 1
    assert session.cursors == [None, applied_cursor]
    assert session.closed is True


@pytest.mark.parametrize(
    "credit",
    [
        {},
        {
            "last_applied": None,
            "schema_version": "manyforge.execution_observation_credit.v2",
            "unexpected": True,
        },
        {
            "last_applied": {
                "application_start_id": "3f9a0000000000a1",
                "source_epoch": "source-1",
                "source_sequence": True,
            },
            "schema_version": "manyforge.execution_observation_credit.v2",
        },
    ],
)
def test_execution_observation_credit_parser_rejects_non_exact_messages(
    credit: dict[str, Any],
) -> None:
    with pytest.raises((RuntimeError, ValueError)):
        _execution_observation_cursor(json.dumps(credit))


def test_execution_observation_credit_parser_rejects_oversized_messages() -> None:
    with pytest.raises(ValueError, match="oversized"):
        _execution_observation_cursor(" " * 4_097)


@pytest.mark.parametrize(
    "path,command,held",
    [
        ("motion-previews", "preview_motion", False),
        ("manual-handover", "read_manual_handover", False),
        ("manual-handover", "read_manual_handover", True),
    ],
)
def test_motion_preview_is_a_thin_non_effectful_execution_route(
    path, command, held
) -> None:
    execution = FakeExecution()
    context = {
        "program_run_id": 4,
        "claim_generation": 1,
        "hold_revision": 3,
    }
    if held:
        execution.manual_handover = {
            "context": context,
            "producer_node_indices": list(range(100_000)),
        }
    app = create_app(service=_service(FakeCore(), FakeManager(), execution))
    body = {
        "application_start_id": _APPLICATION_START_ID,
        "request_context": {
            "request_key": "a2" * 16,
            "source_label": "operator_ui",
        },
        "program_revision": "sha256:" + "a" * 64,
        "program_binding_id": "sha256:" + "b" * 64,
        "program_run_id": None,
        "expected_graph_revision": "sha256:" + "c" * 64,
        "expected_retained_bundle_id": "sha256:" + "d" * 64,
        "expected_scene_revision": {
            "scene_id": "sha256:" + "e" * 64,
            "revision_id": 1,
            "content_hash": "sha256:" + "f" * 64,
        },
        "participants": [
            {
                "target": {"component_id": "controlled_component", "command_target_id": "command_target"},
                "required_capability_id": "execution.trajectory.execute",
                "action_span": None,
                "payload": {
                    "kind": "motion",
                    "move_id": "robot-control-joint-preview",
                    "base_frame": {"component_id": "controlled_component", "frame_id": "base"},
                    "tcp_endpoint": {"kind": "current"},
                    "tolerances": {
                        "joint_position_tol_rad": 0.001,
                        "translation_tol_m": 0.001,
                        "rotation_tol_rad": 0.001,
                    },
                    "speed_profile": {
                        "velocity_scale": 0.5,
                        "acceleration_scale": 0.5,
                        "max_tcp_linear_speed_mps": None,
                    },
                    "timeouts": {
                        "planning_timeout_s": 2.0,
                        "execution_timeout_s": 10.0,
                    },
                    "cache_mode": "default",
                    "target_mode": "absolute",
                    "target_reference": None,
                    "offset_reference": None,
                    "motion": {
                        "kind": "joint_goal",
                        "joint_names": ["joint1"],
                        "positions_rad": [0.1],
                    },
                    "collision_rules": [],
                    "per_joint_dynamics_limits": {},
                    "motion_interrupt_scopes": [],
                    "runtime_object_bindings": [],
                },
            }
        ],
    }

    with TestClient(app) as client:
        response = client.post(f"/api/execution/{path}", json=body)

    assert response.status_code == 200, response.text
    assert response.json()["command"] == command
    assert [kind for kind, _request in execution.requests] == [command]
    assert execution.principals == [(command, None)]
    if command == "read_manual_handover":
        assert response.json()["manual_handover"] == (context if held else None)
        assert "handover" not in response.json()
        assert len(response.content) < 1024


@pytest.mark.parametrize("case", ["held", "wrong_path", "wrong_parent", "not_allowed"])
def test_manual_cleanup_uses_shared_control_ingress_and_exact_runner(case) -> None:
    runner = FakeProgramRunner()
    if case == "not_allowed":
        original = runner.cycle_status

        def disabled(**_kwargs):
            result = original()
            for command in result["allowed_commands"]:
                if command["command_kind"] == "program_manual_handover":
                    command.update(
                        allowed=False, disabled_reason="program_cycle_state_starting"
                    )
            return result

        runner.cycle_status = disabled
    execution = FakeExecution()
    app = create_app(
        service=_service(FakeCore(), FakeManager(), execution, program_runner=runner)
    )
    body = {
        **_caller(),
        "request_key": "a3" * 16,
        "program_run_id": 1,
        "expected_run_revision": 1,
        "operation": {
            "request_context": {
                "request_key": "a4" * 16,
                "source_label": "operator_ui",
            },
            "program_revision": "sha256:" + "a" * 64,
            "program_binding_id": "sha256:" + "b" * 64,
            "program_run_id": None,
            "expected_graph_revision": "sha256:" + "c" * 64,
            "expected_retained_bundle_id": "sha256:" + "d" * 64,
            "expected_scene_revision": None,
            "manual_handover": {
                "program_run_id": 2 if case == "wrong_parent" else 1,
                "claim_generation": 1,
                "hold_revision": 3,
            },
            "participants": [
                {
                    "target": {"component_id": "gripper", "command_target_id": "gripper"},
                    "required_capability_id": "tool.gripper.command",
                    "action_span": None,
                    "payload": {
                        "kind": "capability_command",
                        "command_schema_id": "gripper.command_position",
                        "command_schema_revision": "sha256:" + "a" * 64,
                        "completion_timeout_s": 2.0,
                        "caller_options": [],
                        "command_value": {
                            "kind": "gripper_position",
                            "position": {"kind": "linear_m", "value_m": 0.0},
                            "max_effort": None,
                        },
                    },
                }
            ],
        },
    }
    target = 2 if case == "wrong_path" else 1
    with TestClient(app) as client:
        response = client.post(f"/api/program/runs/{target}/manual-handover", json=body)
    assert execution.requests == []
    if case == "held":
        assert response.status_code == 200, response.text
        assert response.json()["command"]["kind"] == "prepare_manual_handover"
        assert response.json()["command"]["request_key"] == "c0" + "a3" * 15
        assert [kind for kind, _ in runner.calls] == ["manual_handover"]
        run_id, received = runner.calls[0][1]
        assert run_id == 1
        assert received["operation"] == body["operation"]
        assert received["expected_run_revision"] == 1
        # The runner gets the formed key (class 3) and no ``A`` (1.15.1).
        assert received["request_key"] == "c0" + "a3" * 15
        assert "application_start_id" not in received
    else:
        assert (
            response.status_code
            == {
                "wrong_path": 400,
                "wrong_parent": 422,
                "not_allowed": 409,
            }[case]
        ), response.text
        assert runner.calls == []


def test_capability_command_preview_is_a_thin_non_effectful_execution_route() -> None:
    execution = FakeExecution()
    app = create_app(service=_service(FakeCore(), FakeManager(), execution))
    body = {
        "application_start_id": _APPLICATION_START_ID,
        "request_context": {
            "request_key": "a5" * 16,
            "source_label": "operator_ui",
        },
        "program_revision": "sha256:" + "a" * 64,
        "program_binding_id": "sha256:" + "b" * 64,
        "program_run_id": None,
        "expected_graph_revision": "sha256:" + "c" * 64,
        "expected_retained_bundle_id": "sha256:" + "d" * 64,
        "expected_scene_revision": {
            "scene_id": "sha256:" + "e" * 64,
            "revision_id": 1,
            "content_hash": "sha256:" + "f" * 64,
        },
        "participants": [
            {
                "target": {"component_id": "controlled_component", "command_target_id": "command_target"},
                "required_capability_id": "tool.gripper.command",
                "action_span": None,
                "payload": {
                    "kind": "capability_command",
                    "command_schema_id": "gripper.command_position",
                    "command_schema_revision": "sha256:" + "1" * 64,
                    "command_value": {
                        "kind": "gripper_position",
                        "position": {"kind": "linear_m", "value_m": 0.02},
                        "max_effort": None,
                    },
                    "completion_timeout_s": 2.0,
                    "caller_options": [
                        {"option_id": "command_duration_s", "value_s": 0.5}
                    ],
                },
            }
        ],
    }

    with TestClient(app) as client:
        response = client.post("/api/execution/capability-command-previews", json=body)
        forged = client.post(
            "/api/execution/capability-command-previews",
            json={**copy.deepcopy(body), "attribution": {"transport": "http"}},
        )

    assert response.status_code == 200, response.text
    assert response.json()["command"] == "preview_capability_command"
    assert forged.status_code == 422
    assert [kind for kind, _request in execution.requests] == [
        "preview_capability_command"
    ]
    assert execution.principals == [("preview_capability_command", None)]


def test_execution_missing_reference_is_a_public_not_found() -> None:
    class MissingExecution:
        def diagnostics(self) -> dict[str, Any]:
            raise AssertionError("not called")

        def submit(
            self,
            _request: object,
            *,
            trusted_principal_id: str | None,
        ) -> dict[str, Any]:
            raise AssertionError("not called")

        def read(self, _operation_id: int) -> dict[str, Any]:
            return {
                "api_version": "manyforge.execution_command_response.v8",
                "ok": False,
                "error": {
                    "code": "missing_reference",
                    "message": "operation is not resident",
                    "details": {"reason": "operation_not_resident"},
                },
            }

    app = create_app(service=_service(FakeCore(), FakeManager(), MissingExecution()))
    with TestClient(app) as client:
        response = client.get(
            "/api/execution/operations/9",
            params={"application_start_id": _APPLICATION_START_ID},
        )

    assert response.status_code == 404
    assert response.json()["error"]["code"] == "missing_reference"


def test_planning_job_routes_read_cancel_and_release_at_once() -> None:
    """OD-213 (1): a plan is a job; its routes answer at once, typed refusals
    keep their HTTP status."""

    execution = FakeExecution()
    app = create_app(service=_service(FakeCore(), FakeManager(), execution))
    with TestClient(app) as client:
        read = client.get("/api/execution/pick-place/plans/job-1")
        cancel = client.post("/api/execution/pick-place/plans/job-1/cancel")
        release = client.post("/api/execution/pick-place/plans/job-1/release")
        unknown = client.get("/api/execution/pick-place/plans/unknown")
        unfinished = client.post("/api/execution/pick-place/plans/unfinished/release")
        too_long = client.get("/api/execution/pick-place/plans/" + "a" * 97)

    assert read.status_code == 200, read.text
    assert read.json()["planning_job"] == {"job_id": "job-1", "state": "planning"}
    assert cancel.status_code == 200
    assert cancel.json()["command"] == "cancel_planning_job"
    assert release.status_code == 200
    assert release.json()["command"] == "release_planning_job"
    assert unknown.status_code == 404
    assert unknown.json()["error"]["code"] == "planning_job_unknown"
    assert unfinished.status_code == 409
    assert unfinished.json()["error"]["code"] == "planning_job_unfinished"
    assert too_long.status_code == 422
    assert [request for request in execution.requests if request[0].endswith("_job")] == [
        ("read_planning_job", "job-1"),
        ("cancel_planning_job", "job-1"),
        ("release_planning_job", "job-1"),
        ("read_planning_job", "unknown"),
        ("release_planning_job", "unfinished"),
    ]


def test_operation_controls_and_scale_control_are_thin_fenced_routes() -> None:
    execution = FakeExecution()
    app = create_app(
        service=_service(
            FakeCore(),
            FakeManager(),
            execution,
            program_runner=FakeProgramRunner(active=False),
        )
    )
    context = {
        "request_key": "a6" * 16,
        "source_label": "operator_ui",
    }
    control = {
        "application_start_id": _APPLICATION_START_ID,
        "request_context": context,
        "operation_id": 1,
        "expected_operation_revision": 3,
        "reason": "operator request",
    }
    stop = {
        "application_start_id": _APPLICATION_START_ID,
        "request_context": context,
        "operations": [
            {
                "operation_id": 1,
                "expected_operation_revision": 3,
            }
        ],
        "reason": "operator Stop",
    }
    scale_control = {
        "application_start_id": _APPLICATION_START_ID,
        "request_context": context,
        "selector": {
            "program_binding_id": "binding-1",
            "component_id": "robot",
            "command_target_id": "arm",
        },
        "expected_control_generation": 0,
        "scale": 0.4,
    }

    with TestClient(app) as client:
        response = client.post("/api/execution/operations/1/reset", json=control)
        assert response.status_code == 200, response.text
        assert client.post("/api/execution/stops", json=stop).status_code == 200
        assert (
            client.post(
                "/api/execution/runtime-scale-control", json=scale_control
            ).status_code
            == 200
        )
        assert (
            client.get(
                "/api/execution/runtime-scale-control",
                params=scale_control["selector"],
            ).status_code
            == 200
        )
        group_query = '[{"component_id":"robot-a","command_target_id":"arm"},{"component_id":"robot-b","command_target_id":"arm"}]'
        assert (
            client.get(
                "/api/execution/runtime-scale-control",
                params={
                    "program_binding_id": "binding-1",
                    "group_targets": group_query,
                },
            ).status_code
            == 200
        )
        assert (
            client.get(
                "/api/execution/runtime-scale-control",
                params={
                    "program_binding_id": "binding-1",
                    "group_targets": '[{"command_target_id":"arm","command_target_id":"arm"}]',
                },
            ).status_code
            == 422
        )
        assert (
            client.get(
                "/api/execution/runtime-scale-control",
                params={
                    "program_binding_id": "binding-1",
                    "group_targets": '[{"component_id":"robot","command_target_id":NaN}]',
                },
            ).status_code
            == 422
        )
        valid_group = (
            '[{"component_id":"robot-a","command_target_id":"arm"},'
            '{"component_id":"robot-b","command_target_id":"arm"}]'
        )
        assert (
            client.get(
                "/api/execution/runtime-scale-control",
                params=[
                    ("program_binding_id", "binding-1"),
                    ("group_targets", "not-json"),
                    ("group_targets", valid_group),
                ],
            ).status_code
            == 422
        )
        for key in ("program_binding_id", "component_id", "command_target_id"):
            params = [
                ("program_binding_id", "binding-1"),
                ("component_id", "robot"),
                ("command_target_id", "arm"),
                (key, "first"),
                (key, "last"),
            ]
            assert (
                client.get(
                    "/api/execution/runtime-scale-control", params=params
                ).status_code
                == 422
            )
        assert (
            client.get(
                "/api/execution/runtime-scale-control",
                params={
                    "program_binding_id": "binding-1",
                    "group_targets": "[" * 2000 + "]" * 2000,
                },
            ).status_code
            == 422
        )

    assert [kind for kind, _request in execution.requests] == [
        "reset",
        "stop",
        "set_runtime_scale_control",
        "get_runtime_scale_control",
        "get_runtime_scale_control",
    ]
    assert execution.requests[-1][1].model_dump(mode="json") == {
        "program_binding_id": "binding-1",
        "group_targets": [
            {"component_id": "robot-a", "command_target_id": "arm"},
            {"component_id": "robot-b", "command_target_id": "arm"},
        ],
    }
    assert execution.principals == [
        ("reset", None),
        ("stop", None),
        ("set_runtime_scale_control", None),
    ]


def test_execution_mutation_principal_can_only_come_from_trusted_adapter() -> None:
    execution = FakeExecution()
    app = create_app(
        service=_service(
            FakeCore(),
            FakeManager(),
            execution,
            program_runner=FakeProgramRunner(active=False),
        ),
        trusted_principal_adapter=FakeTrustedAdapter(),
    )
    body = {
        "application_start_id": _APPLICATION_START_ID,
        "request_context": {
            "request_key": "a7" * 16,
            "source_label": "operator_ui",
        },
        "operation_id": 1,
        "expected_operation_revision": 3,
        "reason": None,
    }
    with TestClient(app) as client:
        forged = client.post(
            "/api/execution/operations/1/reset",
            json={**body, "principal_id": "forged"},
        )
        forged_context = client.post(
            "/api/execution/operations/1/reset",
            json={
                **body,
                "request_context": {
                    **body["request_context"],
                    "principal_id": "forged",
                },
            },
        )
        accepted = client.post("/api/execution/operations/1/reset", json=body)

    assert forged.status_code == 422
    assert forged_context.status_code == 422
    assert accepted.status_code == 200
    assert execution.principals == [("reset", "operator.7")]


def test_operation_control_paths_accept_bounded_stop_and_promote_mixed_scope() -> None:
    execution = FakeExecution()
    app = create_app(
        service=_service(
            FakeCore(),
            FakeManager(),
            execution,
            program_runner=FakeProgramRunner(active=False),
        )
    )
    context = {
        "request_key": "a6" * 16,
        "source_label": "operator_ui",
    }
    with TestClient(app) as client:
        mismatch = client.post(
            "/api/execution/operations/1/reset",
            json={
                "application_start_id": _APPLICATION_START_ID,
                "request_context": context,
                "operation_id": 2,
                "expected_operation_revision": 1,
                "reason": None,
            },
        )
        broad_stop = client.post(
            "/api/execution/stops",
            json={
                "application_start_id": _APPLICATION_START_ID,
                "request_context": context,
                "operations": [
                    {
                        "operation_id": operation_id,
                        "expected_operation_revision": 1,
                    }
                    for operation_id in (1, 2)
                ],
                "reason": None,
            },
        )
        mixed_stop = client.post(
            "/api/execution/stops",
            json={
                "application_start_id": _APPLICATION_START_ID,
                "request_context": context,
                "operations": [
                    {
                        "operation_id": 1,
                        "expected_operation_revision": 1,
                    }
                ],
                "components": [
                    {
                        "controllable_component_id": "robot-1",
                        "expected_graph_revision": "sha256:" + "1" * 64,
                        "expected_component_lifecycle_generation": 1,
                    }
                ],
                "reason": None,
            },
        )
        invalid_scale = client.post(
            "/api/execution/runtime-scale-control",
            json={
                "application_start_id": _APPLICATION_START_ID,
                "request_context": context,
                "selector": {
                    "program_binding_id": "binding-1",
                    "component_id": "robot",
                    "command_target_id": "arm",
                },
                "expected_control_generation": 0,
                "scale": 1.01,
            },
        )

    assert mismatch.status_code == 400
    assert mismatch.json()["detail"]["code"] == ("execution_operation_path_invalid")
    assert broad_stop.status_code == 200
    assert mixed_stop.status_code == 200
    assert invalid_scale.status_code == 422
    assert [kind for kind, _request in execution.requests] == [
        "stop",
        "recognized_stop",
    ]


@pytest.mark.parametrize(
    ("code", "expected_status"),
    [
        ("operator_alarm_acknowledgement_confirmation_required", 400),
        ("operator_alarm_acknowledgement_reason_required", 400),
        ("operator_alarm_acknowledge_all_confirmation_required", 400),
        ("operator_alarm_membership_mismatch", 409),
    ],
)
def test_alarm_owner_rejections_preserve_their_public_http_class(
    code: str,
    expected_status: int,
) -> None:
    core = FakeCore()

    def reject(**_kwargs: Any) -> dict[str, Any]:
        raise HeadlessApiError(code, "injected owner rejection")

    core.acknowledge_alarm = reject  # type: ignore[method-assign]
    app = create_app(service=_service(core, FakeManager()))
    with TestClient(app) as client:
        response = client.post(
            "/api/execution/alarms/condition-aaaaaaaaaaaaaaaaaaaaaaaa/acknowledge",
            json={
                **_caller(),
                "activation_id": "activation.1",
                "expected_record_revision": 1,
                "reason": None,
                "confirmed": True,
            },
        )

    assert response.status_code == expected_status
    assert response.json()["detail"]["code"] == code


class _PersistentValuesRunner:
    def __init__(self) -> None:
        self.calls: list[tuple[str, Any]] = []

    def persistent_values(self) -> dict[str, Any]:
        self.calls.append(("read", None))
        return {"project_path": "/projects/cell-pick.scenario", "keys": []}

    def persistent_value_action(
        self, action: str, body: dict[str, Any]
    ) -> dict[str, Any]:
        self.calls.append((action, copy.deepcopy(body)))
        if body.get("key") == "halted":
            raise ProgramRunnerClientError(
                "persistent_key_run_conflict",
                "Program run 1 refused the edit",
                producer="kernel",
            )
        kind = {
            "set": "persistent_value_set",
            "reset": "persistent_value_reset",
            "clear": "persistent_values_clear",
        }[action]
        return _command_reply(kind, body["request_key"], step="applying")


def test_persistent_values_proxy_the_program_runner_with_its_refusals() -> None:
    runner = _PersistentValuesRunner()
    client = TestClient(
        create_app(service=_service(FakeCore(), FakeManager(), program_runner=runner))
    )
    base = "/api/program/persistent-values"
    caller = {
        "request_key": "a8" * 16,
        "source_label": "operator_ui",
        "project_path": "/projects/cell-pick.scenario",
    }
    edit = {
        **caller,
        "key": "layer",
        "expected_program_revision": "sha256:" + "a" * 64,
    }

    assert client.get(base).json() == {
        "project_path": "/projects/cell-pick.scenario", "keys": []
    }
    # The runner's row at acceptance is forwarded unchanged (OD-214); the
    # formed key (class 3) names it.
    formed = "c0" + "a8" * 15
    assert client.post(base, json={**edit, "value": 2}).json() == _command_reply(
        "persistent_value_set", formed, step="applying"
    )
    assert client.post(f"{base}/reset", json=edit).json() == _command_reply(
        "persistent_value_reset", formed, step="applying"
    )
    assert client.post(f"{base}/clear", json=caller).json() == _command_reply(
        "persistent_values_clear", formed, step="applying"
    )
    refused = client.post(
        base,
        json={
            **edit,
            "key": "halted",
            "value": 2,
            "program_run_id": 1,
            "expected_run_revision": 3,
            # Naming a run names a start-minted value (contract 1.6).
            "application_start_id": _APPLICATION_START_ID,
        },
    )
    assert refused.status_code == 409
    assert refused.json()["detail"]["code"] == "persistent_key_run_conflict"
    assert refused.json()["detail"]["producer"] == "kernel"
    # A relative or non-normalized project folder is refused before the runner.
    for path in ("projects/cell-pick.scenario", "/projects/./cell-pick.scenario"):
        assert client.post(
            f"{base}/clear", json={**caller, "project_path": path}
        ).status_code == 422
    # The former Scenario-id addressed routes are gone.
    assert client.get(
        "/api/program/scenarios/cell-pick/persistent-values"
    ).status_code == 404

    assert [name for name, _body in runner.calls] == [
        "read",
        "set",
        "reset",
        "clear",
        "set",
    ]
    assert runner.calls[1][1]["value"] == 2


def test_program_run_admitted_speeds_copy_the_latest_owner_diagnostic_per_robot() -> None:
    client, core, _manager = _client()
    calls: list[dict[str, Any]] = []

    def prepared(sequence: int, run: int, component: str, admitted: float) -> dict[str, Any]:
        return {
            "sequence": sequence,
            "event": {
                "event_type": "operation_prepared",
                "occurred_at_utc_ns": str(1791108000000000000 + sequence * 10**9),
                "payload": {
                    "schema_version": "manyforge.operation_history_event.v2",
                    "journal_payload": {
                        "record_kind": "operation_prepared",
                        "intent": {
                            "transition_reason": "subordinate_motion_prepared",
                            "prepared_motion_diagnostics": [{
                                "participant_id": {"operation_id": sequence, "ordinal": 1},
                                "requested_tcp_linear_speed_mps": 0.15,
                                "deployment_maximum_tcp_linear_speed_mps": 0.1,
                                "admitted_tcp_linear_speed_mps": admitted,
                            }],
                        },
                        "operation_state": {
                            "operation_id": sequence,
                            "program_run_id": run,
                            "participants": [{
                                "participant_id": {"operation_id": sequence, "ordinal": 1},
                                "controllable_component_id": component,
                                "command_target_id": "arm",
                            }],
                        },
                    },
                },
            },
        }

    def history_export(**kwargs: Any) -> dict[str, Any]:
        calls.append(kwargs)
        return {
            "schema_version": "manyforge.historian_export_page.v1",
            "events": [
                prepared(9, 1, "lite6_robot", 0.1),
                prepared(8, 1, "lite6_robot", 0.05),  # older: not shown
                prepared(7, 2, "ur5e_robot", 0.2),  # another run
            ],
            "truncated": False,
            "next_before_sequence": None,
        }

    core.history_export = history_export  # type: ignore[attr-defined]
    with client:
        response = client.get(
            "/api/execution/program-runs/1/admitted-speeds",
            params={"application_start_id": _APPLICATION_START_ID},
        )
    assert response.status_code == 200, response.text
    assert calls[0]["event_types"] == ["operation_prepared"]
    # The store compares a minted id by its decimal text.
    assert calls[0]["correlations"] == {"program_run_id": "1"}
    assert response.json() == {
        "schema_version": "manyforge.program_run_admitted_speeds.v3",
        "program_run_id": 1,
        "application_start_id": _APPLICATION_START_ID,
        "display": "3f9a/run1",
        "truncated": False,
        "next_before_sequence": None,
        "targets": [{
            "controllable_component_id": "lite6_robot",
            "command_target_id": "arm",
            "operation_id": 9,
            "occurred_at_wall": "2026-10-04T10:00:09.000000000Z",
            "requested_tcp_linear_speed_mps": 0.15,
            "deployment_maximum_tcp_linear_speed_mps": 0.1,
            "admitted_tcp_linear_speed_mps": 0.1,
        }],
    }


def test_program_run_admitted_speeds_stop_at_the_page_limit_counting_empty_pages() -> None:
    client, core, _manager = _client()
    cursors: list[Any] = []

    def row(sequence: int) -> dict[str, Any]:
        return {
            "sequence": sequence,
            "event": {
                "event_type": "operation_prepared",
                "occurred_at_wall": "2026-10-04T10:00:00Z",
                "payload": {
                    "schema_version": "manyforge.operation_history_event.v2",
                    "journal_payload": {
                        "record_kind": "operation_prepared",
                        "intent": {
                            "transition_reason": "subordinate_motion_prepared",
                            "prepared_motion_diagnostics": [{
                                "participant_id": {"operation_id": sequence, "ordinal": 1},
                                "requested_tcp_linear_speed_mps": 0.15,
                                "deployment_maximum_tcp_linear_speed_mps": 0.1,
                                "admitted_tcp_linear_speed_mps": 0.1,
                            }],
                        },
                        "operation_state": {
                            "operation_id": sequence,
                            "program_run_id": 1,
                            "participants": [{
                                "participant_id": {"operation_id": sequence, "ordinal": 1},
                                "controllable_component_id": "lite6_robot",
                                "command_target_id": "arm",
                            }],
                        },
                    },
                },
            },
        }

    def history_export(**kwargs: Any) -> dict[str, Any]:
        cursors.append(kwargs.get("before_sequence"))
        # Pages end at the scan bound without a row, then the row.
        if len(cursors) <= 6:
            return {
                "schema_version": "manyforge.historian_export_page.v1",
                "events": [],
                "truncated": True,
                "next_before_sequence": 1000 - len(cursors),
            }
        return {
            "schema_version": "manyforge.historian_export_page.v1",
            "events": [row(5)],
            "truncated": False,
            "next_before_sequence": None,
        }

    core.history_export = history_export  # type: ignore[attr-defined]
    with client:
        response = client.get(
            "/api/execution/program-runs/1/admitted-speeds",
            params={"application_start_id": _APPLICATION_START_ID},
        )
    assert response.status_code == 200, response.text
    # Every page counts toward the limit of 4, the empty ones too; the result
    # says it stopped there and gives the cursor to continue at.
    assert len(cursors) == 4
    body = response.json()
    assert body["targets"] == []
    assert body["truncated"] is True
    assert body["next_before_sequence"] == 996


def test_program_only_apply_preserves_scene_and_still_reconciles_values():
    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    core.committed_activation["scene_initialization"] = "preserve"
    service.notify_committed_apply()
    service.notify_committed_apply()
    assert runner.reconciliations == 2
    assert not [row for row in runner.calls if row[0] == "prepare_scene"]
    assert service._apply_scene_attempted is None


def test_replacing_headless_loses_scene_attempt_memory_for_initializing_apply():
    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    service.notify_committed_apply()
    replacement = _status_reading_service(core, _CommittingManager("succeeded"), runner)
    replacement.notify_committed_apply()
    assert len([row for row in runner.calls if row[0] == "prepare_scene"]) == 2


def test_operation_reset_carries_no_output_acknowledgement() -> None:
    """Reset is never gated on an unknown output's outcome."""

    execution = FakeExecution()
    app = create_app(
        service=_service(
            FakeCore(),
            FakeManager(),
            execution,
            program_runner=FakeProgramRunner(active=False),
        )
    )
    body = {
        "application_start_id": _APPLICATION_START_ID,
        "request_context": {
            "request_key": "a9" * 16,
            "source_label": "operator_ui",
        },
        "operation_id": 1,
        "expected_operation_revision": 3,
        "reason": None,
    }
    with TestClient(app) as client:
        plain = client.post("/api/execution/operations/1/reset", json=body)

    assert plain.status_code == 200
    assert len([request for kind, request in execution.requests if kind == "reset"]) == 1


def test_request_validation_refusal_maps_each_field_path_to_its_code() -> None:
    client, _core, manager = _client()
    response = client.post(
        "/api/manager/apply", headers={"X-Request-ID": "validation-1"}, json={}
    )
    assert response.status_code == 422
    detail = response.json()["detail"]
    assert detail["code"] == "invalid_request"
    assert detail["producer"] == "headless_api"
    assert detail["request_id"] == "validation-1"
    assert detail["details"]
    assert all(path.startswith("body") for path in detail["details"])
    assert all(isinstance(code, str) and code for code in detail["details"].values())
    assert next(iter(detail["details"])) in detail["message"]
    assert manager.requests == []


def test_uncaught_failure_answers_with_the_typed_carrier() -> None:
    app = create_app(service=_service(FakeCore(), FakeManager()))

    def boom() -> None:
        raise RuntimeError("owner exploded")

    app.add_api_route("/api/test/boom", boom, methods=["GET"])
    response = TestClient(app, raise_server_exceptions=False).get("/api/test/boom")
    assert response.status_code == 500
    detail = response.json()["detail"]
    assert isinstance(detail.pop("request_id"), str)
    assert detail == {
        "code": "headless_api_internal_failure",
        "details": {},
        "message": "owner exploded",
        "producer": "headless_api",
    }


class _SceneRetryWait:
    def __init__(self, on_wait):
        self.on_wait = on_wait
        self.waits = []
        self.stopped = False

    def is_set(self):
        return self.stopped

    def set(self):
        self.stopped = True

    def wait(self, seconds):
        self.waits.append(seconds)
        self.on_wait()
        return self.stopped


def test_apply_scene_retries_only_readiness_with_backoff_and_a_key_per_attempt():
    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    waiter = _SceneRetryWait(lambda: None)
    service._apply_scene_stop = waiter
    original = runner.prepare_applied_scene
    attempts = []

    def prepare(body):
        attempts.append(copy.deepcopy(body))
        if len(attempts) < 3:
            raise ProgramRunnerClientError("authoring_not_ready", "not ready")
        return original(body)

    runner.prepare_applied_scene = prepare
    service.notify_committed_apply()
    assert len(attempts) == 3
    # Each attempt is its own request with its own Headless key (BS 11.6);
    # the Applied identity stays the same.
    keys = [body["request_key"] for body in attempts]
    assert len(set(keys)) == 3
    assert [body["expected_applied_record_digest"] for body in attempts] == [
        attempts[0]["expected_applied_record_digest"]
    ] * 3
    assert waiter.waits == [0.25, 0.25]
    assert len([row for row in runner.calls if row[0] == "prepare_scene"]) == 1
    service.notify_committed_apply()
    assert len(attempts) == 3


def test_apply_scene_retries_a_busy_runner_and_succeeds_when_it_frees():
    """OD-144: busy with another command is refused before any effect, so
    the Apply's scene step tries again."""
    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    waiter = _SceneRetryWait(lambda: None)
    service._apply_scene_stop = waiter
    original = runner.prepare_applied_scene
    attempts = []

    def prepare(body):
        attempts.append(copy.deepcopy(body))
        if len(attempts) < 3:
            raise ProgramRunnerClientError(
                "execution_control_ingress_busy", "another Program command is in progress",
                details={"command_in_progress": "start"},
            )
        return original(body)

    runner.prepare_applied_scene = prepare
    service.notify_committed_apply()
    assert len(attempts) == 3
    assert len({body["request_key"] for body in attempts}) == 3
    assert waiter.waits == [0.25, 0.25]
    assert len([row for row in runner.calls if row[0] == "prepare_scene"]) == 1
    assert service._initial_scene_failure is None


def test_empty_apply_busy_runner_is_failed_before_effect_not_unknown():
    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    core.applied_program_status_projection.update(
        executable=False, program_revision=None,
        program_binding_id=None, program=None, non_executable=None,
    )
    service._empty_scene_applies.add((2, 1))
    calls = []

    def busy(body):
        calls.append(body)
        raise ProgramRunnerClientError(
            "execution_control_ingress_busy", "another Program command is in progress",
            details={"command_in_progress": "reset"},
        )

    runner.prepare_applied_scene = busy
    service.notify_committed_apply()
    status = service.program_cycle_status(include_scene_clear=True)["scene_clear"]
    assert status["state"] == "failed"
    assert status["reason"]["code"] == "scene_clear_failed"
    assert status["reason"]["details"]["reason"] == "execution_control_ingress_busy"
    assert len(calls) == 1


def test_apply_scene_retry_stops_when_new_apply_is_committed():
    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    attempts = []
    original = runner.prepare_applied_scene

    def prepare(body):
        attempts.append(copy.deepcopy(body))
        if len(attempts) == 1:
            raise ProgramRunnerClientError("authoring_not_ready", "not ready")
        return original(body)

    def supersede():
        core.committed_activation["apply_id"] = 3
        core.committed_activation["apply_generation"] = 2
        core.committed_activation["record_digest"] = "sha256:" + "f" * 64
        core.applied_program_status_projection["record_digest"] = core.committed_activation["record_digest"]
        _set_applied_record_digest(core.applied_program, core.committed_activation["record_digest"])

    runner.prepare_applied_scene = prepare
    service._apply_scene_stop = _SceneRetryWait(supersede)
    service.notify_committed_apply()
    assert len(attempts) == 1
    service.notify_committed_apply()
    assert len(attempts) == 2
    assert attempts[1]["expected_applied_record_digest"] == "sha256:" + "f" * 64


def test_apply_scene_retry_stops_on_service_close():
    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    attempts = []

    def prepare(body):
        attempts.append(body)
        raise ProgramRunnerClientError("authoring_not_ready", "not ready")

    runner.prepare_applied_scene = prepare
    waiter = _SceneRetryWait(service.close)
    service._apply_scene_stop = waiter
    service.notify_committed_apply()
    assert waiter.stopped
    assert len(attempts) == 1
    assert waiter.waits == [0.25]


def test_apply_scene_retry_has_no_time_limit():
    # OD-214: no 30 s bound; a typed refusal before effects is tried again
    # until the preparation is sent (or superseded, or the service closes).
    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    original = runner.prepare_applied_scene
    attempts = []

    def prepare(body):
        attempts.append(body)
        if len(attempts) <= 200:
            raise ProgramRunnerClientError("authoring_not_ready", "not ready")
        return original(body)

    runner.prepare_applied_scene = prepare
    waiter = _SceneRetryWait(lambda: None)
    service._apply_scene_stop = waiter
    service.notify_committed_apply()
    assert len(attempts) == 201
    assert waiter.waits == [0.25] * 200
    assert len([row for row in runner.calls if row[0] == "prepare_scene"]) == 1
    assert service._initial_scene_failure is None


def test_apply_scene_waits_for_the_admission_to_open_before_sending():
    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    original_admission = service.authoring_admission
    reads = []

    def admission():
        reads.append(1)
        value = dict(original_admission())
        if len(reads) <= 3:
            value["authoring_allowed"] = False
        return value

    service.authoring_admission = admission
    waiter = _SceneRetryWait(lambda: None)
    service._apply_scene_stop = waiter
    service.notify_committed_apply()
    # Nothing is sent while the admission is closed.
    assert waiter.waits == [0.25] * 3
    assert len([row for row in runner.calls if row[0] == "prepare_scene"]) == 1
    assert service._initial_scene_failure is None


def test_apply_scene_wait_for_the_admission_ends_when_the_host_is_lost():
    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    original_admission = service.authoring_admission
    reads = []

    def admission():
        reads.append(1)
        if len(reads) > 2:
            raise HeadlessApiError("execution_owner_unavailable", "execution host closed the socket")
        return {**original_admission(), "authoring_allowed": False}

    service.authoring_admission = admission
    service._apply_scene_stop = _SceneRetryWait(lambda: None)
    service.notify_committed_apply()
    assert [row for row in runner.calls if row[0] == "prepare_scene"] == []
    assert _scene_preparation_rows(core) == [("failed", "execution_owner_unavailable", None)]
    failure = service._initial_scene_failure
    assert failure is not None and failure["state"] == "failed"
    assert failure["reason"]["code"] == "execution_owner_unavailable"


def test_apply_scene_does_not_retry_untyped_authoring_not_ready():
    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    attempts = []
    waiter = _SceneRetryWait(lambda: None)

    def prepare(body):
        attempts.append(body)
        raise HeadlessApiError("authoring_not_ready", "local refusal")

    runner.prepare_applied_scene = prepare
    service._apply_scene_stop = waiter
    service.notify_committed_apply()
    assert len(attempts) == 1
    assert waiter.waits == []


def test_apply_scene_does_not_retry_unknown_runner_outcome():
    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    attempts = []

    def prepare(body):
        attempts.append(body)
        raise ProgramRunnerClientError("program_runner_unavailable", "request outcome unknown")

    runner.prepare_applied_scene = prepare
    service.notify_committed_apply()
    service.notify_committed_apply()
    assert len(attempts) == 1



def _assert_link_error(error):
    """`error` is a LinkError of the published read schema (details by code)."""
    from jsonschema import Draft202012Validator

    definitions = json.loads((Path(__file__).resolve().parents[1] / "rest_schemas.json").read_text())["definitions"]
    Draft202012Validator({"$ref": "#/definitions/manyforge_link_LinkError", "definitions": definitions}).validate(error)


def test_an_unencodable_execution_command_is_a_schema_valid_typed_error():
    from manyforge_headless_api.execution import _canonical_json

    with pytest.raises(HeadlessApiError) as raised:
        _canonical_json({"x": float("nan")})
    assert raised.value.code == "execution_command_invalid"
    _assert_link_error({"code": raised.value.code, "details": dict(raised.value.details),
                        "producer": raised.value.producer})


def test_initial_scene_failure_status_is_apply_scoped_and_runner_independent():
    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    def failed(_body):
        raise ProgramRunnerClientError(
            "program_scene_preparation_failed", "scene unavailable", details=program_run_details())
    runner.prepare_applied_scene = failed
    service.notify_committed_apply()
    runner.cycle_status = lambda **_kwargs: (_ for _ in ()).throw(
        ProgramRunnerClientError("program_runner_unavailable", "offline"))
    failure = service.runtime()["initial_scene_failure"]
    assert failure["state"] == "unknown"
    assert failure["reason"] == {"code": "program_scene_preparation_failed", "details": program_run_details(), "producer": "program_runner"}
    _assert_link_error(failure["reason"])
    assert failure["apply_id"] == 2
    core.committed_activation["apply_id"] = 3
    core.committed_activation["apply_generation"] = 2
    assert service.initial_scene_status()["initial_scene_failure"] is None


def test_initial_scene_status_preserves_condition_if_identity_read_fails():
    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    runner.prepare_applied_scene = lambda _body: (_ for _ in ()).throw(
        ProgramRunnerClientError(
            "program_scene_preparation_failed", "broken", details=program_run_details()))
    service.notify_committed_apply()
    original = service.committed_scenario_activation
    service.committed_scenario_activation = lambda: (_ for _ in ()).throw(
        HeadlessApiError("manager_command_unavailable", "identity unavailable"))
    status = service.initial_scene_status()
    assert status["initial_scene_failure"]["reason"] == {"code": "program_scene_preparation_failed", "details": program_run_details(), "producer": "program_runner"}
    _assert_link_error(status["initial_scene_failure"]["reason"])
    assert "identity_error" not in status
    service.committed_scenario_activation = original
    assert service.initial_scene_status()["initial_scene_failure"] is not None


def test_initial_scene_condition_clears_only_after_successful_reload_reset():
    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    identity = service._current_apply_identity()
    service._record_initial_scene_failure(identity, HeadlessApiError("authoring_not_ready", "not ready"), dispatched=False)
    request = _cycle_reset_request().model_copy(update={"reload_initial_scene": True})
    runner.reset_cycle = lambda _body: (_ for _ in ()).throw(
        ProgramRunnerClientError("program_runner_unavailable", "offline"))
    with pytest.raises(HeadlessApiError):
        service.program_cycle_reset(request)
    assert service.initial_scene_status()["initial_scene_failure"] is not None
    # OD-214: the Reset answers at acceptance; the condition clears only
    # when its row ends ``succeeded`` in the followed cycle status.
    key = request.request_key
    runner.reset_cycle = lambda body: _command_reply("reset", body["request_key"])
    service.program_cycle_reset(request)
    assert service.initial_scene_status()["initial_scene_failure"] is not None
    other = {**_command_reply("reset", "c3" * 16)["command"], "end": _command_end("succeeded")}
    service.observe_runner_commands({"in_progress": None, "ended": [other]})
    assert service.initial_scene_status()["initial_scene_failure"] is not None
    ended = {**_command_reply("reset", key, step="restoring_scene")["command"],
             "end": _command_end("succeeded")}
    service.observe_runner_commands({"in_progress": None, "ended": [ended]})
    assert service.initial_scene_status()["initial_scene_failure"] is None
    assert service._scene_reloading_resets == {}


@pytest.mark.parametrize("outcome", ["refused", "failed", "unknown"])
def test_initial_scene_condition_stays_after_a_reload_reset_that_did_not_succeed(outcome):
    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    identity = service._current_apply_identity()
    service._record_initial_scene_failure(identity, HeadlessApiError("authoring_not_ready", "not ready"), dispatched=False)
    request = _cycle_reset_request().model_copy(update={"reload_initial_scene": True})
    runner.reset_cycle = lambda body: _command_reply("reset", body["request_key"])
    service.program_cycle_reset(request)
    ended = {**_command_reply("reset", request.request_key)["command"],
             "end": _command_end(outcome, "program_cycle_recovery_required")}
    service.observe_runner_commands({"in_progress": None, "ended": [ended]})
    assert service.initial_scene_status()["initial_scene_failure"] is not None
    # The followed Reset ended: nothing is kept for it.
    assert service._scene_reloading_resets == {}


def test_initial_scene_condition_clears_at_once_when_the_reply_already_ended():
    """An idle Reset whose row ended before the reply (a replay, or no
    effects left) is acted on from the reply itself."""

    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    identity = service._current_apply_identity()
    service._record_initial_scene_failure(identity, HeadlessApiError("authoring_not_ready", "not ready"), dispatched=False)
    request = _cycle_reset_request().model_copy(update={"reload_initial_scene": True})
    runner.reset_cycle = lambda body: _command_reply(
        "reset", body["request_key"], step="restoring_scene", end=_command_end("succeeded")
    )
    service.program_cycle_reset(request)
    assert service.initial_scene_status()["initial_scene_failure"] is None
    assert service._scene_reloading_resets == {}


def test_initial_scene_success_clears_condition_for_same_apply():
    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    identity = service._current_apply_identity()
    service._record_initial_scene_failure(identity, HeadlessApiError("authoring_not_ready", "not ready"), dispatched=False)
    service.notify_committed_apply()
    assert service.initial_scene_status()["initial_scene_failure"] is None


def test_initial_scene_transport_loss_is_unknown_and_not_retried():
    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    attempts = []
    def lost(body):
        attempts.append(body)
        raise ProgramRunnerClientError("program_runner_unavailable", "connection lost")
    runner.prepare_applied_scene = lost
    service.notify_committed_apply()
    service.notify_committed_apply()
    assert len(attempts) == 1
    failure = service.initial_scene_status()["initial_scene_failure"]
    assert failure["state"] == "unknown"
    assert failure["reason"] == {"code": "program_runner_unavailable", "details": {}, "producer": "program_runner"}


def test_initial_scene_failure_before_runner_call_is_known_and_wakes_status():
    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    wakes = []
    service.initial_scene_observer = lambda: wakes.append(True)
    service.authoring_admission = lambda: (_ for _ in ()).throw(
        HeadlessApiError("admission_unavailable", "admission offline"))
    service.notify_committed_apply()
    failure = service.runtime()["initial_scene_failure"]
    assert failure["state"] == "failed"
    assert failure["reason"] == {"code": "admission_unavailable", "details": {}, "producer": "headless_api"}
    assert wakes
    assert not [row for row in runner.calls if row[0] == "prepare_scene"]


def test_initial_scene_applied_status_failure_is_attributed_to_confirmed_apply():
    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    service.program_applied_status = lambda: (_ for _ in ()).throw(
        HeadlessApiError("program_status_unavailable", "selection unavailable"))
    service.notify_committed_apply()
    failure = service.runtime()["initial_scene_failure"]
    assert failure["apply_id"] == 2
    assert failure["state"] == "failed"
    assert failure["reason"] == {"code": "program_status_unavailable", "details": {}, "producer": "headless_api"}


def test_initial_scene_failures_with_one_code_stay_apart_in_status_and_history():
    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    reasons = iter(["link_lost", "link_lost", "selection_stale"])
    def failed(_body):
        raise ProgramRunnerClientError(
            "program_scene_preparation_failed", reason=next(reasons), details=program_run_details(),
            reference={"writer_epoch": 7, "sequence": 41},
            cause={"code": "program_runner_unavailable", "producer": "program_runner",
                   "reference": {"writer_epoch": 7, "sequence": 40}})
    runner.prepare_applied_scene = failed
    seen = []
    for _ in range(3):
        service._apply_scene_attempted = None  # the explicit retry of the same Apply
        service.notify_committed_apply()
        seen.append(service.initial_scene_status()["initial_scene_failure"]["reason"])
    assert [row["reason"] for row in seen] == ["link_lost", "link_lost", "selection_stale"]
    for row in seen:
        _assert_link_error(row)
    # The status carries the typed error as carriers pass it: the Runner's
    # outer reference kept, the cause one level deep with its reference.
    assert seen[0] == {
        "code": "program_scene_preparation_failed", "reason": "link_lost",
        "details": program_run_details(), "producer": "program_runner",
        "reference": {"writer_epoch": 7, "sequence": 41},
        "cause": {"code": "program_runner_unavailable", "producer": "program_runner",
                  "reference": {"writer_epoch": 7, "sequence": 40}},
    }
    # An identical repeat is not recorded again; a different reason is.
    assert [reason for _outcome, _code, reason in _scene_preparation_rows(core)] == [
        "link_lost", "selection_stale"]


def test_initial_scene_last_confirmed_arrival_wins_for_same_apply():
    service, _core = _scene_completion_service(_NotifiedRunner())
    identity = service._current_apply_identity()
    first = HeadlessApiError("scene_failed", "first failure")
    later = HeadlessApiError("scene_failed", "later failure")
    service._record_initial_scene_failure(identity, first, dispatched=True)
    service._clear_initial_scene_failure(identity)
    assert service.initial_scene_status()["initial_scene_failure"] is None
    service._record_initial_scene_failure(identity, later, dispatched=True)
    assert service.initial_scene_status()["initial_scene_failure"]["reason"]["code"] == "scene_failed"
    service._clear_initial_scene_failure(identity)
    assert service.initial_scene_status()["initial_scene_failure"] is None


def test_initial_scene_unconfirmed_identity_does_not_change_existing_condition():
    service, _core = _scene_completion_service(_NotifiedRunner())
    identity = service._current_apply_identity()
    service._record_initial_scene_failure(identity, HeadlessApiError("first", "first failure"), dispatched=False)
    original = service.committed_scenario_activation
    service.committed_scenario_activation = lambda: (_ for _ in ()).throw(
        HeadlessApiError("manager_command_unavailable", "identity unavailable"))
    service._record_initial_scene_failure(identity, HeadlessApiError("later", "later failure"), dispatched=True)
    service._clear_initial_scene_failure(identity)
    service.committed_scenario_activation = original
    assert service.initial_scene_status()["initial_scene_failure"]["reason"]["code"] == "first"


def test_preserve_apply_does_not_read_applied_status_or_create_scene_failure():
    runner = _NotifiedRunner()
    service, core = _scene_completion_service(runner)
    core.committed_activation["scene_initialization"] = "preserve"
    reads = []
    def failed_status():
        reads.append(True)
        raise HeadlessApiError("program_status_unavailable", "selection unavailable")
    service.program_applied_status = failed_status
    service.notify_committed_apply()
    assert reads == []
    assert service.initial_scene_status()["initial_scene_failure"] is None


def test_unconfirmed_apply_follower_does_not_create_or_replace_a_condition():
    runner = _NotifiedRunner()
    service, _core = _scene_completion_service(runner)
    service.committed_scenario_activation = lambda: (_ for _ in ()).throw(
        HeadlessApiError("manager_command_unavailable", "identity unavailable"))
    service.notify_committed_apply()
    assert service.initial_scene_status() == {"initial_scene_failure": None}
    assert not [row for row in runner.calls if row[0] == "prepare_scene"]


def test_motion_preview_http_failure_keeps_noncommittable_diagnostic() -> None:
    from manyforge_headless_api.tests.test_execution_events import _bounded_diagnostic, _direct_motion_request

    execution = FakeExecution()
    diagnostic = _bounded_diagnostic()
    failure = {"api_version": "manyforge.execution_command_response.v8", "ok": False,
               "error": {"code": "validation_collision", "message": "collision", "details": {}},
               "diagnostic_preview": diagnostic}
    execution.preview_motion = lambda _request, **_kwargs: failure
    app = create_app(service=_service(FakeCore(), FakeManager(), execution))
    with TestClient(app) as client:
        response = client.post(
            "/api/execution/motion-previews",
            json={
                **_direct_motion_request().model_dump(mode="json"),
                "application_start_id": _APPLICATION_START_ID,
            },
        )
    assert response.status_code == 500  # Existing mapping for this native refusal.
    assert response.json() == failure
    assert "preview_receipt" not in response.json()


def test_cartesian_diagnostic_failure_details_survive_http() -> None:
    from manyforge_headless_api.tests.test_execution_events import _direct_motion_request

    execution = FakeExecution()
    failure = {
        "api_version": "manyforge.execution_command_response.v8",
        "ok": False,
        "error": {
            "code": "cartesian_incomplete",
            "message": "Cartesian solver failed",
            "details": {
                "reason": "cartesian_ik_failure",
                "cartesian_collision_disabled_diagnostic": "failed",
                "original_error_code": "cartesian_incomplete",
            },
        },
    }
    execution.preview_motion = lambda _request, **_kwargs: failure
    app = create_app(service=_service(FakeCore(), FakeManager(), execution))
    with TestClient(app) as client:
        response = client.post(
            "/api/execution/motion-previews",
            json={
                **_direct_motion_request().model_dump(mode="json"),
                "application_start_id": _APPLICATION_START_ID,
            },
        )
    assert response.status_code >= 400
    assert response.json() == failure
    assert "preview_receipt" not in response.json()

def test_reference_validation_is_read_only_and_preserves_generation() -> None:
    notice = {"code": "loop_without_wait",
              "location": {"document": "program", "path": "/forest/0",
                           "node_instance_id": "poll", "parameter": None}}
    class CandidatePreparer:
        def validate_program_references(self, **_kwargs):
            return {"diagnostics": [], "total_count": 0, "truncated": False,
                    "notices": [notice], "notices_total_count": 2,
                    "selector_facts": {key: [] for key in ("components", "targets", "signals", "frames", "bodies", "rules")}}

    service = _service(FakeCore(), FakeManager(), activation_preparer=CandidatePreparer())
    def unexpected_admission():
        raise AssertionError("read-only validation must not wait for admission")
    service._await_idle_admission = unexpected_admission
    generation = {"workspace_epoch": "epoch", "workspace_revision": 1,
                  "program_draft_id": "program", "program_draft_revision": 2,
                  "deployment_draft_id": "deployment", "deployment_draft_revision": 3}
    digest = "sha256:" + "0" * 64
    response = TestClient(create_app(service=service)).post(
        "/api/program/reference-validation",
        json={"schema_version": "manyforge.program_reference_validation_request.v3",
              "workspace_generation": generation, "program_content_digest": digest,
              "program": {}, "draft": True, "deployment": {}, "model_source_closure": {}},
    )
    assert response.status_code == 200
    assert response.json() == {
        "schema_version": "manyforge.program_reference_validation_response.v3",
        "workspace_generation": generation, "program_content_digest": digest,
        "diagnostics": [], "total_count": 0, "truncated": False,
        "notices": [notice], "notices_total_count": 2,
        "selector_facts": {key: [] for key in ("components", "targets", "signals", "frames", "bodies", "rules")},
    }


def test_reference_validation_takes_exactly_one_model_source_form() -> None:
    forwarded = []
    class CandidatePreparer:
        def validate_program_references(self, **kwargs):
            forwarded.append(kwargs)
            if kwargs["model_source_closure"] is None:
                raise HeadlessApiError("model_sources_unknown", "unknown")
            return {"diagnostics": [], "total_count": 0, "truncated": False,
                    "notices": [], "notices_total_count": 0,
                    "selector_facts": {key: [] for key in ("components", "targets", "signals", "frames", "bodies", "rules")}}

    client = TestClient(create_app(service=_service(FakeCore(), FakeManager(), activation_preparer=CandidatePreparer())))
    base = {"schema_version": "manyforge.program_reference_validation_request.v3",
            "workspace_generation": {"workspace_epoch": "epoch", "workspace_revision": 1,
                                     "program_draft_id": "program", "program_draft_revision": 2,
                                     "deployment_draft_id": "deployment", "deployment_draft_revision": 3},
            "program_content_digest": "sha256:" + "0" * 64, "program": {}, "draft": True, "deployment": {}}
    source_digest = "sha256:" + "1" * 64
    for extra in ({}, {"model_source_closure": {}, "model_source_closure_digest": source_digest},
                  {"model_source_closure_digest": "1" * 64}):
        assert client.post("/api/program/reference-validation", json={**base, **extra}).status_code == 422
    assert forwarded == []
    assert client.post("/api/program/reference-validation", json={**base, "model_source_closure": {}}).status_code == 200
    response = client.post("/api/program/reference-validation", json={**base, "model_source_closure_digest": source_digest})
    assert response.status_code == 409
    assert response.json()["detail"]["code"] == "model_sources_unknown"
    assert [(row["model_source_closure"], row["model_source_closure_digest"]) for row in forwarded] == [({}, None), (None, source_digest)]


def test_component_frame_lookup_is_correlated_and_read_only() -> None:
    core = FakeCore()
    requests = []
    def lookup(request):
        requests.append(request)
        return {**request, "schema_version": "manyforge.component_frame_lookup_result.v1", "exists": True}
    core.lookup_component_frame = lookup
    service = _service(core, FakeManager())
    service._await_idle_admission = lambda: (_ for _ in ()).throw(AssertionError("must not await admission"))
    body = {"schema_version": "manyforge.component_frame_lookup.v1",
            "retained_bundle_id": "sha256:" + "a" * 64,
            "graph_revision": "sha256:" + "b" * 64,
            "frame": {"component_id": "tool", "frame_id": "tcp"}}
    client = TestClient(create_app(service=service))
    response = client.post("/api/program/component-frame-lookup", json=body)
    assert response.status_code == 200
    assert response.json() == {**body, "schema_version": "manyforge.component_frame_lookup_result.v1", "exists": True}
    assert requests == [body]
    assert client.post("/api/program/component-frame-lookup", json={**body, "frame": {**body["frame"], "frame_id": "x" * 129}}).status_code == 422
    core.lookup_component_frame = lambda request: {**request, "schema_version": "manyforge.component_frame_lookup_result.v1", "exists": True, "graph_revision": "sha256:" + "c" * 64}
    assert client.post("/api/program/component-frame-lookup", json=body).status_code == 502


def test_candidate_response_overflow_is_typed_and_never_truncated() -> None:
    from manyforge_headless_api.models import ProgramReferenceValidationRequest
    class CandidatePreparer:
        def validate_program_references(self, **_kwargs):
            return {"diagnostics": [], "total_count": 0, "truncated": False,
                    "notices": [], "notices_total_count": 0,
                    "selector_facts": {"components": [{"component_id": "x" * (16 * 1024 * 1024)}],
                                       "targets": [], "signals": [], "frames": [], "bodies": [], "rules": []}}
    request = ProgramReferenceValidationRequest.model_validate({
        "schema_version": "manyforge.program_reference_validation_request.v3",
        "workspace_generation": {"workspace_epoch": "e", "workspace_revision": 1,
            "program_draft_id": "p", "program_draft_revision": 0,
            "deployment_draft_id": "d", "deployment_draft_revision": 0},
        "program_content_digest": "sha256:" + "a" * 64, "program": {}, "draft": True,
        "deployment": {}, "model_source_closure": {},
    })
    with pytest.raises(HeadlessApiError) as caught:
        _service(FakeCore(), FakeManager(), activation_preparer=CandidatePreparer()).validate_program_references(request)
    assert caught.value.code == "draft_candidate_response_too_large"
    assert caught.value.details["bound_bytes"] == 16 * 1024 * 1024
    assert caught.value.details["actual_bytes"] > caught.value.details["bound_bytes"]


def test_manager_reference_refusal_crosses_socket_to_http(tmp_path: Path, monkeypatch) -> None:
    import socket
    from types import SimpleNamespace
    monkeypatch.setitem(
        globals(), "build_node_environment",
        lambda: SimpleNamespace(manifest=SimpleNamespace(environment_digest="sha256:" + "1" * 64)),
    )
    from manyforge_headless_api.tests.test_manager import (
        _reference_error,
        _request,
        _socket_client,
    )

    server = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    path = tmp_path / "manager-command.sock"
    server.bind(str(path))
    path.chmod(0o600)
    server.listen(1)
    error = _reference_error()
    wire = {"api_version": "manyforge.manager_command_response.v3", "ok": False,
            "error": error, "request_key": "b2" * 16}

    def serve() -> None:
        connection, _ = server.accept()
        with connection:
            connection.recv(128 * 1024)
            # One marked packet, as the Manager sends a reply (packet_framing.hpp).
            connection.send(b"\x02" + rfc8785.dumps(wire))

    worker = threading.Thread(target=serve, daemon=True)
    worker.start()
    try:
        manager = _socket_client(tmp_path)
        with TestClient(create_app(service=_service(FakeCore(), manager))) as client:
            response = client.post(
                "/api/manager/apply",
                json={
                    **_request().model_dump(mode="json"),
                    "application_start_id": _APPLICATION_START_ID,
                },
            )
        assert response.status_code == _error_status("program_reference_validation_failed")
        detail = response.json()["detail"]
        assert detail["code"] == error["code"]
        assert detail["producer"] == "component_manager"
        assert detail["details"] == error["details"]
        # OD-547: the REST answer carries the reference to the Manager's
        # record that keeps the refusal whole, and the text REST keeps.
        assert detail["reference"] == error["reference"]
        assert "reason" not in detail and isinstance(detail["message"], str)
    finally:
        server.close()
        worker.join(timeout=2)
    assert not worker.is_alive()


# OD-93: assistant projection reads carry a strong content ETag.


def _fresh_source(digest: str, age_ns: int = 7) -> dict[str, Any]:
    return {
        "available": True,
        "freshness": "fresh",
        "known_gaps": [],
        "receiver_age_ns": age_ns,
        "source_content_digest": digest,
    }


def _conditional_app(reads: dict[str, Any]) -> TestClient:
    from types import SimpleNamespace

    from manyforge_headless_api.identity import RequestAdmission

    # Only the three routes are exercised (no lifespan): a read-only stub.
    service = SimpleNamespace(
        admission=RequestAdmission(_APPLICATION_START_ID),
        assistant_mode=lambda mode_id: copy.deepcopy(reads["mode"]),
        node_environment=lambda: copy.deepcopy(reads["environment"]),
        assistant_mode_context=lambda mode_id: copy.deepcopy(reads["context"]),
    )
    return TestClient(create_app(service=service))  # type: ignore[arg-type]


def _conditional_reads(age_ns: int = 7) -> dict[str, Any]:
    mode = {"mode": "composer-assistant", "source": _fresh_source("sha256:" + "1" * 64, age_ns)}
    environment = {
        "availability": {"execution_available": True},
        "source": _fresh_source("sha256:" + "2" * 64, age_ns),
    }
    source_model = {"source": _fresh_source("sha256:" + "3" * 64, age_ns)}
    return {
        "mode": mode,
        "environment": environment,
        "context": {
            "assistant_mode": mode,
            "node_environment": environment,
            "schema_version": "manyforge.assistant_mode_context.v1",
            "source_model": source_model,
        },
    }


@pytest.mark.parametrize(
    "path",
    [
        "/api/assistant/modes/composer-assistant",
        "/api/assistant/modes/composer-assistant/context",
        "/api/node-environment",
    ],
)
def test_assistant_projection_reads_answer_304_for_the_same_content(path: str) -> None:
    reads = _conditional_reads()
    client = _conditional_app(reads)
    first = client.get(path)
    assert first.status_code == 200
    etag = first.headers["etag"]
    assert etag.startswith('"') and etag.endswith('"') and len(etag) == 66
    assert first.json() == reads["context" if path.endswith("/context") else (
        "environment" if path == "/api/node-environment" else "mode")]

    again = client.get(path, headers={"If-None-Match": etag})
    assert again.status_code == 304
    assert again.content == b""
    assert again.headers["etag"] == etag

    # A restarted Headless (new ages, same content) keeps the tag.
    restarted = _conditional_app(_conditional_reads(99))
    assert restarted.get(path, headers={"If-None-Match": etag}).status_code == 304

    # Different content: a full answer with a different tag.
    changed = _conditional_reads()
    changed["mode"]["source"]["source_content_digest"] = "sha256:" + "4" * 64
    changed["environment"]["source"]["source_content_digest"] = "sha256:" + "4" * 64
    moved = _conditional_app(changed).get(path, headers={"If-None-Match": etag})
    assert moved.status_code == 200
    assert moved.headers["etag"] != etag

    # A source that is not fresh is never answered from the reader's copy.
    stale = _conditional_reads()
    stale["mode"]["source"]["freshness"] = "stale"
    stale["environment"]["source"]["freshness"] = "stale"
    refused = _conditional_app(stale).get(path, headers={"If-None-Match": etag})
    assert refused.status_code == 200
    assert "etag" not in refused.headers


def test_node_environment_etag_covers_the_runner_joined_availability() -> None:
    reads = _conditional_reads()
    etag = _conditional_app(reads).get("/api/node-environment").headers["etag"]
    reads["environment"]["availability"] = {"execution_available": False}
    joined = _conditional_app(reads).get(
        "/api/node-environment", headers={"If-None-Match": etag}
    )
    assert joined.status_code == 200
    assert joined.headers["etag"] != etag


def _counted_assistant_mode_builds(monkeypatch: pytest.MonkeyPatch) -> list[str]:
    import manyforge_headless_api.service as service_module

    builds: list[str] = []
    build = service_module._assistant_mode

    def counted(native: dict[str, Any], offers: Any) -> dict[str, Any]:
        builds.append(native["mode"])
        return build(native, offers)

    monkeypatch.setattr(service_module, "_assistant_mode", counted)
    return builds


def test_an_unchanged_assistant_mode_is_built_once_and_answered_304(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    # OD-93 / OD-467 (ac): an unchanged read neither joins nor hashes the mode.
    builds = _counted_assistant_mode_builds(monkeypatch)
    client = TestClient(create_app(service=_service(FakeCore(), FakeManager())))
    context_path = "/api/assistant/modes/composer-assistant/context"
    mode_path = "/api/assistant/modes/composer-assistant"

    first = client.get(context_path)
    assert first.status_code == 200
    etag = first.headers["etag"]
    mode = client.get(mode_path)
    assert mode.status_code == 200
    assert builds == ["composer-assistant"]

    for _ in range(3):
        again = client.get(context_path, headers={"If-None-Match": etag})
        assert again.status_code == 304
        assert again.headers["etag"] == etag
        assert client.get(mode_path).json() == mode.json()
    assert builds == ["composer-assistant"]


def test_a_changed_assistant_mode_input_builds_again_with_a_new_tag(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    builds = _counted_assistant_mode_builds(monkeypatch)
    core = FakeCore()
    client = TestClient(create_app(service=_service(core, FakeManager())))
    path = "/api/assistant/modes/composer-assistant/context"
    tags = [client.get(path).headers["etag"]]

    # A new offer set (the assistant nodes need the model-query offer).
    core.capability_offers = ["assistant.model.query"]
    changed = client.get(path, headers={"If-None-Match": tags[-1]})
    assert changed.status_code == 200
    tags.append(changed.headers["etag"])

    # A new native mode projection (another bundle).
    native = core.assistant_mode_projection

    def moved(mode_id: str) -> dict[str, Any]:
        projection = native(mode_id)
        projection["retained_bundle_id"] = "bundle.2"
        projection["source"]["source_content_digest"] = "sha256:" + "e" * 64
        return projection

    core.assistant_mode_projection = moved  # type: ignore[method-assign]
    changed = client.get(path, headers={"If-None-Match": tags[-1]})
    assert changed.status_code == 200
    tags.append(changed.headers["etag"])

    assert len(builds) == 3
    assert len(set(tags)) == 3


def test_the_built_assistant_mode_is_byte_identical_to_a_fresh_join() -> None:
    core = FakeCore()
    service = _service(core, FakeManager())
    service.assistant_mode_context("composer-assistant")
    kept = service.assistant_mode_context("composer-assistant")["assistant_mode"]
    fresh = _assistant_mode(
        core.assistant_mode_projection("composer-assistant"),
        core.node_environment_projection()["capability_offers"],
    )
    assert rfc8785.dumps(kept) == rfc8785.dumps(fresh)
    assert rfc8785.dumps(service.assistant_mode("composer-assistant")) == (
        rfc8785.dumps(fresh)
    )
    # A new service (a restarted Headless) builds the same bytes.
    restarted = _service(FakeCore(), FakeManager())
    assert rfc8785.dumps(
        restarted.assistant_mode_context("composer-assistant")["assistant_mode"]
    ) == rfc8785.dumps(kept)


def test_headless_client_conditional_reads_return_none_on_304() -> None:
    from manyforge_headless_api.client import HeadlessHttpClient

    reads = _conditional_reads()
    client = HeadlessHttpClient("http://testserver", client=_conditional_app(reads))
    payload, etag = client.assistant_mode_context_if_changed("composer-assistant", None)
    assert payload == reads["context"] and etag is not None
    assert client.assistant_mode_context_if_changed("composer-assistant", etag) == (
        None,
        etag,
    )
    mode, mode_etag = client.assistant_mode_if_changed("composer-assistant", None)
    assert mode == reads["mode"]
    assert client.assistant_mode_if_changed("composer-assistant", mode_etag) == (
        None,
        mode_etag,
    )
    environment, environment_etag = client.node_environment_if_changed(None)
    assert environment == reads["environment"]
    assert client.node_environment_if_changed(environment_etag) == (
        None,
        environment_etag,
    )
    # Plain reads are unchanged.
    assert client.assistant_mode("composer-assistant") == reads["mode"]


def test_program_stop_naming_two_runs_is_a_malformed_stop() -> None:
    """A Program group Stop whose path and body name different runs is
    invalid, so it goes through the recognized-malformed Stop call (the
    Kernel widens it to Stop all)."""
    execution = FakeExecution()
    runner = FakeProgramRunner()
    app = create_app(service=_service(FakeCore(), FakeManager(), execution, program_runner=runner))
    body = {
        **_caller(),
        "program_run_id": 2,
        "reason": "operator stop",
    }
    with TestClient(app) as client:
        replies = [
            client.post(
                f"/api/program/runs/1/{route}",
                json=body,
                headers={"x-request-id": f"program.mismatch.{index}"},
            )
            for index, route in enumerate(("motion-stop",))
        ]
    assert [reply.status_code for reply in replies] == [200], [r.text for r in replies]
    # The body was validated, so the caller's label is kept.
    assert [request for request in execution.requests if request[0] == "recognized_stop"] == [
        ("recognized_stop", {
            "request_key": _headless_key(index + 1),
            "recognized_route": route,
            "reason": "recognized_stop_payload_invalid",
            "source_label": "operator_ui",
        })
        for index, route in enumerate(("/api/execution/stops",))
    ]
    assert [call[0] for call in runner.calls] == []


def _stale_start_stop_post(
    client: TestClient, entry: str, start: str | None
) -> httpx.Response:
    """A valid operation or group Stop on ``entry`` naming ``start``."""

    from manyforge_headless_api.control_protocol import (
        EXECUTION_COMMAND_SCHEMA,
        ControlFreshnessAuthority,
    )

    named = {} if start is None else {"application_start_id": start}
    operation_stop = {
        **named,
        "request_context": {"request_key": _CALLER_KEY, "source_label": "operator_ui"},
        "operations": [{"operation_id": 7, "expected_operation_revision": 1}],
    }
    if entry == "/api/execution/stops":
        return client.post(entry, json=operation_stop)
    if entry == "/api/program/runs/1/motion-stop":
        body = {**_caller(), "program_run_id": 1}
        body.pop("application_start_id")
        return client.post(entry, json={**body, **named})
    freshness = ControlFreshnessAuthority(
        clock_ns=lambda: 1_000_000_000, secret=b"x" * 32
    ).issue(execution_control_revision=1)
    return client.post(
        entry,
        json={
            "command_envelope": {
                "schema_version": EXECUTION_COMMAND_SCHEMA,
                "command_kind": "operation_stop",
                "source_label": "operator_ui",
                "control_session_number": None,
                "client_sequence": None,
                "freshness": freshness.model_dump(mode="json"),
                "expected_execution_control_revision": 1,
            },
            "payload": operation_stop,
        },
    )


@pytest.mark.parametrize(
    "entry",
    [
        "/api/execution/stops",
        "/api/program/runs/1/motion-stop",
        "/api/control/commands",
    ],
)
@pytest.mark.parametrize("start", [None, _OTHER_START_ID])
def test_a_stop_naming_another_or_no_start_is_stop_all_recorded_stale_start(
    entry: str, start: str | None
) -> None:
    """Never refused (OD-244): it goes as the recognized Stop of the
    operation-Stop route with the caller's formed key, and the Kernel records
    why it widened it (`stale_start`); the reply keeps its shape."""

    execution = FakeExecution()
    runner = FakeProgramRunner()
    app = create_app(
        service=_service(FakeCore(), FakeManager(), execution, program_runner=runner)
    )
    with TestClient(app) as client:
        response = _stale_start_stop_post(client, entry, start)

    assert response.status_code == 200, response.text
    assert execution.requests == [
        (
            "recognized_stop",
            {
                "request_key": _FORMED_CALLER_KEY,
                "recognized_route": "/api/execution/stops",
                "reason": "recognized_stop_start_not_current",
                "source_label": "operator_ui",
            },
        )
    ]
    reply = response.json()
    if entry == "/api/control/commands":
        assert reply["receipt"]["disposition"] == "received"
        assert reply["receipt"]["code"] == "operation_stop_received"
        assert reply["receipt"]["request_key"] == _FORMED_CALLER_KEY
        reply = reply["result"]
    assert reply["ok"] is True and reply["command"] == "recognized_stop"
    assert reply["accepted"]["requested"] == "operation"
    assert reply["accepted"]["applied"] == "stop_all"
    assert reply["accepted"]["widen_reason"] == "stale_start"
    assert runner.calls == []


@pytest.mark.parametrize(
    ("entry", "host_call"),
    [
        ("/api/execution/stops", "stop"),
        ("/api/control/commands", "stop"),
    ],
)
def test_a_stop_naming_the_current_start_is_not_widened(entry: str, host_call: str) -> None:
    execution = FakeExecution()
    app = create_app(service=_service(FakeCore(), FakeManager(), execution))
    with TestClient(app) as client:
        response = _stale_start_stop_post(client, entry, _APPLICATION_START_ID)

    assert response.status_code == 200, response.text
    ((name, request),) = execution.requests
    assert name == host_call
    assert request.request_context.request_key == _FORMED_CALLER_KEY


# Contract 1.6: the one ``A`` check of the runner-originated and preparation
# routes; 1.5: replies naming an id carry ``A`` and its display form.


def _model_attempt_body() -> dict[str, Any]:
    digest = "sha256:" + "a" * 64
    return {
        "schema_version": "manyforge.program_model_attempt.v2",
        "model_attempt_id": "80" + "00" * 6 + "01" + "00" * 5 + "01" + "0001",
        "program_run_id": 1,
        "node_instance_id": "query.1",
        "node_attempt_id": 1,
        "external_attempt_index": 1,
        "assistant_projection_digest": digest,
        "model_endpoint_alias": "selection",
        "external_resource_alias": "site_llm",
        "model_id": "model-a",
        "prompt_template_id": "select-object",
        "prompt_template_version": "v1",
        "prompt_template_digest": digest,
        "prompt_digest": digest,
        "argument_digests": {},
        "attachment_digest": None,
        "audit_policy": {
            "redact_argument_values": True,
            "store_full_prompts": False,
            "store_full_responses": False,
        },
        "prompt_text": None,
        "argument_values": None,
        "outcome": "timeout",
        "error_code": "model_timeout",
        "error_message": "deadline reached",
        "response_digest": None,
        "validated_output_digest": None,
        "model_version": "",
        "occurred_at_ns": 123,
        "occurred_at_utc_ns": 456,
        "latency_ms": 30_000.0,
        "usage": None,
        "response_value": None,
    }


def _activation_preparation_body() -> dict[str, Any]:
    return {
        "request_key": "a7" * 16,
        "scenario_id": "scenario_a",
        "project_path": "/projects/scenario_a.scenario",
        "source_document_digest": "sha256:" + "6" * 64,
        "captured_input_digest": "sha256:" + "8" * 64,
        "deployment": {"api_version": "manyforge.deployment.v1"},
        "model_source_closure": {
            "schema_version": "manyforge.activation_model_source_closure.v1",
            "components": [],
        },
        "scene_mesh_closure": {
            "schema_version": "manyforge.activation_scene_mesh_closure.v1",
            "meshes": [],
        },
        "program": {"api_version": "manyforge.program.v5"},
        "expected_admission_generation": _ADMISSION_GENERATION,
    }


@pytest.mark.parametrize(
    ("path", "body"),
    [
        ("/api/program/model-attempts", _model_attempt_body),
        ("/api/activation-preparations", _activation_preparation_body),
    ],
)
@pytest.mark.parametrize(
    ("start", "code", "status"),
    [
        (None, "start_identity_required", 400),
        (_OTHER_START_ID, "stale_application_start_id", 409),
    ],
)
def test_runner_and_preparation_routes_check_the_application_start(
    path: str, body, start: str | None, code: str, status: int
) -> None:
    core = FakeCore()
    preparer = FakeActivationPreparer()
    service = _service(core, FakeManager(), activation_preparer=preparer)
    client = TestClient(create_app(service=service))
    payload = body()
    if start is not None:
        payload["application_start_id"] = start
    with client:
        response = client.post(path, json=payload)
        accepted = client.post(
            path, json={**body(), "application_start_id": _APPLICATION_START_ID}
        )

    assert response.status_code == status, response.text
    assert response.json()["detail"]["code"] == code
    assert accepted.status_code == 200, accepted.text
    if path == "/api/activation-preparations":
        # Answered at acceptance (OD-214): the preparation ends after.
        _preparation_ended(service, accepted.json()["command"]["request_key"])
    # Only the request naming this start reached its owner.
    assert len(core.model_attempts) + len(preparer.calls) == 1


def test_execution_stop_reply_carries_the_start_and_its_display() -> None:
    class StopExecution(FakeExecution):
        def stop(
            self, request: object, *, trusted_principal_id: str | None
        ) -> dict[str, Any]:
            super().stop(request, trusted_principal_id=trusted_principal_id)
            return {
                "ok": True,
                "command": "stop",
                "accepted": {"request_key": "c0" + "b3" * 15, "event_id": 12},
            }

    execution = StopExecution()
    app = create_app(service=_service(FakeCore(), FakeManager(), execution))
    body = {
        "application_start_id": _APPLICATION_START_ID,
        "request_context": {"request_key": "b3" * 16, "source_label": "operator_ui"},
        "operations": [
            {
                "operation_id": 7,
                "expected_operation_revision": 1,
            }
        ],
        "reason": None,
    }
    with TestClient(app) as client:
        response = client.post("/api/execution/stops", json=body)

    assert response.status_code == 200, response.text
    reply = response.json()
    assert reply["accepted"]["event_id"] == 12
    assert reply["application_start_id"] == _APPLICATION_START_ID
    assert reply["display"] == "3f9a/stop12"
    # The Kernel receives the key formed from the client's (class 3).
    assert execution.requests[0][1].request_context.request_key == "c0" + "b3" * 15


def test_history_discovery_lists_starts_and_one_starts_runs() -> None:
    client, core, _manager = _client()
    calls: list[dict[str, Any]] = []

    def history_discovery(**kwargs: Any) -> dict[str, Any]:
        calls.append(kwargs)
        return {
            "schema_version": "manyforge.historian_discovery.v1",
            "kind": kwargs["kind"],
            "values": [],
            "truncated": False,
            "next_after": None,
        }

    core.history_discovery = history_discovery  # type: ignore[method-assign]
    with client:
        starts = client.get(
            "/api/execution/history/discovery",
            params={"kind": "application_start_id", "after": _OTHER_START_ID, "limit": 4},
        )
        runs = client.get(
            "/api/execution/history/discovery",
            params={"kind": "program_run_id", "application_start_id": _OTHER_START_ID},
        )
        too_many = client.get(
            "/api/execution/history/discovery", params={"kind": "application_start_id", "limit": 33}
        )
    assert starts.status_code == 200, starts.text
    assert runs.status_code == 200, runs.text
    assert calls == [
        {"kind": "application_start_id", "after": _OTHER_START_ID, "limit": 4, "application_start_id": None},
        {"kind": "program_run_id", "after": "", "limit": 32, "application_start_id": _OTHER_START_ID},
    ]
    assert too_many.status_code == 422


def test_history_start_is_a_filter_and_numbers_default_to_the_current_start() -> None:
    client, core, _manager = _client()
    calls: list[dict[str, Any]] = []

    def history(**kwargs: Any) -> dict[str, Any]:
        calls.append(kwargs)
        return {
            "schema_version": "manyforge.historian_summary_page.v3",
            "events": [],
            "next_before_sequence": None,
            "truncated": False,
        }

    core.history = history  # type: ignore[method-assign]
    with client:
        accepted = [
            client.get(
                "/api/execution/history",
                params={"operation_id": "3f9a/op7", "application_start_id": _APPLICATION_START_ID},
            ),
            # The copy form carries ``A`` in full: no separate parameter needed.
            client.get("/api/execution/history", params={"operation_id": f"{_APPLICATION_START_ID}/op7"}),
            # A bare number means the current start (the store binds it).
            client.get("/api/execution/history", params={"operation_id": "7"}),
            # An earlier start by number, by its copy form and as a whole.
            client.get(
                "/api/execution/history",
                params={"operation_id": "7", "application_start_id": _OTHER_START_ID},
            ),
            client.get("/api/execution/history", params={"operation_id": f"{_OTHER_START_ID}/op7"}),
            client.get("/api/execution/history", params={"application_start_id": _OTHER_START_ID}),
            client.get("/api/execution/history", params={"limit": 3}),
        ]
        prefix_not_named = client.get("/api/execution/history", params={"operation_id": "0bad/op7"})
        prefix_of_another = client.get(
            "/api/execution/history",
            params={"operation_id": "0bad/op7", "application_start_id": _APPLICATION_START_ID},
        )
        two_starts = client.get(
            "/api/execution/history",
            params={"operation_id": f"{_OTHER_START_ID}/op7", "application_start_id": _APPLICATION_START_ID},
        )
        malformed_start = client.get("/api/execution/history", params={"application_start_id": "3F9A"})
        wrong_kind = client.get(
            "/api/execution/history",
            params={"operation_id": "3f9a/stop7", "application_start_id": _APPLICATION_START_ID},
        )
        # The removed filter name follows the rule for unknown parameters.
        removed = client.get("/api/execution/history", params={"source_owner_epoch": _APPLICATION_START_ID})

    for response in accepted:
        assert response.status_code == 200, response.text
    assert [(call["correlations"], call["application_start_id"]) for call in calls] == [
        ({"operation_id": "7"}, _APPLICATION_START_ID),
        ({"operation_id": "7"}, _APPLICATION_START_ID),
        ({"operation_id": "7"}, None),
        ({"operation_id": "7"}, _OTHER_START_ID),
        ({"operation_id": "7"}, _OTHER_START_ID),
        ({}, _OTHER_START_ID),
        ({}, None),
    ]
    assert prefix_not_named.status_code == 400
    assert prefix_not_named.json()["detail"]["code"] == "historian_query_invalid"
    for response in (prefix_of_another, two_starts, malformed_start, wrong_kind):
        assert response.status_code == 422, response.text
    assert removed.status_code == 422
    assert removed.json()["detail"]["code"] == "invalid_request"
    assert removed.json()["detail"]["details"] == {"query.source_owner_epoch": "extra_forbidden"}


@pytest.mark.parametrize("route,kind", [
    ("/api/execution/stop-all", "stop_all"),
    ("/api/execution/halt", "halt"),
])
def test_stop_all_and_halt_routes_reach_the_kernel_with_no_program(
    route: str, kind: str
) -> None:
    """Stop all and Halt name no run and need no ``A``: they act with no
    Program loaded and never through the Program runner."""

    execution = FakeExecution()
    runner = FakeProgramRunner()
    app = create_app(
        service=_service(FakeCore(), FakeManager(), execution, program_runner=runner)
    )
    with TestClient(app) as client:
        response = client.post(
            route,
            json={"request_context": {"request_key": "b4" * 16, "source_label": "operator_ui"}},
        )
    assert response.status_code == 200, response.text
    reply = response.json()
    assert reply["command"] == kind
    assert reply["display"].endswith(f"/stop{reply['accepted']['event_id']}")
    ((called, request),) = [row for row in execution.requests if row[0] == kind]
    assert request.request_context.request_key == "c0" + "b4" * 15
    assert [call[0] for call in runner.calls] == []


def test_a_control_command_is_aged_at_composers_forwarded_receipt_time() -> None:
    """OD-240: the freshness age ends at Composer's receipt (its header)."""

    import base64

    from manyforge_headless_api.control_protocol import (
        CONTROL_FRESHNESS_VALID_FOR_NS,
        CONTROL_RECEIVED_MONOTONIC_NS_HEADER,
        EXECUTION_COMMAND_SCHEMA,
    )

    class Runner(FakeProgramRunner):
        def cycle_status(self, *, before_command: bool = False) -> dict[str, Any]:
            status = super().cycle_status(before_command=before_command)
            status["allowed_commands"].sort(key=lambda row: row["command_kind"])
            return status

    app = create_app(
        service=_service(
            FakeCore(), FakeManager(), FakeExecution(), program_runner=Runner()
        )
    )
    with TestClient(app) as client:
        freshness = client.get("/api/control/state").json()["freshness"]
        issued_at_ns = int.from_bytes(
            base64.urlsafe_b64decode(freshness["context_id"] + "===")[:8], "big"
        )
        response = client.post(
            "/api/control/commands",
            headers={
                CONTROL_RECEIVED_MONOTONIC_NS_HEADER: str(
                    issued_at_ns + CONTROL_FRESHNESS_VALID_FOR_NS + 1
                )
            },
            json={
                "command_envelope": {
                    "schema_version": EXECUTION_COMMAND_SCHEMA,
                    "command_kind": "program_run",
                    "source_label": "operator_ui",
                    "control_session_number": None,
                    "client_sequence": None,
                    "freshness": freshness,
                    "expected_execution_control_revision": freshness[
                        "execution_control_revision"
                    ],
                },
                "payload": _caller(),
            },
        )
    assert response.status_code == 409, response.text
    assert response.json()["detail"]["code"] == "control_freshness_expired"
    assert response.json()["detail"]["details"] == {
        "elapsed_ns": CONTROL_FRESHNESS_VALID_FOR_NS + 1,
        "valid_for_ns": CONTROL_FRESHNESS_VALID_FOR_NS,
    }


def test_applied_read_takes_frame_facts_from_the_managers_current_publication() -> None:
    # OD-640: a repeat Apply with identical frame-fact identities, and no
    # Headless refresh in between: the facts are the Manager's read of its
    # current publication, never a capture Headless kept from the first.
    identities = {
        "graph_revision": "sha256:" + "1" * 64,
        "program_binding_id": "sha256:" + "2" * 64,
        "program_revision": "sha256:" + "3" * 64,
        "record_digest": "sha256:" + "4" * 64,
        "retained_bundle_id": "sha256:" + "5" * 64,
    }

    class Manager:
        publication = "first"

        def run_start_read(
            self, kind: str, members: dict[str, Any] | None = None
        ) -> dict[str, Any]:
            if kind == "applied_selection":
                return {
                    "program": None,
                    "program_binding": None,
                    "program_frame_facts": {"identities": dict(identities)},
                }
            assert kind == "program_frame_facts"
            assert members == identities
            if self.publication == "second":
                raise HeadlessApiError(
                    "node_environment_projection_invalid", "damaged at the second publication"
                )
            return {"captured_by": self.publication}

    manager = Manager()
    service = type("Service", (), {})()
    service.manager = manager
    service.core = None
    first = HeadlessService._applied_read(service, "applied_selection")
    assert first["program_frame_facts"] == {"captured_by": "first"}
    manager.publication = "second"
    with pytest.raises(HeadlessApiError) as refused:
        HeadlessService._applied_read(service, "applied_selection")
    assert refused.value.code == "node_environment_projection_invalid"
