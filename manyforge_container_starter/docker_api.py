"""The Docker Engine API over its Unix socket, as the container starter uses it (stdlib `http.client`).

One HTTP connection per call, so that calls on different threads never share one. No timeouts (OD-214): `wait`
blocks until the container exits and `follow_logs` until its log ends; every other call is answered by the daemon.
Unversioned paths: the daemon serves its own API version (the fields used here are stable across versions).
"""
from __future__ import annotations

import http.client
import json
import socket
import struct
from typing import Callable
from urllib.parse import quote, urlencode

from .starter import DockerError

DOCKER_SOCKET = "/var/run/docker.sock"
_FRAME_HEADER = struct.Struct(">BxxxI")
_LINE_BYTES = 64 * 1024


class _UnixConnection(http.client.HTTPConnection):
    def __init__(self, path: str):
        super().__init__("localhost")
        self._path = path

    def connect(self) -> None:
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.connect(self._path)
        self.sock = sock


class LogDemultiplexer:
    """Docker's multiplexed log stream (a container without a TTY): 8-byte headers {stream, 0, 0, 0, size BE},
    then `size` bytes. Feeds whole lines (stdout and stderr together) to `on_line`; a line longer than 64 KiB is cut
    there."""

    def __init__(self, on_line: Callable[[str], None]):
        self._on_line = on_line
        self._pending = b""
        self._line = b""

    def feed(self, data: bytes) -> None:
        self._pending += data
        while len(self._pending) >= _FRAME_HEADER.size:
            _stream, size = _FRAME_HEADER.unpack_from(self._pending)
            if len(self._pending) < _FRAME_HEADER.size + size:
                return
            payload = self._pending[_FRAME_HEADER.size:_FRAME_HEADER.size + size]
            self._pending = self._pending[_FRAME_HEADER.size + size:]
            self._lines(payload)

    def _lines(self, payload: bytes) -> None:
        self._line += payload
        while b"\n" in self._line:
            line, self._line = self._line.split(b"\n", 1)
            self._on_line(line.decode("utf-8", "replace").rstrip("\r"))
        if len(self._line) > _LINE_BYTES:
            self._on_line(self._line[:_LINE_BYTES].decode("utf-8", "replace"))
            self._line = b""

    def close(self) -> None:
        if self._line:
            self._on_line(self._line.decode("utf-8", "replace").rstrip("\r"))
            self._line = b""


def _message(body: bytes) -> str:
    try:
        return str(json.loads(body).get("message", ""))[:400]
    except (ValueError, AttributeError):
        return body.decode("utf-8", "replace")[:400]


class DockerEngine:
    """The starter's Docker seam (starter.Docker) on the Engine API."""

    def __init__(self, socket_path: str = DOCKER_SOCKET):
        self.socket_path = socket_path

    def _call(self, method: str, path: str, body: dict | None = None) -> tuple[int, bytes]:
        connection = _UnixConnection(self.socket_path)
        try:
            payload = None if body is None else json.dumps(body).encode("utf-8")
            headers = {} if payload is None else {"Content-Type": "application/json"}
            connection.request(method, path, body=payload, headers=headers)
            response = connection.getresponse()
            return response.status, response.read()
        finally:
            connection.close()

    def _ok(self, method: str, path: str, body: dict | None = None, accept: tuple = ()) -> bytes:
        status, data = self._call(method, path, body)
        if 200 <= status < 300 or status in accept:
            return data
        raise DockerError(status, _message(data))

    def default_runtime(self) -> str:
        """The daemon's default runtime (read once at the starter's start)."""
        return str(json.loads(self._ok("GET", "/info")).get("DefaultRuntime", ""))

    def image_present(self, reference: str) -> bool:
        status, data = self._call("GET", f"/images/{quote(reference, safe='')}/json")
        if status == 404:
            return False
        if status != 200:
            raise DockerError(status, _message(data))
        return True

    def create(self, name: str, body: dict) -> str:
        data = self._ok("POST", "/containers/create?" + urlencode({"name": name}), body)
        return str(json.loads(data).get("Id", ""))

    def start(self, name: str) -> None:
        self._ok("POST", f"/containers/{quote(name)}/start", accept=(304,))

    def container_owner(self, container_id: str) -> tuple[str, str, str] | None:
        status, data = self._call("GET", f"/containers/{quote(container_id)}/json")
        if status == 404:
            return None
        if status != 200:
            raise DockerError(status, _message(data))
        row = json.loads(data)
        if row.get("Id") != container_id:
            raise DockerError(status, "unexpected container id from Docker")
        labels = (row.get("Config", {}).get("Labels") or {})
        return (row.get("Name", "").removeprefix("/"), labels.get("manyforge.component_id", ""),
                labels.get("manyforge.template", ""))

    def wait(self, name: str) -> int | None:
        data = self._ok("POST", f"/containers/{quote(name)}/wait")
        code = json.loads(data).get("StatusCode")
        return code if isinstance(code, int) and not isinstance(code, bool) else None

    def logs_tail(self, name: str, lines: int) -> str:
        data = self._ok("GET", f"/containers/{quote(name)}/logs?" +
                        urlencode({"stdout": 1, "stderr": 1, "tail": lines}))
        collected: list[str] = []
        demux = LogDemultiplexer(collected.append)
        demux.feed(data)
        demux.close()
        return "\n".join(collected)

    def follow_logs(self, name: str, on_line: Callable[[str], None]) -> None:
        connection = _UnixConnection(self.socket_path)
        try:
            connection.request("GET", f"/containers/{quote(name)}/logs?" +
                               urlencode({"stdout": 1, "stderr": 1, "follow": 1}))
            response = connection.getresponse()
            if response.status != 200:
                raise DockerError(response.status, _message(response.read()))
            demux = LogDemultiplexer(on_line)
            while True:
                chunk = response.read1(65536)
                if not chunk:
                    break
                demux.feed(chunk)
            demux.close()
        finally:
            connection.close()

    def stop(self, name: str, grace_s: int) -> None:
        # 304: already stopped; 404: no such container. Neither is an error for a stop.
        self._ok("POST", f"/containers/{quote(name)}/stop?" + urlencode({"t": grace_s}), accept=(304, 404))

    def remove(self, name: str) -> None:
        self._ok("DELETE", f"/containers/{quote(name)}", accept=(404,))
