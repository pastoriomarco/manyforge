"""Request shapes of the releases the latency suite compares (OD-441).

0.3.1 and 0.4.0 expose the same public API for every request the suite makes
(checked 2026-11-29 between tag v0.3.1 and ee1dbc49: the routes of
manyforge_headless_api/app.py, ExecutionCommandEnvelopeDTO
`manyforge.execution_command.v2`, ProgramSelectionStopRequest,
RuntimeScaleControlRequest, MockIoInputRequest `manyforge.mock_io_input_request.v3`,
IoSignalReadRequest `manyforge.target_observation_query.v3`, unchanged; the
control dispatcher differs by one line, and scripts/soak/load_soak.py by the
New check and a process name). So one adapter serves both. It is the 0.2.x
suite's AdapterV2 (2026-11-16), checked by hand on a rig then.

Timed requests:
  stop    `program_motion_stop` on the control exchange, POST
          /api/control/commands, which answers with the ingress receipt and
          its `received_monotonic_ns` (the HTTP ingress share). Kernel-first:
          Headless hands it to the execution host, never to the Program
          runner or engine (control_dispatch.py, both releases).
  scale   `runtime_scale` on the control exchange.
  edge    POST /api/execution/io-signals/mock-input (no receipt); the host
          applies the Mock sample inline before it answers.

Setup (Load, Prepare/Enable, Execute, motion start, Resume, Reset, Halt)
reuses the release's own scripts/soak/load_soak.py, loaded from the tree
under test. Every read that fences a timed request (freshness, revision,
source epoch, control generation) happens while the body is built, before
the entry timestamp.

Application start identity `A` (contract 1.6): a request naming a
start-minted value carries `application_start_id`; load_soak.py does not send
it, so this adapter wraps load_soak's `call` in the harness process (the
release's file is unchanged). A Stop without `A` would be widened to Stop all,
so every timed Stop carries it.
"""

from __future__ import annotations

import importlib.util
import json
import re
import time
import urllib.error
import urllib.parse
import urllib.request
import uuid
from pathlib import Path
from types import ModuleType
from typing import Any, Callable

_RUN_PATH = re.compile(r"^/api/program/runs/\d+")
_START_VALUE_POSTS = ("/api/program/cycle/", "/api/cycle/")
START_RETRY_S = 30.0


def load_soak_module(source_root: Path) -> ModuleType:
    path = source_root / "scripts" / "soak" / "load_soak.py"
    spec = importlib.util.spec_from_file_location("mf_latency_load_soak", path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load {path}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def find(value: Any, predicate: Callable[[dict[str, Any]], bool]) -> dict[str, Any] | None:
    stack = [value]
    while stack:
        item = stack.pop(0)
        if isinstance(item, dict):
            if predicate(item):
                return item
            stack.extend(item.values())
        elif isinstance(item, list):
            stack.extend(item)
    return None


class Adapter:
    def __init__(self, soak: ModuleType, headless: str) -> None:
        self.soak = soak
        self.headless = headless
        self.start_id: str | None = None
        self._release_call = soak.call
        soak.call = self._call_with_start_id

    def headless_get(self, path: str) -> Any:
        try:
            with urllib.request.urlopen(self.headless + path, timeout=30) as response:
                return json.loads(response.read())
        except urllib.error.HTTPError as error:
            raise RuntimeError(f"GET {path}: HTTP {error.code} {error.read()[:300]!r}") from error

    def refresh_start_id(self) -> str:
        self.start_id = self.headless_get("/api/control/state")["application_start_id"]
        return self.start_id

    def _call_with_start_id(self, method: str, path: str, body: Any = None, timeout: float = 60):
        start = self.start_id or self.refresh_start_id()
        if method == "GET" and _RUN_PATH.match(path) and "application_start_id=" not in path:
            path += ("&" if "?" in path else "?") + "application_start_id=" + start
        if method == "POST" and isinstance(body, dict) and "application_start_id" not in body and (
                _RUN_PATH.match(path) or path.startswith(_START_VALUE_POSTS)):
            body = {**body, "application_start_id": start}
        return self._release_call(method, path, body, timeout)

    def _command(self, kind: str, payload: dict[str, Any]) -> tuple[str, dict]:
        control = self.headless_get("/api/control/state")
        self.start_id = control["application_start_id"]
        body_payload = {**payload, "request_key": uuid.uuid4().hex}
        if kind not in ("program_run", "stop_all", "halt"):
            body_payload["application_start_id"] = control["application_start_id"]
        return "/api/control/commands", {
            "command_envelope": {
                "schema_version": "manyforge.execution_command.v2",
                "command_kind": kind,
                "source_label": "operator_ui",
                "control_session_number": None,
                "client_sequence": None,
                "freshness": control["freshness"],
                "expected_execution_control_revision": control["execution_control_revision"],
            },
            "payload": body_payload,
        }

    def motion_stop(self, run_id: Any) -> tuple[str, dict[str, Any]]:
        return self._command("program_motion_stop", {
            "program_run_id": run_id, "group_ids": ["all"], "reason": "latency suite motion Stop"})

    def runtime_scale(self, run_id: Any, scale: float) -> tuple[str, dict[str, Any]]:
        cc = self.soak.controls(run_id) or {}
        group = next((g for g in cc.get("execution_selections", {}).get("groups", [])
                      if isinstance(g.get("runtime_scale_selector"), dict)), None)
        if group is None:
            raise RuntimeError("no group offers a runtime_scale_selector")
        selector = group["runtime_scale_selector"]
        query = urllib.parse.urlencode({
            k: json.dumps(v, separators=(",", ":")) if isinstance(v, (list, dict)) else v
            for k, v in selector.items() if v is not None})
        status = self.headless_get(f"/api/execution/runtime-scale-control?{query}")
        state = find(status, lambda d: "control_generation" in d and "selector" in d)
        if state is None:
            raise RuntimeError("runtime-scale-control status has no control_generation")
        return self._command("runtime_scale", {
            "selector": state["selector"],
            "expected_control_generation": state["control_generation"], "scale": scale})

    def mock_input(self, signal: dict[str, str], value: bool) -> tuple[str, dict[str, Any]]:
        targets = self.headless_get("/api/execution/targets")

        def binds(d: dict[str, Any]) -> bool:
            # A signal reference {component_id, signal_name} anywhere inside
            # the binding (the targets answer nests it per target).
            return find(d, lambda x: x.get("component_id") == signal["component_id"]
                        and x.get("signal_name") == signal["signal_name"]) is not None

        found = find(targets, lambda d: "program_binding_id" in d and binds(d))
        if found is None:
            raise RuntimeError(f"no Program binding binds {signal}")
        base = {"program_binding_id": found["program_binding_id"], "signal": dict(signal)}
        _, read = self.soak.post("/api/execution/io-signals/read", {
            "schema_version": "manyforge.target_observation_query.v3", "kind": "io_signal", **base})
        epoch = (find(read, lambda d: "source_epoch" in d) or {}).get("source_epoch")
        return "/api/execution/io-signals/mock-input", {
            "schema_version": "manyforge.mock_io_input_request.v3", **base,
            "expected_source_epoch": epoch, "value": value}

    def node_attempt_ends(self, node_instance_id: str, since_ns: int) -> list[int]:
        """End instants (CLOCK_MONOTONIC, the engine's clock) of a node's
        attempts that ended at or after `since_ns`, from History's
        `program_node_attempt_finished` events (OD-375; written by the 0.4.0
        engine, absent at 0.3.1). The event is stamped at the attempt's end
        (`finished_at_ns`, manyforge_headless history_records.cpp)."""
        ends: list[int] = []
        before: int | None = None
        while True:
            query = {"event_types": "program_node_attempt_finished",
                     "node_instance_id": node_instance_id, "limit": 32}
            if before is not None:
                query["before_sequence"] = before
            page = self.headless_get("/api/execution/history?" + urllib.parse.urlencode(query))
            older = False
            for row in page.get("events", []):
                at = int(row["event"]["occurred_at_ns"])
                if at >= since_ns:
                    ends.append(at)
                else:
                    older = True
            before = page.get("next_before_sequence")
            if older or not page.get("truncated") or before is None:
                return sorted(ends)

    def start_run(self) -> Any:
        """Execute; right after a Reset it can be refused `authoring_not_ready`
        (retryable): retried for up to START_RETRY_S. A release before 0.5.0
        needs it even after readiness said `can_execute`."""
        deadline = time.monotonic() + START_RETRY_S
        while True:
            try:
                return self.soak.start_run()
            except self.soak.StepFailed as error:
                code = ((getattr(error, "info", None) or {}).get("error") or {}).get("code")
                if code != "authoring_not_ready" or time.monotonic() > deadline:
                    raise
                time.sleep(0.5)

    def resume(self, run_id: Any) -> bool:
        cc = self.soak.controls(run_id)
        return bool(cc) and self.soak.resume_held(run_id, cc)

    def end_run(self, run_id: Any) -> None:
        self.soak.halt(run_id)
