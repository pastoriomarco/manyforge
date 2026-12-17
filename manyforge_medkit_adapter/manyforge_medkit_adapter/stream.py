"""A read-only client of ManyForge's control WebSocket (``/ws/control``).

It sends only ``client_hello``, ``heartbeat_echo`` and ``state_applied``;
never a command. A reader thread answers heartbeats at once and merges each
state into the current shell (snapshot, then deltas); the caller consumes the
newest merged shell and returns the state credit when it has handled it
(docs/reference/CONTROL_WEBSOCKET.md).
"""

from __future__ import annotations

import json
import threading
from typing import Any, Callable, Final
from urllib.parse import urlsplit, urlunsplit

PROTOCOL: Final = "manyforge.execution_control.v7"
SOURCE_LABEL: Final = "ros2_medkit_bridge"
MAXIMUM_SNAPSHOT_BYTES: Final = 16 * 1024 * 1024


class ControlStreamClosed(RuntimeError):
    """The control session ended; the caller reconnects."""


def control_url(base_url: str) -> str:
    parts = urlsplit(base_url)
    scheme = "wss" if parts.scheme == "https" else "ws"
    return urlunsplit((scheme, parts.netloc, parts.path.rstrip("/") + "/ws/control", "", ""))


class ShellMerger:
    """The reader side: merges states and answers heartbeats (pure; the
    transport is the ``send`` callable)."""

    def __init__(self, session: int, send: Callable[[str], None]) -> None:
        self._session = session
        self._send = send
        self._client_sequence = 0
        self._lock = threading.Condition()
        self._shell: dict[str, Any] | None = None
        self._changed = False
        self._first = False
        self._credit: str | None = None
        self._error: BaseException | None = None

    def receive(self, text: str) -> None:
        message = json.loads(text)
        if message.get("control_session_number") != self._session:
            raise ControlStreamClosed("control message names another session")
        kind = message["message_kind"]
        if kind == "heartbeat_challenge":
            self._client_sequence += 1
            self._send(
                json.dumps(
                    {
                        "message_kind": "heartbeat_echo",
                        "control_session_number": self._session,
                        "client_sequence": str(self._client_sequence),
                        "challenge_sequence": message["challenge_sequence"],
                    }
                )
            )
        elif kind in ("snapshot", "delta"):
            update = message["shell"]
            with self._lock:
                if kind == "snapshot":
                    self._shell = dict(update)
                    self._first = True
                elif self._shell is not None:
                    self._shell.update({k: v for k, v in update.items() if k != "complete"})
                if "state_sequence" in message and message["state_sequence"] is not None:
                    self._credit = message["state_sequence"]
                self._changed = self._shell is not None
                self._lock.notify()
        elif kind == "error":
            raise ControlStreamClosed(f"control link closed: {message['error']}")
        # command_receipt never arrives: this client sends no command.

    def fail(self, error: BaseException) -> None:
        with self._lock:
            self._error = error
            self._lock.notify()

    def take(self) -> tuple[dict[str, Any], bool, str | None]:
        """Wait for the newest merged shell: ``(shell, first, credit)``."""

        with self._lock:
            while not self._changed and self._error is None:
                self._lock.wait()
            if self._error is not None:
                raise ControlStreamClosed(str(self._error)) from self._error
            assert self._shell is not None
            value = (dict(self._shell), self._first, self._credit)
            self._changed, self._first, self._credit = False, False, None
            return value

    def credit(self, state_sequence: str) -> None:
        self._send(
            json.dumps(
                {
                    "message_kind": "state_applied",
                    "control_session_number": self._session,
                    "state_sequence": state_sequence,
                }
            )
        )


def follow(
    base_url: str,
    client_incarnation: str,
    handle: Callable[[dict[str, Any], bool], None],
) -> None:
    """One control session: ``handle(shell, first)`` for each newest state
    (``first`` for the session's snapshot). Returns never; raises
    ``ControlStreamClosed`` or the transport's error when the session ends."""

    from websockets.sync.client import connect

    with connect(
        control_url(base_url),
        max_size=MAXIMUM_SNAPSHOT_BYTES,
        open_timeout=10,
        close_timeout=1,
        proxy=None,
    ) as websocket:
        websocket.send(
            json.dumps(
                {
                    "schema_version": PROTOCOL,
                    "message_kind": "client_hello",
                    "supported_versions": [PROTOCOL],
                    "client_incarnation": client_incarnation,
                    "source_label": SOURCE_LABEL,
                }
            )
        )
        hello = json.loads(websocket.recv())
        if hello.get("message_kind") != "server_hello" or hello.get("schema_version") != PROTOCOL:
            raise ControlStreamClosed(f"control session refused: {hello}")
        merger = ShellMerger(hello["control_session_number"], websocket.send)

        def read() -> None:
            try:
                for text in websocket:
                    merger.receive(text)
                merger.fail(ControlStreamClosed("control session closed"))
            except BaseException as error:  # noqa: BLE001 - handed to the consumer
                merger.fail(error)

        reader = threading.Thread(target=read, name="medkit-control-reader", daemon=True)
        reader.start()
        while True:
            shell, first, credit = merger.take()
            handle(shell, first)
            if credit is not None:
                merger.credit(credit)
