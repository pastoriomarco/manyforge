"""OD-541 (2): one connection admission at the single Headless listener.

The listener is uvicorn's own server with the admitting protocols on a
loopback port; the Stop workers' slot keeping runs on an event loop with
threads that block until released. No sleeps for ordering: each step waits
for the event it needs.
"""

from __future__ import annotations

import asyncio
import json
import socket
import threading
import time
from typing import Any

import pytest

from manyforge_headless_api.connection_admission import (
    CONNECTION_LIMIT_CODE,
    HEADLESS_DESCRIPTOR_CEILING,
    HeadlessConnectionAdmission,
    admitted_connection,
    admitted_protocols,
    connection_capacity,
)
from manyforge_headless_api.execution_control import ExecutionStopRunner
from manyforge_headless_api.native import HeadlessApiError


def test_the_limit_is_half_the_descriptors_left_under_the_process_ceiling() -> None:
    assert connection_capacity(1024, 100) == 462
    # A container's limit can be a million; the process ceiling holds.
    assert connection_capacity(1_000_000, 96) == (HEADLESS_DESCRIPTOR_CEILING - 96) // 2
    assert connection_capacity(100, 100) == 0
    assert connection_capacity(50, 100) == 0


def test_no_connection_left_refuses_the_start() -> None:
    admission = HeadlessConnectionAdmission()
    with pytest.raises(HeadlessApiError) as refused:
        admission.configure(0)
    assert refused.value.code == CONNECTION_LIMIT_CODE
    assert refused.value.details == {"maximum_admitted": 0}


def test_a_slot_is_kept_while_its_stop_awaits_acceptance_after_the_client_left() -> None:
    admission = HeadlessConnectionAdmission()
    admission.configure(1)
    first = admission.admit()
    assert first is not None
    assert admission.admit() is None
    first.stop_started()
    # The client disconnects while its Stop awaits the host's acceptance.
    first.closed()
    assert admission.status()["admitted"] == 1
    assert admission.admit() is None
    first.stop_settled()
    assert admission.status() == {"maximum_admitted": 1, "admitted": 0, "refused": 2}
    assert admission.admit() is not None


def test_a_stop_worker_keeps_the_slot_until_it_returns_even_when_its_caller_is_cancelled() -> None:
    admission = HeadlessConnectionAdmission()
    admission.configure(2)
    runner = ExecutionStopRunner(2, thread_name_prefix="manyforge_test_control")
    started = threading.Event()
    accepted = threading.Event()

    def stop() -> str:
        started.set()
        accepted.wait(timeout=5.0)
        return "accepted"

    async def exercise() -> None:
        connection = admission.admit()
        assert connection is not None
        caller = asyncio.create_task(runner.run(stop, connection=connection))
        assert await asyncio.to_thread(started.wait, 5.0)
        # The handler is cancelled and the connection closes (a disconnect).
        caller.cancel()
        with pytest.raises(asyncio.CancelledError):
            await caller
        connection.closed()
        assert admission.status()["admitted"] == 1
        accepted.set()
        while admission.status()["admitted"] != 0:
            await asyncio.sleep(0.001)

    try:
        asyncio.run(exercise())
    finally:
        accepted.set()
        runner.close()


def test_the_stop_workers_never_refuse_and_never_queue_behind_each_other() -> None:
    runner = ExecutionStopRunner(3, thread_name_prefix="manyforge_test_control")
    release = threading.Event()
    running = threading.Barrier(4)

    def stop() -> None:
        running.wait(timeout=5.0)
        release.wait(timeout=5.0)

    async def exercise() -> None:
        stops = [asyncio.create_task(runner.run(stop)) for _ in range(3)]
        # All three run at once: one worker each.
        await asyncio.to_thread(running.wait, 5.0)
        release.set()
        await asyncio.gather(*stops)

    try:
        asyncio.run(exercise())
    finally:
        release.set()
        runner.close()


async def _app(scope: dict[str, Any], receive: Any, send: Any) -> None:
    """Answers each request with whether it arrived on an admitted slot."""

    if scope["type"] == "websocket":
        await receive()
        await send({"type": "websocket.accept"})
        await send({"type": "websocket.send",
                    "text": json.dumps({"admitted": admitted_connection(scope) is not None})})
        message = await receive()
        assert message["type"] == "websocket.disconnect"
        return
    assert scope["type"] == "http"
    await receive()
    body = json.dumps({"admitted": admitted_connection(scope) is not None}).encode()
    await send({"type": "http.response.start", "status": 200,
                "headers": [(b"content-type", b"application/json"),
                            (b"content-length", str(len(body)).encode())]})
    await send({"type": "http.response.body", "body": body})


class _Listener:
    def __init__(self, admission: HeadlessConnectionAdmission) -> None:
        import uvicorn

        http, ws = admitted_protocols(admission)
        config = uvicorn.Config(
            _app, host="127.0.0.1", port=0, http=http, ws=ws if ws is not None else "none",
            lifespan="off", log_level="warning",
        )
        self.server = uvicorn.Server(config)
        self.thread = threading.Thread(target=self.server.run, daemon=True)
        self.thread.start()
        deadline = time.monotonic() + 10.0
        while not self.server.started:
            assert time.monotonic() < deadline, "listener did not start"
            time.sleep(0.01)
        self.port = self.server.servers[0].sockets[0].getsockname()[1]

    def connect(self) -> socket.socket:
        return socket.create_connection(("127.0.0.1", self.port), timeout=5.0)

    def close(self) -> None:
        self.server.should_exit = True
        self.thread.join(timeout=10.0)


def _get(connection: socket.socket) -> bytes:
    connection.sendall(b"GET / HTTP/1.1\r\nhost: x\r\n\r\n")
    return connection.recv(65536)


def _read_all(connection: socket.socket) -> bytes:
    data = b""
    while chunk := connection.recv(65536):
        data += chunk
    return data


def test_a_connection_over_the_limit_is_refused_at_connect_with_the_typed_answer() -> None:
    admission = HeadlessConnectionAdmission()
    admission.configure(1)
    listener = _Listener(admission)
    try:
        first = listener.connect()
        assert b'"admitted": true' in _get(first)
        second = listener.connect()
        # Refused before anything is parsed: one typed answer, then closed.
        refusal = _read_all(second)
        second.close()
        head, _, body = refusal.partition(b"\r\n\r\n")
        assert head.startswith(b"HTTP/1.1 ")
        assert b"connection: close" in head
        detail = json.loads(body)["detail"]
        assert detail["code"] == CONNECTION_LIMIT_CODE
        assert detail["details"] == {"maximum_admitted": 1}
        # The admitted connection keeps working.
        assert b'"admitted": true' in _get(first)
        first.close()
        # Its slot is free once it closed.
        deadline = time.monotonic() + 5.0
        while admission.status()["admitted"] != 0:
            assert time.monotonic() < deadline
            time.sleep(0.01)
        third = listener.connect()
        assert b'"admitted": true' in _get(third)
        third.close()
    finally:
        listener.close()


def test_an_upgraded_websocket_keeps_its_connection_slot_until_it_closes() -> None:
    from websockets.sync.client import connect

    admission = HeadlessConnectionAdmission()
    admission.configure(1)
    listener = _Listener(admission)
    try:
        with connect(f"ws://127.0.0.1:{listener.port}/ws/control") as websocket:
            assert json.loads(websocket.recv()) == {"admitted": True}
            # The WebSocket holds the one slot.
            refused = listener.connect()
            assert CONNECTION_LIMIT_CODE.encode() in _read_all(refused)
            refused.close()
        deadline = time.monotonic() + 5.0
        while admission.status()["admitted"] != 0:
            assert time.monotonic() < deadline
            time.sleep(0.01)
    finally:
        listener.close()
