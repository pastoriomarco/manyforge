# SPDX-License-Identifier: Apache-2.0
"""HTTP API of the hand-eye container (the Composer reaches it; the GUI never moves
the robot through it). Schema: models.py, published at /openapi.json.

  GET    /health
  POST   /v1/sessions                                  SessionRequest -> status
  GET    /v1/sessions/{id}                             status (live view, samples, plan)
  DELETE /v1/sessions/{id}
  GET    /v1/sessions/{id}/preview.jpg                 latest annotated view
  POST   /v1/sessions/{id}/poses                       planned poses (from the seed sample)
  POST   /v1/sessions/{id}/program                     ProgramRequest -> Program subtree
  POST   /v1/sessions/{id}/run                         RunLinkRequest: the run executing it,
                                                       then followed on ManyForge's /ws/control
  POST   /v1/sessions/{id}/samples/{sample_id}/exclude {"excluded": bool}
  POST   /v1/sessions/{id}/solve                       SolveRequest -> 202 status (solve.state)
  GET    /v1/sessions/{id}/result                      CalibrationRecord of the last solve
"""

from __future__ import annotations

from typing import Annotated, Any, Protocol

from fastapi import FastAPI, Path, Request
from fastapi.exceptions import RequestValidationError
from fastapi.responses import JSONResponse, Response
from pydantic import BaseModel, ConfigDict

from .models import (API_VERSION, CalibrationRecord, ErrorBody, PlannedPoseRow, ProgramRequest, RunLinkRequest,
                     SessionRequest, SessionStatus, SolveRequest)
from .session import Refusal, Registry, Session

SessionId = Annotated[str, Path(pattern=r"^s[0-9]{1,12}$")]


class ExcludeRequest(BaseModel):
    model_config = ConfigDict(extra="forbid")
    excluded: bool


class Observer(Protocol):
    """run_observer.RunObserver: follows a linked run's pushed status."""

    def follow(self, session: Session, program_run_id: int) -> None: ...

    def stop(self, session: Session) -> None: ...


def create_app(registry: Registry, observer: Observer) -> FastAPI:
    app = FastAPI(title="ManyForge hand-eye calibration", version=API_VERSION,
                  responses={404: {"model": ErrorBody}, 409: {"model": ErrorBody}, 422: {"model": ErrorBody}})

    @app.exception_handler(Refusal)
    def refusal(_request: Request, error: Refusal) -> JSONResponse:
        return JSONResponse(status_code=error.status, content={"code": error.code})

    @app.exception_handler(RequestValidationError)
    def invalid_request(_request: Request, _error: RequestValidationError) -> JSONResponse:
        return JSONResponse(status_code=422, content={"code": "invalid_request"})

    @app.get("/health")
    def health() -> dict[str, Any]:
        return {"api_version": API_VERSION}

    @app.post("/v1/sessions", status_code=201, response_model=SessionStatus)
    def create(body: SessionRequest) -> dict[str, Any]:
        return registry.create(body).status()

    @app.get("/v1/sessions/{session_id}", response_model=SessionStatus)
    def status(session_id: SessionId) -> dict[str, Any]:
        return registry.get(session_id).status()

    @app.delete("/v1/sessions/{session_id}", status_code=204)
    def close(session_id: SessionId) -> Response:
        observer.stop(registry.close(session_id))
        return Response(status_code=204)

    @app.get("/v1/sessions/{session_id}/preview.jpg")
    def preview(session_id: SessionId) -> Response:
        jpeg = registry.get(session_id).preview()
        if jpeg is None:
            return Response(status_code=204)
        return Response(content=jpeg, media_type="image/jpeg")

    @app.post("/v1/sessions/{session_id}/poses", response_model=dict[str, list[PlannedPoseRow]])
    def poses(session_id: SessionId) -> dict[str, Any]:
        return {"poses": registry.get(session_id).plan()}

    @app.post("/v1/sessions/{session_id}/program")
    def program(session_id: SessionId, body: ProgramRequest) -> dict[str, Any]:
        return {"subtree": registry.get(session_id).program(body.kept_indices)}

    @app.post("/v1/sessions/{session_id}/run", response_model=SessionStatus)
    def link_run(session_id: SessionId, body: RunLinkRequest) -> dict[str, Any]:
        session = registry.get(session_id)
        session.link_run(body.program_run_id)
        observer.follow(session, body.program_run_id)
        return session.status()

    @app.post("/v1/sessions/{session_id}/samples/{sample_id}/exclude", response_model=SessionStatus)
    def exclude(session_id: SessionId, sample_id: Annotated[int, Path(ge=1, le=64)],
                body: ExcludeRequest) -> dict[str, Any]:
        session = registry.get(session_id)
        session.exclude(sample_id, body.excluded)
        return session.status()

    @app.post("/v1/sessions/{session_id}/solve", status_code=202, response_model=SessionStatus)
    def solve(session_id: SessionId, body: SolveRequest) -> dict[str, Any]:
        session = registry.get(session_id)
        session.start_solve(body.method)
        return session.status()

    @app.get("/v1/sessions/{session_id}/result", response_model=CalibrationRecord | None,
             response_model_exclude_none=True)
    def result(session_id: SessionId) -> Any:
        record = registry.get(session_id).record()
        if record is None:
            return Response(status_code=204)
        return record

    return app
