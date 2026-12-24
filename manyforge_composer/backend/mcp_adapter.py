"""Optional stateless MCP transport over the existing Composer HTTP owners.

The closed table is routing, not execution policy. Requests traverse the real
ASGI routes, including their DTOs, attribution, freshness and reserved Stop
capacity. No MCP session, command receipt, retry loop or worker is retained.
"""

from __future__ import annotations

import base64
from contextvars import ContextVar
from copy import deepcopy
import json
import logging
import math
import re
import time
from typing import Any

import httpx
from fastapi import FastAPI
from pydantic import BaseModel, ConfigDict, Field, ValidationError
from starlette.concurrency import run_in_threadpool
from starlette.convertors import PathConvertor
from starlette.requests import Request
from starlette.responses import JSONResponse
from starlette.routing import Route
from starlette.types import Receive, Scope, Send
from manyforge_headless_api.client import REQUEST_ID_HEADER
from manyforge_headless_api.edge_rejections import invalid_request_rejection
from manyforge_headless_api.control_protocol import is_stop_command
from manyforge_headless_api.versions import software_version

from .app import _LOGGED_ERROR_CODE, IN_PROCESS_MCP_CALLER, McpCaller, count_edge_rejection
from .observability_index import index_routes
from .read_schemas import COMPOSER_READS
from manyforge_headless_api.read_schemas import response_schema, schema_id
from manyforge_headless_api.request_validation import request_validation_detail
from .security import SecurityConfig

logger = logging.getLogger(__name__)
# The id of the outer MCP request whose tool call is being carried out; its
# inner requests carry it (Composer forwards it to Headless).
_OUTER_REQUEST_ID: ContextVar[str | None] = ContextVar(
    "manyforge_mcp_outer_request_id", default=None
)
# The address of the MCP client whose tool call is being carried out.
_OUTER_CLIENT_ADDRESS: ContextVar[str | None] = ContextVar(
    "manyforge_mcp_outer_client_address", default=None
)
# A tool answer larger than this is not read for its refusal code.
_MAXIMUM_LOGGED_ANSWER_BYTES = 64 * 1024
# JSON reads whose route answers 204 (no body) while there is no value yet. The
# tool declares that state in its outputSchema and answers it as structured
# content, so a client validating against the schema accepts it.
_NO_RESULT_YET: dict[str, str] = {
    "/api/handeye/sessions/{session_id}/result": "no calibration record before a solve",
}
_NO_RESULT_SCHEMA: dict[str, Any] = {
    "type": "object",
    "properties": {"available": {"const": False}},
    "required": ["available"],
    "additionalProperties": False,
}


def _tool_error_code(response: httpx.Response) -> str | None:
    """The typed code of a refused tool call: its error body's, a rejected
    command receipt's or an ``ok: false`` result's."""

    if len(response.content) > _MAXIMUM_LOGGED_ANSWER_BYTES or not response.headers.get(
        "content-type", ""
    ).startswith("application/json"):
        return None
    try:
        value = json.loads(response.content)
    except ValueError:
        return None
    if not isinstance(value, dict):
        return None
    detail, receipt, error = value.get("detail"), value.get("receipt"), value.get("error")
    if isinstance(detail, dict):
        code = detail.get("code")
    elif isinstance(receipt, dict) and receipt.get("disposition") == "rejected":
        code = receipt.get("code")
    elif value.get("ok") is False and isinstance(error, dict):
        code = error.get("code")
    else:
        return None
    return code if isinstance(code, str) and _LOGGED_ERROR_CODE.fullmatch(code) else None

# One routing inventory, also used to generate the public tool contract.
# Each action names an existing route; callers never supply a URL or method.
TOOL_ROUTES: dict[str, dict[str, tuple[str, str]]] = {
    "manyforge_scene_edit": {"transact": ("POST", "/api/scene/transactions")},
    "manyforge_program_load": {
        "open_draft": ("POST", "/api/program/open-draft"),
        "new_draft": ("POST", "/api/program/new-draft"),
        "apply": ("POST", "/api/program/apply"),
    },
    "manyforge_program_tree": {
        "mutate": ("POST", "/api/program/draft/mutations"),
    },
    "manyforge_program_validate": {
        "source": ("POST", "/api/program/validate"),
    },
    "manyforge_cycle_control": {
        "command": ("POST", "/api/control/commands"),
    },
    "manyforge_skills": {
        "expand": ("POST", "/api/skills/expand"),
    },
    "manyforge_intervention": {
        "recover": ("POST", "/api/cycle/recovery-actions"),
        "manual_result": ("POST", "/api/program/runs/{program_run_id}/manual-result"),
        "blackboard": ("POST", "/api/program/runs/{program_run_id}/blackboard-values"),
        "node_preview": (
            "POST",
            "/api/program/runs/{program_run_id}/node-correction-previews",
        ),
    },
    "manyforge_deployment": {
        "open_draft": ("POST", "/api/deployment/open-draft"),
        "mutate": ("POST", "/api/deployment/draft/mutations"),
        "add_components": ("POST", "/api/deployment/draft/components"),
        "stop_policy": ("POST", "/api/deployment/draft/controlled-stop"),
        "motion_limit": ("POST", "/api/deployment/draft/motion-target-limit"),
        "preview": ("POST", "/api/deployment/preview"),
        "apply": ("POST", "/api/deployment/apply"),
        "discard": ("POST", "/api/deployment/discard"),
        "revert_preview": ("POST", "/api/deployment/revert/preview"),
        "revert": ("POST", "/api/deployment/revert"),
    },
    # The same server-side Load and New as the GUI.
    "manyforge_scenario": {
        "load": ("POST", "/api/scenario/load"),
        "new": ("POST", "/api/scenario/new"),
        # The one Save of the open Scenario (OD-369).
        "save": ("POST", "/api/scenario-documents/save"),
    },
    "manyforge_components": {
        "action": ("POST", "/api/components/{component_id}/actions"),
        "group_action": ("POST", "/api/components/actions"),
    },
    "manyforge_io": {
        "set": ("POST", "/api/io/{signal_id}/set"),
    },
    "manyforge_kernel": {
        "motion_preview": ("POST", "/api/execution/motion-previews"),
        "capability_preview": ("POST", "/api/execution/capability-command-previews"),
        "submit": ("POST", "/api/execution/operations"),
        "reset": ("POST", "/api/execution/operations/{operation_id}/reset"),
        "stop": ("POST", "/api/execution/stops"),
        "stop_all": ("POST", "/api/execution/stop-all"),
        "scale": ("POST", "/api/execution/runtime-scale-control"),
        "mark_signal_recording": ("POST", "/api/execution/signal-recordings/marks"),
    },
    "manyforge_session": {
        "discard": ("POST", "/api/program/discard"),
        "revert": ("POST", "/api/program/revert"),
    },
}


# Tools whose commands answer at acceptance (OD-214): the reply is the
# command's row. The tool description names the read that carries its `end`.
_COMMAND_OUTCOMES: dict[str, str] = {
    "manyforge_cycle_control": (
        " `command` returns at acceptance: the receipt "
        "(`manyforge.execution_command_receipt.v3`) names the command's "
        "`request_key` and, for a Program command, the runner's row in "
        "`command`. The outcome is that row's `end` (null while it runs) in "
        "`runner_commands` of `manyforge_read_cycle_status`, found by `request_key`."
    ),
    "manyforge_intervention": (
        " `recover`, `manual_result` and `blackboard` return at acceptance "
        "with the runner's row (`manyforge.program_command_reply.v1`). The "
        "outcome is that row's `end` (null while it runs) in `runner_commands` "
        "of `manyforge_read_cycle_status`, found by the row's `request_key`."
    ),
    "manyforge_deployment": (
        " `apply` and `revert` return at acceptance with the Apply's row "
        "(`manyforge.apply_command_reply.v1`). The outcome is that row's `end` "
        "(null while it runs) in `apply_commands` of "
        "`manyforge_read_deployment_workspace`, found by `request_key`."
    ),
    "manyforge_program_load": (
        " `apply` returns at acceptance with the Apply's row "
        "(`manyforge.apply_command_reply.v1`). The outcome is that row's `end` "
        "(null while it runs) in `apply_commands` of "
        "`manyforge_read_deployment_workspace`, found by `request_key`; "
        "it ends once the Manager accepted the Apply, named by the row's `step_source`."
    ),
    "manyforge_session": (
        " `revert` returns at acceptance with the Apply's row "
        "(`manyforge.apply_command_reply.v1`). The outcome is that row's `end` "
        "(null while it runs) in `apply_commands` of "
        "`manyforge_read_deployment_workspace`, found by `request_key`; "
        "it ends once the Manager accepted the Apply, named by the row's `step_source`."
    ),
    "manyforge_scenario": (
        " `load` and `new` return at acceptance with the Apply's row "
        "(`manyforge.apply_command_reply.v1`). The outcome is that row's `end` "
        "(null while it runs) in `apply_commands` of "
        "`manyforge_read_deployment_workspace`, found by `request_key`."
    ),
}


def read_tool_routes(app: FastAPI) -> dict[str, tuple[str, str]]:
    """One read tool per JSON or image GET of the observability index."""

    return {
        row["mcp_tool"]: ("GET", row["path"])
        for row in index_routes(app)
        if row["mcp_tool"] is not None
    }


def tool_route(
    name: str, action: str | None, read_routes: dict[str, tuple[str, str]]
) -> tuple[str, str] | None:
    """The route of a tool call: a generated read tool takes no action, a
    grouped tool names one."""

    if name in read_routes:
        return read_routes[name] if action is None else None
    return TOOL_ROUTES.get(name, {}).get(action) if action is not None else None


class _ToolCallRefused(ValueError):
    """A tool call this adapter refuses itself; its text is the adapter's."""


class ToolArguments(BaseModel):
    model_config = ConfigDict(extra="forbid", strict=True, allow_inf_nan=False)

    # Absent for a generated read tool (one route per tool).
    action: str | None = Field(default=None, min_length=1, max_length=64)
    path: dict[str, str] = Field(default_factory=dict, max_length=4)
    query: dict[str, Any] = Field(default_factory=dict, max_length=32)
    # The route, not this transport envelope, owns payload validation. In
    # particular a Stop body reaches its route, which forwards it unchanged.
    body: Any = None


def _reserved_stop(path: str, body: Any) -> bool:
    if path in {"/api/execution/stops", "/api/execution/stop-all"}:
        return True
    if path == "/api/control/commands" and isinstance(body, dict):
        envelope = body.get("command_envelope")
        return (
            isinstance(envelope, dict)
            and isinstance(envelope.get("command_kind"), str)
            and is_stop_command(envelope["command_kind"])
        )
    return False


class _JsonObject(dict):
    def __init__(self, pairs):
        super().__init__(pairs)
        self.duplicate = len(pairs) != len(self)


def _has_duplicate(value: Any) -> bool:
    if isinstance(value, _JsonObject):
        return value.duplicate or any(_has_duplicate(v) for v in value.values())
    return isinstance(value, list) and any(_has_duplicate(v) for v in value)


# A NaN or Infinity constant, or a number too large for a float (`1e999`);
# the SDK would turn it into `null`.
_NONFINITE: Any = object()


def _float_or_nonfinite(text: str) -> Any:
    value = float(text)
    return _NONFINITE if math.isinf(value) else value


def _has_malformed(value: Any) -> bool:
    if value is _NONFINITE:
        return True
    if isinstance(value, _JsonObject):
        return value.duplicate or any(_has_malformed(v) for v in value.values())
    return isinstance(value, list) and any(_has_malformed(v) for v in value)


def _checked_envelope(body: bytes) -> bytes:
    # The SDK uses last-member-wins JSON decoding and turns NaN/Infinity into
    # `null`. Never let that silently narrow a Stop selector or change another
    # effect. An unambiguous native Stop route forwards a malformed body
    # (as `{}`) for Headless to promote; a control-command Stop with a
    # non-finite number in its payload is forwarded with `payload: {}`, which
    # Headless turns into Stop all (a Halt stays a Halt). Any other tool call
    # with a duplicate member or a non-finite number is refused (OD-232).
    envelope = json.loads(
        body,
        object_pairs_hook=_JsonObject,
        parse_constant=lambda _: _NONFINITE,
        parse_float=_float_or_nonfinite,
    )
    if not _has_malformed(envelope):
        return body
    duplicate = _has_duplicate(envelope)
    if not (isinstance(envelope, dict) and envelope.get("method") == "tools/call"):
        if not duplicate:
            return body  # not a tool call: nothing is carried out
        raise ValueError("duplicate member or non-finite number in MCP request")
    params = envelope.get("params")
    arguments = params.get("arguments") if isinstance(params, dict) else None
    if isinstance(arguments, dict):
        name, action = params.get("name"), arguments.get("action")
        route = (
            TOOL_ROUTES.get(name, {}).get(action)
            if isinstance(name, str) and isinstance(action, str)
            else None
        )
        native_stop = route in {
            ("POST", "/api/execution/stops"),
            ("POST", "/api/execution/stop-all"),
        }
        if native_stop:
            arguments.pop("body", None)
            if not _has_malformed(envelope):
                arguments["body"] = None
                return json.dumps(envelope, allow_nan=False).encode("utf-8")
        stop_body = arguments.get("body")
        if (
            not duplicate
            and route == ("POST", "/api/control/commands")
            and _reserved_stop(route[1], stop_body)
            and "payload" in stop_body
        ):
            del stop_body["payload"]
            if not _has_malformed(envelope):
                stop_body["payload"] = {}
                return json.dumps(envelope, allow_nan=False).encode("utf-8")
        if (
            not duplicate
            and route is not None
            and (native_stop or _reserved_stop(route[1], arguments.get("body")))
        ):
            # A Stop with a non-finite number outside the parts above (e.g.
            # in a control-command envelope) passes as it came.
            return body
    raise ValueError("duplicate member or non-finite number in MCP request")


def _read_tool_contract(
    api: dict[str, Any], name: str, path: str
) -> dict[str, Any] | None:
    operation = api["paths"].get(path, {}).get("get")
    if operation is None:
        return None
    properties: dict[str, Any] = {}
    required: list[str] = []
    for location in ("path", "query"):
        parameters = [p for p in operation.get("parameters", []) if p["in"] == location]
        if not parameters:
            continue
        keys = [p["name"] for p in parameters if p.get("required")]
        properties[location] = {
            "type": "object",
            "additionalProperties": False,
            "properties": {
                # URL path components are string-encoded, including counters.
                p["name"]: (
                    {"type": "string", "minLength": 1, "maxLength": 512}
                    if location == "path"
                    else p["schema"]
                )
                for p in parameters
            },
            "required": keys,
        }
        if keys:
            required.append(location)
    summary = operation.get("description") or operation.get("summary") or ""
    identifier = schema_id(path, COMPOSER_READS)
    output = {}
    if identifier != "image":
        result = response_schema(identifier)
        if identifier.endswith("[]"):
            definitions = result.pop("definitions", {})
            result = {"type": "object", "properties": {"result": result},
                      "required": ["result"], "additionalProperties": False,
                      "definitions": definitions}
        if path in _NO_RESULT_YET:
            definitions = result.pop("definitions", {})
            result = {"definitions": definitions, "oneOf": [result, _NO_RESULT_SCHEMA]}
        output["outputSchema"] = {"type": "object", **result}
    return {
        "name": name,
        **output,
        "description": f"Read GET {path}. {summary}".strip(),
        "inputSchema": {
            "type": "object",
            "additionalProperties": False,
            "properties": properties,
            "required": required,
        },
        "annotations": {
            "readOnlyHint": True,
            "destructiveHint": False,
            "idempotentHint": True,
            "openWorldHint": False,
        },
    }


def tool_contracts(app: FastAPI) -> list[dict[str, Any]]:
    """Derive action schemas from actual routes, never a second DTO copy:
    the grouped tools, then one read tool per GET of the observability
    index."""
    api = app.openapi()
    result = []
    for name, actions in TOOL_ROUTES.items():
        variants = []
        definitions: dict[str, Any] = {}

        def local_refs(value: Any) -> Any:
            if isinstance(value, list):
                return [local_refs(item) for item in value]
            if not isinstance(value, dict):
                return value
            value = deepcopy(value)
            ref = value.get("$ref", "")
            if ref.startswith("#/components/schemas/"):
                key = ref.rsplit("/", 1)[1]
                value["$ref"] = f"#/$defs/{key}"
                if key not in definitions:
                    definitions[key] = {}  # allow recursive DTO definitions
                    definitions[key] = local_refs(api["components"]["schemas"][key])
            return {key: local_refs(item) for key, item in value.items()}

        read_only = True
        for action, (method, path) in actions.items():
            operation = api["paths"].get(path, {}).get(method.lower())
            if operation is None:
                continue  # unconfigured runtime routes are not advertised
            properties: dict[str, Any] = {"action": {"const": action, "type": "string"}}
            required = ["action"]
            for location in ("path", "query"):
                parameters = [p for p in operation.get("parameters", []) if p["in"] == location]
                if parameters:
                    keys = [p["name"] for p in parameters if p.get("required")]
                    properties[location] = {
                        "type": "object",
                        "additionalProperties": False,
                        "properties": {p["name"]: local_refs(p["schema"]) for p in parameters},
                        "required": keys,
                    }
                    # URL path components are string-encoded, including counters.
                    if location == "path":
                        properties[location]["properties"] = {
                            p["name"]: {
                                "type": "string",
                                "minLength": 1,
                                "maxLength": 512,
                            }
                            for p in parameters
                        }
                    if keys:
                        required.append(location)
            request = operation.get("requestBody", {})
            if "application/json" in request.get("content", {}):
                body = local_refs(request["content"]["application/json"]["schema"])
                # A forwarded route documents its body as one self-contained
                # schema (routes_headless._documented_body); its definitions
                # join the tool's own.
                definitions.update(body.pop("$defs", {}))
                body.pop("$id", None)
                properties["body"] = body
                if request.get("required"):
                    required.append("body")
            read_only &= path in {
                "/api/program/validate",
                "/api/skills/expand",
            }
            variants.append(
                {
                    "type": "object",
                    "additionalProperties": False,
                    "description": f"{method} {path}",
                    "properties": properties,
                    "required": required,
                }
            )
        if variants:
            result.append(
                {
                    "name": name,
                    "description": (
                        "Thin ManyForge API adapter. Submit once; observe owner state. "
                        "Bodies use the unchanged REST DTOs. No implicit Apply, retry, "
                        "confirmation or identity selection. See each action's schema."
                        + _COMMAND_OUTCOMES.get(name, "")
                    ),
                    "inputSchema": {
                        "type": "object",
                        "oneOf": variants,
                        "$defs": definitions,
                    },
                    "annotations": {
                        "readOnlyHint": read_only,
                        "destructiveHint": not read_only,
                        "idempotentHint": read_only,
                        "openWorldHint": False,
                    },
                }
            )
    for name, (_method, path) in read_tool_routes(app).items():
        contract = _read_tool_contract(api, name, path)
        if contract is not None:
            result.append(contract)
    return result


class ComposerMcpAdapter:
    def __init__(self, app: FastAPI, security: SecurityConfig) -> None:
        # Optional dependency: normal Composer/headless startup never imports it.
        from mcp import types
        from mcp.server.lowlevel import Server
        from mcp.server.transport_security import TransportSecuritySettings

        self._app = app
        # The generated read tools: one per GET of the observability index.
        self._read_routes = read_tool_routes(app)
        # The real routes' `{name:path}` parameters (e.g. a member signal
        # `<member_id>/<signal>` in `/api/io/{signal_id:path}/set`): their
        # values hold `/`, and each segment is checked as a path component.
        self._multi_segment = {
            route.path_format: {
                key
                for key, convertor in route.param_convertors.items()
                if isinstance(convertor, PathConvertor)
            }
            for route in app.routes
            if isinstance(route, Route)
        }
        server = Server("ManyForge", version=software_version())
        contracts = [types.Tool.model_validate(value) for value in tool_contracts(app)]

        @server.list_tools()
        async def list_tools():
            return contracts

        # The actual HTTP routes validate the payload; a Stop route forwards
        # it unchanged. Do not preempt that rule with SDK JSON-schema checks.
        @server.call_tool(validate_input=False)
        async def call_tool(name: str, arguments: dict[str, Any]):
            outer = getattr(server.request_context.request, "state", None)
            token = _OUTER_REQUEST_ID.set(getattr(outer, "request_id", None))
            peer = getattr(server.request_context.request, "client", None)
            address_token = _OUTER_CLIENT_ADDRESS.set(getattr(peer, "host", None))
            try:
                response = await self._logged_invoke(name, arguments)
            finally:
                _OUTER_CLIENT_ADDRESS.reset(address_token)
                _OUTER_REQUEST_ID.reset(token)
            if response.is_success and response.headers.get("content-type", "").startswith(
                "image/"
            ):
                return [
                    types.ImageContent(
                        type="image",
                        mimeType=response.headers["content-type"],
                        data=base64.b64encode(response.content).decode("ascii"),
                    )
                ]
            route = tool_route(name, arguments.get("action"), self._read_routes)[1]
            text = (
                response.content.decode("utf-8")
                if _reserved_stop(route, arguments.get("body"))
                else await run_in_threadpool(response.content.decode, "utf-8")
            )
            structured = None
            # A successful answer without a body (204: no result yet) is a read
            # with no value: a read that declares it answers {"available": false}.
            if response.status_code == 204 and route in _NO_RESULT_YET:
                structured = {"available": False}
            elif (
                response.is_success
                and response.status_code != 204
                and name in self._read_routes
            ):
                value = await run_in_threadpool(json.loads, text)
                structured = value if isinstance(value, dict) else {"result": value}
            return types.CallToolResult(
                content=[types.TextContent(type="text", text=text)],
                structuredContent=structured,
                isError=not response.is_success,
            )

        self._server = server
        self._security = TransportSecuritySettings(
            allowed_hosts=security.mcp_allowed_hosts,
            allowed_origins=security.cors_origins,
        )

    async def handle_request(self, scope: Scope, receive: Receive, send: Send) -> None:
        from mcp.server.streamable_http_manager import StreamableHTTPSessionManager

        if scope["type"] == "http" and scope["method"] == "POST":
            # The outer Composer middleware already bounds this to 1 MiB.
            # Keep the check off the ordinary worker pool so Stop cannot queue.
            try:
                body = _checked_envelope(await Request(scope, receive).body())
            except (ValueError, UnicodeError, RecursionError):
                self._refused(scope["client"][0] if scope.get("client") else None, "Invalid or ambiguous MCP JSON request")
                await JSONResponse(
                    {
                        "jsonrpc": "2.0",
                        "id": None,
                        "error": {
                            "code": -32600,
                            "message": "Invalid or ambiguous MCP JSON request",
                        },
                    },
                    status_code=400,
                )(scope, receive, send)
                return
            upstream_receive = receive
            delivered = False

            async def replay_receive():
                nonlocal delivered
                if delivered:
                    return await upstream_receive()
                delivered = True
                return {"type": "http.request", "body": body, "more_body": False}

            receive = replay_receive

        # SDK 1.27's stateless handler terminates transport only on normal
        # return. A request-local task group also closes it on cancellation or
        # send failure; nothing is retained until application shutdown.
        manager = StreamableHTTPSessionManager(
            self._server,
            stateless=True,
            json_response=True,
            security_settings=self._security,
        )
        async with manager.run():
            await manager.handle_request(scope, receive, send)

    def _refused(self, client_address: str | None, message: str) -> None:
        """Count one call this adapter refused itself, by its client."""

        count_edge_rejection(
            {"app": self._app, "client": None if client_address is None else (client_address, 0)},
            invalid_request_rejection("invalid_request", "composer", message),
        )

    async def _logged_invoke(
        self, name: str, arguments: dict[str, Any]
    ) -> httpx.Response:
        """Carry out one tool call and write its one log line."""

        action = arguments.get("action") if isinstance(arguments, dict) else None
        route = (
            tool_route(name, action, self._read_routes)
            if action is None or isinstance(action, str)
            else None
        )
        fields: dict[str, Any] = {
            "tool": name,
            "action": action,
            "route": None if route is None else f"{route[0]} {route[1]}",
            "status_code": None,
            "error_code": None,
            "request_id": _OUTER_REQUEST_ID.get(),
        }
        started_at = time.monotonic()
        try:
            response = await self.invoke(name, arguments)
        except Exception as error:
            fields["error_type"] = type(error).__name__
            # Refused here, before any route that would record it: why, never
            # what the call carried.
            if isinstance(error, _ToolCallRefused):
                self._refused(_OUTER_CLIENT_ADDRESS.get(), str(error))
            elif isinstance(error, ValidationError):
                self._refused(_OUTER_CLIENT_ADDRESS.get(), request_validation_detail(
                    error.errors(), producer="composer", request_id=None)["message"])
            raise
        else:
            fields["status_code"] = response.status_code
            if response.status_code >= 400 or (route is not None and route[0] != "GET"):
                fields["error_code"] = _tool_error_code(response)
            return response
        finally:
            fields["duration_ms"] = round((time.monotonic() - started_at) * 1000.0, 1)
            logger.info(
                "mcp tool %s %s %s %.1fms",
                name,
                action,
                fields["status_code"],
                fields["duration_ms"],
                extra=fields,
            )

    async def invoke(self, name: str, arguments: dict[str, Any]) -> httpx.Response:
        args = ToolArguments.model_validate(arguments)
        route = tool_route(name, args.action, self._read_routes)
        if route is None:
            raise _ToolCallRefused("unknown ManyForge tool or action")
        method, path = route
        expected = set(re.findall(r"\{([^{}]+)\}", path))
        if set(args.path) != expected:
            raise _ToolCallRefused("path fields do not match this action")
        multi_segment = self._multi_segment.get(path, set())
        for key, value in args.path.items():
            segments = value.split("/") if key in multi_segment else [value]
            if len(value) > 512 or any(
                segment in {".", ".."}
                or re.fullmatch(r"[A-Za-z0-9_.:-]+", segment) is None
                for segment in segments
            ):
                raise _ToolCallRefused("invalid path component")
            path = path.replace("{" + key + "}", value)
        if method == "GET" and args.body is not None:
            raise _ToolCallRefused("read actions do not accept a body")
        # No network round trip or alternate route policy. The existing app
        # preserves sync-route offloading and execution/Stop lane selection.
        async with httpx.AsyncClient(
            transport=httpx.ASGITransport(app=self._app),
            base_url="http://manyforge.internal",
            follow_redirects=False,
        ) as client:

            def encode_body() -> bytes:
                return json.dumps(args.body, allow_nan=False, separators=(",", ":")).encode("utf-8")

            body = None
            if args.body is not None:
                if _reserved_stop(path, args.body):
                    # Stop cannot wait for the ordinary AnyIO pool. Both MCP
                    # and REST already cap this envelope at 1 MiB.
                    try:
                        body = encode_body()
                    except (ValueError, TypeError):
                        body = b"null"  # the Stop route forwards it as `{}`
                else:
                    body = await run_in_threadpool(encode_body)
            # Under the outer request's id. The adapter's mark and the MCP
            # client's address go to the app in-process, never as headers.
            headers = {"Content-Type": "application/json"}
            if (outer_request_id := _OUTER_REQUEST_ID.get()) is not None:
                headers[REQUEST_ID_HEADER] = outer_request_id
            caller_token = IN_PROCESS_MCP_CALLER.set(McpCaller(_OUTER_CLIENT_ADDRESS.get()))
            try:
                return await client.request(
                    method,
                    path,
                    params=args.query,
                    content=body,
                    headers=headers,
                )
            finally:
                IN_PROCESS_MCP_CALLER.reset(caller_token)
