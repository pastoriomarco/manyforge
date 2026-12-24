# SPDX-License-Identifier: Apache-2.0
"""How a calibration's solve ended, into ManyForge's History (one
`command_finished` record), through the Headless API that also serves the control
stream. Called on the solve's own thread; a record that can't be sent is logged."""

from __future__ import annotations

from collections.abc import Callable
import json
import logging
from urllib.parse import urlsplit, urlunsplit
from urllib.request import ProxyHandler, Request, build_opener

RecordSolve = Callable[[str, str, str | None, str | None], None]
CONNECT_SECONDS = 5.0


def outcome_body(session_id: str, method: str, code: str | None, failure: str | None) -> dict:
    """`POST /api/execution/history/command-outcomes`: solved (no code), or not and
    why; `failure` is the type of an unexpected one (its text is in the log only)."""
    error = None
    if code is not None:
        error = {"code": code, "producer": "handeye"}
        if failure is not None:
            error["external_text"] = {"text": failure, "cut": False}
    return {"command": "handeye_solve", "outcome": "succeeded" if code is None else "failed",
            "error": error, "facts": {"session_id": session_id, "method": method}}


def solve_recorder(control_url: str) -> RecordSolve:
    url = urlsplit(control_url)
    target = urlunsplit(("https" if url.scheme == "wss" else "http", url.netloc,
                         "/api/execution/history/command-outcomes", "", ""))
    opener = build_opener(ProxyHandler({}))

    def record(session_id: str, method: str, code: str | None, failure: str | None) -> None:
        body = json.dumps(outcome_body(session_id, method, code, failure)).encode("utf-8")
        try:
            with opener.open(Request(target, data=body, headers={"Content-Type": "application/json"}),
                             timeout=CONNECT_SECONDS):
                pass
        except OSError:
            logging.getLogger(__name__).warning("History did not get the solve's end", exc_info=True)

    return record
