"""Closed, effect-free native target-query wire and evidence contracts."""

from copy import deepcopy

import pytest
from fastapi.testclient import TestClient
from pydantic import ValidationError

from manyforge_headless_api.app import create_app
from manyforge_headless_api.execution import ExecutionCommandClient
from manyforge_headless_api.tests.fake_gateway import FakeGateway
from manyforge_headless_api.models import TargetObservationQuery
from manyforge_headless_api.native import HeadlessApiError
from manyforge_headless_api.tests.test_app import FakeCore, FakeManager, _service


def _query(kind="frame_pose"):
    return {
        "schema_version": "manyforge.target_observation_query.v3",
        "program_binding_id": "sha256:" + "a" * 64,
        "target": {"component_id": "robot", "command_target_id":
                   "arm" if kind == "frame_pose" else "gripper"},
        "kind": kind,
        **({"frame": {"component_id": "robot", "frame_id": "tcp"}}
           if kind == "frame_pose" else {}),
    }


def _response(query, coordinate_kind="angular_rad"):
    value = (
        {
            "position_m": {"x_m": 0.1, "y_m": 0.2, "z_m": 0.3},
            "orientation": {"x": 0.0, "y": 0.0, "z": 0.0, "w": 1.0},
        }
        if query["kind"] == "frame_pose"
        else {
            "state": "completed",
            "command_id": 1,
            "generation": 2,
            "revision": 3,
            "active_control_configuration_id": "configuration.1",
            "active_control_configuration_generation": 4,
            "source_id": "gripper.provider.1",
            "source_revision": "sha256:" + "b" * 64,
            "source_epoch": "source.1",
            "grasp_confirmed": None,
            "observed_position": {
                "kind": coordinate_kind,
                "value_rad" if coordinate_kind == "angular_rad" else "value_m": 0.02,
            },
        }
    )
    return {
        "ok": True,
        "command": "query_target",
        "api_version": "manyforge.execution_command_response.v8",
        "target_observation": {
            **query,
            "schema_version": "manyforge.target_observation.v3",
            "source_epoch": "source.1",
            "source_sequence": 7,
            "value": value,
        },
    }


def _client(response):
    requests = []

    def exchange(request):
        requests.append(deepcopy(request))
        return deepcopy(response)

    client = ExecutionCommandClient(FakeGateway(exchange))
    return client, requests


@pytest.mark.parametrize(
    "kind,coordinate",
    [
        ("frame_pose", "angular_rad"),
        ("gripper_status", "angular_rad"),
        ("gripper_status", "linear_m"),
    ],
)
def test_query_has_one_exact_read_and_preserves_typed_owner_evidence(kind, coordinate):
    query = _query(kind)
    response = _response(query, coordinate)
    client, requests = _client(response)
    assert client.query_target(TargetObservationQuery.model_validate(query)) == response
    assert requests == [
        {
            "api_version": "manyforge.execution_command.v6",
            "command": "query_target",
            "query": query,
        }
    ]


def test_frame_query_may_request_an_exact_relative_frame():
    query = {**_query(), "relative_to_frame": {"component_id": "robot", "frame_id": "base"}}
    response = _response(query)
    client, requests = _client(response)

    assert client.query_target(TargetObservationQuery.model_validate(query)) == response
    assert requests[0]["query"] == query


def test_frame_pose_http_read_preserves_the_relative_frame_and_fresh_pose():
    query = {**_query(), "relative_to_frame": {"component_id": "robot", "frame_id": "base"}}
    owner_result = _response(query)
    execution, requests = _client(owner_result)
    with TestClient(create_app(service=_service(FakeCore(), FakeManager(), execution))) as client:
        response = client.post("/api/execution/frame-pose", json=query)
        crossed = client.post("/api/execution/frame-pose", json=_query("gripper_status"))
        extra = client.post("/api/execution/frame-pose", json={**query, "signal": None})

    assert response.status_code == 200
    assert response.json() == owner_result
    assert crossed.status_code == 422 and extra.status_code == 422
    assert requests == [{
        "api_version": "manyforge.execution_command.v6",
        "command": "query_target",
        "query": query,
    }]


@pytest.mark.parametrize(
    "binding,code,reason,status",
    [
        ("sha256:" + "a" * 64, "invalid_request", "observation_stale", 400),
        ("sha256:" + "b" * 64, "execution_target_observation_unavailable",
         "observation_owner_missing", 503),
    ],
)
def test_frame_pose_http_read_keeps_typed_owner_refusal(binding, code, reason, status):
    query = {**_query(), "program_binding_id": binding}
    error = {"code": code, "reason": reason, "details": {}, "producer": "kernel"}
    execution, requests = _client({"ok": False, "command": "query_target", "error": error})
    with TestClient(create_app(service=_service(FakeCore(), FakeManager(), execution))) as client:
        response = client.post("/api/execution/frame-pose", json=query)

    assert response.status_code == status
    detail = response.json()["detail"]
    assert {field: detail[field] for field in error} == error
    assert len(requests) == 1
    assert requests[0]["query"] == query


@pytest.mark.parametrize(
    "change",
    [
        {"kind": "dispatch"},
        # Query v3 names no owner epoch (contract 1.16.4, rule 1).
        {"owner_epoch": "owner.1"},
        {"program_binding_id": "other"},
        {"target": {"component_id": "", "command_target_id": "arm"}},
        {"frame": None},
        {"request_key": "0" * 32},
        {"schema_version": "manyforge.target_observation_query.v1"},
    ],
)
def test_query_rejects_unknown_or_crossed_request_shapes(change):
    with pytest.raises(ValidationError):
        TargetObservationQuery.model_validate({**_query(), **change})


def test_gripper_query_cannot_name_an_arbitrary_frame():
    with pytest.raises(ValidationError):
        TargetObservationQuery.model_validate(
            {**_query("gripper_status"), "frame": {"component_id": "robot", "frame_id": "tcp"}}
        )
    with pytest.raises(ValidationError):
        TargetObservationQuery.model_validate(
            {
                **_query("gripper_status"),
                "relative_to_frame": {"component_id": "robot", "frame_id": "base"},
            }
        )


def test_owner_rejection_is_not_retried_or_replaced_by_cached_state():
    client, requests = _client(
        {
            "ok": False,
            "error": {
                "code": "observation_expired",
                "message": "source is not current",
            },
        }
    )
    with pytest.raises(HeadlessApiError) as caught:
        client.query_target(TargetObservationQuery.model_validate(_query()))
    assert caught.value.code == "observation_expired"
    assert len(requests) == 1


_FRAME = {"component_id": "robot.2", "frame_id": "tcp"}


def _transform_query(**change):
    return {
        "schema_version": "manyforge.target_observation_query.v3",
        "program_binding_id": "sha256:" + "a" * 64,
        "kind": "frame_transform",
        "pose": {
            "position_m": {"x_m": 0.1, "y_m": 0.0, "z_m": 0.2},
            "orientation": {"x": 0.0, "y": 0.0, "z": 0.0, "w": 1.0},
        },
        "source_frame": {"type": "component_frame", "frame": _FRAME},
        "target_frame": {"type": "cell_frame"},
        **change,
    }


def _transform_response(query):
    return {
        "ok": True,
        "command": "query_target",
        "api_version": "manyforge.execution_command_response.v8",
        "target_observation": {
            **query,
            "schema_version": "manyforge.target_observation.v3",
            "evaluated_at_ns": "18446744073",
            "scene_revision": {
                "scene_id": "sha256:" + "c" * 64,
                "revision_id": 3,
                "content_hash": "sha256:" + "d" * 64,
            },
            "resolution_evidence_digests": ["sha256:" + "e" * 64],
            "value": {
                "position_m": {"x_m": 1.0, "y_m": 2.0, "z_m": 3.0},
                "orientation": {"x": 0.0, "y": 0.0, "z": 0.0, "w": 1.0},
            },
        },
    }


def test_frame_transform_names_two_frames_and_no_target_and_keeps_its_answer_shape():
    query = _transform_query()
    response = _transform_response(query)
    client, requests = _client(response)

    assert client.query_target(TargetObservationQuery.model_validate(query)) == response
    assert requests[0]["query"] == query


@pytest.mark.parametrize(
    "change",
    [
        {"target": {"component_id": "robot", "command_target_id": "arm"}},
        {"frame": {"component_id": "robot", "frame_id": "tcp"}},
        {"pose": None},
        {"target_frame": None},
        {"source_frame": {"type": "component_frame"}},
        {"source_frame": {"type": "pose", "pose": None}},
        {"source_frame": {"type": "component_frame", "frame": {}}},
    ],
)
def test_frame_transform_query_is_closed(change):
    with pytest.raises(ValidationError):
        TargetObservationQuery.model_validate(_transform_query(**change))
    with pytest.raises(ValidationError):
        TargetObservationQuery.model_validate({**_query(), "pose": _transform_query()["pose"]})


