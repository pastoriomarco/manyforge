"""Explicit thin Composer routes over the hand-eye calibration container's API.

The container (started by the container starter while a calibration runs) serves
``manyforge.handeye.v1`` on loopback; the GUI reaches it here, under
``/api/handeye/``. Bodies are validated with the container's own models before they
are forwarded; answers (its typed ``{code}`` refusals included) pass through with
their status. A lost connection answers ``{"code": "handeye_unavailable"}``.
"""

from __future__ import annotations

from collections.abc import Callable
import json
from typing import Annotated

import httpx
from fastapi import APIRouter, Path
from fastapi.responses import JSONResponse, Response
from pydantic import BaseModel, ConfigDict

from manyforge_handeye.models import ProgramRequest, RunLinkRequest, SessionRequest, SolveRequest
from manyforge_headless_api.client import HeadlessClientError, HeadlessHttpClient
from .command_records import CommandRecords
from .authoring_admission import headless_client_http_exception
from manyforge_headless_api.internal_http import INTERNAL_HTTP_CLIENT_LIMITS

MAXIMUM_RESPONSE_BYTES = 8 * 1024 * 1024

SessionId = Annotated[str, Path(pattern=r"^s[0-9]{1,12}$")]
SampleId = Annotated[int, Path(ge=1, le=64)]


class ExcludeRequest(BaseModel):
    model_config = ConfigDict(extra="forbid")
    excluded: bool


def _unavailable() -> JSONResponse:
    return JSONResponse(status_code=503, content={"code": "handeye_unavailable"})


def handeye_client() -> httpx.Client:
    return httpx.Client(timeout=None, limits=INTERNAL_HTTP_CLIENT_LIMITS, trust_env=False)


def handeye_endpoint(owner: HeadlessHttpClient | None) -> str | None:
    if owner is None:
        return None
    try:
        cameras = owner.components()
    except HeadlessClientError as error:
        raise headless_client_http_exception(error) from error
    return next((entry["url"] for camera in cameras for entry in camera.get("endpoints", [])
                 if entry["role_id"] == "handeye"), None)


def create_handeye_router(
    endpoint: Callable[[], str | None], client: httpx.Client,
    records: CommandRecords | None = None,
) -> APIRouter:
    """``records``: a refused start of a calibration or of its solve goes to
    History; the solve's end is the container's own record."""

    router = APIRouter(prefix="/api/handeye")

    def recorded(command: str, response: Response, **facts: str) -> Response:
        if records is not None and response.status_code >= 400:
            try:
                error = json.loads(bytes(response.body))
            except ValueError:
                error = None
            records.command(command, "refused", {
                "producer": "handeye", **(error if isinstance(error, dict) else {}),
            }, **facts)
        return response

    def forward(method: str, path: str, body: BaseModel | None = None) -> Response:
        base = endpoint()
        if base is None:
            return _unavailable()
        try:
            with client.stream(method, base + "/v1" + path,
                             json=None if body is None else body.model_dump(mode="json")) as upstream:
                chunks, size = [], 0
                for chunk in upstream.iter_bytes():
                    size += len(chunk)
                    if size > MAXIMUM_RESPONSE_BYTES:
                        return JSONResponse(status_code=502, content={"code": "headless_http_response_oversized"})
                    chunks.append(chunk)
        except httpx.HTTPError:
            return _unavailable()
        return Response(content=b"".join(chunks), status_code=upstream.status_code,
                        media_type=upstream.headers.get("content-type"))

    @router.post("/sessions")
    def create(body: SessionRequest) -> Response:
        return recorded("handeye_start", forward("POST", "/sessions", body))

    @router.get("/sessions/{session_id}")
    def status(session_id: SessionId) -> Response:
        return forward("GET", f"/sessions/{session_id}")

    @router.delete("/sessions/{session_id}")
    def close(session_id: SessionId) -> Response:
        return forward("DELETE", f"/sessions/{session_id}")

    @router.get("/sessions/{session_id}/preview.jpg")
    def preview(session_id: SessionId) -> Response:
        return forward("GET", f"/sessions/{session_id}/preview.jpg")

    @router.post("/sessions/{session_id}/poses")
    def poses(session_id: SessionId) -> Response:
        return forward("POST", f"/sessions/{session_id}/poses")

    @router.post("/sessions/{session_id}/program")
    def program(session_id: SessionId, body: ProgramRequest) -> Response:
        return forward("POST", f"/sessions/{session_id}/program", body)

    @router.post("/sessions/{session_id}/run")
    def link_run(session_id: SessionId, body: RunLinkRequest) -> Response:
        return forward("POST", f"/sessions/{session_id}/run", body)

    @router.post("/sessions/{session_id}/samples/{sample_id}/exclude")
    def exclude(session_id: SessionId, sample_id: SampleId, body: ExcludeRequest) -> Response:
        return forward("POST", f"/sessions/{session_id}/samples/{sample_id}/exclude", body)

    @router.post("/sessions/{session_id}/solve")
    def solve(session_id: SessionId, body: SolveRequest) -> Response:
        return recorded(
            "handeye_solve", forward("POST", f"/sessions/{session_id}/solve", body),
            session_id=session_id, method=body.method,
        )

    @router.get("/sessions/{session_id}/result")
    def result(session_id: SessionId) -> Response:
        return forward("GET", f"/sessions/{session_id}/result")

    return router
