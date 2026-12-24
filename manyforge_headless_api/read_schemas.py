"""Success bodies for public reads, shared by Headless, Composer and MCP."""

from __future__ import annotations

from functools import cache
import json
from pathlib import Path
from typing import Any

from fastapi import FastAPI
from fastapi.routing import APIRoute

_READS = {
    "/api/health": "HeadlessHealthRead",
    "/api/runtime": "RuntimeRead",
    "/api/components": "ComponentState[]",
    "/api/components/{component_id}/recover-enable/preflight": "RecoveryPreflight",
    "/api/cell/latch": "CellLatch",
    "/api/execution/global-rules": "GlobalRulesRead",
    "/api/execution/operation-progress": "OperationProgressRead",
    "/api/versions": "VersionsRead",
    "/api/error-catalog": "ErrorCatalogRead",
    "/api/io": "SignalSample[]",
    "/api/program/readiness": "ReadinessRead",
    "/api/cell/authoring-admission": "AuthoringAdmission",
    "/api/manager/status": "ManagerStatusProjection",
    "/api/manager/graph": "ManagerGraphProjection",
    "/api/manager/diff": "ManagerDiffRead",
    "/api/node-environment": "NodeEnvironmentProjection",
    "/api/skills": "SkillsRead",
    "/api/source-model": "SourceModelRead",
    "/api/source-model-context": "SourceModelContextRead",
    "/api/program/applied": "AppliedSelection",
    "/api/program/applied/status": "AppliedStatus",
    "/api/program/committed-activation": "CommittedActivation",
    "/api/program/diagnostics/health": "P1DiagnosticHealth",
    "/api/program/runs": "P2RunIndex",
    "/api/program/runs/{program_run_id}": "P2RunStatus",
    "/api/cycle/status": "CycleRead",
    "/api/control/state": "ControlRead",
    "/api/control/diagnostics": "ControlDiagnosticsRead",
    "/api/program/runs/{program_run_id}/runtime-controls": "P2RuntimeControlsProjection",
    "/api/program/runs/{program_run_id}/blackboard-values": "P1RuntimeBlackboardValues",
    "/api/program/persistent-values": "P1PersistentValues",
    "/api/viewer-model/urdf": "binary",
    "/api/viewer-model/resource": "binary",
    "/api/assistant/modes": "AssistantModesRead",
    "/api/assistant/modes/{mode_id}": "AssistantModeRead",
    "/api/assistant/modes/{mode_id}/context": "AssistantContextRead",
    "/api/activation-preparations/{captured_input_digest}": "PreparedActivationRead",
    "/api/manager/apply/status": "ApplyStatusRead",
    "/api/execution/diagnostics": "ExecutionDiagnosticsRead",
    "/api/execution/identity": "ExecutionIdentityRead",
    "/api/execution/targets": "ExecutionTargetsRead",
    "/api/execution/control-state": "ExecutionControlRead",
    "/api/execution/operations/{operation_id}": "OperationRead",
    "/api/execution/pick-place/plans/{job_id}": "PlanningJobRead",
    "/api/execution/runtime-scale-control": "RuntimeScaleRead",
    "/api/scene": "SceneRead",
    "/api/execution/alarms": "AlarmsRead",
    "/api/execution/alarms/metrics": "AlarmMetricsRead",
    "/api/execution/history": "HistoryRead",
    "/api/execution/history/export": "HistoryExportRead",
    "/api/execution/history/captures": "ManagerHistoryCapturePage",
    "/api/execution/history/discovery": "ManagerHistoryDiscovery",
    "/api/debug/export": "DebugRead",
    "/api/debug/export/ros2-medkit": "NormalizedTraceRead",
    "/api/execution/program-runs/{program_run_id}/admitted-speeds": "AdmittedSpeedsRead",
    "/api/execution/history/health": "ManagerHistoryHealth",
    "/api/execution/history/{sequence}": "HistoryDetailRead",
    "/api/execution/history/events/{event_id}": "HistoryDetailRead",
    "/api/program/runs/{program_run_id}/node-attempts/{node_attempt_id}/inputs": "NodeAttemptInputsRead",
    "/api/site-settings": "SiteSettingsRead",
}


def schema_id(path: str, local: dict[str, str]) -> str:
    name = local[path] if path in local else _READS[path]
    return name if name in ("binary", "image") else "manyforge.link." + name


@cache
def _definitions() -> dict[str, Any]:
    return json.loads(Path(__file__).with_name("rest_schemas.json").read_bytes())["definitions"]


def _body(identifier: str, prefix: str, definitions: dict[str, Any]) -> dict[str, Any]:
    """Collect just the reachable graph, retaining recursive types by reference."""
    source = _definitions()

    def visit(value: Any) -> Any:
        if isinstance(value, list):
            return [visit(item) for item in value]
        if not isinstance(value, dict):
            return value
        result = {key: visit(item) for key, item in value.items()}
        if "$ref" in value:
            name = value["$ref"].removeprefix("#/definitions/")
            if name not in definitions:
                definitions[name] = {}
                definitions[name] = visit(source[name])
            result["$ref"] = prefix + name
        return result

    name = identifier.removesuffix("[]").replace(".", "_")
    item = visit({"$ref": "#/definitions/" + name})
    return {"type": "array", "items": item} if identifier.endswith("[]") else item


def response_schema(identifier: str) -> dict[str, Any]:
    """Standalone JSON Schema for an MCP read."""
    definitions: dict[str, Any] = {}
    body = _body(identifier, "#/definitions/", definitions)
    if "$ref" in body:
        body = definitions[body["$ref"].split("/")[-1]]
    return {**body, "definitions": definitions}


def describe_reads(app: FastAPI, local: dict[str, str]) -> None:
    """Declare FastAPI responses without converting or filtering owner payloads."""
    definitions: dict[str, Any] = {}

    def content(identifier: str) -> dict[str, Any]:
        if identifier in ("binary", "image"):
            media = ("image/jpeg", "image/png") if identifier == "image" else ("application/octet-stream",)
            return {kind: {"schema": {"type": "string", "format": "binary"}} for kind in media}
        body = _body(identifier, "#/components/schemas/", definitions)
        return {"application/json": {"schema": body}}

    for route in app.routes:
        if not isinstance(route, APIRoute) or "GET" not in route.methods:
            continue
        if route.path_format == "/api/{unavailable_path}":
            continue
        identifier = schema_id(route.path_format, local)
        route.responses[200] = {"content": content(identifier)}

    # FastAPI merges generic dict/list return hints into explicit responses.
    # Publish only the link shape, also for lazily included routers.
    generate = app.openapi

    def openapi() -> dict[str, Any]:
        document = generate()
        for path, operations in document["paths"].items():
            if "get" not in operations or path == "/api/{unavailable_path}":
                continue
            operation = operations["get"]
            if "x-schema-id" not in operation:
                identifier = schema_id(path, local)
                operation["responses"]["200"]["content"] = content(identifier)
                operation["x-schema-id"] = identifier
        document.setdefault("components", {}).setdefault("schemas", {}).update(definitions)
        return document

    app.openapi = openapi
