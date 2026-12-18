"""Composer forwards the hand-eye calibration API under /api/handeye/."""

import json

import httpx
from fastapi import FastAPI
from fastapi.testclient import TestClient

from manyforge_composer.backend.routes_handeye import create_handeye_router


def _app(handler) -> TestClient:
    app = FastAPI()
    upstream = httpx.Client(transport=httpx.MockTransport(handler))
    app.include_router(create_handeye_router(lambda: "http://handeye.test", upstream))
    return TestClient(app)


def test_validated_bodies_are_forwarded_and_answers_pass_through():
    seen = []

    def handler(request: httpx.Request) -> httpx.Response:
        seen.append((request.method, request.url.path, json.loads(request.content or b"null")))
        if request.url.path.endswith("/solve"):
            return httpx.Response(409, json={"code": "solve_running"})
        return httpx.Response(200, json={"ok": True})

    client = _app(handler)
    assert client.post("/api/handeye/sessions/s1/run", json={"program_run_id": 4}).json() == {"ok": True}
    answer = client.post("/api/handeye/sessions/s1/solve", json={"method": "reproj"})
    assert answer.status_code == 409 and answer.json() == {"code": "solve_running"}
    assert seen == [("POST", "/v1/sessions/s1/run", {"program_run_id": 4}),
                    ("POST", "/v1/sessions/s1/solve", {"method": "reproj"})]


def test_an_invalid_body_never_reaches_the_container():
    seen = []
    client = _app(lambda request: seen.append(request) or httpx.Response(200, json={}))
    assert client.post("/api/handeye/sessions/s1/solve", json={"method": "magic"}).status_code == 422
    assert client.get("/api/handeye/sessions/x/result").status_code == 422
    assert seen == []


def test_an_unreachable_container_is_a_typed_answer():
    def handler(request: httpx.Request) -> httpx.Response:
        raise httpx.ConnectError("refused", request=request)

    answer = _app(handler).get("/api/handeye/sessions/s1")
    assert answer.status_code == 503 and answer.json() == {"code": "handeye_unavailable"}


def test_oversized_answer_has_its_own_cause(monkeypatch):
    from manyforge_composer.backend import routes_handeye

    monkeypatch.setattr(routes_handeye, "MAXIMUM_RESPONSE_BYTES", 3)
    response = _app(lambda _: httpx.Response(200, content=b"abcd")).get("/api/handeye/sessions/s1")
    assert response.status_code == 502
    assert response.json() == {"code": "headless_http_response_oversized"}


def test_endpoint_follows_the_live_camera():
    from manyforge_composer.backend.routes_handeye import handeye_endpoint

    class Owner:
        def components(self):
            return self.rows

    owner = Owner()
    owner.rows = [{"endpoints": [{"role_id": "assistant_request", "url": "http://127.0.0.1:8000"}]}]
    assert handeye_endpoint(owner) is None
    owner.rows.append({"endpoints": [{"role_id": "handeye", "url": "http://127.0.0.1:45789"}]})
    assert handeye_endpoint(owner) == "http://127.0.0.1:45789"
    owner.rows.clear()
    assert handeye_endpoint(owner) is None
