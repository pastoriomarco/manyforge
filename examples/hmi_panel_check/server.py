#!/usr/bin/env python3
"""HMI panel compatibility check: standalone test server (Python 3.10+, Windows or Linux).

Python standard library only. Serves the check page on http (default port 8080)
and https (8443, self-signed certificate), a WebSocket echo (/echo), a value
stream (/values?n=50&hz=10) and a measurement sink (POST /results).

The https certificate is generated at the first start into ./certs. That needs
either the `cryptography` package (pip install cryptography) or the `openssl`
command; without both, https is skipped and http still runs. You can also put
your own server.crt / server.key into ./certs.
"""
import argparse
import base64
import datetime
import hashlib
import ipaddress
import json
import os
import re
import socket
import ssl
import struct
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

HERE = Path(__file__).resolve().parent
STATIC = {"": "index.html", "index.html": "index.html", "check.js": "check.js", "check.css": "check.css"}
TYPES = {".html": "text/html; charset=utf-8", ".js": "application/javascript; charset=utf-8",
         ".css": "text/css; charset=utf-8"}
MAX_RESULTS_BYTES = 50 * 1024 * 1024
MAX_POST_BYTES = 64 * 1024
WS_GUID = b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


# ---------------------------------------------------------------- WebSocket (RFC 6455)

def ws_accept_key(key):
    return base64.b64encode(hashlib.sha1(key.encode() + WS_GUID).digest()).decode()


def read_exact(rfile, n):
    data = b""
    while len(data) < n:
        chunk = rfile.read(n - len(data))
        if not chunk:
            raise EOFError
        data += chunk
    return data


def read_frame(rfile):
    """Return (opcode, payload) of one complete message; control frames come through as they are."""
    message, first_op = b"", None
    while True:
        b0, b1 = read_exact(rfile, 2)
        fin, op = b0 & 0x80, b0 & 0x0F
        n = b1 & 0x7F
        if n == 126:
            n = struct.unpack(">H", read_exact(rfile, 2))[0]
        elif n == 127:
            n = struct.unpack(">Q", read_exact(rfile, 8))[0]
        if n > 1 << 20:
            raise EOFError
        mask = read_exact(rfile, 4) if b1 & 0x80 else None
        payload = read_exact(rfile, n)
        if mask:
            payload = bytes(c ^ mask[i % 4] for i, c in enumerate(payload))
        if op >= 8:
            return op, payload
        if first_op is None:
            first_op = op
        message += payload
        if fin:
            return first_op, message


def build_frame(op, payload, mask=False):
    head = bytes([0x80 | op])
    n = len(payload)
    m = 0x80 if mask else 0
    if n < 126:
        head += bytes([m | n])
    elif n < 65536:
        head += bytes([m | 126]) + struct.pack(">H", n)
    else:
        head += bytes([m | 127]) + struct.pack(">Q", n)
    if mask:
        key = os.urandom(4)
        payload = bytes(c ^ key[i % 4] for i, c in enumerate(payload))
        return head + key + payload
    return head + payload


# ---------------------------------------------------------------- results store

class Results:
    def __init__(self, directory, max_bytes):
        self.dir, self.max_bytes, self.lock = Path(directory), max_bytes, threading.Lock()

    def total(self):
        return sum(p.stat().st_size for p in self.dir.glob("*.jsonl")) if self.dir.exists() else 0

    def append(self, ip, record):
        """Append one JSON line to results/<ip>-<date>.jsonl; False once the total bound is reached."""
        line = json.dumps(record, separators=(",", ":")) + "\n"
        with self.lock:
            if self.total() + len(line.encode()) > self.max_bytes:
                return False
            self.dir.mkdir(parents=True, exist_ok=True)
            name = re.sub(r"[^0-9A-Za-z.]", "_", ip) + "-" + datetime.date.today().isoformat() + ".jsonl"
            with open(self.dir / name, "a", encoding="utf-8", newline="\n") as f:
                f.write(line)
        return True


# ---------------------------------------------------------------- HTTP

class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "hmi-panel-check"

    def setup(self):
        if self.server.tls:
            self.request.settimeout(10)
            self.request.do_handshake()
            self.request.settimeout(None)
        super().setup()

    def log_message(self, fmt, *args):
        pass

    def reply(self, code, body=b"", ctype="text/plain; charset=utf-8"):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)
        self.close_connection = True

    @property
    def scheme(self):
        return "https" if self.server.tls else "http"

    def do_GET(self):
        url = urlsplit(self.path)
        name = url.path.lstrip("/")
        if name in ("echo", "values"):
            return self.websocket(name, parse_qs(url.query))
        if name not in STATIC:
            return self.reply(404, b"not found")
        file = STATIC[name]
        if file == "index.html":
            self.server.results.append(self.client_address[0], {
                "kind": "server_page_load", "ts": time.time(), "scheme": self.scheme,
                "port": self.server.server_address[1], "query": url.query,
                "user_agent": self.headers.get("User-Agent", "")})
        self.reply(200, (HERE / file).read_bytes(), TYPES[Path(file).suffix])

    def do_POST(self):
        if urlsplit(self.path).path != "/results":
            return self.reply(404, b"not found")
        try:
            n = int(self.headers.get("Content-Length") or 0)
            if n < 0:
                raise ValueError
        except ValueError:
            return self.reply(400, b"invalid Content-Length")
        if n > MAX_POST_BYTES:
            return self.reply(413, b"too large")
        stored = 0
        for raw in self.rfile.read(n).decode("utf-8", "replace").splitlines():
            if not raw.strip():
                continue
            try:
                record = json.loads(raw)
                record["server_ts"] = time.time()
            except (ValueError, TypeError):
                return self.reply(400, b"not JSON lines")
            if not self.server.results.append(self.client_address[0], record):
                return self.reply(507, b"results bound reached")
            stored += 1
        self.reply(200, json.dumps({"stored": stored}).encode(), "application/json")

    def websocket(self, name, query):
        key = self.headers.get("Sec-WebSocket-Key")
        if not key or "websocket" not in self.headers.get("Upgrade", "").lower():
            return self.reply(400, b"WebSocket upgrade expected")
        self.wfile.write(("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                          "Connection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n"
                          % ws_accept_key(key)).encode())
        self.wfile.flush()
        self.close_connection = True
        send_lock = threading.Lock()
        closed = threading.Event()

        def send(op, payload):
            with send_lock:
                self.wfile.write(build_frame(op, payload))
                self.wfile.flush()

        def reader():
            try:
                while not closed.is_set():
                    op, payload = read_frame(self.rfile)
                    if op == 8:
                        send(8, payload[:2])
                        break
                    if op == 9:
                        send(10, payload)
                    elif op in (1, 2) and name == "echo":
                        send(op, payload)
            except (OSError, EOFError, ValueError):
                pass
            finally:
                closed.set()

        t = threading.Thread(target=reader, daemon=True)
        t.start()
        try:
            if name == "values":
                n = max(1, min(1000, int(query.get("n", [self.server.values_n])[0])))
                hz = max(0.1, min(100.0, float(query.get("hz", [self.server.values_hz])[0])))
                seq, nxt = 0, time.monotonic()
                while not closed.is_set() and not self.server.stopping.is_set():
                    seq += 1
                    vals = [round((seq * (i + 1)) % 1000 / 10.0, 1) for i in range(n)]
                    send(1, json.dumps({"seq": seq, "t": time.time(), "v": vals}).encode())
                    nxt += 1.0 / hz
                    closed.wait(max(0.0, nxt - time.monotonic()))
            else:
                while not closed.is_set() and not self.server.stopping.is_set():
                    closed.wait(0.5)
        except (OSError, ValueError):
            pass
        finally:
            closed.set()


class Server(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, addr, results, tls_context=None, values_n=50, values_hz=10.0):
        self.results, self.tls_context, self.tls = results, tls_context, tls_context is not None
        self.values_n, self.values_hz = values_n, values_hz
        self.stopping = threading.Event()
        super().__init__(addr, Handler)

    def get_request(self):
        sock, addr = super().get_request()
        if self.tls_context:
            sock = self.tls_context.wrap_socket(sock, server_side=True, do_handshake_on_connect=False)
        return sock, addr

    def handle_error(self, request, client_address):
        pass  # failed TLS handshakes (panel without the certificate) and dropped sockets are normal here


def start(results_dir, http_port, https_port, cert=None, key=None, host="0.0.0.0",
          max_bytes=MAX_RESULTS_BYTES, values_n=50, values_hz=10.0):
    """Start the servers in threads. Returns (servers, [http_port, https_port or None])."""
    results = Results(results_dir, max_bytes)
    servers = [Server((host, http_port), results, None, values_n, values_hz)]
    if cert:
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(cert, key)
        servers.append(Server((host, https_port), results, ctx, values_n, values_hz))
    for s in servers:
        threading.Thread(target=s.serve_forever, daemon=True).start()
    ports = [s.server_address[1] for s in servers]
    return servers, ports + [None] * (2 - len(ports))


def stop(servers):
    for s in servers:
        s.stopping.set()
        s.shutdown()
        s.server_close()


# ---------------------------------------------------------------- certificate

def host_ip():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("192.0.2.1", 9))  # sends nothing; selects the outgoing interface
        return s.getsockname()[0]
    except OSError:
        return "127.0.0.1"
    finally:
        s.close()


def ensure_cert(cert_dir, ip):
    """Return (crt, key) paths, creating a self-signed certificate (IP in subjectAltName) if missing.
    Returns None when neither the cryptography package nor openssl is available."""
    cert_dir = Path(cert_dir)
    crt, key = cert_dir / "server.crt", cert_dir / "server.key"
    if crt.exists() and key.exists():
        return crt, key
    cert_dir.mkdir(parents=True, exist_ok=True)
    names = ["localhost", socket.gethostname()]
    ips = sorted({ip, "127.0.0.1"})
    try:
        from cryptography import x509
        from cryptography.hazmat.primitives import hashes, serialization
        from cryptography.hazmat.primitives.asymmetric import rsa
        from cryptography.x509.oid import NameOID
        k = rsa.generate_private_key(public_exponent=65537, key_size=2048)
        name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "hmi-panel-check")])
        now = datetime.datetime.now(datetime.timezone.utc)
        san = [x509.DNSName(n) for n in names] + [x509.IPAddress(ipaddress.ip_address(i)) for i in ips]
        cert = (x509.CertificateBuilder().subject_name(name).issuer_name(name).public_key(k.public_key())
                .serial_number(x509.random_serial_number()).not_valid_before(now - datetime.timedelta(days=1))
                .not_valid_after(now + datetime.timedelta(days=825))
                .add_extension(x509.SubjectAlternativeName(san), critical=False)
                .add_extension(x509.BasicConstraints(ca=True, path_length=None), critical=True)
                .sign(k, hashes.SHA256()))
        key.write_bytes(k.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.TraditionalOpenSSL,
                                        serialization.NoEncryption()))
        crt.write_bytes(cert.public_bytes(serialization.Encoding.PEM))
        return crt, key
    except ImportError:
        pass
    san = ",".join(["DNS:" + n for n in names] + ["IP:" + i for i in ips])
    try:
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-sha256", "-days", "825",
                        "-subj", "/CN=hmi-panel-check", "-addext", "subjectAltName=" + san,
                        "-keyout", str(key), "-out", str(crt)], check=True, capture_output=True)
        return crt, key
    except (OSError, subprocess.CalledProcessError):
        return None


def fingerprint(crt):
    der = ssl.PEM_cert_to_DER_cert(Path(crt).read_text())
    h = hashlib.sha256(der).hexdigest().upper()
    return ":".join(h[i:i + 2] for i in range(0, len(h), 2))


# ---------------------------------------------------------------- main

def main():
    p = argparse.ArgumentParser(description="HMI panel compatibility check server")
    p.add_argument("--http-port", type=int, default=8080)
    p.add_argument("--https-port", type=int, default=8443)
    p.add_argument("--host-ip", help="address the panel uses (default: detected)")
    p.add_argument("--certs", default=str(HERE / "certs"))
    p.add_argument("--results", default=str(HERE / "results"))
    p.add_argument("--values", type=int, default=50, help="default values per push")
    p.add_argument("--hz", type=float, default=10.0, help="default push rate")
    a = p.parse_args()
    ip = a.host_ip or host_ip()
    cert = ensure_cert(a.certs, ip)
    servers, ports = start(a.results, a.http_port, a.https_port, *(cert or (None, None)),
                           values_n=a.values, values_hz=a.hz)
    print("http  : http://%s:%d/" % (ip, ports[0]))
    if cert:
        print("https : https://%s:%d/" % (ip, ports[1]))
        print("certificate to import on the panel: %s" % Path(cert[0]).resolve())
        print("certificate SHA-256 fingerprint   : %s" % fingerprint(cert[0]))
    else:
        print("https : DISABLED (no certificate). Install the cryptography package (pip install cryptography),"
              " or openssl, or put server.crt and server.key into %s" % a.certs)
    print("results: %s (bound %d MB). Ctrl+C to stop." % (Path(a.results).resolve(), MAX_RESULTS_BYTES // 2**20))
    sys.stdout.flush()
    import signal
    signal.signal(signal.SIGTERM, lambda *_: (_ for _ in ()).throw(KeyboardInterrupt()))
    try:
        while True:
            time.sleep(0.5)
    except KeyboardInterrupt:
        pass
    print("shutting down")
    stop(servers)


if __name__ == "__main__":
    main()
