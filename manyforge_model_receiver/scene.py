"""The model nodes' scene reads at the Manager, the scene owner (S2.6).

The runner read the logical scene through Headless HTTP (``/api/scene``,
``/api/scene/resource-poses/query``, ``/api/program/component-frame-lookup``).
The run path no longer passes through Headless (S1.10; OD-416 D2), so the
receiver reads the owner on ``manager-command.sock`` (M3) through the C++
gateway's binding (``manyforge_headless_py.Gateway``):

- ``scene_owner_read`` -> the projection revision and the snapshot (what the
  selection nodes and the ``state_json`` attachment read);
- ``scene_pose_query`` -> the carried objects' resolved poses;
- ``component_frame_lookup`` -> a model-supplied target frame's existence,
  a run-start read: the result is the reply's ``value`` (OD-467 (v)).

The port's checks are kept, read from the owner: the snapshot names the
captured deployment and its revision is the projection's; a pose answer of
the same Scene's newer revision is accepted, another lineage refused.
"""

from __future__ import annotations

from collections.abc import Mapping
from typing import Any, Final, Protocol

from manyforge_behavior.assistant_program_port import (
    HeadlessProgramSceneSource,
    ProgramAssistantPortError,
)


_POSE_RESPONSE_API: Final = "manyforge.scene_resource_pose_response.v1"


class ManagerGateway(Protocol):
    """``manyforge_headless_py.Gateway`` (Manager calls only)."""

    def manager(self, command: str, members: dict[str, Any] = ...) -> dict[str, Any]: ...


def _value(reply: Any, command: str) -> Mapping[str, Any]:
    if not isinstance(reply, Mapping) or reply.get("ok") is not True:
        error = reply.get("error") if isinstance(reply, Mapping) else None
        code = error.get("code") if isinstance(error, Mapping) else "manager_command_response_invalid"
        raise ProgramAssistantPortError(f"Manager {command} refused: {code}")
    return reply


class _ManagerSceneTransport:
    """The port's scene transport methods, answered by the Manager."""

    def __init__(self, gateway: ManagerGateway) -> None:
        self._gateway = gateway

    def owner_read(self) -> Mapping[str, Any]:
        return _value(self._gateway.manager("scene_owner_read", {}), "scene_owner_read")

    def resolve_scene_resources(self, query: Mapping[str, Any]) -> dict[str, Any]:
        reply = _value(
            self._gateway.manager(
                "scene_pose_query",
                {
                    "expected_projection_revision": dict(query["expected_projection_revision"]),
                    "scene_resource_ids": list(query["scene_resource_ids"]),
                },
            ),
            "scene_pose_query",
        )
        return {
            "api_version": _POSE_RESPONSE_API,
            "poses": reply.get("poses"),
            "projection_revision": reply.get("projection_revision"),
        }

    def lookup_component_frame(self, body: Mapping[str, Any]) -> dict[str, Any]:
        reply = self._gateway.manager("component_frame_lookup", dict(body))
        if isinstance(reply, Mapping) and reply.get("ok") is not True:
            error = reply.get("error") or {}
            failure = RuntimeError(error.get("message", "component frame lookup refused"))
            failure.code = error.get("code")  # type: ignore[attr-defined]
            raise failure
        # The Manager's run-start read envelope {api_version, ok, read, value}.
        if not (
            isinstance(reply, Mapping)
            and reply.get("read") == "component_frame_lookup"
            and isinstance(reply.get("value"), Mapping)
        ):
            raise ProgramAssistantPortError(
                "Manager component_frame_lookup refused: manager_command_response_invalid"
            )
        return dict(reply["value"])


def _project_vector(raw: Any) -> dict[str, Any]:
    if not isinstance(raw, Mapping) or set(raw) != {"x_m", "y_m", "z_m"}:
        raise ProgramAssistantPortError("Manager scene vector must contain x_m, y_m, z_m")
    return {"x": raw["x_m"], "y": raw["y_m"], "z": raw["z_m"]}


def _project_pose(raw: Any) -> dict[str, Any]:
    if not isinstance(raw, Mapping):
        raise ProgramAssistantPortError("Manager scene pose must be an object")
    orientation = raw.get("orientation")
    if not isinstance(orientation, Mapping) or set(orientation) != {"x", "y", "z", "w"}:
        raise ProgramAssistantPortError("Manager scene pose orientation must contain x, y, z, w")
    return {
        "position_m": _project_vector(raw.get("position_m")),
        "orientation_xyzw": [
            orientation["x"],
            orientation["y"],
            orientation["z"],
            orientation["w"],
        ],
    }


def _project_shape(raw: Any) -> dict[str, Any]:
    if not isinstance(raw, Mapping):
        raise ProgramAssistantPortError("Manager scene collision shape must be an object")
    kind = raw.get("type")
    if kind == "box":
        return {"type": "box", "dimensions_m": _project_vector(raw.get("box_dimensions_m"))}
    if kind == "sphere":
        return {"type": "sphere", "radius_m": raw.get("sphere_radius_m")}
    if kind == "cylinder":
        return {
            "type": "cylinder",
            "height_m": raw.get("cylinder_height_m"),
            "radius_m": raw.get("cylinder_radius_m"),
        }
    if kind == "mesh":
        return {
            "type": "mesh",
            "resource_uri": raw.get("mesh_resource_uri"),
            "scale": _project_vector(raw.get("mesh_scale")),
        }
    raise ProgramAssistantPortError(f"Manager scene collision shape has unsupported type: {kind!r}")


def _project_object(raw: Any) -> dict[str, Any]:
    if not isinstance(raw, Mapping):
        raise ProgramAssistantPortError("Manager scene object must be an object")
    projected = dict(raw)
    raw_shapes = raw.get("collision_shapes")
    if not isinstance(raw_shapes, list):
        raise ProgramAssistantPortError("Manager scene object collision_shapes must be a list")
    projected["collision_shapes"] = [_project_shape(shape) for shape in raw_shapes]
    placement = raw.get("placement")
    if isinstance(placement, Mapping) and placement.get("kind") == "cell_fixed":
        fixed = dict(placement)
        fixed["pose_in_cell"] = _project_pose(placement.get("pose_in_cell"))
        projected["placement"] = fixed
    return projected


def _project_snapshot(snapshot: Mapping[str, Any]) -> dict[str, Any]:
    projected = dict(snapshot)
    raw_objects = snapshot.get("objects")
    if not isinstance(raw_objects, list):
        raise ProgramAssistantPortError("Manager scene snapshot objects must be a list")
    projected["objects"] = [_project_object(item) for item in raw_objects]
    return projected


class ManagerProgramSceneSource(HeadlessProgramSceneSource):
    """The port's scene source over the Manager's owner reads."""

    def __init__(self, gateway: ManagerGateway) -> None:
        transport = _ManagerSceneTransport(gateway)
        self._manager = transport
        # The base keeps the transport for the pose query and frame lookup.
        self._transport = transport

    def _snapshot(self, context: Any) -> tuple[str, Mapping[str, Any], Mapping[str, Any]]:
        reply = self._manager.owner_read()
        active = reply.get("projection_revision")
        snapshot = reply.get("logical_scene")
        if not isinstance(active, Mapping) or not isinstance(snapshot, Mapping):
            raise ProgramAssistantPortError("Manager scene owner read has no projection")
        if (
            active.get("retained_bundle_id") != context.retained_bundle_id
            or active.get("graph_revision") != context.graph_revision
        ):
            raise ProgramAssistantPortError(
                "logical scene differs from the captured Program deployment"
            )
        if dict(snapshot.get("revision") or {}) != dict(active.get("scene_revision") or {}):
            raise ProgramAssistantPortError("logical scene snapshot and active projection disagree")
        cell_id = snapshot.get("cell_id")
        if not isinstance(cell_id, str) or not cell_id:
            raise ProgramAssistantPortError("cell_id must be bounded non-empty text")
        return cell_id, active, _project_snapshot(snapshot)


__all__ = ["ManagerGateway", "ManagerProgramSceneSource"]
