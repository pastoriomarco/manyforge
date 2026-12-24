"""Headless process entry point for managed-execution tests."""

from __future__ import annotations

from contextvars import Context
from typing import Any
from unittest.mock import patch

from fastapi import FastAPI
import manyforge_headless_py as core

from manyforge_headless_api import app, cli
from manyforge_headless_api.execution import (
    ExecutionCommandClient,
    _sparse_request_with_complete_context,
)
from manyforge_headless_api.models import ProgramRunStopIntentRequest
from manyforge_headless_api.native import HeadlessApiConfig


class FixedTrustedPrincipalAdapter:
    def resolve(self, _request: object) -> app.TrustedPrincipal:
        return app.TrustedPrincipal("operator.process-test", "process-test")


def create_managed_execution_app(config: HeadlessApiConfig) -> FastAPI:
    urgent = app.open_urgent_link(core)
    with patch.object(app, "open_urgent_link", return_value=urgent):
        application = app.create_app(
            config, trusted_principal_adapter=FixedTrustedPrincipalAdapter()
        )
    # The internal replay and cleanup use the same Manager-supplied link as
    # the real app. One UrgentLink reads all replies for that descriptor.
    internal = ExecutionCommandClient(
        core.Gateway(None, None, attribution="internal", urgent=urgent)
    )

    @application.post("/api/_test/program-run-stop")
    def stop_program_run(request: ProgramRunStopIntentRequest) -> dict[str, Any]:
        # This route triggers a runner-style call. The HTTP peer's attribution
        # belongs to the test trigger and must not reach the internal gateway.
        return Context().run(
            internal._host,
            "stop_program_run", {"request": _sparse_request_with_complete_context(request)}
        )

    return application


if __name__ == "__main__":
    with patch.object(cli, "create_app", create_managed_execution_app):
        raise SystemExit(cli.main())
