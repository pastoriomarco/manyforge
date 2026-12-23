"""Recorded-response stand-ins at the external edges of the model examples
(OD-470 (ba), (ab)): no product change, test-only.

Two parties outside ManyForge take part in a Scenario whose Program queries a
model (`assistant.query_model`):

- the model server: each `ai_model` component of the Deployment names an
  OpenAI-compatible `base_url` (`GET /models`, `POST /chat/completions`).
  ModelEndpointStandIn serves every such address and answers each request
  with the response recorded for it;
- the browser's viewer, for a node with `scene_attachment: snapshot_image`:
  Composer asks its bound viewer (`/ws/scene/snapshot`) for a frame and the
  viewer uploads it. ViewerSnapshotStandIn binds as that viewer and uploads
  the recorded frame.

Recordings: tests/contract/model_recordings/<scenario>.json (the endpoints'
model lists and one response per request) and <scenario>.snapshot.jpg (the
viewer frame). A request is keyed by its exact canonical JSON body with each
inline image replaced by the image's sha256, so a change in what ManyForge
sends to the model (prompt, variables, tool schema, image) finds no
recording: the stand-in answers HTTP 404 and records the request in
`unmatched`, which the test asserts empty (the request is printed for a new
recording).

Recording, once per Scenario (as the goldens, example_runs.check_golden): a
lane with MANYFORGE_E2E_RECORD_GOLDEN=1 and no recording forwards each
request to the real server named in MANYFORGE_MODEL_RECORD_UPSTREAM
("127.0.0.1:8000=http://<server>:8000/v1,..." per Deployment address; an
address with none answers 503 at recording and in replay) and writes the
recording, never over an existing one. The viewer frame for a recording is
MANYFORGE_SNAPSHOT_RECORD_IMAGE: a JPEG of the Scenario's scene from a real
viewer (Composer's `/api/scene/snapshot/render?width=640&height=480&format=jpeg`
with the Scenario loaded in a browser).

The committed recordings are the answers of Cosmos-Reason2-8B (Q4_K_M,
llama.cpp, temperature 0), served under each Deployment's model name.
"""

from __future__ import annotations

import base64
import hashlib
import json
import os
import shutil
import threading
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any, Iterator
from urllib.parse import urlsplit

import httpx

REPOSITORY_ROOT = Path(__file__).resolve().parents[2]
EXAMPLES = REPOSITORY_ROOT / "examples"
RECORDINGS = REPOSITORY_ROOT / "tests" / "contract" / "model_recordings"
RECORD_VARIABLE = "MANYFORGE_E2E_RECORD_GOLDEN"
UPSTREAM_VARIABLE = "MANYFORGE_MODEL_RECORD_UPSTREAM"
SNAPSHOT_VARIABLE = "MANYFORGE_SNAPSHOT_RECORD_IMAGE"
# The real server's answer time at recording (the nodes' own timeouts bound
# the replay; this bounds only the recording run).
UPSTREAM_TIMEOUT_S = 300.0


def _document(scenario_id: str, member: str) -> dict[str, Any]:
    return json.loads((EXAMPLES / f"{scenario_id}.scenario" / member).read_text(encoding="utf-8"))


def _walk(value: Any) -> Iterator[dict[str, Any]]:
    if isinstance(value, dict):
        yield value
        for item in value.values():
            yield from _walk(item)
    elif isinstance(value, list):
        for item in value:
            yield from _walk(item)


def model_addresses(scenario_id: str) -> dict[str, str]:
    """`host:port` -> URL path prefix of every ai_model component's base_url."""
    out = {}
    for node in _walk(_document(scenario_id, "deployment.yaml")):
        if node.get("runtime_kind") == "ai_model":
            url = urlsplit(node["runtime_configuration"]["base_url"])
            out[url.netloc] = url.path.rstrip("/")
    return out


def queries_model(scenario_id: str) -> bool:
    return any(node.get("node_id") == "assistant.query_model"
               for node in _walk(_document(scenario_id, "program.yaml")))


def attaches_snapshot(scenario_id: str) -> bool:
    return any((node.get("parameters") or {}).get("scene_attachment") == "snapshot_image"
               for node in _walk(_document(scenario_id, "program.yaml")))


def _recording_mode(path: Path) -> bool:
    """Replay when the recording exists; record once when the lane asks."""
    if path.exists():
        return False
    if os.environ.get(RECORD_VARIABLE) == "1":
        return True
    raise AssertionError(f"no recording {path} (record it with {RECORD_VARIABLE}=1 and "
                         f"{UPSTREAM_VARIABLE}; see model_endpoint_standin.py)")


def request_key(body: bytes) -> tuple[str, Any]:
    """The request's key and its recorded form: the canonical JSON with each
    inline image replaced by its sha256."""
    request = json.loads(body)
    for node in _walk(request):
        image = node.get("image_url")
        if isinstance(image, dict) and isinstance(image.get("url"), str) and image["url"].startswith("data:"):
            data = base64.b64decode(image["url"].split(",", 1)[1])
            image["url"] = "sha256:" + hashlib.sha256(data).hexdigest()
    canonical = json.dumps(request, sort_keys=True, separators=(",", ":"), ensure_ascii=False)
    return "sha256:" + hashlib.sha256(canonical.encode("utf-8")).hexdigest(), request


class ModelEndpointStandIn:
    """Serves every ai_model address of `scenario_id`'s Deployment with the
    recorded responses (context manager)."""

    def __init__(self, scenario_id: str) -> None:
        self.scenario_id = scenario_id
        self.path = RECORDINGS / f"{scenario_id}.json"
        self.recording_mode = _recording_mode(self.path)
        self.addresses = model_addresses(scenario_id)
        self.unmatched: list[Any] = []
        self._lock = threading.Lock()
        if self.recording_mode:
            self._upstream = dict(item.split("=", 1) for item in
                                  filter(None, os.environ.get(UPSTREAM_VARIABLE, "").split(",")))
            self.recording: dict[str, Any] = {"endpoints": {}, "exchanges": {}}
        else:
            self._upstream = {}
            self.recording = json.loads(self.path.read_text(encoding="utf-8"))
        self._servers: list[ThreadingHTTPServer] = []

    def __enter__(self) -> "ModelEndpointStandIn":
        for address, prefix in self.addresses.items():
            host, port = address.rsplit(":", 1)
            server = ThreadingHTTPServer((host, int(port)), self._handler(address, prefix))
            server.daemon_threads = True
            threading.Thread(target=server.serve_forever, daemon=True).start()
            self._servers.append(server)
        return self

    def __exit__(self, *exc: object) -> None:
        for server in self._servers:
            server.shutdown()
            server.server_close()
        if self.recording_mode and not self.unmatched:
            with self.path.open("x", encoding="utf-8") as file:
                json.dump(self.recording, file, indent=2, sort_keys=True)
                file.write("\n")

    # --- answers ---------------------------------------------------------------

    def _forward(self, address: str, method: str, path: str, body: bytes | None) -> tuple[int, Any]:
        upstream = self._upstream.get(address)
        if upstream is None:
            return 503, {"error": {"message": f"no upstream for {address} at recording"}}
        request = urllib.request.Request(upstream.rstrip("/") + path, data=body, method=method,
                                         headers={"Content-Type": "application/json"})
        try:
            with urllib.request.urlopen(request, timeout=UPSTREAM_TIMEOUT_S) as response:
                return response.status, json.loads(response.read())
        except urllib.error.HTTPError as error:
            return error.code, json.loads(error.read() or b"{}")
        except urllib.error.URLError as error:
            return 503, {"error": {"message": f"upstream unreachable: {error.reason}"}}

    def models(self, address: str) -> tuple[int, Any]:
        with self._lock:
            endpoints = self.recording["endpoints"]
            if self.recording_mode and address not in endpoints:
                status, body = self._forward(address, "GET", "/models", None)
                endpoints[address] = {"status": status, "response": body}
            row = endpoints.get(address, {"status": 503, "response": {"error": {"message": "not recorded"}}})
            return row["status"], row["response"]

    def chat(self, address: str, body: bytes) -> tuple[int, Any]:
        key, request = request_key(body)
        with self._lock:
            row = self.recording["exchanges"].get(key)
        if row is None and self.recording_mode:
            status, response = self._forward(address, "POST", "/chat/completions", body)
            if not 200 <= status < 300:  # a recording holds only the server's answers
                with self._lock:
                    self.unmatched.append({"address": address, "key": key, "status": status,
                                           "response": response})
                return status, response
            row = {"address": address, "request": request, "status": status, "response": response}
            with self._lock:
                self.recording["exchanges"].setdefault(key, row)
        if row is None:
            with self._lock:
                self.unmatched.append({"address": address, "key": key, "request": request})
            return 404, {"error": {"message": f"no recorded response for {key}"}}
        return row["status"], row["response"]

    def _handler(self, address: str, prefix: str) -> type[BaseHTTPRequestHandler]:
        standin = self

        class Handler(BaseHTTPRequestHandler):
            def _answer(self, status: int, body: Any) -> None:
                data = json.dumps(body).encode("utf-8")
                self.send_response(status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def do_GET(self) -> None:  # noqa: N802
                if self.path == f"{prefix}/models":
                    self._answer(*standin.models(address))
                else:
                    self._answer(404, {"error": {"message": "not a model endpoint path"}})

            def do_POST(self) -> None:  # noqa: N802
                body = self.rfile.read(int(self.headers.get("Content-Length", "0")))
                if self.path == f"{prefix}/chat/completions":
                    self._answer(*standin.chat(address, body))
                else:
                    self._answer(404, {"error": {"message": "not a model endpoint path"}})

            def log_message(self, format: str, *args: object) -> None:  # noqa: A002
                pass  # the stack's own log tells the run

        return Handler


class ViewerSnapshotStandIn:
    """Binds as Composer's one snapshot viewer and answers each capture with
    the recorded frame of `scenario_id` (context manager)."""

    def __init__(self, composer_url: str, scenario_id: str) -> None:
        self.path = RECORDINGS / f"{scenario_id}.snapshot.jpg"
        if _recording_mode(self.path):
            source = os.environ.get(SNAPSHOT_VARIABLE)
            assert source, f"recording {self.path} needs {SNAPSHOT_VARIABLE} (a real viewer's JPEG)"
            self.path.parent.mkdir(parents=True, exist_ok=True)
            with open(source, "rb") as image, self.path.open("xb") as copy:
                shutil.copyfileobj(image, copy)
        self.image = self.path.read_bytes()
        self.composer_url = composer_url.rstrip("/")
        self.answered = 0
        self._connection: Any = None
        self._thread: threading.Thread | None = None

    def __enter__(self) -> "ViewerSnapshotStandIn":
        from websockets.sync.client import connect  # noqa: PLC0415

        url = urlsplit(self.composer_url)
        self._connection = connect(f"ws://{url.netloc}/ws/scene/snapshot")
        self._thread = threading.Thread(target=self._serve, daemon=True)
        self._thread.start()
        return self

    def __exit__(self, *exc: object) -> None:
        self._connection.close()
        assert self._thread is not None
        self._thread.join(timeout=30)

    def _serve(self) -> None:
        from websockets.exceptions import ConnectionClosed  # noqa: PLC0415

        with httpx.Client(timeout=10.0) as client:
            try:
                for message in self._connection:
                    request = json.loads(message)
                    if request.get("type") != "snapshot_request":
                        continue
                    frame = request["requiredFrame"]
                    client.post(
                        f"{self.composer_url}/api/scene/snapshot/upload/{request['requestId']}",
                        content=self.image,
                        headers={"Content-Type": request["mime"],
                                 "X-ManyForge-Viewer-Application-Start-Id": frame["applicationStartId"],
                                 "X-ManyForge-Viewer-Generation": str(frame["generation"])},
                    ).raise_for_status()
                    self.answered += 1
            except ConnectionClosed:
                return
