import json
import socket
import ssl
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import server  # noqa: E402

NOCHECK = ssl.create_default_context()
NOCHECK.check_hostname = False
NOCHECK.verify_mode = ssl.CERT_NONE


@pytest.fixture
def srv(tmp_path):
    cert = server.ensure_cert(tmp_path / "certs", "127.0.0.1")
    assert cert, "openssl or cryptography needed for the tests"
    servers, ports = server.start(tmp_path / "results", 0, 0, *cert, host="127.0.0.1",
                                  max_bytes=2000, values_n=5, values_hz=20)
    yield ports, tmp_path
    server.stop(servers)


def get(url):
    try:
        with urllib.request.urlopen(url, context=NOCHECK, timeout=5) as r:
            return r.status, r.read()
    except urllib.error.HTTPError as e:
        return e.code, b""


def post(url, data):
    req = urllib.request.Request(url, data=data.encode(), method="POST")
    try:
        with urllib.request.urlopen(req, context=NOCHECK, timeout=5) as r:
            return r.status
    except urllib.error.HTTPError as e:
        return e.code


def bases(ports):
    return "http://127.0.0.1:%d" % ports[0], "https://127.0.0.1:%d" % ports[1]


class WS:
    """Minimal masked WebSocket client."""

    def __init__(self, base, path):
        host, port = base.split("//")[1].split(":")
        raw = socket.create_connection((host, int(port)), timeout=5)
        self.sock = NOCHECK.wrap_socket(raw) if base.startswith("https") else raw
        key = "dGhlIHNhbXBsZSBub25jZQ=="
        self.sock.sendall(("GET %s HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                           "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n" % (path, key)).encode())
        self.rfile = self.sock.makefile("rb")
        status = self.rfile.readline()
        assert b"101" in status
        while self.rfile.readline() not in (b"\r\n", b""):
            pass

    def send(self, text):
        self.sock.sendall(server.build_frame(1, text.encode(), mask=True))

    def recv(self):
        return server.read_frame(self.rfile)[1].decode()


def test_accept_key_rfc_example():
    assert server.ws_accept_key("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo="


def test_pages_http_and_https(srv):
    ports, tmp = srv
    for base in bases(ports):
        for name in ("", "check.js", "check.css"):
            assert get(base + "/" + name)[0] == 200
        assert get(base + "/nothing")[0] == 404
    log = "".join(p.read_text() for p in (tmp / "results").glob("*.jsonl"))
    assert '"scheme":"https"' in log and '"scheme":"http"' in log


def test_echo_both(srv):
    ports, _ = srv
    for base in bases(ports):
        ws = WS(base, "/echo")
        for i in range(3):
            ws.send("%d:abc" % i)
            assert ws.recv() == "%d:abc" % i


def test_results_append_and_bound(srv):
    ports, tmp = srv
    http = bases(ports)[0]
    assert post(http + "/results", json.dumps({"kind": "t", "n": 1}) + "\n" + json.dumps({"kind": "t", "n": 2})) == 200
    files = list((tmp / "results").glob("127.0.0.1-*.jsonl"))
    assert len(files) == 1 and len(files[0].read_text().splitlines()) == 2
    status = 200
    for _ in range(100):
        status = post(http + "/results", json.dumps({"kind": "fill", "pad": "x" * 100}))
        if status != 200:
            break
    assert status == 507
    assert sum(p.stat().st_size for p in (tmp / "results").glob("*.jsonl")) <= 2000
    assert post(http + "/results", "not json") in (400, 507)


def test_values_rate(srv):
    ports, _ = srv
    ws = WS(bases(ports)[1], "/values?n=7&hz=20")
    t0 = time.monotonic()
    msgs = [json.loads(ws.recv()) for _ in range(11)]
    dt = time.monotonic() - t0
    assert all(len(m["v"]) == 7 for m in msgs)
    assert [m["seq"] for m in msgs] == list(range(1, 12))
    assert 0.35 < dt < 0.9  # 10 intervals at 20 Hz = 0.5 s


def test_cert_has_ip_san_and_fingerprint(tmp_path):
    crt, _ = server.ensure_cert(tmp_path, "10.1.2.3")
    out = subprocess.run(["openssl", "x509", "-in", str(crt), "-noout", "-text"],
                         capture_output=True, text=True).stdout
    assert "IP Address:10.1.2.3" in out
    assert len(server.fingerprint(crt)) == 95
