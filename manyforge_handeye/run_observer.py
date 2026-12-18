# SPDX-License-Identifier: Apache-2.0
"""Follows the linked Program run through ManyForge's pushed control stream.

The same stream the GUI follows (`/ws/control`, protocol
manyforge.execution_control.v7, read-only client): its shell's `program_cycle.run`
carries the run's own `node_statuses` (which dwell timer runs now) and `run_end`
(completed, failed, stopped, cell_fault), pushed as they change. The client answers
heartbeat challenges and credits each consumed state, as every control client does.

One connection per linked run, on its own thread (never a ROS callback, no session
lock across socket work). Reads await the server or local cancellation; nothing decides an outcome by time. The run's
end ends the connection. A connection lost before the end is shown on the session
(`observation_lost`, no more samples); linking the run again opens a new one.
"""

from __future__ import annotations

import asyncio
import json
import threading
import uuid
from typing import Any

from websockets.asyncio.client import connect
from websockets.exceptions import WebSocketException

from .session import Session

# Pinned to manyforge_headless_api.control_protocol.CONTROL_PROTOCOL_VERSION (tested).
PROTOCOL = "manyforge.execution_control.v7"
MAX_MESSAGE_BYTES = 16 * 1024 * 1024


def run_facts(shell: dict[str, Any], program_run_id: int) -> tuple[dict[str, str], str | None] | None:
    """(node_statuses, end_reason) of that run in a control shell, or None when the
    shell's Program cycle shows another run or none."""
    run = (shell.get("program_cycle") or {}).get("run")
    if not run or (run.get("capture") or {}).get("program_run_id") != program_run_id:
        return None
    end = run.get("run_end")
    return run.get("node_statuses") or {}, end["end_reason"] if end else None


class ControlStreamReader:
    """Protocol steps of one read-only control client (no socket of its own)."""

    def __init__(self, program_run_id: int) -> None:
        self.program_run_id = program_run_id
        self.session_number: int | None = None
        self.shell: dict[str, Any] | None = None
        self._client_sequence = 0

    @staticmethod
    def hello() -> dict[str, Any]:
        return {"schema_version": PROTOCOL, "message_kind": "client_hello",
                "supported_versions": [PROTOCOL], "client_incarnation": f"handeye-{uuid.uuid4().hex}",
                "source_label": "handeye_calibration"}

    def receive(self, message: dict[str, Any]) -> tuple[list[dict[str, Any]], tuple | None]:
        """Replies to send, and the run's facts when this message changed state."""
        kind = message.get("message_kind")
        if self.session_number is None:
            if kind != "server_hello" or message.get("schema_version") != PROTOCOL:
                raise ValueError("control_protocol_mismatch")
            self.session_number = message["control_session_number"]
            return [], None
        if kind == "error":
            raise ValueError("control_stream_closed")
        if message.get("control_session_number") != self.session_number:
            raise ValueError("control_session_mismatch")
        replies: list[dict[str, Any]] = []
        if kind == "heartbeat_challenge":
            self._client_sequence += 1
            replies.append({"message_kind": "heartbeat_echo",
                            "control_session_number": self.session_number,
                            "client_sequence": str(self._client_sequence),
                            "challenge_sequence": message["challenge_sequence"]})
            return replies, None
        if kind not in ("snapshot", "delta"):
            return replies, None
        update = message["shell"]
        if kind == "snapshot":
            self.shell = dict(update)
        elif self.shell is not None:
            self.shell.update({k: v for k, v in update.items() if k != "complete"})
        if "state_sequence" in message and message["state_sequence"] is not None:
            replies.append({"message_kind": "state_applied",
                            "control_session_number": self.session_number,
                            "state_sequence": message["state_sequence"]})
        facts = run_facts(self.shell, self.program_run_id) if self.shell is not None else None
        return replies, facts


class RunObserver:
    def __init__(self, control_url: str) -> None:
        self._url = control_url
        self._loop = asyncio.new_event_loop()
        self._current: tuple[Session, asyncio.Task] | None = None
        self._thread = threading.Thread(target=self._loop.run_forever, name="handeye-run-observer")
        self._thread.start()

    def follow(self, session: Session, program_run_id: int) -> None:
        generation = session.run_generation()
        self._loop.call_soon_threadsafe(self._start, session, program_run_id, generation)

    def _start(self, session: Session, program_run_id: int, generation: int) -> None:
        if not session.follows(program_run_id, generation):
            return
        self._stop()
        self._current = (session, self._loop.create_task(self._follow(session, program_run_id, generation)))

    def stop(self, session: Session | None = None) -> None:
        self._loop.call_soon_threadsafe(self._stop, session)

    def _stop(self, session: Session | None = None) -> None:
        if self._current is not None and (session is None or session is self._current[0]):
            self._current[1].cancel()
            self._current = None

    def shutdown(self) -> None:
        async def shutdown_tasks() -> None:
            pending = asyncio.all_tasks() - {asyncio.current_task()}
            self._current = None
            for task in pending:
                task.cancel()
            await asyncio.gather(*pending, return_exceptions=True)

        asyncio.run_coroutine_threadsafe(shutdown_tasks(), self._loop).result()
        self._loop.call_soon_threadsafe(self._loop.stop)
        self._thread.join()
        self._loop.close()

    async def _follow(self, session: Session, program_run_id: int, generation: int) -> None:
        reader = ControlStreamReader(program_run_id)
        ended = False
        socket = None
        try:
            socket = await connect(self._url, open_timeout=None, close_timeout=None, ping_interval=None,
                                   max_size=MAX_MESSAGE_BYTES, proxy=None)
            await socket.send(json.dumps(reader.hello()))
            while not ended:
                replies, facts = reader.receive(json.loads(await socket.recv()))
                for reply in replies:
                    await socket.send(json.dumps(reply))
                if facts is not None:
                    session.observe_run(*facts, generation=generation)
                    ended = facts[1] is not None
        except (WebSocketException, OSError, AttributeError, TypeError, ValueError, KeyError):
            if not ended:
                session.run_observation_lost(program_run_id, generation=generation)
        finally:
            # This read-only session owns this transport. Closing it must not
            # depend on an acknowledgement from the peer.
            if socket is not None:
                socket.transport.abort()
            if self._current is not None and self._current[1] is asyncio.current_task():
                self._current = None
