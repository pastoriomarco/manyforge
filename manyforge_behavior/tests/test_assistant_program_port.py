"""Focused Program model-request and selection contracts."""

from __future__ import annotations

import json
from typing import Any

import pytest

from manyforge_behavior.assistant_program_port import (
    ProgramModelResponse,
)
from manyforge_behavior.scene_selection import (
    SceneSelectionError,
    build_scene_selection_context,
    validate_scene_selection,
)


_DIGEST_A = "sha256:" + "a" * 64


def _scene_object(
    resource_id: str,
    *,
    position: tuple[float, float, float],
    shape: str = "box",
    carried: bool = False,
) -> dict[str, Any]:
    collision_shape: dict[str, Any]
    if shape == "sphere":
        collision_shape = {"type": "sphere", "radius_m": 0.01}
    else:
        collision_shape = {
            "type": "box",
            "dimensions_m": {"x": 0.02, "y": 0.02, "z": 0.02},
        }
    placement = (
        {
            "kind": "carried",
            "carried_object_attachment_id": f"attachment.{resource_id}",
            "carried_object_attachment_revision": _DIGEST_A,
        }
        if carried
        else {
            "kind": "cell_fixed",
            "cell_id": "cell-a",
            "pose_in_cell": {
                "position_m": {
                    "x": position[0],
                    "y": position[1],
                    "z": position[2],
                },
                "orientation_xyzw": [0.0, 0.0, 0.0, 1.0],
            },
        }
    )
    return {
        "scene_resource_id": resource_id,
        "collision_shapes": [collision_shape],
        "placement": placement,
        "provider_evidence": None,
    }


def test_pure_selection_restores_deterministic_context_and_closed_validation() -> None:
    fields, encoded = build_scene_selection_context(
        selection_request_text="Select the sphere object.",
        scene_objects=[
            {
                **_scene_object(
                    "sphere_part", position=(0.4, -0.14, 0.009), shape="sphere"
                ),
                "pose_in_cell": {
                    "position_m": {"x": 0.4, "y": -0.14, "z": 0.009},
                    "orientation_xyzw": [0.0, 0.0, 0.0, 1.0],
                },
                "attached": False,
            },
            {
                **_scene_object("cube_part", position=(0.4, 0.14, 0.009)),
                "pose_in_cell": {
                    "position_m": {"x": 0.4, "y": 0.14, "z": 0.009},
                    "orientation_xyzw": [0.0, 0.0, 0.0, 1.0],
                },
                "attached": False,
            },
        ],
        candidate_object_ids=["sphere_part", "cube_part"],
        frame_id="cell-a",
    )

    assert set(fields) == {"candidate_object_ids", "selection_request_text"}
    context = {**fields, "scene_context_id": "scene-selection-1"}
    assert context["candidate_object_ids"] == ["cube_part", "sphere_part"]
    manifest = json.loads(encoded)
    assert manifest["spatial_semantics"]["rankings"][
        "left_to_right_by_base_y_desc"
    ] == ["cube_part", "sphere_part"]
    assert validate_scene_selection(
        selection_context=context,
        scene_context_json=encoded,
        selection_response={
            "confidence": 0.92,
            "matched_attributes": ["shape=sphere"],
            "outcome": "selected",
            "reason": "sphere requested",
            "selected_object_id": "sphere_part",
        },
    )["selected_object_id"] == "sphere_part"

    tampered = {**context, "candidate_object_ids": ["sphere_part"]}
    with pytest.raises(SceneSelectionError, match="manifest disagrees"):
        validate_scene_selection(
            selection_context=tampered,
            scene_context_json=encoded,
            selection_response={
                "confidence": 0.92,
                "matched_attributes": [],
                "outcome": "selected",
                "reason": "",
                "selected_object_id": "sphere_part",
            },
        )


@pytest.mark.parametrize(
    ("response", "reason_code"),
    [
        (
            {
                "confidence": 0.92,
                "matched_attributes": [],
                "outcome": "selected",
                "reason": "not in the candidate set",
                "selected_object_id": "table",
            },
            "selected_object_not_in_context",
        ),
        (
            {
                "confidence": 0.2,
                "matched_attributes": [],
                "outcome": "no_match",
                "reason": "",
                "selected_object_id": "",
            },
            "selection_no_match",
        ),
    ],
)
def test_selection_validation_preserves_authored_failure_policy(
    response: dict[str, Any],
    reason_code: str,
) -> None:
    fields, encoded = build_scene_selection_context(
        selection_request_text="Select the sphere object.",
        scene_objects=[
            {
                **_scene_object(
                    "sphere_part",
                    position=(0.4, -0.14, 0.009),
                    shape="sphere",
                ),
                "pose_in_cell": {
                    "position_m": {"x": 0.4, "y": -0.14, "z": 0.009},
                    "orientation_xyzw": [0.0, 0.0, 0.0, 1.0],
                },
                "attached": False,
            }
        ],
        candidate_object_ids=["sphere_part"],
        frame_id="cell-a",
    )
    context = {**fields, "scene_context_id": "scene-selection-1"}
    with pytest.raises(SceneSelectionError) as captured:
        validate_scene_selection(
            selection_context=context,
            scene_context_json=encoded,
            selection_response=response,
        )
    assert captured.value.reason_code == reason_code

    if response["outcome"] == "no_match":
        assert validate_scene_selection(
            selection_context=context,
            scene_context_json=encoded,
            selection_response=response,
            allow_no_match=True,
        )["outcome"] == "no_match"


def test_model_transport_response_rejects_unbounded_or_non_json_metadata() -> None:
    with pytest.raises(ValueError, match="model_version"):
        ProgramModelResponse(model_version="x" * 4_097)

    cyclic_usage: dict[str, Any] = {}
    cyclic_usage["cycle"] = cyclic_usage
    with pytest.raises(ValueError, match="finite acyclic JSON"):
        ProgramModelResponse(usage=cyclic_usage)

    with pytest.raises(ValueError, match="fixed byte bound"):
        ProgramModelResponse(usage={"detail": "x" * (64 * 1024)})
