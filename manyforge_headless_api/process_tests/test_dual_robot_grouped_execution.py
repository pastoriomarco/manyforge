"""Process qualification for one native two-robot cell."""

from __future__ import annotations

from contextlib import contextmanager
from concurrent.futures import ThreadPoolExecutor
from copy import deepcopy
import json
import signal
import os
import shutil
import sys
from tempfile import TemporaryDirectory
import time
import threading
import uuid
from pathlib import Path
from typing import Any, Callable, Iterator

import httpx
import pytest

from manyforge_headless_api.client import HeadlessClientError, HeadlessHttpClient
from manyforge_headless_api.component_model import enable_all_targets, owner_ids
from manyforge_headless_api.process_tests.host_probe import HostProbe
from manyforge_headless_api.models import OperationIntentRequest, TargetObservationQuery
from manyforge_headless_api.process_tests.test_process_stack import (
    keep_failure_evidence,
    ProcessStack,
    _apply_command,
    _composer_fence,
    _composer_snapshot_stream,
    _matching_composer_snapshot,
    _read_only_tree,
    _request_key,
    _required_path,
    _runner_command_end,
    _runner_command_succeeded,
    _started_run,
)


# The examples' model sources live in the repository (manyforge_example_models),
# an allowed folder under the project path rule (OD-335).
REPOSITORY_ROOT = Path(__file__).resolve().parents[2]
CELL_ID = "dual_robot_wall_cell"
ADMISSION_FILENAME = f"canonical-empty-admission.{CELL_ID}.json"
GROUPED_SCENARIO = "mock_dual_arm_shared_group"
ISOLATION_SCENARIO = "mock_dual_arm_separate_groups"
# Orin (4 CPUs) measured Load max: 28.438s; 60s is >2x for this test only,
# not a product deadline. Load answers at acceptance (OD-214): this bounds the
# request and, separately, following its row to its end.
LOAD_HTTP_TIMEOUT_SECONDS = 60.0
# Near the wall the UR5e start keeps about 9 cm of clearance, while its
# Program goal reaches about 6 cm through the wall.
MOVED_UR5E_ROOT_POSITION_M = [-0.2, 0.68, 0.0]
# With the wall removed, these two goals put both wrists at the same point
# of the cell, about (0.00, 0.42, 0.40) m: link centre lines 3 mm apart.
# Each goal is 0.4 m or more from the other robot's all-zero pose and from
# its initial pose.
PEER_CLASH_UR5E_GOAL_RAD = [-1.75, -1.34, 1.52, -1.63, -1.85, 0.0]
PEER_CLASH_LITE6_GOAL_RAD = [1.57, 0.61, 1.83, 0.0, 0.0, 0.0]
# The gripper component mounted on each arm (its own Mock launch).
MOUNTED_GRIPPER = {"lite6_robot": "lite_gripper", "ur5e_robot": "robotiq_2f_85"}


def _application_start_id(client: HeadlessHttpClient) -> str:
    """This start's ``A`` as the control projection names it (contract 1.6)."""

    return client.request("GET", "/api/control/state")["application_start_id"]


@contextmanager
def _dual_robot_stack() -> Iterator[ProcessStack]:
    # POSIX socket paths are bounded. Keep this process fixture's private root
    # short regardless of pytest's descriptive test-directory names.
    with TemporaryDirectory(prefix="mf-dual-robot-") as temporary_root:
        root = Path(temporary_root)
        source = _required_path("MANYFORGE_DUAL_ROBOT_CELL_BOOTSTRAP_ROOT")
        examples = _required_path("MANYFORGE_EXAMPLE_SCENARIO_ROOT")
        bootstrap = root / "cell-bootstrap"
        shutil.copytree(source, bootstrap)
        stack_root = root / "stack"
        stack_root.mkdir()
        with _read_only_tree(bootstrap):
            stack = ProcessStack(
                stack_root,
                package_root=bootstrap,
                cell_id=CELL_ID,
                composer_fs_roots=(examples, stack_root),
                freshness_milliseconds=120_000,
                enable_program_runner=True,
            )
            try:
                stack.prepare_native_package(ADMISSION_FILENAME, ros2_control=True)
                stack.start_manager()
                stack.start_program_runner()
                stack.start_api()
                stack.wait_manager_source()
                stack.wait_program_runner()
                stack.wait_authoring_admission(expected_allowed=True)
                stack.start_composer()
                stack.wait_composer()
                yield stack
            except BaseException:
                stack.log.flush()
                keep_failure_evidence(root)
                log_path = stack_root / "process-stack.log"
                if log_path.is_file():
                    print(
                        "\n--- dual-robot process log ---\n"
                        + log_path.read_text(encoding="utf-8", errors="replace"),
                        file=sys.stderr,
                    )
                raise
            finally:
                stack.close()


@contextmanager
def _load_request_client(
    base_url: str,
    *,
    transport: httpx.BaseTransport | None = None,
) -> Iterator[HeadlessHttpClient]:
    """Use the measured Load deadline for one request through the bounded client."""
    with httpx.Client(
        base_url=base_url,
        timeout=httpx.Timeout(LOAD_HTTP_TIMEOUT_SECONDS),
        transport=transport,
    ) as http_client:
        with HeadlessHttpClient(
            base_url,
            timeout_seconds=30.0,
            client=http_client,
        ) as headless:
            yield headless


def test_load_request_client_uses_injected_timeout_and_standard_http_mapping() -> None:
    # MockTransport returns immediately, so no real 60-second wait is involved.
    observed_timeouts: list[dict[str, float]] = []
    # Load answers at acceptance with its row (OD-214).
    accepted = {
        "schema_version": "manyforge.apply_command_reply.v1",
        "command": {
            "kind": "scenario_load",
            "request_key": "0" * 31 + "1",
            "step": None,
            "accepted_at_ns": "1",
            "end": None,
            "step_source": None,
        },
    }
    refusal = {
        "detail": {
            "code": "stale_generation",
            "message": "Load fence is stale",
            "details": {"generation": 7},
            "producer": "composer",
        }
    }

    def respond(request: httpx.Request) -> httpx.Response:
        observed_timeouts.append(request.extensions["timeout"])
        if request.url.path == "/api/load-refusal":
            return httpx.Response(409, json=refusal)
        return httpx.Response(200, json=accepted)

    http_transport = httpx.MockTransport(respond)
    with _load_request_client(
        "http://composer.test",
        transport=http_transport,
    ) as composer:
        injected_client = composer._client
        assert composer._timeout_seconds == 30.0
        assert composer.request(
            "POST", "/api/scenario/load", body={"path": "/fixture.scenario"}
        ) == accepted
        with pytest.raises(HeadlessClientError) as raised:
            composer.request("POST", "/api/load-refusal", body={})

    expected_timeout = {
        key: LOAD_HTTP_TIMEOUT_SECONDS
        for key in ("connect", "read", "write", "pool")
    }
    assert observed_timeouts == [expected_timeout, expected_timeout]
    assert injected_client.is_closed
    assert raised.value.code == "stale_generation"
    assert raised.value.status_code == 409
    assert raised.value.details == {"generation": 7}
    assert raised.value.producer == "composer"
    assert raised.value.response == refusal


def _applied_activation_order(stack: ProcessStack) -> list[str]:
    """The Applied components in cell order, as `GET /api/components` lists them."""
    with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
        applied = headless.program_applied_status()
        assert applied["origin"]["kind"] == "scenario", applied
        component_ids = [row["component_id"] for row in headless.components()]
        assert component_ids, applied
        return component_ids


def _component_states(headless: HeadlessHttpClient) -> dict[str, dict[str, Any]]:
    return {row["component_id"]: row for row in headless.components()}


def _wait_lifecycle(
    stack: ProcessStack, component_ids: list[str], lifecycle: str,
    timeout_seconds: float = 60.0,
) -> None:
    with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
        deadline = time.monotonic() + timeout_seconds
        while True:
            states = _component_states(headless)
            if all(states.get(cid, {}).get("lifecycle") == lifecycle
                   and "action" not in states[cid] for cid in component_ids):
                return
            if time.monotonic() >= deadline:
                raise AssertionError(
                    f"components did not become {lifecycle} within "
                    f"{timeout_seconds:.0f} s: {states!r}"
                )
            time.sleep(0.1)


def _activate_loaded_components(stack: ProcessStack) -> list[str]:
    """Prepare (where needed) and Enable every Applied component (V2-6)."""
    component_ids = _applied_activation_order(stack)
    with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
        states = _component_states(headless)
        unprepared = [cid for cid in component_ids
                      if states[cid]["lifecycle"] == "not_prepared"]
        if unprepared:
            headless.component_actions("prepare", unprepared)
    _wait_lifecycle(stack, [cid for cid in component_ids if cid in unprepared], "prepared")
    with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
        headless.component_actions(
            "enable", enable_all_targets(headless.components()))
    _wait_components_reached_requested_target(stack, component_ids)
    return component_ids


def _disable_for_reload(stack: ProcessStack, component_id: str) -> None:
    with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
        assert _component_states(headless)[component_id]["lifecycle"] == "enabled"
        headless.component_action(component_id, "disable")
    _wait_lifecycle(stack, [component_id], "prepared")


def _wait_components_reached_requested_target(
    stack: ProcessStack, component_ids: list[str], timeout_seconds: float = 60.0
) -> None:
    """Every activated component is enabled; a robot controller owner has no Enable
    and is ready when prepared."""
    with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
        owners = owner_ids(headless.components())
    _wait_lifecycle(stack, [cid for cid in component_ids if cid in owners],
                    "prepared", timeout_seconds)
    _wait_lifecycle(stack, [cid for cid in component_ids if cid not in owners],
                    "enabled", timeout_seconds)


def observe_applied_activation_projection(
    headless: HeadlessHttpClient,
    composer: HeadlessHttpClient,
    status: dict[str, Any],
    scenario_id: str,
    *,
    predecessor: dict[str, Any] | None = None,
    timeout_seconds: float = 30.0,
    monotonic: Callable[[], float] = time.monotonic,
    sleep: Callable[[float], None] = time.sleep,
    on_observation: Callable[[dict[str, Any]], None] | None = None,
) -> dict[str, Any]:
    """Read the accepted Apply's exact projection before any activation effect."""
    assert status["state"] == "succeeded" and status["ok"] is True, status
    expected = status["candidate_projection_revision"]
    request_key = status["request_key"]
    start = _application_start_id(headless)
    apply_identity = (status["apply_id"], status["apply_generation"])
    deployment_revision = status["prepared_activation"]["deployment_revision"]
    program_binding_id = status["prepared_activation"]["program_binding_id"]
    prior_publication, prior_selected, prior_program = None, None, None
    if predecessor is not None:
        prior_source = predecessor["source"]
        assert (prior_source["available"] is True and prior_source["freshness"] == "fresh"
                and prior_source["known_gaps"] == []), predecessor
        prior_publication = predecessor["publication"]
        prior_selected = predecessor["managerApplied"]
        prior_program = predecessor["applied_status"]
        prior_order = prior_selected["activationOrder"]
        assert prior_publication is not None, predecessor
        assert prior_publication.get("transaction", {}).get("kind") in {"bootstrap", "named_apply"}, predecessor
        if prior_publication is not None and prior_publication["transaction"]["kind"] == "named_apply":
            prior_apply = predecessor["apply_status"]
            transaction = prior_publication["transaction"]
            assert (prior_apply["apply_id"], prior_apply["apply_generation"]) == (
                transaction["apply_id"], transaction["apply_generation"]
            ), predecessor
            assert prior_apply["state"] == "succeeded" and prior_apply["ok"] is True, predecessor
            assert prior_apply["candidate_projection_revision"] == prior_publication["projection_revision"], predecessor
            assert prior_program is not None, predecessor
            for field in ("deployment_revision", "program_binding_id"):
                assert prior_apply["prepared_activation"][field] == prior_program[field], predecessor
        if prior_publication is not None and prior_publication["transaction"]["kind"] == "named_apply":
            assert prior_order is not None and prior_program is not None, predecessor
            prior_revision = prior_publication["projection_revision"]
            assert prior_order["retainedBundleId"] == prior_revision["retained_bundle_id"], predecessor
            assert prior_order["graphRevision"] == prior_revision["graph_revision"], predecessor
        else:
            assert prior_program is None, predecessor
            assert prior_selected == {"scenarioId": None, "deploymentRevision": None,
                                      "activationOrder": None}, predecessor
        if prior_program is not None:
            assert prior_program["origin"]["kind"] == "scenario", predecessor
            assert prior_selected["scenarioId"] == prior_program["origin"]["scenario_id"], predecessor
            assert prior_selected["deploymentRevision"] == prior_program["deployment_revision"], predecessor
            assert prior_order["retainedBundleId"] == prior_program["retained_bundle_id"], predecessor
            assert prior_order["graphRevision"] == prior_program["graph_revision"], predecessor
    deadline = monotonic() + timeout_seconds
    while True:
        current = headless.manager_apply_status(*apply_identity, application_start_id=start)
        assert (current["apply_id"], current["apply_generation"]) == apply_identity, current
        assert current["state"] == "succeeded" and current["ok"] is True, current
        assert current["candidate_projection_revision"] == expected, current
        assert current["request_key"] == request_key, current
        assert current["prepared_activation"] == status["prepared_activation"], current
        manager = headless.manager_status()
        source, payload = manager["source"], manager["status"]
        publication = payload["active"].get("publication")
        publication_is_prior = publication is not None and publication == prior_publication
        if publication is not None and not publication_is_prior:
            assert publication.get("transaction", {}).get("kind") == "named_apply", publication
            transaction = publication["transaction"]
            assert (transaction["apply_id"], transaction["apply_generation"]) == apply_identity, publication
            assert publication["projection_revision"] == expected, publication
        selected = composer.request("GET", "/api/deployment/workspace")["managerApplied"]
        order = selected["activationOrder"]
        selection_is_candidate = (
            order is not None and selected["scenarioId"] == scenario_id
            and selected["deploymentRevision"] == deployment_revision
            and order["retainedBundleId"] == expected["retained_bundle_id"]
            and order["graphRevision"] == expected["graph_revision"]
        )
        selection_is_prior = (predecessor is not None and selected == prior_selected
                              and not selection_is_candidate)
        if order is None and not selection_is_prior:
            absent = selected == {"scenarioId": None, "deploymentRevision": None,
                                  "activationOrder": None}
            assert absent or (selected["scenarioId"] == scenario_id
                              and selected["deploymentRevision"] == deployment_revision), selected
        if order is not None and not selection_is_prior:
            assert selected["scenarioId"] == scenario_id, selected
            assert selected["deploymentRevision"] == deployment_revision, selected
            assert order["retainedBundleId"] == expected["retained_bundle_id"], order
            assert order["graphRevision"] == expected["graph_revision"], order
        applied, applied_error = None, None
        try:
            applied = headless.program_applied_status()
        except HeadlessClientError as error:
            if error.code not in {"program_applied_selection_not_active", "program_applied_selection_not_found"}:
                raise
            applied_error = {"code": error.code, "response": error.response}
        program_is_candidate = (
            applied is not None and applied["origin"]["kind"] == "scenario"
            and applied["origin"]["scenario_id"] == scenario_id
            and applied["deployment_revision"] == deployment_revision
            and applied["retained_bundle_id"] == expected["retained_bundle_id"]
            and applied["graph_revision"] == expected["graph_revision"]
            and applied["program_binding_id"] == program_binding_id
        )
        program_is_prior = (applied is not None and applied == prior_program
                            and not program_is_candidate)
        if applied is not None and not program_is_prior:
            assert applied["origin"]["kind"] == "scenario", applied
            assert applied["origin"]["scenario_id"] == scenario_id, applied
            assert applied["deployment_revision"] == deployment_revision, applied
            assert applied["retained_bundle_id"] == expected["retained_bundle_id"], applied
            assert applied["graph_revision"] == expected["graph_revision"], applied
            assert applied["program_binding_id"] == program_binding_id, applied
        observation = {
            "apply_id": apply_identity[0], "apply_generation": apply_identity[1],
            "candidate": expected, "manager_source": source,
            "manager_ready": payload.get("manager_ready"),
            "runtime_converged": payload.get("runtime", {}).get("converged"),
            "active_publication": publication, "managerApplied": selected,
            "applied_status": applied, "applied_error": applied_error,
        }
        if on_observation is not None:
            on_observation(observation)
        if (order is not None and applied is not None and publication is not None
                and not selection_is_prior and not program_is_prior and not publication_is_prior):
            transaction = publication["transaction"]
            assert transaction["kind"] == "named_apply", publication
            assert (transaction["apply_id"], transaction["apply_generation"]) == apply_identity, publication
            assert publication["projection_revision"] == expected, publication
            if (source["available"] is True and source["freshness"] == "fresh"
                    and source["known_gaps"] == [] and payload["manager_ready"] is True
                    and payload["runtime"]["converged"] is True):
                return observation
        assert monotonic() < deadline, f"Applied activation projection did not settle: {observation!r}"
        sleep(0.02)


def _load_document(stack: ProcessStack, path: str) -> dict[str, Any]:
    """One Load (OD-214: answered at acceptance), its row followed to its end
    within the measured Load deadline."""

    with _load_request_client(stack.composer_url) as loader:
        return _apply_command(
            loader, "/api/scenario/load", {"path": path},
            timeout_seconds=LOAD_HTTP_TIMEOUT_SECONDS,
        )


def _loaded_document_path(composer: HeadlessHttpClient) -> str:
    return composer.request("GET", "/api/authoring/workspace")["project"]["document_path"]


def _load_scenario(
    stack: ProcessStack,
    scenario_id: str,
    *,
    scenario_path: Path | None = None,
    on_configuration_applied: Callable[[dict[str, Any]], None] | None = None,
) -> tuple[dict[str, Any], str]:
    with HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as composer:
        scenarios = composer.request("GET", "/api/scenario-documents")
        rows = {row["scenario_id"]: row for row in scenarios["entries"]}
        ids = set(rows)
        assert {GROUPED_SCENARIO, ISOLATION_SCENARIO} <= ids
        path = str(scenario_path) if scenario_path is not None else rows[scenario_id]["path"]
        with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as previous:
            previous_manager = previous.manager_status()
            previous_publication = previous_manager["status"]["active"].get("publication")
            previous_apply = None
            if (previous_publication is not None
                    and previous_publication["transaction"]["kind"] == "named_apply"):
                transaction = previous_publication["transaction"]
                previous_apply = previous.manager_apply_status(
                    transaction["apply_id"], transaction["apply_generation"],
                    application_start_id=stack.application_start_id,
                )
            try:
                previous_program = previous.program_applied_status()
            except HeadlessClientError as error:
                if error.code not in {"program_applied_selection_not_active", "program_applied_selection_not_found"}:
                    raise
                previous_program = None
        predecessor = deepcopy({
            "source": previous_manager["source"],
            "publication": previous_publication,
            "apply_status": previous_apply,
            "managerApplied": composer.request("GET", "/api/deployment/workspace")["managerApplied"],
            "applied_status": previous_program,
        })
        # Load's row is followed to the end of the whole Apply; components
        # end prepared.
        loaded = _load_document(stack, path)
        assert loaded["end"]["outcome"] == "succeeded", f"{scenario_id}: Load failed: {loaded!r}"
        # The loaded document's path, as the Load once replied it.
        assert _loaded_document_path(composer) == str(Path(path).resolve()), loaded
        with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
            transaction = headless.manager_status()["status"]["active"]["publication"]["transaction"]
            assert transaction["kind"] == "named_apply", transaction
            status = headless.manager_apply_status(
                transaction["apply_id"], transaction["apply_generation"],
                application_start_id=stack.application_start_id,
            )
            observe_applied_activation_projection(
                headless, composer, status, scenario_id, predecessor=predecessor,
            )
            if on_configuration_applied is not None:
                on_configuration_applied(status)
        component_ids = _activate_loaded_components(stack)
        _wait_components_reached_requested_target(stack, component_ids)
        stack.wait_authoring_admission(expected_allowed=True)
        applied = composer.program_applied()
        assert applied["scenario_id"] == scenario_id
        return (
            applied,
            applied["source_document_digest"],
        )


def _save_and_reopen_current_scenario(
    stack: ProcessStack, scenario_id: str
) -> dict[str, Any]:
    directory = stack.root / "saved-scenarios"
    directory.mkdir()
    target = directory / f"{scenario_id}.scenario"
    with (
        _composer_snapshot_stream(stack, client_id=f"dual-robot-save-{scenario_id}") as snapshots,
        HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as composer,
        HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless,
    ):
        manager_before = composer.manager_status()["status"]["active"]
        applied_before = composer.program_applied()
        components_before = {
            component_id: _component_states(headless)[component_id]
            for component_id in ("lite6_robot", "ur5e_robot")
        }
        save_identity = uuid.uuid4().hex
        saved: dict[str, Any] | None = None
        for attempt in range(8):
            draft = composer.request("GET", "/api/program/draft")
            snapshot = _matching_composer_snapshot(snapshots, draft)
            deployment = composer.request("GET", "/api/deployment/workspace")
            try:
                saved = composer.request(
                    "POST",
                    "/api/scenario-documents/save",
                    body={
                        **_composer_fence(
                            snapshot,
                            application_start_id=stack.application_start_id,
                            request_id=(
                                f"dual-robot.{scenario_id}.save.{save_identity}.{attempt}"
                            ),
                        ),
                        "deploymentDraftId": deployment["draft"]["id"],
                        "expectedDeploymentDraftRevision": deployment["draft"][
                            "revision"
                        ],
                        "directory": str(directory),
                        "name": scenario_id,
                        "description": "Native Save/Load qualification copy",
                        "confirmOverwrite": False,
                    },
                )
                break
            except HeadlessClientError as error:
                # These exact admission refusals occur before the Save claim or
                # filesystem write. Refresh the coherent snapshot and retry;
                # never retry an ambiguous or effectful outcome.
                if error.code not in {"authoring_not_ready", "stale_generation"} or attempt == 7:
                    raise
        assert saved is not None
        assert saved["status"] == "saved"
        # Save records "ready" exactly when the saved content is what is
        # Applied (both Drafts match their Applied counterparts), "unknown"
        # otherwise (routes_scenario_documents.py "Ready only when the saved
        # content is exactly what is Applied"). Nothing was edited since Load.
        assert saved["last_known_status"] == "ready"
        assert saved["path"] == str(target.resolve())
        # Save only persists content. Reload configures the same logical Scenario;
        # unchanged Active owners must remain untouched.
        assert composer.manager_status()["status"]["active"] == manager_before
        index = composer.request(
            "GET",
            "/api/scenario-documents",
            params=(("directory", str(directory)),),
        )
        saved_rows = [
            row for row in index["entries"] if row["source_kind"] == "saved"
        ]
        assert len(saved_rows) == 1
        assert saved_rows[0]["path"] == str(target.resolve())

        reopened = _load_document(stack, str(target))
        assert reopened["end"]["outcome"] == "succeeded", reopened
        assert _loaded_document_path(composer) == str(target.resolve())
        # Load closes first: the unchanged cell is retained and
        # its components end prepared; Enable stays the operator's action.
        manager_after = composer.manager_status()["status"]["active"]
        for key in ("retained_bundle_id", "graph_revision", "cell_graph"):
            assert manager_after[key] == manager_before[key]
        for component_id in components_before:
            after = _component_states(headless)[component_id]
            assert after["lifecycle"] == "prepared", (component_id, after)
        _activate_loaded_components(stack)
        stack.wait_authoring_admission(expected_allowed=True)
        applied = composer.program_applied()
        assert applied["scenario_id"] == scenario_id
        for key in ("program_revision", "program_binding_id"):
            assert applied[key] == applied_before[key]
        return applied


def _start_run(
    stack: ProcessStack,
    *,
    scenario_id: str,
    source_document_digest: str,
    applied: dict[str, Any],
) -> dict[str, Any]:
    """Execute: the started run, read from the cycle status once the
    command's row ended ``succeeded`` (OD-214)."""

    retried = {
        "authoring_not_ready",
        "program_node_availability_stale",
        "stale_generation",
    }
    with HeadlessHttpClient(stack.composer_url, timeout_seconds=20.0) as composer:
        draft = composer.request("GET", "/api/program/draft")["program"]
        # One Scenario may be run several times in a test (e.g. after a
        # Program-only reload); each attempt is its own request with its own
        # key (a reused key with a different payload is request_id_conflict).
        # The same refusals may come before acceptance (HTTP) or as the row's end.
        for attempt in range(8):
            try:
                stack.wait_authoring_admission(expected_allowed=True)
                reply = composer.program_run_start(
                    {
                        "request_key": _request_key(),
                        "source_label": "dual_robot_grouped_process_test",
                        "scenario_id": scenario_id,
                        "source_document_digest": source_document_digest,
                        "expected_applied_record_digest": applied["source"][
                            "record_digest"
                        ],
                        "draft_program_revision": draft["program_revision"],
                    }
                )
            except HeadlessClientError as error:
                if error.code not in retried or attempt == 7:
                    raise
                continue
            row, cycle = _runner_command_end(composer, reply, timeout_seconds=20.0)
            # CommandEndDTO: the refusal is the end's typed `error`.
            if (row["end"].get("error") or {}).get("code") in retried and attempt < 7:
                continue
            return _started_run(row, cycle)
        raise AssertionError("unreachable")


def _native_events(stack: ProcessStack) -> list[dict[str, Any]]:
    native = HostProbe(stack.execution_run_root, timeout_seconds=2.0)
    result: list[dict[str, Any]] = []
    after = 0
    while True:
        page = native.events(after, limit=16)
        result.extend(page["events"])
        if not page["has_more"]:
            return result
        after = page["next_after_sequence"]


def _native_events_when(
    stack: ProcessStack, ready: Callable[[list[dict[str, Any]]], bool]
) -> list[dict[str, Any]]:
    """The journal writer writes rows shortly after the actions: read until
    `ready` holds or the bound passes, and return the last read."""
    deadline = time.monotonic() + 5.0
    events = _native_events(stack)
    while not ready(events) and time.monotonic() < deadline:
        time.sleep(0.01)
        events = _native_events(stack)
    return events


def _start_motion(
    client: HeadlessHttpClient,
    started: dict[str, Any],
    *,
    request_id: str,
) -> dict[str, Any]:
    """``request_id`` labels the call site; the request carries a fresh key."""

    del request_id
    program_run_id = started["capture"]["program_run_id"]
    deadline = time.monotonic() + 5.0
    while True:
        cycle = client.program_cycle_status()
        controls = cycle.get("runtime_controls")
        selections = None if controls is None else controls.get("execution_selections")
        if (
            cycle.get("program_run_id") == program_run_id
            and isinstance(selections, dict)
        ):
            break
        if time.monotonic() >= deadline:
            raise RuntimeError(
                f"current motion controls were not published for {program_run_id}: {cycle!r}"
            )
        time.sleep(0.01)
    reply = client.program_run_motion_start(
        program_run_id,
        {
            "request_key": _request_key(),
            "application_start_id": _application_start_id(client),
            "source_label": "dual_robot_grouped_process_test",
            "program_run_id": program_run_id,
            "expected_hold_revision": selections["hold_revision"],
            "reason": "initial operator motion Run",
            "group_ids": ["all"],
        },
    )
    # Answered at acceptance (OD-214): its row is followed to `succeeded`.
    row, _ = _runner_command_succeeded(client, reply)
    return row


def _operation_acceptances(
    stack: ProcessStack, program_run_id: int, *, minimum: int = 2
) -> list[dict[str, Any]]:
    deadline = time.monotonic() + 20.0
    accepted: list[dict[str, Any]] = []
    while time.monotonic() < deadline:
        accepted = [
            event
            for event in _native_events(stack)
            if event["record_kind"] == "operation_accepted"
            and event["payload"]["intent"]["program_run_id"] == program_run_id
        ]
        if len(accepted) >= minimum:
            return accepted
        time.sleep(0.01)
    with HeadlessHttpClient(stack.composer_url, timeout_seconds=5.0) as client:
        run = client.program_run(
            program_run_id, application_start_id=stack.application_start_id
        )
        cycle = client.program_cycle_status()
    raise RuntimeError(
        "two robot operations were not accepted: "
        f"events={accepted!r}, run={run!r}, cycle={cycle!r}"
    )


def _wait_run_state(
    client: HeadlessHttpClient,
    program_run_id: int,
    expected: set[str],
    *,
    timeout_seconds: float = 40.0,
) -> dict[str, Any]:
    deadline = time.monotonic() + timeout_seconds
    start = _application_start_id(client)
    last: dict[str, Any] = {}
    while time.monotonic() < deadline:
        last = client.program_run(program_run_id, application_start_id=start)
        if last["state"] in expected:
            return last
        time.sleep(0.01)
    raise RuntimeError(f"Program run did not reach {sorted(expected)}: {last!r}")


def _wait_group_held(
    client: HeadlessHttpClient, program_run_id: int, group_id: str
) -> tuple[dict[str, Any], dict[str, Any]]:
    deadline = time.monotonic() + 20.0
    last: dict[str, Any] = {}
    while time.monotonic() < deadline:
        last = client.program_cycle_status()
        controls = last.get("runtime_controls")
        selections = None if controls is None else controls.get("execution_selections")
        if isinstance(selections, dict):
            group = next(
                (row for row in selections["groups"] if row["group_id"] == group_id),
                None,
            )
            if group is not None and group["state"] == "held" and group["resume_allowed"]:
                return last, selections
        time.sleep(0.01)
    raise RuntimeError(f"Program selection did not settle held: {last!r}")


def _group_selector(program_binding_id: str) -> dict[str, Any]:
    return {
        "program_binding_id": program_binding_id,
        "group_targets": [
            {
                "component_id": "lite6_robot",
                "command_target_id": "arm",
            },
            {
                "component_id": "ur5e_robot",
                "command_target_id": "arm",
            },
        ],
    }


def _participant_target(participant: dict[str, Any]) -> tuple[str, str]:
    target = participant["target"]
    return target["component_id"], target["command_target_id"]


def _set_scale(
    client: HeadlessHttpClient, selector: dict[str, Any], scale: float, request_id: str
) -> dict[str, Any]:
    """``request_id`` labels the call site; the request carries a fresh key."""

    del request_id
    current = client.runtime_scale_control(selector)["runtime_scale_control"]
    accepted = client.set_runtime_scale_control(
        {
            "application_start_id": _application_start_id(client),
            "request_context": {
                "request_key": _request_key(),
                "source_label": "dual_robot_grouped_process_test",
            },
            "selector": selector,
            "expected_control_generation": current["control_generation"],
            "scale": scale,
        }
    )
    assert accepted["accepted"]["control_generation"] == (
        current["control_generation"] + 1
    )
    return accepted


def _wait_scale_applied(
    client: HeadlessHttpClient,
    selector: dict[str, Any],
    scale: float,
) -> dict[str, Any]:
    deadline = time.monotonic() + 10.0
    last: dict[str, Any] = {}
    while time.monotonic() < deadline:
        last = client.runtime_scale_control(selector)["runtime_scale_control"]
        if last.get("application_state") in {"failed", "rejected"}:
            raise RuntimeError(f"runtime scale was not applied: {last!r}")
        if last.get("effective_scale") == scale:
            return last
        time.sleep(0.01)
    raise RuntimeError(f"runtime scale did not become effective: {last!r}")


def _reset_cycle(client: HeadlessHttpClient, program_run_id: int) -> None:
    cycle = client.program_cycle_status()
    reference = cycle["terminal_or_settlement_reference"]
    reply = client.program_cycle_reset(
        {
            "request_key": _request_key(),
            "application_start_id": _application_start_id(client),
            "source_label": "dual_robot_grouped_process_test",
            "program_run_id": program_run_id,
            "expected_cycle_generation": cycle["cycle_generation"],
            "expected_claim_generation": cycle["cycle_claim_generation"],
            "terminal_reference": reference,
            "settlement_evidence_digest": reference,
        }
    )
    # Answered at acceptance (OD-214): its row is followed to `succeeded`.
    _runner_command_succeeded(client, reply)
    assert client.program_cycle_status()["state"] == "idle_after_reset"


def test_repeated_project_activation_replaces_one_coherent_publication() -> None:
    with _dual_robot_stack() as stack:
        paths = _write_mixed_variants(stack, ("isolation",))
        observed: list[tuple[str, str, str]] = []
        # Alternate Program contents within one logical Scenario. A different
        # Scenario requires Close, which is a separate qualification path.
        for scenario_path in (None, paths["isolation"], None, paths["isolation"]):
            applied, _source_document_digest = _load_scenario(
                stack, GROUPED_SCENARIO, scenario_path=scenario_path
            )
            assert applied["scenario_id"] == GROUPED_SCENARIO
            assert applied["program_binding_id"]
            observed.append(
                (
                    applied["scenario_id"],
                    applied["program_revision"],
                    applied["program_binding_id"],
                )
            )
            with HeadlessHttpClient(
                stack.composer_url, timeout_seconds=10.0
            ) as composer:
                runtime = composer.runtime()
                manager = composer.manager_status()["status"]
            assert runtime["complete"] is True
            assert manager["active"]["retained_bundle_id"] == applied[
                "retained_bundle_id"
            ]
            assert manager["active"]["graph_revision"] == applied[
                "graph_revision"
            ]

        assert observed[0] == observed[2]
        assert observed[1] == observed[3]
        assert observed[0] != observed[1]


@pytest.mark.parametrize("enabled", ["none", "some", "all"])
def test_reload_works_whatever_was_enabled(enabled: str) -> None:
    # OD-86: Load is New then Apply, and New always works. A controller domain
    # whose component was only Prepared has no reconciled active configuration;
    # the Apply fence pins none for it instead of refusing the New. Covers a
    # cell with nothing, part (one arm and its gripper; the other arm, its
    # gripper and I/O members only Prepared) or everything Enabled.
    with _dual_robot_stack() as stack:
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as composer:
            rows = {row["scenario_id"]: row
                    for row in composer.request("GET", "/api/scenario-documents")["entries"]}
        path = rows[GROUPED_SCENARIO]["path"]

        def load() -> dict[str, Any]:
            return _load_document(stack, path)

        first = load()
        assert first["end"]["outcome"] == "succeeded", first
        if enabled == "all":
            _activate_loaded_components(stack)
        elif enabled == "some":
            targets = ["ur5e_robot", MOUNTED_GRIPPER["ur5e_robot"]]
            # The group worker waits for each action result before dispatching
            # the next. Component lifecycle alone does not expose its lock.
            with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
                headless.component_actions("enable", targets)
            _wait_lifecycle(stack, targets, "enabled")
        stack.wait_authoring_admission(expected_allowed=True)

        reloaded = load()
        assert reloaded["end"]["outcome"] == "succeeded", reloaded
        with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
            states = _component_states(headless)
        assert states and all(row["lifecycle"] == "prepared" for row in states.values()), states


def _write_mixed_variants(
    stack: ProcessStack, kinds: tuple[str, ...]
) -> dict[str, Path]:
    """Writes GROUPED variants: `single` keeps only lite6 and its Program
    branch (a Program may not reference a removed component), `solo` also adds
    a target-scoped FK pose read and a bounds check on it, `replace`
    changes only ur5e's controller input so lite6 is retained by the
    component delta, and `move` changes only ur5e's root pose, which is
    shared cell planning model rather than controller identity, so both
    robots are retained."""
    # Keep Composer out of native-only test collection. These helpers are
    # required only by owner-connected scenario tests.
    from manyforge_composer.backend.scenario_artifacts import (
        build_scenario_document,
        load_scenario_artifact,
        save_scenario_artifact,
    )

    examples = _required_path("MANYFORGE_EXAMPLE_SCENARIO_ROOT")
    source = examples / f"{GROUPED_SCENARIO}.scenario"
    document, _ = load_scenario_artifact(str(source), allowed_roots=[str(examples), str(REPOSITORY_ROOT)])
    variants = stack.root / "mixed-scenarios"
    variants.mkdir()
    paths: dict[str, Path] = {}
    for kind in kinds:
        candidate = deepcopy(document)
        source_project = source
        if kind == "isolation":
            source_project = examples / f"{ISOLATION_SCENARIO}.scenario"
            candidate, _ = load_scenario_artifact(
                str(source_project), allowed_roots=[str(examples), str(REPOSITORY_ROOT)]
            )
        # These variants qualify retention during a same-Scenario reload.
        # Their distinct paths/digests remain real independent source facts.
        candidate["scenario_id"] = GROUPED_SCENARIO
        # A Scenario project's folder, scenario_id and name are one name.
        candidate["name"] = GROUPED_SCENARIO
        components = candidate["deployment_draft"]["components"]
        if kind in ("single", "solo", "solo_cartesian"):
            # The Lite 6 robot controller: its owner, arm and (deactivated) I/O members,
            # plus the gripper mounted on its arm (tools are components; an
            # attachment may not name a removed component).
            mounted = {row["child"]["component_id"]
                       for row in candidate["deployment_draft"]["attachments"]
                       if row["parent"]["component_id"] == "lite6_robot"}
            candidate["deployment_draft"]["components"] = [
                row for row in components
                if row["component_id"] == "lite6" or row.get("owner") == "lite6"
                or row["component_id"] in mounted
            ]
            kept = {row["component_id"] for row in candidate["deployment_draft"]["components"]}
            candidate["deployment_draft"]["attachments"] = [
                row for row in candidate["deployment_draft"]["attachments"]
                if row["parent"]["component_id"] in kept and row["child"]["component_id"] in kept
            ]
            program = candidate["program_draft"]
            for root in program["forest"]:
                root["children"] = [
                    child for child in root["children"]
                    if child["instance_id"] != "ur5e_joint_motion"
                ]
        if kind in ("solo", "solo_cartesian"):
            program = candidate["program_draft"]
            # The FK read has a real target-scoped requirement. It writes a
            # declared pose key that the bounds check reads next, so both sit in
            # a sequence: a parallel root would tick them together.
            program["blackboard"] = {
                "namespaces": [{"namespace_id": "check", "owner": "program"}],
                "keys": [{"key": "check.lite6_base", "type": "stored_pose",
                          "access": "read_write", "persistence": "run"}],
            }
            program["forest"][0]["children"].append({
                "instance_id": "lite6_fk_check", "node_id": "sequence", "parameters": {},
                "children": [
                    {"instance_id": "lite6_fk_pose", "node_id": "model.get_frame_pose",
                     "parameters": {
                         "target": {"component_id": "lite6_robot", "command_target_id": "arm"},
                         "frame": {"component_id": "lite6_robot", "frame_id": "base"},
                         "output_key": "check.lite6_base",
                     }, "children": []},
                    {"instance_id": "lite6_fk_bounds", "node_id": "geometry.check_pose_bounds",
                     "value_sources": {
                         "pose": {"kind": "blackboard_key", "reference": "check.lite6_base"},
                     },
                     "parameters": {
                         "frame_ref": {"kind": "cell_frame"},
                         "min_position_m": [-1000.0, -1000.0, -1000.0],
                         "max_position_m": [1000.0, 1000.0, 1000.0],
                     }, "children": []},
                ],
            })
            if kind == "solo_cartesian":
                motion = next(child for root in program["forest"] for child in root["children"]
                              if child["instance_id"] == "lite6_joint_motion")
                motion["node_id"] = "motion.follow_cartesian_path"
                # Authoring rule: value_sources is omitted when empty; unset motion defaults must reference the Program parameter.
                motion["value_sources"] = {
                    key: {"kind": "program_parameter", "reference": key}
                    for key in ("blend_radius_m", "translation_tol_m")
                }
                # The mounted gripper's direct frame is the relative reference;
                # the arm still moves at its Active TCP.
                motion["parameters"] = {
                    "target": {"component_id": "lite6_robot", "command_target_id": "arm"},
                    "base_frame": {"component_id": "lite6_robot", "frame_id": "base"},
                    "tcp_endpoint": {"kind": "current"},
                    "target_mode": "relative",
                    "target_reference": {"type": "component_frame", "frame": {
                        "component_id": "lite_gripper", "frame_id": "tcp"}},
                    "path": [{"position_m": xyz, "orientation": {"rpy_deg": [0, 0, 0]}}
                             for xyz in ([0, 0, 0], [0, 0, 0.01])],
                    "velocity_scale": 0.2, "acceleration_scale": 0.25,
                    "max_tcp_linear_speed_mps": 0.05, "execution_timeout_s": 30,
                }

        elif kind == "move":
            ur5e = next(row for row in components if row["component_id"] == "ur5e_robot")
            ur5e["root_pose_in_cell"]["position_m"] = list(MOVED_UR5E_ROOT_POSITION_M)
        elif kind == "peer_clash":
            # No wall; the UR5e moves first and stays, then the Lite 6 is sent
            # to the place the UR5e occupies.
            program = candidate["program_draft"]
            program["scene"] = [row for row in program["scene"]
                                if row["scene_resource_id"] != "separation_wall"]
            root = program["forest"][0]
            moves = {child["instance_id"]: child for child in root["children"]}
            for instance_id, goal in (("ur5e_joint_motion", PEER_CLASH_UR5E_GOAL_RAD),
                                      ("lite6_joint_motion", PEER_CLASH_LITE6_GOAL_RAD)):
                for row, position_rad in zip(
                        moves[instance_id]["parameters"]["goal"], goal, strict=True):
                    row["position_rad"] = position_rad
            root["node_id"] = "sequence"
            root["parameters"] = {}
            root["children"] = [moves["ur5e_joint_motion"], moves["lite6_joint_motion"]]
        elif kind == "replace":
            ur5e = next(row for row in components if row["component_id"] == "ur5e_robot")
            # Change only B's controller input; A must survive unchanged.
            ur5e["configuration"]["runtime_configuration"]["initial_joint_positions_rad"][0] = 0.1
        elif kind != "isolation":
            assert kind == "single", kind
        target = variants / kind / f"{GROUPED_SCENARIO}.scenario"
        target.parent.mkdir()
        candidate = build_scenario_document(
            scenario_id=candidate["scenario_id"],
            name=candidate["name"],
            description=candidate["description"],
            program_draft=candidate["program_draft"],
            deployment_draft=candidate["deployment_draft"],
            manyforge_version=candidate["saved_status"]["manyforge_version"],
            last_known_status="unknown",
        )
        save_scenario_artifact(
            candidate, str(target),
            allowed_roots=[str(examples), str(stack.root), str(REPOSITORY_ROOT)],
            overwrite=False, source_project_path=str(source_project),
        )
        paths[kind] = target
    return paths


def test_retained_robot_plans_after_apply_retires_its_first_composition() -> None:
    # After a reload with ur5e's controller input changed, the first
    # composition is retired; both robots must still plan and execute.
    # Load is New, then Apply of the project (DEVELOPMENT_WORKBENCH.md
    # "Load, New, Activate, Execute, Run"): no component
    # survives a Load, each is rebuilt and comes up prepared.
    with _dual_robot_stack() as stack:
        _load_scenario(stack, GROUPED_SCENARIO)
        paths = _write_mixed_variants(stack, ("replace",))
        _disable_for_reload(stack, "ur5e_robot")
        applied, source_document_digest = _load_scenario(
            stack, GROUPED_SCENARIO, scenario_path=paths["replace"]
        )
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as client:
            started = _start_run(
                stack,
                scenario_id=applied["scenario_id"],
                source_document_digest=source_document_digest,
                applied=applied,
            )
            program_run_id = started["capture"]["program_run_id"]
            # Motion right after an Apply: wait for the Kernel's attention
            # state of the new configuration, not for a refusal to clear.
            _wait_kernel_attention_reconciled(stack)
            _start_motion(client, started, request_id="dual-robot.retained.motion-start")
            accepted = _operation_acceptances(stack, program_run_id)
            assert {
                _participant_target(event["payload"]["intent"]["participants"][0])
                for event in accepted
            } == {("lite6_robot", "arm"), ("ur5e_robot", "arm")}
            terminal = _wait_run_state(
                client,
                program_run_id,
                {"succeeded", "failed", "intervention_required", "stopped"},
            )
            assert terminal["state"] == "succeeded", terminal
            _reset_cycle(client, program_run_id)


def test_retained_robot_plans_in_the_candidate_cell_planning_model() -> None:
    # Moving ur5e changes the whole-cell planning model. The ur5e planner
    # must plan in the moved cell, where the goal is in collision with the
    # wall. A planner still in the first composition's cell would plan the
    # motion and leave the collision for pre-dispatch validation to reject.
    # Load is New, then Apply of the project (DEVELOPMENT_WORKBENCH.md
    # "Load, New, Activate, Execute, Run"): no component
    # survives a Load, each is rebuilt and comes up prepared.
    with _dual_robot_stack() as stack:
        _load_scenario(stack, GROUPED_SCENARIO)
        paths = _write_mixed_variants(stack, ("move",))
        _disable_for_reload(stack, "ur5e_robot")
        applied, source_document_digest = _load_scenario(
            stack, GROUPED_SCENARIO, scenario_path=paths["move"]
        )
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as client:
            started = _start_run(
                stack,
                scenario_id=applied["scenario_id"],
                source_document_digest=source_document_digest,
                applied=applied,
            )
            program_run_id = started["capture"]["program_run_id"]
            _wait_kernel_attention_reconciled(stack)
            _start_motion(client, started, request_id="dual-robot.moved.motion-start")
            terminal = _wait_run_state(
                client,
                program_run_id,
                {"succeeded", "failed", "intervention_required", "stopped"},
            )
        assert terminal["state"] != "succeeded", terminal

        def ur5e_accepted(events: list[dict[str, Any]]) -> set[int]:
            return {
                event["operation_id"]
                for event in events
                if event["record_kind"] == "operation_accepted"
                and _participant_target(event["payload"]["intent"]["participants"][0])
                == ("ur5e_robot", "arm")
            }

        ur5e_operations = ur5e_accepted(
            _native_events_when(stack, lambda events: len(ur5e_accepted(events)) >= 4)
        )
        # The move node retries a failed plan `automatic_retries` times
        # (node catalog default 3, 1 s apart): four attempts, each refused by
        # the planner for the moved cell.
        assert len(ur5e_operations) == 4, ur5e_operations
        native = HostProbe(stack.execution_run_root, timeout_seconds=5.0)
        for operation_id in ur5e_operations:
            evidence = json.dumps(native.read(operation_id), sort_keys=True)
            assert "native_goal_state_collision" in evidence, evidence
            assert "validation_collision" not in evidence, evidence


def test_robot_is_refused_a_goal_inside_its_peers_actual_position() -> None:
    # The UR5e moves its wrist into the shared zone and stays there. The
    # Lite 6 is then sent to the same place. Its planner must see the UR5e
    # where it actually is and refuse the goal; it must not plan against the
    # UR5e's all-zero pose and move into it.
    with _dual_robot_stack() as stack:
        paths = _write_mixed_variants(stack, ("peer_clash",))
        applied, source_document_digest = _load_scenario(
            stack, GROUPED_SCENARIO, scenario_path=paths["peer_clash"]
        )
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as client:
            started = _start_run(
                stack,
                scenario_id=applied["scenario_id"],
                source_document_digest=source_document_digest,
                applied=applied,
            )
            program_run_id = started["capture"]["program_run_id"]
            _wait_kernel_attention_reconciled(stack)
            _start_motion(client, started, request_id="dual-robot.peer-clash.motion-start")
            terminal = _wait_run_state(
                client,
                program_run_id,
                {"succeeded", "failed", "intervention_required", "stopped"},
            )
        assert terminal["state"] != "succeeded", terminal

        def accepted(events: list[dict[str, Any]], component_id: str) -> set[int]:
            return {
                event["operation_id"]
                for event in events
                if event["record_kind"] == "operation_accepted"
                and _participant_target(event["payload"]["intent"]["participants"][0])
                == (component_id, "arm")
            }

        # One UR5e move, which succeeds; four Lite 6 attempts (the node's
        # three automatic retries), each refused by the planner.
        events = _native_events_when(
            stack, lambda events: len(accepted(events, "lite6_robot")) >= 4
        )
        assert len(accepted(events, "ur5e_robot")) == 1, events
        lite6_operations = accepted(events, "lite6_robot")
        assert len(lite6_operations) == 4, lite6_operations
        native = HostProbe(stack.execution_run_root, timeout_seconds=5.0)
        for operation_id in lite6_operations:
            evidence = json.dumps(native.read(operation_id), sort_keys=True)
            assert "native_goal_state_collision" in evidence, evidence
            # The colliding body is a UR5e link or its gripper, not scenery.
            assert any(name in evidence for name in ("wrist_", "forearm", "robotiq")), evidence


def _kernel_attention_reconciled(
    headless: HeadlessHttpClient, *, minimum_generation: int = 0
) -> bool:
    """Whether the Kernel holds a reconciled attention projection of the
    active configuration, at least `minimum_generation` of the
    owner's current epoch.

    The Kernel admits Program motion by its held copy alone, which lags the
    owner by up to one publication period plus its deadline; the alarm
    snapshot's `kernel_attention` names the copy the Kernel acknowledged.
    """
    runtime = headless.runtime()
    snapshot = headless.alarms(limit=0)
    held = snapshot.get("kernel_attention")
    bundle = runtime.get("active_retained_bundle_id")
    graph = runtime.get("active_graph_revision")
    return (
        isinstance(held, dict)
        and isinstance(bundle, str)
        and isinstance(graph, str)
        and held.get("reconciled") is True
        and held.get("generation", -1) >= minimum_generation
        and held.get("active_configuration")
        == {"graph_revision": graph, "retained_bundle_id": bundle}
    )


def _wait_kernel_attention_reconciled(
    stack: ProcessStack,
    seconds: float = 10.0,
    *,
    minimum_generation: int = 0,
) -> float:
    """Wait until the Kernel would admit by attention; return when it did."""
    deadline = time.monotonic() + seconds
    with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
        while True:
            if _kernel_attention_reconciled(
                headless, minimum_generation=minimum_generation
            ):
                return time.monotonic()
            if time.monotonic() >= deadline:
                raise AssertionError(
                    "the Kernel holds no reconciled attention projection of the "
                    f"active configuration: {headless.alarms(limit=0)!r}"
                )
            time.sleep(0.02)


def test_survivor_moves_after_its_peer_is_removed_from_the_cell() -> None:
    # Removing ur5e removes its joints from the whole-cell planning model, so
    # every lite6 model coordinate changes index. Its planner, scene,
    # kinematics, validator, collision and state projections follow the
    # candidate model, and its Program motion succeeds.
    # Load is New, then Apply of the project (DEVELOPMENT_WORKBENCH.md
    # "Load, New, Activate, Execute, Run"): no component
    # survives a Load, each is rebuilt and comes up prepared.
    with _dual_robot_stack() as stack:
        _load_scenario(stack, GROUPED_SCENARIO)
        paths = _write_mixed_variants(stack, ("solo", "solo_cartesian"))
        _disable_for_reload(stack, "ur5e_robot")
        applied, source_document_digest = _load_scenario(
            stack, GROUPED_SCENARIO, scenario_path=paths["solo"]
        )
        with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
            selection = headless.program_applied()
        assert selection["program_binding_id"] == applied["program_binding_id"]
        arm_binding = next(row for row in selection["program_binding"]["target_bindings"]
                           if row["target"] == {"component_id": "lite6_robot", "command_target_id": "arm"})
        assert any(row["capability_id"] == "model.kinematics.fk"
                   for row in arm_binding["capability_bindings"])
        native = HostProbe(stack.execution_run_root, timeout_seconds=5.0)
        # The robot-role `tcp` frame alias is gone (CHANGELOG 0.2.0, Program
        # changes); the arm's target role declares only `base`.
        for frame_role in ("base",):
            response = native.query_target(TargetObservationQuery.model_validate({
                "schema_version": "manyforge.target_observation_query.v3",
                "program_binding_id": applied["program_binding_id"],
                "target": {"component_id": "lite6_robot", "command_target_id": "arm"},
                "kind": "frame_pose", "frame": {"component_id": "lite6_robot", "frame_id": frame_role},
            }))
            assert response["target_observation"]["source_sequence"] > 0, response
        with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
            assert headless.scene()["scene_runtime"]["payload"]["state"]["state"] == "open"

        with HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as client:
            started = _start_run(
                stack,
                scenario_id=applied["scenario_id"],
                source_document_digest=source_document_digest,
                applied=applied,
            )
            program_run_id = started["capture"]["program_run_id"]
            # The Apply restarts the alarm owner's lifecycle source: motion is
            # admitted once the Kernel holds the owner's reconciled projection
            # of the new configuration.
            _wait_kernel_attention_reconciled(stack)
            _start_motion(client, started, request_id="dual-robot.solo.motion-start")
            accepted = _operation_acceptances(stack, program_run_id, minimum=1)
            assert {
                _participant_target(event["payload"]["intent"]["participants"][0])
                for event in accepted
            } == {("lite6_robot", "arm")}
            terminal = _wait_run_state(
                client,
                program_run_id,
                {"succeeded", "failed", "intervention_required", "stopped"},
            )
            assert terminal["state"] == "succeeded", terminal
            _reset_cycle(client, program_run_id)

        # A reload that changes only the Program after the peer removal: its
        # frame/path reads use the commanded frame/path publication.
        cartesian, digest = _load_scenario(
            stack, GROUPED_SCENARIO, scenario_path=paths["solo_cartesian"]
        )
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as client:
            started = _start_run(stack, scenario_id=cartesian["scenario_id"],
                                 source_document_digest=digest, applied=cartesian)
            program_run_id = started["capture"]["program_run_id"]
            _wait_kernel_attention_reconciled(stack)
            _start_motion(client, started, request_id="dual-robot.solo.cartesian.motion-start")
            terminal = _wait_run_state(client, program_run_id,
                                      {"succeeded", "failed", "intervention_required", "stopped"})
            assert terminal["state"] == "succeeded", terminal
            _reset_cycle(client, program_run_id)



def test_mixed_apply_preserves_survivor_and_observations_during_publication() -> None:
    # Reloads alternate the dual cell with a Lite 6-only cell while a reader
    # polls the observation projection. Load is New, then Apply of the
    # project (DEVELOPMENT_WORKBENCH.md "Load, New, Activate, Execute, Run"):
    # no component survives a Load and the cell is briefly
    # empty, so the Lite 6 rows are rebuilt (new source epochs and sequences).
    # Every observation stays well-formed and each settled inventory is exact.
    # Owners and mounted grippers are components too (ARCHITECTURE.md
    # "Robot controllers: owners and members").
    peer = {"ur5e", "ur5e_robot", "robotiq_2f_85"}
    with _dual_robot_stack() as stack:
        _load_scenario(stack, GROUPED_SCENARIO)
        paths = _write_mixed_variants(stack, ("single", "replace"))

        def target_keys(status: dict[str, Any]) -> set[tuple[str, str, str]]:
            return {
                (component["controllable_component_id"], target["command_target_id"],
                 target["operation_capability_id"])
                for component in status["targets"]["components"]
                for target in component["targets"] if target["command"] is not None
            }

        def inventory_keys(targets: dict[str, Any]) -> set[tuple[str, str, str]]:
            rows = [
                (component["controllable_component_id"], target["command_target_id"],
                 target["operation_capability_id"])
                for component in targets["components"] for target in component["targets"]
            ]
            assert len(rows) == len(set(rows)), targets
            return set(rows)

        def keyed_observations(rows: list[dict[str, Any]]) -> dict[tuple[str, str, str], dict[str, Any]]:
            result = {
                (row["controllable_component_id"], row["command_target_id"],
                 row["operation_capability_id"]): row for row in rows
            }
            assert len(result) == len(rows), rows
            return result

        stop_reader = threading.Event()
        reader_started = threading.Event()

        def read_publications() -> int:
            native = HostProbe(stack.execution_run_root, timeout_seconds=5.0)
            count = 0
            while not stop_reader.is_set():
                # Use the production render projection without competing for
                # Composer/headless's dedicated single-client stream lane.
                response = native.observation()
                if (response.get("ok") is False and response["error"]["code"]
                        == "execution_owner_not_ready"):
                    # Between a Load's New and its Apply the host has no
                    # product; that is the only refusal allowed here.
                    count += 1
                    reader_started.set()
                    continue
                assert_observation(response, allow_empty=True)
                count += 1
                reader_started.set()
            return count

        with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
            native = HostProbe(stack.execution_run_root, timeout_seconds=5.0)
            initial_diagnostics = native.diagnostics()
            assert initial_diagnostics.get("ok") is True, initial_diagnostics
            initial_status = initial_diagnostics["status"]
            assert initial_status["schema_version"] == "manyforge.execution_status.v4"
            host_start = initial_status["identity"]["application_start_id"]
            dual_inventory = inventory_keys(initial_status["targets"])
            dual_supported = target_keys(initial_status)
            single_inventory = {key for key in dual_inventory if key[0] not in peer}
            single_supported = {key for key in dual_supported if key[0] not in peer}
            assert {"lite6_robot", "ur5e_robot"} <= {key[0] for key in dual_inventory}
            # OD-217: one collision-check row per robot engine.
            check_rows = {
                row["controllable_component_id"]: row
                for row in initial_status["runtime_collision_checks"]
            }
            assert {"lite6_robot", "ur5e_robot"} <= set(check_rows), check_rows
            assert all(
                row["check_period_ns"] > 0 and 0 <= row["checks_late"] <= row["checks_run"]
                and row["periods_skipped"] >= row["checks_late"]
                for row in check_rows.values()
            ), check_rows

            initial_response = native.observation()
            assert initial_response.get("ok") is True, initial_response
            initial_observation = initial_response["observation"]
            wake_epoch = initial_observation["source_epoch"]
            assert wake_epoch
            initial_rows = keyed_observations(initial_observation["targets"])
            dual_render = set(initial_rows)
            single_render = {key for key in dual_render if key[0] not in peer}
            assert dual_render <= dual_supported
            assert {"lite6_robot", "ur5e_robot"} <= {key[0] for key in dual_render}
            assert single_render

            # The initial verified frame defines the exact render inventory.
            # Cross-check its coordinates against settled command payloads;
            # the producer omits only component-local gripper resources.
            coordinate_shapes: dict[tuple[str, str, str], tuple[list[str], list[str]]] = {}
            for component in initial_status["targets"]["components"]:
                for target in component["targets"]:
                    command = target["command"]
                    if command is None:
                        continue
                    key = (component["controllable_component_id"], target["command_target_id"],
                           target["operation_capability_id"])
                    if target["presentation"] == "motion":
                        assert key in dual_render, target
                        names = [joint["source_joint_name"] for joint in command["joints"]]
                        coordinate_shapes[key] = (names, ["angular"] * len(names))
                    else:
                        assert target["presentation"] == "gripper", target
                        resource = command["resource"]
                        if key not in dual_render:
                            assert resource["source_kind"] == "component_local", target
                            continue
                        assert resource["source_kind"] == "model_role", target
                        kind = {"angular_rad": "angular", "linear_m": "linear"}[resource["coordinate_kind"]]
                        coordinate_shapes[key] = ([resource["source_coordinate_name"]], [kind])
            assert set(coordinate_shapes) == dual_render

            def assert_observation(
                response: dict[str, Any], *, allow_empty: bool = False,
            ) -> set[tuple[str, str, str]]:
                assert response.get("ok") is True, response
                observation = response["observation"]
                assert observation["schema_version"] == "manyforge.execution_observation.v5"
                assert observation["application_start_id"] == host_start
                assert observation["source_epoch"] == wake_epoch
                rows = keyed_observations(observation["targets"])
                keys = set(rows)
                # Between a Load's New and its Apply the cell is empty.
                assert (keys == dual_render or keys == single_render
                        or (allow_empty and not keys)), observation
                for key, row in rows.items():
                    names, kinds = coordinate_shapes[key]
                    assert names
                    assert row["source_joint_names"] == names, row
                    assert row["coordinate_kinds"] == kinds, row
                    assert len(row["compiled_joint_names"]) == len(names), row
                    assert len(set(row["compiled_joint_names"])) == len(names), row
                    assert row["compiled_joint_names"] == initial_rows[key]["compiled_joint_names"], row
                    assert len(row["positions_si"]) == len(names), row
                    assert row["source_epoch"], row
                    assert row["source_sequence"] >= 0, row
                return keys

            def assert_settled_control_state(
                control_state: dict[str, Any], expected: set[tuple[str, str, str]],
            ) -> None:
                assert control_state["schema_version"] == "manyforge.execution_control_state.v8"
                rows = keyed_observations(control_state["observed_targets"])
                assert set(rows) == expected, control_state
                for key in single_render:
                    if key[0] != "lite6_robot":
                        continue  # the gripper's row carries no joint observation
                    observed = rows[key]["observed"]
                    assert observed["complete"] is True, rows[key]

            assert assert_observation(initial_response) == dual_render
            assert_settled_control_state(initial_status["control_state"], dual_supported)
            with ThreadPoolExecutor(max_workers=1) as executor:
                reader = executor.submit(read_publications)
                try:
                    if not reader_started.wait(timeout=10.0):
                        if reader.done():
                            reader.result()
                        raise AssertionError("concurrent publication reader did not start")
                    for kind in ("single", "restore", "replace", "restore"):
                        _load_scenario(
                            stack, GROUPED_SCENARIO,
                            scenario_path=None if kind == "restore" else paths[kind],
                        )
                        # _load_scenario enabled the rebuilt components again.
                        assert _component_states(headless)["lite6_robot"]["lifecycle"] == "enabled"
                        expected_inventory = single_inventory if kind == "single" else dual_inventory
                        expected_supported = single_supported if kind == "single" else dual_supported
                        diagnostics = native.diagnostics()
                        assert diagnostics.get("ok") is True, diagnostics
                        status = diagnostics["status"]
                        assert status["schema_version"] == "manyforge.execution_status.v4"
                        assert status["identity"]["application_start_id"] == host_start
                        assert inventory_keys(status["targets"]) == expected_inventory
                        assert target_keys(status) == expected_supported
                        assert_settled_control_state(status["control_state"], expected_supported)
                        identity = native.identity()
                        assert identity.get("ok") is True, identity
                        assert identity["identity"]["application_start_id"] == host_start
                        targets = native.targets()
                        assert targets.get("ok") is True, targets
                        assert targets["targets"]["schema_version"] == "manyforge.execution_targets.v5"
                        assert inventory_keys(targets["targets"]) == expected_inventory
                        control_state = native.control_state()
                        assert control_state.get("ok") is True, control_state
                        assert_settled_control_state(control_state["control_state"], expected_supported)
                        assert assert_observation(native.observation()) == (
                            single_render if kind == "single" else dual_render
                        )
                        if reader.done():
                            reader.result()
                            raise AssertionError("concurrent publication reader exited early")
                finally:
                    stop_reader.set()
                assert reader.result(timeout=10.0) > 0


def test_grouped_dual_robot_run_scales_stops_and_resumes() -> None:
    with _dual_robot_stack() as stack:
        _load_scenario(stack, GROUPED_SCENARIO)
        applied = _save_and_reopen_current_scenario(stack, GROUPED_SCENARIO)
        selector = _group_selector(applied["program_binding_id"])
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as client:
            started = _start_run(
                stack,
                scenario_id=applied["scenario_id"],
                source_document_digest=applied["source_document_digest"],
                applied=applied,
            )
            program_run_id = started["capture"]["program_run_id"]
            _wait_kernel_attention_reconciled(stack)
            _start_motion(
                client,
                started,
                request_id="dual-robot.group.motion-start",
            )
            accepted = _operation_acceptances(stack, program_run_id)
            intents = [event["payload"]["intent"] for event in accepted]
            assert len({event["operation_id"] for event in accepted}) == 2
            assert {
                _participant_target(intent["participants"][0]) for intent in intents
            } == {("lite6_robot", "arm"), ("ur5e_robot", "arm")}
            assert all(len(intent["participants"]) == 1 for intent in intents)

            scaled = _set_scale(client, selector, 0.2, "dual-robot.group.scale.active")
            assert scaled["accepted"]["control_generation"] == 1
            scale_status = _wait_scale_applied(client, selector, 0.2)
            assert scale_status["requested_scale"] == 0.2
            assert scale_status["effective_scale"] == 0.2
            assert len(scale_status["group_members"]) == 2

            start = _application_start_id(client)
            stop = client.program_run_motion_stop(
                program_run_id,
                {
                    "request_key": _request_key(),
                    "application_start_id": start,
                    "source_label": "dual_robot_grouped_process_test",
                    "program_run_id": program_run_id,
                    "reason": "qualify grouped ordinary Stop",
                    "group_ids": ["robot_group"],
                },
            )
            # Kernel-first: the selection Stop's reply is the Kernel's
            # acceptance, named by its Stop event id (contracts 1.8, 1.5).
            assert stop["ok"] is True, stop
            assert stop["display"] == (
                f"{start[:4]}/stop{stop['accepted']['stop']['event_id']}"
            )
            cycle, selections = _wait_group_held(client, program_run_id, "robot_group")
            held_run = cycle["run"]
            assert held_run is not None
            reply = client.program_run_motion_resume(
                program_run_id,
                {
                    "request_key": _request_key(),
                    "application_start_id": start,
                    "source_label": "dual_robot_grouped_process_test",
                    "program_run_id": program_run_id,
                    "expected_hold_revision": selections["hold_revision"],
                    "reason": "resume both robots from current observations",
                    "group_ids": ["robot_group"],
                },
            )
            # Answered at acceptance (OD-214): the run as the cycle status
            # showed it when the resume's row ended `succeeded`.
            resumed = _runner_command_succeeded(client, reply)[1]["run"]
            assert resumed["state"] == "running"
            # Both motions resume at scale 0.2: the ur5e's 11.1 s smooth-timed
            # trajectory takes about 56 s.
            terminal = _wait_run_state(
                client, program_run_id, {"succeeded"}, timeout_seconds=120.0)
            assert terminal["state"] == "succeeded"
            _reset_cycle(client, program_run_id)


def test_runner_loss_during_admitted_motion_alarms_stops_the_program_run_and_keeps_admission_closed() -> None:
    # This fixture has no production Workbench supervisor: it keeps the API
    # alive to inspect the process chain, not browser visibility during teardown.
    with _dual_robot_stack() as stack:
        _load_scenario(stack, GROUPED_SCENARIO)
        applied = _save_and_reopen_current_scenario(stack, GROUPED_SCENARIO)
        selector = _group_selector(applied["program_binding_id"])
        with (
            HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as composer,
            HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless,
        ):
            started = _start_run(
                stack, scenario_id=applied["scenario_id"],
                source_document_digest=applied["source_document_digest"], applied=applied,
            )
            program_run_id = started["capture"]["program_run_id"]
            _wait_kernel_attention_reconciled(stack)
            _start_motion(composer, started, request_id="r5.runner-loss.motion-start")
            accepted = _operation_acceptances(stack, program_run_id)
            original_ids = {event["operation_id"] for event in accepted}
            assert len(original_ids) == 2
            # Reuse the genuine fixture's runtime scale control to keep the
            # authored motions active well past the former 1 s lease.
            _set_scale(composer, selector, 0.05, "r5.runner-loss.slow-active-motion")
            _wait_scale_applied(composer, selector, 0.05)
            native = HostProbe(stack.execution_run_root, timeout_seconds=5.0)
            native_start = native.identity()["identity"]["application_start_id"]
            deadline = time.monotonic() + 20.0
            while True:
                before_loss = {operation_id: native.read(operation_id)["operation"]
                               for operation_id in original_ids}
                executing_ids = {operation_id for operation_id, operation in before_loss.items()
                                 if operation["state"] == "executing"}
                if executing_ids:
                    break
                assert time.monotonic() < deadline, before_loss
                time.sleep(0.01)
            cycle_before = composer.program_cycle_status()
            assert cycle_before["program_run_id"] == program_run_id
            assert cycle_before["state"] == "running", cycle_before
            # This read is the final execution witness before the real process
            # kill; mere admission/planning is not enough for this regression.
            executing_ids = {operation_id for operation_id in executing_ids
                             if native.read(operation_id)["operation"]["state"] == "executing"}
            assert executing_ids, before_loss
            killed_at = time.monotonic()
            stack.kill_program_runner()

            alarm_deadline = killed_at + 20.0
            while True:
                alarms = headless.alarms()
                loss = [alarm for alarm in alarms["alarms"]
                        if alarm["definition_id"] == "manyforge.runtime.program_runner_loss"]
                if loss:
                    break
                assert time.monotonic() < alarm_deadline, alarms
                time.sleep(0.01)
            alarm_observed_after_s = time.monotonic() - killed_at
            assert len(loss) == 1, loss
            first_alarm = loss[0]
            assert first_alarm["active"] is True
            assert first_alarm["lifecycle_state"] == "active_unacknowledged"
            assert first_alarm["acknowledgement_required"] is True
            assert first_alarm["priority"] == "high"
            assert first_alarm["activation_count"] == 1
            # History files the alarm under its start; no correlation repeats it.
            assert "source_owner_epoch" not in first_alarm["correlations"]
            established = first_alarm["details"]["established_cycle"]
            assert established["program_run_id"] == program_run_id
            # The cycle status names no runner owner epoch (1.16.4).
            for key in ("cycle_generation", "cycle_claim_generation"):
                assert established[key] == cycle_before[key], (first_alarm, cycle_before)
            assert first_alarm["details"]["failure_predicate"] in {
                "program_runner_liveness_probe", "program_runner_liveness_renewal",
                "program_runner_reconciliation_renewal",
            }
            # OD-296 (a): a lost contact is typed end to end.
            assert first_alarm["details"]["cause"]["code"] == "program_runner_contact_lost"
            # With the Runner silent, the Kernel stops this Program run's
            # motion once (one `runner_loss` Stop event, no operator level)
            # when it latches the Runner loss.
            containment_deadline = time.monotonic() + 20.0
            while True:
                events = _native_events(stack)
                run_stops = [event for event in events
                             if event["record_kind"] == "stop_event_accepted"
                             and event["payload"]["requested"] == "runner_loss"
                             and event["payload"]["source_label"]
                             == "kernel.program_runner_loss"]
                terminals = []
                if run_stops:
                    assert len(run_stops) == 1, run_stops
                    event_id = run_stops[0]["payload"]["event_id"]
                    terminals = [event for event in events
                                 if event["record_kind"] == "stop_event_completed"
                                 and event["payload"]["event_id"] == event_id]
                if terminals:
                    break
                assert time.monotonic() < containment_deadline, events
                time.sleep(0.01)
            assert not [event for event in events
                        if event["record_kind"] == "stop_event_accepted"
                        and event["payload"]["requested"] in {"stop_all", "halt", "cell_stop"}
                        ], events
            stop = run_stops[0]["payload"]
            assert stop["reason"] == "program_runner_loss", stop
            assert executing_ids <= {entry["operation_id"] for entry in stop["covered"]}
            terminal = terminals[0]["payload"]
            assert terminal["result"] == "stopped", terminal
            for operation_id in executing_ids:
                contained = native.read(operation_id)["operation"]
                assert contained["state"] == "stopped", contained
                assert contained["stop_event_id"] == terminal["event_id"]
            # No host exit: the same execution owner still answers.
            assert native.identity()["identity"]["application_start_id"] == native_start

            assert headless.authoring_admission()["authoring_allowed"] is False
            # A distinct valid Execute is refused by readiness (Runner loss),
            # not by a Manager lease.
            # It is built as a request: the journal is a record (it leaves out
            # empty optional fields), not a replay source. It names this run's
            # identity facts and one of its motion targets, with a joint goal
            # at that arm's observed position.
            from manyforge_headless_api.tests.test_models import _planning_motion

            recorded = accepted[0]["payload"]["intent"]
            recorded_target = recorded["participants"][0]["target"]
            status = native.diagnostics()["status"]
            component = next(row for row in status["targets"]["components"]
                             if row["controllable_component_id"]
                             == recorded_target["component_id"])
            # A command target lists one row per capability; the motion row
            # is the one with a direct command and an observed joint state.
            target = next(row for row in component["targets"]
                          if row["command_target_id"] == recorded_target["command_target_id"]
                          and row["presentation"] == "motion" and row["command"] is not None)
            command = target["command"]
            observed = next(
                row["observed"] for row in status["control_state"]["observed_targets"]
                if (row["controllable_component_id"], row["command_target_id"],
                    row["operation_capability_id"]) == (
                        recorded_target["component_id"], recorded_target["command_target_id"],
                        target["operation_capability_id"]))
            refused_run_id = 9_000_001
            refused_key = _request_key()
            refused_request = {
                "request_context": {"request_key": refused_key,
                                    "source_label": "dual_robot_grouped_process_test"},
                "program_revision": recorded["program_revision"],
                "program_binding_id": recorded["program_binding_id"],
                "program_run_id": refused_run_id,
                "expected_graph_revision": recorded["expected_graph_revision"],
                "expected_retained_bundle_id": recorded["expected_retained_bundle_id"],
                "expected_scene_revision": recorded["expected_scene_revision"],
                "participants": [{
                    "target": command["target"],
                    "required_capability_id": target["operation_capability_id"],
                    "action_span": None,
                    "payload": _planning_motion("runner-loss-refused", {
                        "kind": "joint_goal",
                        "joint_names": [joint["source_joint_name"] for joint in command["joints"]],
                        "positions_rad": list(observed["positions_rad"]),
                    }) | {"base_frame": command["base_frame"], "tcp_endpoint": {"kind": "current"}},
                }],
            }
            refused = native.submit(OperationIntentRequest.model_validate(refused_request),
                                    trusted_principal_id=None)
            assert refused["ok"] is False, refused
            assert refused["error"]["code"] != "manager_liveness_not_current", refused
            after_events = _native_events(stack)
            assert not any(
                event["record_kind"] == "operation_accepted"
                and (event["request_key"] == refused_key
                     or event["payload"]["intent"]["program_run_id"] == refused_run_id)
                for event in after_events
            )
            assert {event["operation_id"] for event in after_events
                    if event["record_kind"] == "operation_accepted"
                    and event["payload"]["intent"]["program_run_id"] == program_run_id} == original_ids
            retained = [alarm for alarm in headless.alarms()["alarms"]
                        if alarm["definition_id"] == "manyforge.runtime.program_runner_loss"]
            assert len(retained) == 1
            for key in ("condition_id", "activation_id", "activation_count", "lifecycle_state"):
                assert retained[0][key] == first_alarm[key]
            print(json.dumps({"runner_loss_alarm_observed_after_s": alarm_observed_after_s,
                              "stopped_operation_ids": sorted(executing_ids),
                              "stop_event_id": terminal["event_id"],
                              "refused_code": refused["error"]["code"]}, sort_keys=True))
            # No ACK, Reset, replacement Runner or recovery: this sticky fault
            # requires Workbench restart. Fixture teardown owns process cleanup.


def _executing_operation_ids(native: HostProbe, operation_ids: set[int]) -> set[int]:
    deadline = time.monotonic() + 20.0
    while True:
        executing = {operation_id for operation_id in operation_ids
                     if native.read(operation_id)["operation"]["state"] == "executing"}
        if executing:
            return executing
        assert time.monotonic() < deadline, {
            operation_id: native.read(operation_id)["operation"]["state"]
            for operation_id in operation_ids}
        time.sleep(0.01)


def _wait_operations_stopped(native: HostProbe, operation_ids: set[int]) -> None:
    deadline = time.monotonic() + 20.0
    while True:
        states = {operation_id: native.read(operation_id)["operation"]["state"]
                  for operation_id in operation_ids}
        if all(state == "stopped" for state in states.values()):
            return
        assert time.monotonic() < deadline, states
        time.sleep(0.01)


def test_a_frozen_manager_never_gates_a_users_stop() -> None:
    # The Manager is not in the motion or Stop path: with it frozen (SIGSTOP)
    # for longer than any former lease or status freshness, a Program motion
    # Stop, an operation Stop and a Program Full Stop sent by a client still
    # reach the Kernel and stop the motion. The client uses the run identity
    # it already holds, as the operator's screen does: status reads that ask
    # the Manager for the Scene revision (identity, status, targets, control
    # state) wait for it and are not used while it is frozen.
    with _dual_robot_stack() as stack:
        _load_scenario(stack, GROUPED_SCENARIO)
        applied = _save_and_reopen_current_scenario(stack, GROUPED_SCENARIO)
        selector = _group_selector(applied["program_binding_id"])
        assert stack.manager is not None
        manager_pid = stack.manager.pid
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as composer:
            started = _start_run(
                stack, scenario_id=applied["scenario_id"],
                source_document_digest=applied["source_document_digest"], applied=applied,
            )
            program_run_id = started["capture"]["program_run_id"]
            _wait_kernel_attention_reconciled(stack)
            _start_motion(composer, started, request_id="frozen-manager.motion-start")
            first_ids = {event["operation_id"]
                         for event in _operation_acceptances(stack, program_run_id)}
            _set_scale(composer, selector, 0.05, "frozen-manager.slow-motion")
            _wait_scale_applied(composer, selector, 0.05)
            native = HostProbe(stack.execution_run_root, timeout_seconds=5.0)
            native_start = native.identity()["identity"]["application_start_id"]
            executing = _executing_operation_ids(native, first_ids)
            # Read before the freeze: the client holds the start it built
            # its requests against, as the operator's screen does.
            start = _application_start_id(composer)

            def control() -> dict[str, Any]:
                return {
                    "request_key": _request_key(),
                    "application_start_id": start,
                    "source_label": "dual_robot_grouped_process_test",
                    "program_run_id": program_run_id,
                }

            # 1. Program motion Stop with the Manager frozen.
            os.kill(manager_pid, signal.SIGSTOP)
            try:
                time.sleep(3.0)
                composer.program_run_motion_stop(program_run_id, {
                    **control(),
                    "reason": "Stop with the Manager frozen",
                    "group_ids": ["robot_group"],
                })
                _wait_operations_stopped(native, executing)
            finally:
                os.kill(manager_pid, signal.SIGCONT)

            cycle, selections = _wait_group_held(composer, program_run_id, "robot_group")
            # Answered at acceptance (OD-214): followed to `succeeded`.
            _runner_command_succeeded(composer, composer.program_run_motion_resume(program_run_id, {
                **control(),
                "expected_hold_revision": selections["hold_revision"],
                "reason": "resume before the next frozen-Manager Stops",
                "group_ids": ["robot_group"],
            }))
            resumed_ids = {event["operation_id"]
                           for event in _operation_acceptances(
                               stack, program_run_id, minimum=len(first_ids) + 2)} - first_ids
            resumed = _executing_operation_ids(native, resumed_ids)

            # 2. Operation Stop and 3. Halt with the Manager frozen.
            os.kill(manager_pid, signal.SIGSTOP)
            try:
                time.sleep(3.0)
                target = sorted(resumed)[0]
                operation = native.read(target)["operation"]
                composer.stop_operations({
                    "application_start_id": start,
                    "request_context": {
                        "request_key": _request_key(),
                        "source_label": "dual_robot_grouped_process_test",
                    },
                    "operations": [{
                        "operation_id": target,
                        "expected_operation_revision": operation["operation_revision"],
                    }],
                    "reason": "operation Stop with the Manager frozen",
                })
                _wait_operations_stopped(native, {target})
                # Halt names no run: every operation stops, the Program freezes.
                composer.halt({
                    "request_context": {
                        "request_key": _request_key(),
                        "source_label": "dual_robot_grouped_process_test",
                    },
                })
                _wait_operations_stopped(native, resumed_ids)
            finally:
                os.kill(manager_pid, signal.SIGCONT)
            # Three Stops were accepted by the Kernel while the Manager was frozen.
            def accepted_stops(events: list[dict[str, Any]]) -> list[dict[str, Any]]:
                return [event for event in events
                        if event["record_kind"] == "stop_event_accepted"]

            stops = accepted_stops(_native_events_when(
                stack, lambda events: len(accepted_stops(events)) >= 3))
            assert len(stops) >= 3, stops
            # Nothing exited and the same execution owner still answers.
            assert stack.manager.poll() is None
            assert native.identity()["identity"]["application_start_id"] == native_start


def test_separate_group_stop_does_not_stop_the_other_robot() -> None:
    with _dual_robot_stack() as stack:
        applied, catalog_revision = _load_scenario(stack, ISOLATION_SCENARIO)
        lite6_selector = {
            "program_binding_id": applied["program_binding_id"],
            "component_id": "lite6_robot",
            "command_target_id": "arm",
        }
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as client:
            started = _start_run(
                stack,
                scenario_id=ISOLATION_SCENARIO,
                source_document_digest=catalog_revision,
                applied=applied,
            )
            program_run_id = started["capture"]["program_run_id"]
            _wait_kernel_attention_reconciled(stack)
            _start_motion(
                client,
                started,
                request_id="dual-robot.isolation.motion-start",
            )
            accepted = _operation_acceptances(stack, program_run_id)
            accepted_by_target = {
                _participant_target(event["payload"]["intent"]["participants"][0]): event
                for event in accepted
            }
            assert set(accepted_by_target) == {("lite6_robot", "arm"), ("ur5e_robot", "arm")}

            _set_scale(client, lite6_selector, 0.1, "dual-robot.isolation.scale")
            scale_status = _wait_scale_applied(client, lite6_selector, 0.1)
            assert scale_status["requested_scale"] == 0.1
            assert scale_status["effective_scale"] == 0.1

            start = _application_start_id(client)
            stop = client.program_run_motion_stop(
                program_run_id,
                {
                    "request_key": _request_key(),
                    "application_start_id": start,
                    "source_label": "dual_robot_grouped_process_test",
                    "program_run_id": program_run_id,
                    "reason": "qualify separate-group isolation",
                    "group_ids": ["lite6_arm"],
                },
            )
            assert stop["ok"] is True, stop
            _wait_group_held(client, program_run_id, "lite6_arm")

            native_events = _native_events_when(stack, lambda events: any(
                event["record_kind"] == "stop_event_accepted"
                and event["payload"]["event_id"] == stop["accepted"]["stop"]["event_id"]
                for event in events
            ))
            stop_events = [
                event
                for event in native_events
                if event["record_kind"] == "stop_event_accepted"
                and event["payload"]["event_id"] == stop["accepted"]["stop"]["event_id"]
            ]
            assert len(stop_events) == 1, [
                event["payload"]
                for event in native_events
                if event["record_kind"] == "stop_event_accepted"
            ]
            affected = stop_events[0]["payload"]["covered"]
            assert len(affected) == 1
            assert affected[0]["operation_id"] == (
                accepted_by_target[("lite6_robot", "arm")]["operation_id"]
            )
            assert affected[0]["operation_id"] != (
                accepted_by_target[("ur5e_robot", "arm")]["operation_id"]
            )

            _set_scale(client, lite6_selector, 1.0, "dual-robot.isolation.restore-scale")
            restored_scale = client.runtime_scale_control(lite6_selector)[
                "runtime_scale_control"
            ]
            assert restored_scale["requested_scale"] == 1.0
            assert restored_scale["effective_scale"] is None

            cycle = client.program_cycle_status()
            selections = cycle["runtime_controls"]["execution_selections"]
            reply = client.program_run_motion_resume(
                program_run_id,
                {
                    "request_key": _request_key(),
                    "application_start_id": start,
                    "source_label": "dual_robot_grouped_process_test",
                    "program_run_id": program_run_id,
                    "expected_hold_revision": selections["hold_revision"],
                    "reason": "resume only the selected robot",
                    "group_ids": ["lite6_arm"],
                },
            )
            # Answered at acceptance (OD-214): the run as the cycle status
            # showed it when the resume's row ended `succeeded`.
            resumed = _runner_command_succeeded(client, reply)[1]["run"]
            assert resumed["state"] == "running"
            terminal = _wait_run_state(client, program_run_id, {"succeeded"})
            assert terminal["state"] == "succeeded"
            _reset_cycle(client, program_run_id)



def _assert_stored_authoring_apply_without_linked_children(
    stack: ProcessStack, status: dict[str, Any]
) -> None:
    """Observe the owned journal; this read never acquires or constructs authority."""
    from contextlib import closing
    import sqlite3

    assert status["state"] == "succeeded", status
    revision = status["candidate_projection_revision"]
    journal = stack.manager_root / "manager-apply-journal.sqlite3"
    assert journal.is_file(), journal
    with closing(sqlite3.connect(journal.resolve().as_uri() + "?mode=ro", uri=True)) as connection:
        connection.execute("BEGIN")
        assert connection.execute(
            "SELECT schema_id,schema_version,cell_id FROM apply_journal_metadata WHERE singleton=1"
        ).fetchone() == (
            "manyforge.internal.component-manager.apply-journal.v27", 27, stack.cell_id
        )
        key = (status["apply_id"], status["apply_generation"])
        rows = connection.execute(
            "SELECT request_key,candidate_retained_bundle_id,candidate_graph_revision,"
            "parent_authoring_claim,expected_admission_generation FROM manager_apply_intents "
            "WHERE apply_id=? AND apply_generation=?", key,
        ).fetchall()
        assert len(rows) == 1, (key, rows)
        request_key, bundle, graph, parent, direct_generation = rows[0]
        # 16-byte key column instead of (owner epoch, request id) (contract 1.7).
        assert request_key == bytes.fromhex(status["request_key"])
        assert (bundle, graph) == (revision["retained_bundle_id"], revision["graph_revision"])
        assert isinstance(parent, bytes) and parent, rows
        assert direct_generation is None, rows
        # Nothing is journaled for lifecycle any more; the v17 bring-up
        # plan and child-proof tables are gone from the v22 journal.
        for table in ("manager_apply_bring_up_plans", "manager_apply_bring_up_child_proofs"):
            assert connection.execute(
                "SELECT count(*) FROM sqlite_master WHERE type='table' AND name=?", (table,)
            ).fetchone() == (0,), (key, table)


def _observe_authoring_mock_controllers(
    stack: ProcessStack, component_id: str, state: str, label: str
) -> dict[str, Any]:
    """Reuse the strict process fixture's actual CM/JSB/model/command observer."""
    import subprocess

    helper = Path(__file__).resolve().parents[2] / "manyforge_deployment/test/prepare_activation_tool.py"
    assert helper.is_file(), helper
    output = stack.root / f"{label}.{component_id}.ros-observation.json"
    log_path = stack.root / f"{label}.{component_id}.ros-observation.log"
    with log_path.open("wb") as log:
        result = subprocess.run(
            [sys.executable, str(helper), "--observe-manager-ros",
             "--execution-root", str(stack.execution_run_root),
             "--component", component_id, "--gripper-component", MOUNTED_GRIPPER[component_id],
             "--state", state,
             "--label", f"{label}.{component_id}", "--output", str(output)],
            stdout=log, stderr=subprocess.STDOUT, timeout=15.0, check=False,
        )
    assert result.returncode == 0, log_path.read_text(encoding="utf-8", errors="replace")
    evidence = json.loads(output.read_text(encoding="utf-8"))
    assert evidence["controllers"][evidence["arm_controller"]]["state"] == state, evidence
    assert evidence["controllers"][evidence["gripper_controller"]]["state"] == state, evidence
    if state == "inactive":
        assert evidence["gripper_submit_refusal"]["ok"] is False, evidence
    return evidence


def _commit_authoring_scene_object(
    stack: ProcessStack, operation: dict[str, Any], label: str
) -> dict[str, Any]:
    with HeadlessHttpClient(stack.base_url, timeout_seconds=20.0) as headless:
        scene = headless.scene()["logical_scene"]
        request = {
            "application_start_id": stack.application_start_id,
            "request_context": {
                "request_key": _request_key(),
                "source_label": "dual_robot_authoring_apply_fixture",
            },
            "expected_projection_revision": scene["payload"]["access"]["active_projection"],
            "operation": operation,
        }
        if operation["kind"] == "add_object":
            request["expected_admission_generation"] = stack.wait_authoring_admission(
                expected_allowed=True
            )["admission_generation"]
        else:
            assert operation["kind"] in {"attach_carried_object", "detach_carried_object"}, operation
            # Runtime Attach and Detach use the actual owner/projection CAS.
        committed = headless.commit_scene_transaction(request)
        assert committed["ok"] is True, committed
        deadline = time.monotonic() + 20.0
        while True:
            snapshot = headless.scene()["logical_scene"]["payload"]["snapshot"]
            if snapshot["revision"] == committed["committed_projection_revision"]["scene_revision"]:
                return snapshot
            assert time.monotonic() < deadline, (committed, snapshot)
            time.sleep(0.01)


def _strict_authoring_mock_apply(stack: ProcessStack, *, single: bool) -> None:
    component_ids = ["lite6_robot"] if single else ["lite6_robot", "ur5e_robot"]
    scenario_path = _write_mixed_variants(stack, ("solo",))["solo"] if single else None

    def scene_content(snapshot: dict[str, Any]) -> dict[str, Any]:
        # Revisions advance on every initialization; compare what is in it.
        return {"objects": sorted(row["scene_resource_id"] for row in snapshot["objects"]),
                "carried_object_attachments": snapshot["carried_object_attachments"]}

    def configured_inactive(status: dict[str, Any], *, initial: bool) -> None:
        _assert_stored_authoring_apply_without_linked_children(stack, status)
        with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
            # V2-6: after any Apply the affected components are prepared,
            # never enabled; Enable stays the operator's action.
            states = _component_states(headless)
            for component in component_ids:
                assert states[component]["lifecycle"] == "prepared", states[component]
            # Every Applied component has a target row: robot controller owners
            # and mounted grippers are components too (ARCHITECTURE.md "Robot
            # controllers: owners and members", CHANGELOG
            # 0.2.0 "Tools as components").
            applied_ids = {row["component_id"] for row in headless.components()}
            assert set(component_ids) <= applied_ids, applied_ids
            targets = headless.execution_targets()["targets"]["components"]
            assert {row["controllable_component_id"] for row in targets} == applied_ids, targets
            assert len(targets) == len(applied_ids), targets
            assert all(row["availability"]["command_eligible"] is False for row in targets), targets
        for component in component_ids:
            _observe_authoring_mock_controllers(stack, component, "inactive", "first-load" if initial else "reload")
        # Load initializes the Scene from the project (ARCHITECTURE.md
        # "Scene authority and initialization"): operator-added objects and
        # attachments from before the Load are gone.
        with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
            snapshot = headless.scene()["logical_scene"]["payload"]["snapshot"]
        assert not {"authoring_world_marker", "authoring_carried_marker"} & set(
            scene_content(snapshot)["objects"]), snapshot
        assert snapshot["carried_object_attachments"] == [], snapshot

    _load_scenario(
        stack, GROUPED_SCENARIO, scenario_path=scenario_path,
        on_configuration_applied=lambda status: configured_inactive(status, initial=True),
    )
    for component in component_ids:
        _observe_authoring_mock_controllers(stack, component, "active", "first-activate")
    with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
        (component,) = [row for row in headless.execution_targets()["targets"]["components"]
                        if row["controllable_component_id"] == "lite6_robot"]
        (motion,) = [row for row in component["targets"] if row["presentation"] == "motion"]

    def add_markers() -> None:
        for resource in ("authoring_world_marker", "authoring_carried_marker"):
            _commit_authoring_scene_object(stack, {
                "kind": "add_object", "scene_resource_id": resource,
                "shape": {"type": "box", "box_dimensions_m": {"x_m": 0.02, "y_m": 0.02, "z_m": 0.02}},
                "pose": {"position_m": {"x_m": 3.0 if resource == "authoring_world_marker" else 3.2,
                                        "y_m": 0.0, "z_m": 0.0},
                         "orientation": {"x": 0.0, "y": 0.0, "z": 0.0, "w": 1.0}},
                "frame_ref": {"kind": "cell_frame", "cell_id": stack.cell_id},
            }, resource)

    add_markers()
    attachment = {
        "kind": "attach_carried_object", "carried_object_attachment_id": "authoring_marker_attachment",
        "scene_resource_id": "authoring_carried_marker", "controllable_component_id": "lite6_robot",
        "command_target_id": motion["command_target_id"],
        "frame_role_id": motion["command"]["base_frame"]["frame_id"],
        # Both real Scenario inputs have no structural component attachments;
        # the installed arm's base path crosses none. No touch exemptions.
        "touch_body_roles": [], "expected_component_attachment_revisions": [],
    }
    preserved = _commit_authoring_scene_object(stack, attachment, "attach")
    # The project's own Scene objects (ground, wall) are there too.
    assert {"authoring_world_marker", "authoring_carried_marker"} <= {
        row["scene_resource_id"] for row in preserved["objects"]
    }, preserved
    assert len(preserved["carried_object_attachments"]) == 1, preserved
    assert preserved["carried_object_attachments"][0]["scene_resource_id"] == "authoring_carried_marker", preserved
    for component in component_ids:
        _disable_for_reload(stack, component)
    _load_scenario(
        stack, GROUPED_SCENARIO, scenario_path=scenario_path,
        on_configuration_applied=lambda status: configured_inactive(status, initial=False),
    )
    for component in component_ids:
        _observe_authoring_mock_controllers(stack, component, "active", "reload-activate")
    # The reload initialized the Scene; author the markers and attachment again
    # on the replacement composition.
    with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
        (component,) = [row for row in headless.execution_targets()["targets"]["components"]
                        if row["controllable_component_id"] == "lite6_robot"]
        (motion,) = [row for row in component["targets"] if row["presentation"] == "motion"]
    attachment["command_target_id"] = motion["command_target_id"]
    attachment["frame_role_id"] = motion["command"]["base_frame"]["frame_id"]
    add_markers()
    preserved = _commit_authoring_scene_object(stack, attachment, "attach-after-reload")
    assert len(preserved["carried_object_attachments"]) == 1, preserved

    # Direct Headless attach/detach uses the committed revision and the
    # attachment's actual revision after the replacement composition.
    for index in range(2):
        (carried,) = preserved["carried_object_attachments"]
        detached = _commit_authoring_scene_object(stack, {
            "kind": "detach_carried_object",
            "carried_object_attachment_id": carried["carried_object_attachment_id"],
            "expected_carried_object_attachment_revision": carried["carried_object_attachment_revision"],
            "pose": {"position_m": {"x_m": 3.2, "y_m": 0.0, "z_m": 0.0},
                     "orientation": {"x": 0.0, "y": 0.0, "z": 0.0, "w": 1.0}},
            "frame_ref": {"kind": "cell_frame", "cell_id": stack.cell_id},
        }, f"detach-{index}")
        assert detached["carried_object_attachments"] == [], detached
        assert detached["revision"] != preserved["revision"]
        if index == 0:
            preserved = _commit_authoring_scene_object(stack, attachment, "reattach")
            assert len(preserved["carried_object_attachments"]) == 1, preserved
        else:
            with HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless:
                assert headless.scene()["logical_scene"]["payload"]["snapshot"] == detached


def test_authoring_single_mock_apply_preserves_scene_and_stays_inactive_until_activate() -> None:
    with _dual_robot_stack() as stack:
        _strict_authoring_mock_apply(stack, single=True)


def test_authoring_two_mock_apply_preserves_scene_and_stays_inactive_until_activate() -> None:
    with _dual_robot_stack() as stack:
        _strict_authoring_mock_apply(stack, single=False)


def _deployment_apply_retention_case(stack: ProcessStack, kind: str) -> None:
    """Apply one Draft change without the New implicit in Scenario Load."""
    from manyforge_headless_api.tests.test_models import _planning_motion

    _load_scenario(stack, GROUPED_SCENARIO)
    native = HostProbe(stack.execution_run_root, timeout_seconds=5.0)
    with HeadlessHttpClient(stack.base_url, timeout_seconds=30.0) as headless, HeadlessHttpClient(
        stack.composer_url, timeout_seconds=30.0
    ) as composer:
        before = native.diagnostics()["status"]
        identity = before["identity"]
        component = next(c for c in before["targets"]["components"]
                         if c["controllable_component_id"] == "lite6_robot")
        target = next(t for t in component["targets"] if t["presentation"] == "motion")
        key = ("lite6_robot", target["command_target_id"], target["operation_capability_id"])

        def retained_row() -> dict[str, Any]:
            response = native.observation()
            assert response.get("ok") is True, response
            rows = [row for row in response["observation"]["targets"] if (
                row["controllable_component_id"], row["command_target_id"],
                row["operation_capability_id"]) == key]
            assert len(rows) == 1, response
            return rows[0]

        before_row = retained_row()
        before_state = deepcopy(_component_states(headless)["lite6_robot"])
        assert before_state["lifecycle"] == "enabled", before_state
        assert "action" not in before_state and before_state.get("last_action"), before_state
        publication = headless.manager_status()["status"]["active"]["publication"]
        before_bundle = headless.runtime()["active_retained_bundle_id"]

        observed = next(row["observed"] for row in before["control_state"]["observed_targets"]
                        if (row["controllable_component_id"], row["command_target_id"],
                            row["operation_capability_id"]) == key)
        command = target["command"]
        manual = command["manual_control"]
        positions = list(observed["positions_rad"])
        positions[0] += 0.03
        intent = {
            "application_start_id": stack.application_start_id,
            "request_context": {"request_key": _request_key(), "source_label": "composer_ui"},
            "program_revision": manual["program_revision"],
            # Manual work names no Program run (it has none).
            "program_binding_id": manual["program_binding_id"],
            "expected_graph_revision": identity["graph_revision"],
            "expected_retained_bundle_id": identity["retained_bundle_id"], "expected_scene_revision": None,
            "participants": [{"target": command["target"], "required_capability_id": target["operation_capability_id"],
                "action_span": None, "payload": _planning_motion("retained-apply-baseline", {
                    "kind": "joint_goal", "joint_names": [joint["source_joint_name"] for joint in command["joints"]],
                    "positions_rad": positions}) | {"base_frame": command["base_frame"],
                    "tcp_endpoint": {"kind": "current"}, "speed_profile": {"velocity_scale": 1.0,
                    "acceleration_scale": 1.0, "max_tcp_linear_speed_mps": None},
                    "timeouts": {"planning_timeout_s": 2.0, "execution_timeout_s": 10.0}}}]}
        assert headless.preview_motion(intent)["preview_receipt"]["commit_eligible"] is True

        workspace = composer.request("GET", "/api/deployment/workspace")
        draft = workspace["draft"]
        components = draft["document"]["components"]
        index = next(i for i, row in enumerate(components) if row["component_id"] == "ur5e_robot")
        if kind == "replace":
            path = ["components", index, "configuration", "runtime_configuration", "initial_joint_positions_rad", 0]
            value: Any = 0.1
        else:
            path = ["components", index, "root_pose_in_cell", "position_m"]
            value = MOVED_UR5E_ROOT_POSITION_M
        with _composer_snapshot_stream(stack, client_id=f"retained-apply-{kind}") as snapshots:
            program = composer.request("GET", "/api/program/draft")
            snapshot = _matching_composer_snapshot(snapshots, program)
            fence = _composer_fence(
                snapshot, application_start_id=stack.application_start_id,
                request_id=f"retained-apply.{kind}.edit")
            fence.update({"draftId": draft["id"], "expectedDraftRevision": draft["revision"]})
            composer.request("POST", "/api/deployment/draft/mutations", body={**fence, "path": path, "value": value})
        preview = composer.request("POST", "/api/deployment/preview", body={})
        dispositions = {row["component_id"]: row["disposition"] for row in preview["components"]}
        assert dispositions["lite6_robot"] == "retain", preview
        assert dispositions["ur5e_robot"] == ("replace" if kind == "replace" else "retain"), preview
        stop = threading.Event()
        rows: list[dict[str, Any]] = []
        def read_during_apply() -> None:
            while not stop.is_set():
                rows.append(retained_row())
        with ThreadPoolExecutor(max_workers=1) as pool:
            reader = pool.submit(read_during_apply)
            try:
                # Answered at acceptance (OD-214): read during the whole Apply,
                # until its row ended.
                applied_result = _apply_command(
                    composer, "/api/deployment/apply", {"scope": preview["scope"]},
                    timeout_seconds=30.0,
                )
            finally:
                stop.set()
                reader.result(timeout=10.0)
        assert applied_result["end"]["outcome"] == "succeeded", applied_result
        assert headless.manager_status()["status"]["active"]["publication"] != publication
        assert headless.runtime()["active_retained_bundle_id"] != before_bundle
        after = native.diagnostics()["status"]
        assert after["identity"]["application_start_id"] == identity["application_start_id"]
        after_state = _component_states(headless)["lite6_robot"]
        assert after_state["lifecycle"] == "enabled" and after_state.get("last_action") == before_state["last_action"]
        rows.append(retained_row())
        previous_sequence = before_row["source_sequence"]
        for row in rows:
            assert row["source_sequence"] >= previous_sequence, row
            previous_sequence = row["source_sequence"]
            assert row["source_epoch"] == before_row["source_epoch"], row
            assert row["source_sequence"] >= before_row["source_sequence"], row
            assert row["source_joint_names"] == before_row["source_joint_names"], row
            assert row["compiled_joint_names"] == before_row["compiled_joint_names"], row
        # The Apply's component rows are no longer replied: the confirmed
        # Preview names the same dispositions.
        replaced = [row["component_id"] for row in preview["components"]
                    if row["disposition"] in {"replace", "add"}]
        if replaced:
            states = _component_states(headless)
            enable = [cid for cid in replaced if states[cid]["lifecycle"] == "prepared" and cid not in owner_ids(list(states.values()))]
            if enable:
                headless.component_actions("enable", enable)
                _wait_components_reached_requested_target(stack, enable)
        applied = composer.program_applied()
        started = _start_run(stack, scenario_id=applied["scenario_id"],
                             source_document_digest=applied["source_document_digest"], applied=applied)
        run = started["capture"]["program_run_id"]
        _wait_kernel_attention_reconciled(stack)
        _start_motion(composer, started, request_id=f"retained-apply.{kind}.motion")
        terminal = _wait_run_state(composer, run, {"succeeded", "failed", "intervention_required", "stopped"})
        if kind == "replace":
            assert terminal["state"] == "succeeded", terminal
            accepted = _operation_acceptances(stack, run)
            assert {_participant_target(event["payload"]["intent"]["participants"][0]) for event in accepted} == {("lite6_robot", "arm"), ("ur5e_robot", "arm")}
            _reset_cycle(composer, run)
        else:
            assert terminal["state"] != "succeeded", terminal
            def ur5e_accepted(events: list[dict[str, Any]]) -> set[int]:
                return {event["operation_id"] for event in events
                        if event["record_kind"] == "operation_accepted" and
                        _participant_target(event["payload"]["intent"]["participants"][0]) == ("ur5e_robot", "arm")}

            operations = ur5e_accepted(_native_events_when(
                stack, lambda events: len(ur5e_accepted(events)) >= 4))
            assert len(operations) == 4, operations
            for operation in operations:
                evidence = json.dumps(native.read(operation), sort_keys=True)
                assert "native_goal_state_collision" in evidence and "validation_collision" not in evidence, evidence


def test_deployment_apply_retains_enabled_robot_and_plans_after_peer_replacement() -> None:
    with _dual_robot_stack() as stack:
        _deployment_apply_retention_case(stack, "replace")


def test_deployment_apply_retained_robot_uses_candidate_cell_collision_model() -> None:
    with _dual_robot_stack() as stack:
        _deployment_apply_retention_case(stack, "move")
