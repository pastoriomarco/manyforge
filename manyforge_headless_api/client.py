"""Bounded thin HTTP client shared by CLI, Composer, and assistant adapters."""

from __future__ import annotations

from contextvars import ContextVar
from copy import deepcopy
import hashlib
import json
import re
import threading
from typing import Any, Iterable, Mapping, Sequence
from urllib.parse import quote, urlsplit, urlunsplit

import httpx
from websockets.sync.client import ClientConnection, connect as connect_websocket

from .control_protocol import CONTROL_RECEIVED_MONOTONIC_NS_HEADER
from .identity import HISTORY_EVENT_ID_PATTERN, format_request_key, http_request_key
from .internal_http import INTERNAL_HTTP_CLIENT_LIMITS
from .native import (
    MAX_ASSISTANT_MODE_CONTEXT_RESPONSE_BYTES,
    MAX_SOURCE_MODEL_CONTEXT_RESPONSE_BYTES,
    MAX_VIEWER_MODEL_RESOURCE_BYTES,
    MAX_VIEWER_MODEL_RESOURCE_URI_BYTES,
    MAX_VIEWER_MODEL_URDF_BYTES,
    ViewerModelAsset,
    strict_json_object,
    strict_json_value,
)
from .program_binding_transport import ProgramBindingTransportError
from .program_runner_client import persistent_values_path
from .program_binding_projection import (
    validate_applied_program_selection,
    validate_committed_scenario_activation,
)
from .models import (
    MAX_RUNTIME_SCALE_SELECTOR_JSON_BYTES,
    ManagerApplyAcknowledgementContext,
    RuntimeScaleControlSelectorRequest,
)


MAX_HTTP_RESPONSE_BYTES = 64 * 1024 * 1024
# The caller's request id, carried to Headless so one command can be
# followed across processes; and the transport an in-process caller (the
# Composer MCP adapter) marks its requests with.
REQUEST_ID_HEADER = "X-Request-ID"
TRANSPORT_HEADER = "X-ManyForge-Transport"
# The client's network address as the outermost edge saw it (the browser or
# MCP client peer), which an in-process caller forwards.
CLIENT_ADDRESS_HEADER = "X-ManyForge-Client-Address"
# Headers every request of this context carries (Composer sets them for the
# request it serves). Starlette copies the context into a sync route's
# worker thread; background threads and executor lanes start without it.
outbound_headers: ContextVar[Mapping[str, str] | None] = ContextVar(
    "manyforge_headless_outbound_headers", default=None
)
_CONDITION_ID_PATTERN = re.compile(r"^condition-[0-9a-f]{24}$")
_ASSISTANT_MODE_PATTERN = re.compile(r"^[a-z][a-z0-9.-]*$")
_SHA256_PATTERN = re.compile(r"^sha256:[0-9a-f]{64}$")
_OBSERVATION_CREDIT_SCHEMA = "manyforge.execution_observation_credit.v2"
_MAXIMUM_OBSERVATION_FRAME_BYTES = 4 * 1024 * 1024
# Command calls (OD-214): runner commands, stored-value edits, control
# commands, activation preparation and the Apply's Manager submissions answer
# at acceptance and are followed through their published status. A scene
# commit is answered once Headless's mirror shows what it committed (OD-293),
# a wait with no time limit. Only the connection is bounded; the wait for the
# reply is not.
_COMMAND_PATH = re.compile(
    r"^/api/(?:"
    r"program/runs(?:/[1-9][0-9]*/(?:motion-start|resume-motion|resume-halt"
    r"|reset|blackboard-values|manual-result))?"
    r"|program/cycle/reset|cycle/recovery-actions"
    r"|program/persistent-values(?:/reset|/clear)?"
    r"|control/commands|activation-preparations"
    r"|manager/apply(?:/release-for-new)?"
    r"|scene/transactions"
    r")$"
)


def _with_outbound_headers(
    headers: Mapping[str, str] | None,
) -> Mapping[str, str] | None:
    """The context's outbound headers under the call's own."""

    outbound = outbound_headers.get()
    return headers if not outbound else {**outbound, **(headers or {})}


class HeadlessClientError(RuntimeError):
    def __init__(
        self,
        code: str,
        message: str,
        status_code: int | None = None,
        *,
        details: Mapping[str, Any] | None = None,
        response: Mapping[str, Any] | None = None,
        producer: str = "headless_api",
        reason: str | None = None,
        cause: Mapping[str, Any] | None = None,
        external_text: Mapping[str, Any] | None = None,
        reference: Mapping[str, Any] | None = None,
    ) -> None:
        super().__init__(message)
        self.code = code
        self.status_code = status_code
        self.details = deepcopy(dict(details or {}))
        self.response = dict(response) if response is not None else None
        # The owner that produced the refusal, as the headless API reported it.
        self.producer = producer
        # The typed error's other members (C18, C19), as the owner sent them.
        self.reason = reason
        self.cause = None if cause is None else deepcopy(dict(cause))
        self.external_text = None if external_text is None else deepcopy(dict(external_text))
        self.reference = None if reference is None else deepcopy(dict(reference))


class HeadlessExecutionObservationStream:
    """One credited WebSocket to the Headless native-observation proxy."""

    def __init__(self, base_url: str, timeout_seconds: float) -> None:
        parsed = urlsplit(base_url)
        if parsed.scheme not in {"http", "https"} or not parsed.netloc:
            raise ValueError("headless base URL is invalid")
        path = parsed.path.rstrip("/") + "/ws/execution/observations"
        self._url = urlunsplit(
            (
                "wss" if parsed.scheme == "https" else "ws",
                parsed.netloc,
                path,
                "",
                "",
            )
        )
        self._timeout_seconds = timeout_seconds
        self._connection: ClientConnection | None = None

    def __enter__(self) -> "HeadlessExecutionObservationStream":
        self._connection = connect_websocket(
            self._url,
            open_timeout=self._timeout_seconds,
            close_timeout=min(self._timeout_seconds, 1.0),
            max_size=_MAXIMUM_OBSERVATION_FRAME_BYTES,
        )
        return self

    def close(self) -> None:
        connection = self._connection
        self._connection = None
        if connection is not None:
            connection.close()

    def __exit__(self, *_exc: object) -> None:
        self.close()

    def next(
        self,
        cursor: Mapping[str, Any] | None,
        cancelled: threading.Event,
    ) -> dict[str, Any]:
        connection = self._connection
        if connection is None:
            raise HeadlessClientError(
                "headless_observation_stream_closed",
                "headless execution observation stream is closed",
            )
        last_applied = None if cursor is None else dict(cursor)
        connection.send(
            json.dumps(
                {
                    "last_applied": last_applied,
                    "schema_version": _OBSERVATION_CREDIT_SCHEMA,
                },
                allow_nan=False,
                ensure_ascii=False,
                separators=(",", ":"),
                sort_keys=True,
            )
        )
        while not cancelled.is_set():
            try:
                payload = connection.recv(timeout=0.25)
            except TimeoutError:
                continue
            if not isinstance(payload, str):
                raise HeadlessClientError(
                    "headless_observation_stream_invalid",
                    "headless execution observation frame is not text",
                )
            try:
                return strict_json_object(
                    payload,
                    label="headless execution observation frame",
                    maximum_bytes=_MAXIMUM_OBSERVATION_FRAME_BYTES,
                )
            except RuntimeError as exc:
                raise HeadlessClientError(
                    "headless_observation_stream_invalid",
                    str(exc),
                ) from exc
        raise HeadlessClientError(
            "headless_observation_stream_cancelled",
            "headless execution observation demand ended",
        )


class HeadlessViewerPoseStream(HeadlessExecutionObservationStream):
    """One credited viewer-only Manager projection stream."""

    def __init__(self, base_url: str, timeout_seconds: float) -> None:
        super().__init__(base_url, timeout_seconds)
        self._url = self._url.removesuffix("/ws/execution/observations") + "/ws/scene/viewer-poses"

    def next(self, cursor: int | None, cancelled: threading.Event) -> dict[str, Any]:
        connection = self._connection
        if connection is None:
            raise HeadlessClientError("headless_viewer_pose_closed", "viewer pose stream is closed")
        connection.send(json.dumps({"last_applied": cursor}, separators=(",", ":")))
        while not cancelled.is_set():
            try:
                payload = connection.recv(timeout=0.25)
            except TimeoutError:
                continue
            if not isinstance(payload, str):
                raise HeadlessClientError("headless_viewer_pose_invalid", "viewer pose frame is not text")
            return strict_json_object(payload, label="headless viewer pose frame", maximum_bytes=_MAXIMUM_OBSERVATION_FRAME_BYTES)
        raise HeadlessClientError("headless_viewer_pose_cancelled", "viewer pose demand ended")


class HeadlessHttpClient:
    """Transport only: never cache, reconcile, or infer owner state."""

    def __init__(
        self,
        base_url: str,
        *,
        timeout_seconds: float = 2.0,
        client: httpx.Client | None = None,
    ) -> None:
        if timeout_seconds <= 0 or timeout_seconds > 30:
            raise ValueError("HTTP timeout must be in (0, 30] seconds")
        self._owns_client = client is None
        self._base_url = base_url.rstrip("/")
        self._client = client or httpx.Client(
            base_url=self._base_url,
            timeout=httpx.Timeout(timeout_seconds),
            limits=INTERNAL_HTTP_CLIENT_LIMITS,
        )
        self._timeout_seconds = timeout_seconds

    @property
    def control_websocket_url(self) -> str:
        """Public low-latency execution-control session URL."""

        parsed = urlsplit(self._base_url)
        return urlunsplit(
            (
                "wss" if parsed.scheme == "https" else "ws",
                parsed.netloc,
                parsed.path.rstrip("/") + "/ws/control",
                "",
                "",
            )
        )

    def open_execution_observation_stream(
        self,
    ) -> HeadlessExecutionObservationStream:
        return HeadlessExecutionObservationStream(
            self._base_url,
            self._timeout_seconds,
        )

    def open_viewer_pose_stream(self) -> HeadlessViewerPoseStream:
        return HeadlessViewerPoseStream(self._base_url, self._timeout_seconds)

    @staticmethod
    def _error_from_response(
        value: dict[str, Any],
        status_code: int,
    ) -> HeadlessClientError:
        detail = value.get("detail")
        carrier = detail if isinstance(detail, dict) else value.get("error")
        if not isinstance(carrier, dict):
            carrier = {}
        code = carrier.get("code")
        # A typed refusal without a text is named by its code: its text is the
        # catalogue's, at the presentation. Only an untyped answer is named by
        # its HTTP status.
        message = carrier.get("message") or code
        details = carrier.get("details")
        producer = carrier.get("producer")
        normalized_details = dict(details) if isinstance(details, dict) else {}
        return HeadlessClientError(
            code if isinstance(code, str) and code else "headless_http_error",
            (
                message
                if isinstance(message, str) and message
                else f"headless API returned HTTP {status_code}"
            ),
            status_code,
            details=normalized_details,
            response=value,
            producer=producer if isinstance(producer, str) and producer else "headless_api",
            reason=carrier.get("reason") if isinstance(carrier.get("reason"), str) else None,
            cause=carrier.get("cause") if isinstance(carrier.get("cause"), dict) else None,
            external_text=(
                carrier.get("external_text")
                if isinstance(carrier.get("external_text"), dict) else None
            ),
            reference=carrier.get("reference") if isinstance(carrier.get("reference"), dict) else None,
        )

    @staticmethod
    def _response_bound(method: str, path: str) -> int:
        maximum = MAX_HTTP_RESPONSE_BYTES
        if method.upper() == "GET":
            if path == "/api/source-model-context":
                maximum = MAX_SOURCE_MODEL_CONTEXT_RESPONSE_BYTES
            elif path.startswith("/api/assistant/modes/") and path.endswith("/context"):
                maximum = MAX_ASSISTANT_MODE_CONTEXT_RESPONSE_BYTES
        return maximum

    def _request_payload(
        self,
        method: str,
        path: str,
        *,
        params: Sequence[tuple[str, str | int]] = (),
        body: Mapping[str, Any] | None = None,
        timeout_seconds: float | None = None,
        headers: Mapping[str, str] | None = None,
    ) -> tuple[bytes, int, int, str | None]:
        """Read one bounded response without imposing projection semantics.

        Returns the body, status, byte bound and the response ETag.
        """

        if not path.startswith("/api/") or ".." in path:
            raise ValueError("headless API path is invalid")
        if timeout_seconds is not None and (
            not isinstance(timeout_seconds, (int, float))
            or timeout_seconds <= 0
        ):
            raise ValueError("per-request HTTP timeout must be positive")
        maximum_response_bytes = self._response_bound(method, path)
        try:
            if timeout_seconds is not None:
                timeout_override: dict[str, Any] = {
                    "timeout": min(float(timeout_seconds), self._timeout_seconds)
                }
            elif method.upper() == "POST" and _COMMAND_PATH.match(path):
                timeout_override = {
                    "timeout": httpx.Timeout(None, connect=self._timeout_seconds)
                }
            else:
                timeout_override = {}
            with self._client.stream(
                method,
                path,
                params=params,
                json=dict(body) if body is not None else None,
                headers=_with_outbound_headers(headers),
                **timeout_override,
            ) as response:
                chunks: list[bytes] = []
                size = 0
                for chunk in response.iter_bytes():
                    size += len(chunk)
                    if size > maximum_response_bytes:
                        raise HeadlessClientError(
                            "headless_http_response_oversized",
                            "headless API response exceeds its byte bound",
                            response.status_code,
                        )
                    chunks.append(chunk)
                status_code = response.status_code
                etag = response.headers.get("etag")
        except HeadlessClientError:
            raise
        except httpx.TimeoutException as exc:
            raise HeadlessClientError(
                "headless_http_timeout",
                f"headless API request timed out: {exc}",
            ) from exc
        except httpx.HTTPError as exc:
            raise HeadlessClientError(
                "headless_http_unavailable",
                f"headless API request failed: {exc}",
            ) from exc
        return b"".join(chunks), status_code, maximum_response_bytes, etag

    @staticmethod
    def _decode_response(
        payload: bytes,
        *,
        status_code: int,
        maximum_response_bytes: int,
        array: bool = False,
    ) -> Any:
        try:
            text = payload.decode("utf-8", errors="strict")
        except UnicodeDecodeError as exc:
            raise HeadlessClientError(
                "headless_http_response_invalid",
                "headless API response is not UTF-8",
                status_code,
            ) from exc
        try:
            if array and status_code < 400:
                value = strict_json_value(
                    text,
                    label="headless HTTP response",
                    maximum_bytes=maximum_response_bytes,
                )
            else:
                return strict_json_object(
                    text,
                    label="headless HTTP response",
                    maximum_bytes=maximum_response_bytes,
                )
        except RuntimeError as exc:
            raise HeadlessClientError(
                getattr(exc, "code", "headless_http_response_invalid"),
                str(exc),
                status_code,
            ) from exc
        if not isinstance(value, list):
            raise HeadlessClientError(
                "headless_http_response_invalid",
                "headless API response root must be an array",
                status_code,
            )
        return value

    def request(
        self,
        method: str,
        path: str,
        *,
        params: Sequence[tuple[str, str | int]] = (),
        body: Mapping[str, Any] | None = None,
        timeout_seconds: float | None = None,
        headers: Mapping[str, str] | None = None,
    ) -> dict[str, Any]:
        payload, status_code, maximum, _etag = self._request_payload(
            method,
            path,
            params=params,
            body=body,
            timeout_seconds=timeout_seconds,
            headers=headers,
        )
        value = self._decode_response(
            payload,
            status_code=status_code,
            maximum_response_bytes=maximum,
        )
        if status_code >= 400:
            raise self._error_from_response(value, status_code)
        return value

    def request_if_changed(
        self, path: str, etag: str | None
    ) -> tuple[dict[str, Any] | None, str | None]:
        """Conditional GET: ``(None, etag)`` when the owner answers 304.

        Otherwise the decoded object and its ETag (``None`` when untagged).
        The caller owns whatever it keeps for the tag; this stays transport.
        """

        payload, status_code, maximum, response_etag = self._request_payload(
            "GET",
            path,
            headers={"If-None-Match": etag} if etag is not None else None,
        )
        if status_code == 304:
            return None, etag
        value = self._decode_response(
            payload,
            status_code=status_code,
            maximum_response_bytes=maximum,
        )
        if status_code >= 400:
            raise self._error_from_response(value, status_code)
        return value, response_etag

    def request_array(self, path: str) -> list[Any]:
        """GET of an endpoint whose body is a plain JSON array."""

        payload, status_code, maximum, _etag = self._request_payload("GET", path)
        value = self._decode_response(
            payload,
            status_code=status_code,
            maximum_response_bytes=maximum,
            array=True,
        )
        if status_code >= 400:
            raise self._error_from_response(value, status_code)
        return value

    def get_json_payload(
        self,
        path: str,
        *,
        params: Sequence[tuple[str, str | int]] = (),
    ) -> bytes:
        """Relay one bounded owner JSON object without parse/re-encode churn.

        This is for transparent in-process proxy routes whose browser consumer
        already strictly validates the public DTO. Error responses are still
        decoded here so Composer preserves the normal typed HTTP failure.
        """

        payload, status_code, maximum, _etag = self._request_payload(
            "GET", path, params=params
        )
        if status_code >= 400:
            value = self._decode_response(
                payload,
                status_code=status_code,
                maximum_response_bytes=maximum,
            )
            raise self._error_from_response(value, status_code)
        try:
            text = payload.decode("utf-8", errors="strict")
        except UnicodeDecodeError as exc:
            raise HeadlessClientError(
                "headless_http_response_invalid",
                "headless API response is not UTF-8",
                status_code,
            ) from exc
        # Full public DTO validation happens once in the browser. Retaining
        # object framing here prevents an accidental non-JSON transport reply
        # without repeating the expensive parse/allocate/encode cycle.
        stripped = text.strip()
        if not stripped.startswith("{") or not stripped.endswith("}"):
            raise HeadlessClientError(
                "headless_http_response_invalid",
                "headless API response is not a JSON object",
                status_code,
            )
        return payload

    def _request_viewer_asset(
        self,
        path: str,
        *,
        params: Sequence[tuple[str, str]] = (),
        expected_kind: str,
        expected_retained_bundle_id: str | None,
        expected_logical_uri: str | None,
        maximum_bytes: int,
    ) -> ViewerModelAsset:
        try:
            with self._client.stream(
                "GET", path, params=params, headers=_with_outbound_headers(None)
            ) as response:
                chunks: list[bytes] = []
                size = 0
                for chunk in response.iter_bytes():
                    size += len(chunk)
                    if size > maximum_bytes:
                        raise HeadlessClientError(
                            "headless_http_response_oversized",
                            "viewer-model asset exceeds its byte bound",
                            response.status_code,
                        )
                    chunks.append(chunk)
                payload = b"".join(chunks)
                if response.status_code >= 400:
                    try:
                        error_payload = strict_json_object(
                            payload.decode("utf-8", errors="strict"),
                            label="headless viewer-model error response",
                        )
                    except (UnicodeDecodeError, RuntimeError) as exc:
                        raise HeadlessClientError(
                            "headless_http_response_invalid",
                            "headless viewer-model error response is invalid",
                            response.status_code,
                        ) from exc
                    raise self._error_from_response(
                        error_payload,
                        response.status_code,
                    )
                headers = response.headers
                metadata = {
                    "asset_kind": headers.get("x-manyforge-asset-kind"),
                    "cell_id": headers.get("x-manyforge-cell-id"),
                    "content_digest": headers.get("x-manyforge-content-digest"),
                    "graph_revision": headers.get("x-manyforge-graph-revision"),
                    "product_contract_id": headers.get(
                        "x-manyforge-product-contract-id"
                    ),
                    "product_contract_revision": headers.get(
                        "x-manyforge-product-contract-revision"
                    ),
                    "product_id": headers.get("x-manyforge-product-id"),
                    "retained_bundle_id": headers.get("x-manyforge-retained-bundle-id"),
                    "viewer_model_revision": headers.get(
                        "x-manyforge-viewer-model-revision"
                    ),
                }
                if metadata["asset_kind"] != expected_kind:
                    raise HeadlessClientError(
                        "headless_http_response_invalid",
                        "headless viewer-model asset kind is invalid",
                        response.status_code,
                    )
                for field in (
                    "cell_id",
                    "graph_revision",
                    "product_contract_id",
                    "product_id",
                ):
                    value = metadata[field]
                    if not isinstance(value, str) or not value:
                        raise HeadlessClientError(
                            "headless_http_response_invalid",
                            f"headless viewer-model {field} is invalid",
                            response.status_code,
                        )
                for field in (
                    "content_digest",
                    "product_contract_revision",
                    "retained_bundle_id",
                    "viewer_model_revision",
                ):
                    value = metadata[field]
                    if (
                        not isinstance(value, str)
                        or _SHA256_PATTERN.fullmatch(value) is None
                    ):
                        raise HeadlessClientError(
                            "headless_http_response_invalid",
                            f"headless viewer-model {field} is invalid",
                            response.status_code,
                        )
                if (
                    metadata["product_id"] != "cell_viewer_model"
                    or metadata["product_contract_id"] != "manyforge.viewer_model"
                    or (
                        expected_retained_bundle_id is not None
                        and metadata["retained_bundle_id"]
                        != expected_retained_bundle_id
                    )
                ):
                    raise HeadlessClientError(
                        "headless_http_response_invalid",
                        "headless viewer-model selection identity is invalid",
                        response.status_code,
                    )
                media_type = headers.get("content-type", "").split(";", 1)[0]
                if not media_type or not payload:
                    raise HeadlessClientError(
                        "headless_http_response_invalid",
                        "headless viewer-model asset is empty or untyped",
                        response.status_code,
                    )
                actual_digest = f"sha256:{hashlib.sha256(payload).hexdigest()}"
                if metadata["content_digest"] != actual_digest:
                    raise HeadlessClientError(
                        "headless_http_response_invalid",
                        "headless viewer-model bytes do not match their digest",
                        response.status_code,
                    )
                return ViewerModelAsset(
                    asset_kind=expected_kind,
                    cell_id=metadata["cell_id"],
                    graph_revision=metadata["graph_revision"],
                    retained_bundle_id=metadata["retained_bundle_id"],
                    product_id=metadata["product_id"],
                    product_contract_id=metadata["product_contract_id"],
                    product_contract_revision=metadata["product_contract_revision"],
                    viewer_model_revision=metadata["viewer_model_revision"],
                    logical_uri=expected_logical_uri,
                    media_type=media_type,
                    byte_size=len(payload),
                    content_digest=metadata["content_digest"],
                    bytes=payload,
                )
        except HeadlessClientError:
            raise
        except httpx.HTTPError as exc:
            raise HeadlessClientError(
                "headless_http_unavailable",
                f"headless API request failed: {exc}",
            ) from exc

    def runtime(self) -> dict[str, Any]:
        return self.request("GET", "/api/runtime")

    def authoring_admission(self) -> dict[str, Any]:
        return self.request("GET", "/api/cell/authoring-admission")

    def acquire_authoring_transaction(self, body: Mapping[str, Any]) -> dict[str, Any]:
        return self.request("POST", "/api/program/authoring-transactions", body=body)

    def settle_authoring_transaction(self, body: Mapping[str, Any]) -> dict[str, Any]:
        return self.request(
            "POST", "/api/program/authoring-transactions/settle", body=body
        )

    # Component model v2.

    @staticmethod
    def _path_identity(prefix: str, identity: str, suffix: str = "") -> str:
        if not identity or len(identity.encode("utf-8")) > 256:
            raise ValueError("identity must be bounded non-empty text")
        if "/" in identity or ".." in identity:
            raise ValueError("identity is invalid for an HTTP path")
        return f"{prefix}/{identity}{suffix}"

    def components(self) -> list[Any]:
        return self.request_array("/api/components")

    def component_action(self, component_id: str, action: str) -> dict[str, Any]:
        return self.request(
            "POST",
            self._path_identity("/api/components", component_id, "/actions"),
            body={"action": action},
        )

    def component_actions(self, action: str, component_ids: Sequence[str]) -> dict[str, Any]:
        return self.request(
            "POST",
            "/api/components/actions",
            body={"action": action, "component_ids": list(component_ids)},
        )

    def component_recovery_preflight(self, component_id: str) -> dict[str, Any]:
        return self.request(
            "GET",
            self._path_identity("/api/components", component_id, "/recover-enable/preflight"),
        )

    def component_recover_enable(
        self, component_id: str, confirmation: dict[str, Any]
    ) -> dict[str, Any]:
        return self.request(
            "POST",
            self._path_identity("/api/components", component_id, "/recover-enable"),
            body=confirmation,
        )

    def component_recover_enable_group(self, targets: Sequence[Any]) -> dict[str, Any]:
        return self.request(
            "POST", "/api/components/recover-enable", body={"targets": list(targets)}
        )

    def cell_latch(self) -> dict[str, Any]:
        return self.request("GET", "/api/cell/latch")

    def io_signals(self) -> list[Any]:
        return self.request_array("/api/io")

    def global_rules(self) -> dict[str, Any]:
        return self.request("GET", "/api/execution/global-rules")

    def operation_progress(self) -> dict[str, Any]:
        return self.request("GET", "/api/execution/operation-progress")

    def versions(self) -> dict[str, Any]:
        return self.request("GET", "/api/versions")

    def error_catalog(self) -> dict[str, Any]:
        return self.request("GET", "/api/error-catalog")

    def set_io_output(self, signal_id: str, value: bool | float) -> dict[str, Any]:
        # `signal_id` is `<component_id>/<signal_name>`.
        component_id, _, signal_name = signal_id.partition("/")
        return self.request(
            "POST",
            self._path_identity(
                self._path_identity("/api/io", component_id), signal_name, "/set"
            ),
            body={"value": value},
        )

    def program_readiness(self) -> dict[str, Any]:
        return self.request("GET", "/api/program/readiness")

    def health(self) -> dict[str, Any]:
        return self.request("GET", "/api/health")

    def manager_status(self) -> dict[str, Any]:
        return self.request("GET", "/api/manager/status")

    def manager_graph(self) -> dict[str, Any]:
        return self.request("GET", "/api/manager/graph")

    def manager_diff(self) -> dict[str, Any]:
        return self.request("GET", "/api/manager/diff")

    def node_environment(self) -> dict[str, Any]:
        return self.request("GET", "/api/node-environment")

    def node_environment_if_changed(
        self, etag: str | None
    ) -> tuple[dict[str, Any] | None, str | None]:
        return self.request_if_changed("/api/node-environment", etag)

    def source_model(self) -> dict[str, Any]:
        return self.request("GET", "/api/source-model")

    def source_model_context(self) -> dict[str, Any]:
        return self.request("GET", "/api/source-model-context")

    def site_settings(self) -> dict[str, Any]:
        return self.request("GET", "/api/site-settings")

    def program_applied(self) -> dict[str, Any]:
        projection = self.request("GET", "/api/program/applied")
        try:
            validate_applied_program_selection(projection)
        except (ProgramBindingTransportError, TypeError, ValueError) as error:
            raise HeadlessClientError(
                "program_applied_selection_invalid",
                "headless API returned an invalid Applied Program projection",
            ) from error
        return projection

    def program_applied_status(self) -> dict[str, Any]:
        return self.request("GET", "/api/program/applied/status")

    def committed_scenario_activation(self) -> dict[str, Any]:
        projection = self.request("GET", "/api/program/committed-activation")
        try:
            return validate_committed_scenario_activation(projection)
        except (ProgramBindingTransportError, TypeError, ValueError) as error:
            raise HeadlessClientError(
                "program_activation_invalid",
                "headless API returned an invalid committed Scenario activation",
            ) from error

    def program_scene_prepare(self, body: Mapping[str, Any]) -> dict[str, Any]:
        result = self.request("POST", "/api/program/scene-preparations", body=body)
        if body.get("clear_empty_scene") is True and body.get("expected_applied_record_digest") is None:
            clear = result.get("scene_clear")
            if (not isinstance(clear, dict)
                or clear.get("request_key")
                != format_request_key(http_request_key(body.get("request_key")))
                or clear.get("state") not in {"succeeded", "partial", "failed", "unknown", "superseded"}):
                raise HeadlessClientError("program_scene_preparation_invalid",
                                          "headless API returned an invalid Scene clear result", status_code=502)
            return result
        if (
            result.get("schema_version") != "manyforge.program_scene_preparation.v1"
            or result.get("status") != "prepared"
            or not isinstance(result.get("prepared_scene"), dict)
        ):
            raise HeadlessClientError(
                "program_scene_preparation_invalid",
                "headless API returned an invalid scene-preparation result",
                status_code=502,
            )
        return result

    def program_cycle_status(self) -> dict[str, Any]:
        return self.request("GET", "/api/cycle/status")

    def program_cycle_reset(self, body: Mapping[str, Any]) -> dict[str, Any]:
        return self.request("POST", "/api/program/cycle/reset", body=body)

    def cycle_recovery_action(self, body: Mapping[str, Any]) -> dict[str, Any]:
        return self.request("POST", "/api/cycle/recovery-actions", body=body)

    def commit_program_model_attempt(
        self,
        record: Mapping[str, Any],
    ) -> dict[str, Any]:
        return self.request(
            "POST",
            "/api/program/model-attempts",
            body=record,
        )

    def record_program_node_attempts(self, batch: Mapping[str, Any]) -> dict[str, Any]:
        return self.request("POST", "/api/program/node-attempts", body=batch)

    def lookup_component_frame(self, body: Mapping[str, Any]) -> dict[str, Any]:
        return self.request("POST", "/api/program/component-frame-lookup", body=body)

    @staticmethod
    def _program_run_path(program_run_id: int) -> str:
        if type(program_run_id) is not int or not 1 <= program_run_id <= 9_007_199_254_740_991:
            raise ValueError("program_run_id is invalid")
        return f"/api/program/runs/{program_run_id}"

    def program_runs(
        self,
        *,
        active_only: bool = False,
        limit: int = 128,
    ) -> dict[str, Any]:
        if type(active_only) is not bool:
            raise ValueError("active_only must be boolean")
        if type(limit) is not int or not 1 <= limit <= 4_096:
            raise ValueError("Program-run index limit is outside its bound")
        return self.request(
            "GET",
            "/api/program/runs",
            params=(
                ("active_only", "true" if active_only else "false"),
                ("limit", limit),
            ),
        )

    def program_run_start(self, body: Mapping[str, Any]) -> dict[str, Any]:
        return self.request("POST", "/api/program/runs", body=body)

    def program_run(
        self, program_run_id: int, *, application_start_id: str
    ) -> dict[str, Any]:
        return self.request(
            "GET",
            self._program_run_path(program_run_id),
            params=(("application_start_id", application_start_id),),
        )

    def program_run_motion_stop(
        self,
        program_run_id: int,
        body: Mapping[str, Any],
    ) -> dict[str, Any]:
        return self.request(
            "POST",
            f"{self._program_run_path(program_run_id)}/motion-stop",
            body=body,
        )

    def program_run_motion_resume(
        self,
        program_run_id: int,
        body: Mapping[str, Any],
    ) -> dict[str, Any]:
        return self.request(
            "POST",
            f"{self._program_run_path(program_run_id)}/resume-motion",
            body=body,
        )

    def program_run_motion_start(
        self,
        program_run_id: int,
        body: Mapping[str, Any],
    ) -> dict[str, Any]:
        return self.request(
            "POST",
            f"{self._program_run_path(program_run_id)}/motion-start",
            body=body,
        )

    def program_run_resume_halt(
        self,
        program_run_id: int,
        body: Mapping[str, Any],
    ) -> dict[str, Any]:
        return self.request(
            "POST",
            f"{self._program_run_path(program_run_id)}/resume-halt",
            body=body,
        )

    def program_run_discard_halt(
        self,
        program_run_id: int,
        body: Mapping[str, Any],
    ) -> dict[str, Any]:
        return self.request(
            "POST",
            f"{self._program_run_path(program_run_id)}/reset",
            body=body,
        )

    def program_runtime_controls(
        self, program_run_id: int, *, application_start_id: str
    ) -> dict[str, Any]:
        return self.request(
            "GET",
            f"{self._program_run_path(program_run_id)}/runtime-controls",
            params=(("application_start_id", application_start_id),),
        )

    def program_runtime_blackboard_values(
        self, program_run_id: int, *, application_start_id: str
    ) -> dict[str, Any]:
        return self.request(
            "GET",
            f"{self._program_run_path(program_run_id)}/blackboard-values",
            params=(("application_start_id", application_start_id),),
        )

    def program_node_correction_preview(
        self, program_run_id: int, body: Mapping[str, Any]
    ) -> dict[str, Any]:
        """Effect-free native preview of one held motion node with proposals."""

        return self.request(
            "POST",
            f"{self._program_run_path(program_run_id)}/node-correction-previews",
            body=body,
        )

    def program_runtime_control_action(
        self,
        program_run_id: int,
        suffix: str,
        body: Mapping[str, Any],
    ) -> dict[str, Any]:
        allowed = {
            "blackboard-values",
            "manual-result",
        }
        if suffix not in allowed:
            raise ValueError("runtime-control action is unsupported")
        return self.request(
            "POST",
            f"{self._program_run_path(program_run_id)}/{suffix}",
            body=body,
        )

    def program_persistent_values(self) -> dict[str, Any]:
        return self.request("GET", persistent_values_path())

    def program_persistent_value_action(
        self, action: str, body: Mapping[str, Any]
    ) -> dict[str, Any]:
        return self.request("POST", persistent_values_path(action), body=body)

    def viewer_model_urdf(self) -> ViewerModelAsset:
        asset = self._request_viewer_asset(
            "/api/viewer-model/urdf",
            expected_kind="urdf",
            expected_retained_bundle_id=None,
            expected_logical_uri=None,
            maximum_bytes=MAX_VIEWER_MODEL_URDF_BYTES,
        )
        if asset.media_type != "application/xml":
            raise HeadlessClientError(
                "headless_http_response_invalid",
                "headless viewer-model URDF has the wrong media type",
            )
        return asset

    def viewer_model_resource(
        self,
        retained_bundle_id: str,
        logical_uri: str,
    ) -> ViewerModelAsset:
        if _SHA256_PATTERN.fullmatch(retained_bundle_id) is None:
            raise ValueError("retained bundle ID is invalid")
        if (
            not isinstance(logical_uri, str)
            or not logical_uri
            or len(logical_uri.encode("utf-8")) > MAX_VIEWER_MODEL_RESOURCE_URI_BYTES
            or "\x00" in logical_uri
        ):
            raise ValueError("viewer-model resource URI is invalid")
        return self._request_viewer_asset(
            "/api/viewer-model/resource",
            params=(
                ("retained_bundle_id", retained_bundle_id),
                ("logical_uri", logical_uri),
            ),
            expected_kind="resource",
            expected_retained_bundle_id=retained_bundle_id,
            expected_logical_uri=logical_uri,
            maximum_bytes=MAX_VIEWER_MODEL_RESOURCE_BYTES,
        )

    def assistant_modes(self) -> dict[str, Any]:
        return self.request("GET", "/api/assistant/modes")

    @staticmethod
    def _assistant_mode_path(mode_id: str) -> str:
        if (
            not isinstance(mode_id, str)
            or len(mode_id.encode("utf-8")) > 256
            or _ASSISTANT_MODE_PATTERN.fullmatch(mode_id) is None
        ):
            raise ValueError("assistant mode ID is invalid")
        return f"/api/assistant/modes/{mode_id}"

    @staticmethod
    def _assistant_mode_context_path(mode_id: str) -> str:
        if (
            not isinstance(mode_id, str)
            or re.fullmatch(r"[a-z][a-z0-9.-]*", mode_id) is None
            or len(mode_id.encode("utf-8")) > 256
        ):
            raise ValueError("assistant mode identity is invalid")
        return f"/api/assistant/modes/{mode_id}/context"

    def assistant_mode(self, mode_id: str) -> dict[str, Any]:
        return self.request("GET", self._assistant_mode_path(mode_id))

    def assistant_mode_if_changed(
        self, mode_id: str, etag: str | None
    ) -> tuple[dict[str, Any] | None, str | None]:
        return self.request_if_changed(self._assistant_mode_path(mode_id), etag)

    def assistant_mode_context(self, mode_id: str) -> dict[str, Any]:
        return self.request("GET", self._assistant_mode_context_path(mode_id))

    def assistant_mode_context_if_changed(
        self, mode_id: str, etag: str | None
    ) -> tuple[dict[str, Any] | None, str | None]:
        return self.request_if_changed(
            self._assistant_mode_context_path(mode_id), etag
        )

    def manager_deployment_candidate_preview(
        self, body: Mapping[str, Any]
    ) -> dict[str, Any]:
        return self.request(
            "POST", "/api/manager/deployment-candidates/preview", body=body
        )

    def prepare_activation(self, body: Mapping[str, Any]) -> dict[str, Any]:
        """Start one activation preparation; answered at acceptance with its
        row (``manyforge.activation_preparation_reply.v1``)."""

        return self.request("POST", "/api/activation-preparations", body=body)

    def prepared_activation(self, captured_input_digest: str) -> dict[str, Any]:
        """The prepared activation of a preparation that ended ``succeeded``."""

        if not isinstance(captured_input_digest, str) or not _SHA256_PATTERN.fullmatch(
            captured_input_digest
        ):
            raise ValueError("captured_input_digest is invalid")
        return self.request(
            "GET", f"/api/activation-preparations/{captured_input_digest}"
        )

    def manager_apply(self, body: Mapping[str, Any]) -> dict[str, Any]:
        return self.request("POST", "/api/manager/apply", body=body)

    def manager_apply_status(
        self,
        apply_id: int,
        apply_generation: int,
        *,
        application_start_id: str,
        timeout_seconds: float | None = None,
    ) -> dict[str, Any]:
        if (
            type(apply_id) is not int
            or not 1 <= apply_id <= 9_007_199_254_740_991
            or type(apply_generation) is not int
            or not 1 <= apply_generation <= 9_007_199_254_740_991
        ):
            raise ValueError("Manager Apply identity is invalid")
        return self.request(
            "GET",
            "/api/manager/apply/status",
            params=(
                ("apply_id", apply_id),
                ("apply_generation", apply_generation),
                ("application_start_id", application_start_id),
            ),
            timeout_seconds=timeout_seconds,
        )

    def manager_apply_acknowledge(
        self,
        apply_id: int,
        apply_generation: int,
        request_context: ManagerApplyAcknowledgementContext | Mapping[str, Any],
        *,
        application_start_id: str,
        timeout_seconds: float | None = None,
    ) -> dict[str, Any]:
        if (
            type(apply_id) is not int
            or not 1 <= apply_id <= 9_007_199_254_740_991
            or type(apply_generation) is not int
            or not 1 <= apply_generation <= 9_007_199_254_740_991
        ):
            raise ValueError("Manager Apply identity is invalid")
        context = (
            request_context
            if isinstance(request_context, ManagerApplyAcknowledgementContext)
            else ManagerApplyAcknowledgementContext.model_validate(request_context)
        )
        return self.request(
            "POST",
            "/api/manager/apply/acknowledge",
            params=(
                ("apply_id", apply_id),
                ("apply_generation", apply_generation),
            ),
            body={
                "application_start_id": application_start_id,
                "request_context": context.model_dump(mode="json", exclude_none=True),
            },
            timeout_seconds=timeout_seconds,
        )

    def manager_apply_release_for_new(
        self,
        request_context: ManagerApplyAcknowledgementContext | Mapping[str, Any],
        *,
        timeout_seconds: float | None = None,
    ) -> dict[str, Any]:
        context = (
            request_context
            if isinstance(request_context, ManagerApplyAcknowledgementContext)
            else ManagerApplyAcknowledgementContext.model_validate(request_context)
        )
        return self.request(
            "POST",
            "/api/manager/apply/release-for-new",
            body={"request_context": context.model_dump(mode="json", exclude_none=True)},
            timeout_seconds=timeout_seconds,
        )

    def execution_diagnostics(self) -> dict[str, Any]:
        return self.request("GET", "/api/execution/diagnostics")

    def execution_identity(self) -> dict[str, Any]:
        return self.request("GET", "/api/execution/identity")

    def execution_targets(self) -> dict[str, Any]:
        return self.request("GET", "/api/execution/targets")

    def execution_control_state(self) -> dict[str, Any]:
        return self.request("GET", "/api/execution/control-state")

    def read_io_signal(self, body: Mapping[str, Any]) -> dict[str, Any]:
        """Read one bound boolean signal (`query_target` kind `io_signal`)."""
        return self.request("POST", "/api/execution/io-signals/read", body=body)

    def read_frame_pose(self, body: Mapping[str, Any]) -> dict[str, Any]:
        return self.request("POST", "/api/execution/frame-pose", body=body)

    def set_mock_io_input(self, body: Mapping[str, Any]) -> dict[str, Any]:
        """Set one installed Mock input; never a hardware command."""
        return self.request("POST", "/api/execution/io-signals/mock-input", body=body)

    def mark_signal_recording(self, body: Mapping[str, Any]) -> dict[str, Any]:
        """One operator mark: a signal recording follows."""
        return self.request("POST", "/api/execution/signal-recordings/marks", body=body)

    def control_projection(self) -> dict[str, Any]:
        """Read the public transport-neutral execution-control projection."""

        return self.request("GET", "/api/control/state")

    def submit_control_command(
        self,
        body: Mapping[str, Any],
        *,
        received_monotonic_ns: int | None = None,
    ) -> dict[str, Any]:
        """Submit one strict public command envelope without adding semantics.

        ``received_monotonic_ns``: when the caller (Composer, on the same
        host) received the command; Headless ages its freshness to then.
        """

        return self.request(
            "POST",
            "/api/control/commands",
            body=body,
            headers=(
                None
                if received_monotonic_ns is None
                else {CONTROL_RECEIVED_MONOTONIC_NS_HEADER: str(received_monotonic_ns)}
            ),
        )

    def execute(self, body: Mapping[str, Any]) -> dict[str, Any]:
        return self.request("POST", "/api/execution/operations", body=body)

    def preview_motion(self, body: Mapping[str, Any]) -> dict[str, Any]:
        return self.request("POST", "/api/execution/motion-previews", body=body)

    def read_manual_handover(self, body: Mapping[str, Any]) -> dict[str, Any]:
        return self.request("POST", "/api/execution/manual-handover", body=body)

    def preview_capability_command(self, body: Mapping[str, Any]) -> dict[str, Any]:
        return self.request(
            "POST", "/api/execution/capability-command-previews", body=body
        )

    def plan_pick(self, body: Mapping[str, Any]) -> dict[str, Any]:
        return self.request("POST", "/api/execution/pick-place/plans/pick", body=body)

    def plan_place(self, body: Mapping[str, Any]) -> dict[str, Any]:
        return self.request("POST", "/api/execution/pick-place/plans/place", body=body)

    @staticmethod
    def _planning_job_path(job_id: str) -> str:
        if (
            not isinstance(job_id, str)
            or not job_id
            or len(job_id.encode("utf-8")) > 96
            or "/" in job_id
        ):
            raise ValueError("planning job id is invalid")
        return f"/api/execution/pick-place/plans/{quote(job_id, safe='')}"

    def read_planning_job(self, job_id: str) -> dict[str, Any]:
        return self.request("GET", self._planning_job_path(job_id))

    def cancel_planning_job(self, job_id: str) -> dict[str, Any]:
        return self.request("POST", f"{self._planning_job_path(job_id)}/cancel")

    def release_planning_job(self, job_id: str) -> dict[str, Any]:
        return self.request("POST", f"{self._planning_job_path(job_id)}/release")

    @staticmethod
    def _operation_path(operation_id: int) -> str:
        if type(operation_id) is not int or not 1 <= operation_id <= 9_007_199_254_740_991:
            raise ValueError("operation_id is invalid")
        return f"/api/execution/operations/{operation_id}"

    def operation(
        self, operation_id: int, *, application_start_id: str
    ) -> dict[str, Any]:
        return self.request(
            "GET",
            self._operation_path(operation_id),
            params=(("application_start_id", application_start_id),),
        )

    def _operation_control(
        self,
        operation_id: int,
        control: str,
        body: Mapping[str, Any],
    ) -> dict[str, Any]:
        return self.request(
            "POST",
            f"{self._operation_path(operation_id)}/{control}",
            body=body,
        )

    def reset_operation(
        self, operation_id: int, body: Mapping[str, Any]
    ) -> dict[str, Any]:
        return self._operation_control(operation_id, "reset", body)

    def stop_operations(self, body: Mapping[str, Any]) -> dict[str, Any]:
        return self.request("POST", "/api/execution/stops", body=body)

    def recognized_malformed_stop(self, path: str) -> dict[str, Any]:
        if path not in {
            "/api/execution/stops",
            "/api/execution/stop-all",
            "/api/execution/halt",
        }:
            raise ValueError("recognized malformed Stop path is invalid")
        # The Headless adapter is the semantic Stop ingress. Forward one
        # deliberately non-normalizable bounded body through the exact route
        # so it mints the internal malformed-ingress identity and the Kernel
        # widens it from that route (Halt stays Halt, the others Stop all);
        # Composer must not invent that identity or duplicate Kernel
        # admission semantics.
        return self.request("POST", path, body={})

    def stop_all(self, body: Mapping[str, Any]) -> dict[str, Any]:
        return self.request("POST", "/api/execution/stop-all", body=body)

    def halt(self, body: Mapping[str, Any]) -> dict[str, Any]:
        return self.request("POST", "/api/execution/halt", body=body)

    def set_runtime_scale_control(self, body: Mapping[str, Any]) -> dict[str, Any]:
        return self.request("POST", "/api/execution/runtime-scale-control", body=body)

    def runtime_scale_control(self, selector: Mapping[str, Any]) -> dict[str, Any]:
        validated = RuntimeScaleControlSelectorRequest.model_validate(selector)
        normalized = validated.model_dump(mode="json")
        if validated.group_targets is not None:
            encoded = json.dumps(
                normalized["group_targets"],
                ensure_ascii=False,
                separators=(",", ":"),
                allow_nan=False,
            )
            if len(encoded.encode("utf-8")) > MAX_RUNTIME_SCALE_SELECTOR_JSON_BYTES:
                raise ValueError("runtime-scale group target list is too large")
            params = (
                ("program_binding_id", normalized["program_binding_id"]),
                ("group_targets", encoded),
            )
        else:
            params = tuple(
                (key, normalized[key])
                for key in ("component_id", "program_binding_id", "command_target_id")
            )
        return self.request(
            "GET",
            "/api/execution/runtime-scale-control",
            params=params,
        )

    def scene(self) -> dict[str, Any]:
        return self.request("GET", "/api/scene")

    def resolve_scene_resources(self, body: Mapping[str, Any]) -> dict[str, Any]:
        return self.request("POST", "/api/scene/resource-poses/query", body=body)

    def commit_scene_transaction(self, body: Mapping[str, Any]) -> dict[str, Any]:
        return self.request("POST", "/api/scene/transactions", body=body)

    def alarms(
        self,
        *,
        limit: int | None = None,
        states: Iterable[str] = (),
        ordering: str = "default",
    ) -> dict[str, Any]:
        if ordering not in {"default", "attention_newest"}:
            raise ValueError("alarm snapshot ordering is unsupported")
        params: list[tuple[str, str | int]] = []
        if limit is not None:
            params.append(("limit", limit))
        params.extend(("states", state) for state in states)
        if ordering != "default":
            params.append(("ordering", ordering))
        return self.request("GET", "/api/execution/alarms", params=params)

    def alarm_metrics(self) -> dict[str, Any]:
        return self.request("GET", "/api/execution/alarms/metrics")

    def acknowledge_alarm(
        self,
        condition_id: str,
        body: Mapping[str, Any],
    ) -> dict[str, Any]:
        if _CONDITION_ID_PATTERN.fullmatch(condition_id) is None:
            raise ValueError("condition_id is not a canonical alarm condition id")
        return self.request(
            "POST",
            f"/api/execution/alarms/{condition_id}/acknowledge",
            body=body,
        )

    def acknowledge_all(self, body: Mapping[str, Any]) -> dict[str, Any]:
        return self.request(
            "POST",
            "/api/execution/alarms/acknowledge-all",
            body=body,
        )

    def history(
        self,
        *,
        params: Sequence[tuple[str, str | int]] = (),
    ) -> dict[str, Any]:
        return self.request("GET", "/api/execution/history", params=params)

    def history_payload(
        self,
        *,
        params: Sequence[tuple[str, str | int]] = (),
    ) -> bytes:
        return self.get_json_payload("/api/execution/history", params=params)

    def history_captures(
        self,
        *,
        params: Sequence[tuple[str, str | int]] = (),
    ) -> dict[str, Any]:
        return self.request("GET", "/api/execution/history/captures", params=params)

    def history_detail(self, sequence: int) -> dict[str, Any]:
        if not 1 <= sequence <= 9_007_199_254_740_991:
            raise ValueError("history sequence must be a positive safe integer")
        return self.request("GET", f"/api/execution/history/{sequence}")

    def history_event(self, event_id: str) -> dict[str, Any]:
        if re.fullmatch(HISTORY_EVENT_ID_PATTERN, event_id) is None:
            raise ValueError("history event id must be event-<32 hex>")
        return self.request("GET", f"/api/execution/history/events/{event_id}")

    def historian_health(self) -> dict[str, Any]:
        return self.request("GET", "/api/execution/history/health")

    def record_program_reset_outcome(self, body: Mapping[str, Any]) -> dict[str, Any]:
        """One Program Reset terminal into History (OD-305)."""
        return self.request(
            "POST", "/api/execution/history/program-reset-outcomes", body=body
        )

    def record_command_outcome(self, body: Mapping[str, Any]) -> dict[str, Any]:
        """How one command Composer ran itself ended, into History."""
        return self.request("POST", "/api/execution/history/command-outcomes", body=body)

    def record_request_rejections(
        self, *, source: str | None, window_start_ns: int, window_end_ns: int, count: int,
        first_rejection: Mapping[str, Any],
    ) -> dict[str, Any]:
        """One client's requests Composer refused in one closed window, into
        History (``EdgeRejectionWindows``' port)."""
        return self.request("POST", "/api/execution/history/request-rejections", body={
            "source": source, "window_start_ns": str(window_start_ns),
            "window_end_ns": str(window_end_ns), "count": count,
            "first_rejection": dict(first_rejection),
        })

    def close(self) -> None:
        if self._owns_client:
            self._client.close()

    def __enter__(self) -> "HeadlessHttpClient":
        return self

    def __exit__(self, *_args: object) -> None:
        self.close()
