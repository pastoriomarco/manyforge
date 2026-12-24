"""The starter's local socket: newline-delimited JSON over a Unix stream socket (protocol.schema.json).

One request per line, one response per line, events interleaved on the same connection (a line with an `event`
member). Every line the starter writes is RFC 8785 canonical JSON (sorted members, no spaces, integers only, NFC
text), which the execution host parses as such. A closed connection stops nothing (OD-344); its later events are
dropped. Bounded (C3): at most `max_connections` connections (one more is closed at once) and request lines of at most
REQUEST_LINE_BYTES (a longer one is answered `starter_request_invalid` and the connection is closed).
"""
from __future__ import annotations

import json
import socketserver
import threading

from .starter import DETAIL_BYTES, PROTOCOL_VERSION, Starter

REQUEST_LINE_BYTES = 2 * 1024 * 1024 + 64 * 1024


def encode(message: dict) -> bytes:
    """One canonical JSON line (the starter writes only integers, booleans, null, text and objects)."""
    return (json.dumps(message, sort_keys=True, separators=(",", ":"), ensure_ascii=False) + "\n").encode("utf-8")


def serve(socket_path: str, starter: Starter, max_connections: int = 32) -> socketserver.ThreadingUnixStreamServer:
    slots = threading.BoundedSemaphore(max_connections)

    class Handler(socketserver.StreamRequestHandler):
        def handle(self) -> None:
            if not slots.acquire(blocking=False):
                return      # full: the connection is closed at once
            try:
                self._serve()
            finally:
                slots.release()

        def _serve(self) -> None:
            write_lock = threading.Lock()     # one line at a time; guards the write only

            def send(message: dict) -> None:
                data = encode(message)
                with write_lock:
                    try:
                        self.wfile.write(data)
                        self.wfile.flush()
                    except (OSError, ValueError):
                        pass  # the client is gone: its events are dropped; nothing is stopped
            try:
                while True:
                    raw = self.rfile.readline(REQUEST_LINE_BYTES + 1)
                    if not raw:
                        return
                    if len(raw) > REQUEST_LINE_BYTES or not raw.endswith(b"\n"):
                        send({"v": PROTOCOL_VERSION, "id": None, "outcome": "failed",
                              "error": {"code": "starter_request_invalid", "detail": "line too long"[:DETAIL_BYTES]}})
                        return
                    try:
                        request = json.loads(raw)
                    except ValueError:
                        request = None
                    send(starter.handle(request, send))
            except OSError:
                pass  # the client went away: nothing is stopped (OD-344)
            finally:
                starter.detach(send)

    server = socketserver.ThreadingUnixStreamServer(socket_path, Handler)
    server.daemon_threads = True
    return server
