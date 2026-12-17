"""The gateway's manifest reload (``POST /api/v1/manifest/reload``).

The gateway reads its manifest file at start. After the bridge rewrites the
file it has the gateway read it again: the gateway validates the new manifest
as at start and swaps its entity tree, or refuses it and keeps the previous
one. The route needs a token of the gateway's ``deployer`` role, which allows
this write and nothing else. The bridge gets it with the client credentials
the container generates at each start. A reload is one request (with its token
request) and is never retried.
"""

from __future__ import annotations

from dataclasses import dataclass
import json
from typing import Any, Final
from urllib.error import HTTPError
from urllib.request import Request, urlopen

RELOADED: Final = "reloaded"
# No answer from the gateway (not listening, or the connection broke).
GATEWAY_UNREACHABLE: Final = "gateway-unreachable"


@dataclass(frozen=True)
class GatewayClient:
    base_url: str
    client_id: str
    client_secret: str
    timeout_s: float


@dataclass(frozen=True)
class ManifestReload:
    """``code`` is ``reloaded``, the gateway's error code (its vendor code when it has one, e.g.
    ``x-medkit-manifest-invalid``) or ``gateway-unreachable``."""

    code: str
    message: str = ""
    errors: tuple[str, ...] = ()

    @property
    def ok(self) -> bool:
        return self.code == RELOADED


class _Refused(Exception):
    def __init__(self, reload: ManifestReload) -> None:
        super().__init__(reload.code)
        self.reload = reload


def _refusal(status: int, body: bytes) -> ManifestReload:
    try:
        error = json.loads(body)
    except ValueError:
        error = None
    if not isinstance(error, dict):
        return ManifestReload(f"http-{status}")
    # The gateway's error body, or OAuth2's on the token route.
    code = error.get("vendor_code") or error.get("error_code") or error.get("error") or f"http-{status}"
    message = error.get("message") or error.get("error_description") or ""
    parameters = error.get("parameters") if isinstance(error.get("parameters"), dict) else {}
    errors = tuple(
        f"{item.get('rule_id', '')}: {item.get('message', '')}".strip(": ")
        for item in parameters.get("errors", [])
        if isinstance(item, dict)
    )
    return ManifestReload(str(code), str(message), errors)


def _post(client: GatewayClient, path: str, body: Any = None, token: str | None = None) -> dict[str, Any]:
    headers = {}
    data = b""
    if body is not None:
        headers["Content-Type"] = "application/json"
        data = json.dumps(body).encode("utf-8")
    if token is not None:
        headers["Authorization"] = f"Bearer {token}"
    request = Request(f"{client.base_url.rstrip('/')}{path}", data=data, headers=headers, method="POST")
    try:
        with urlopen(request, timeout=client.timeout_s) as reply:
            return json.load(reply)
    except HTTPError as error:
        raise _Refused(_refusal(error.code, error.read())) from None


def _token(client: GatewayClient) -> str:
    return _post(
        client,
        "/api/v1/auth/authorize",
        {
            "grant_type": "client_credentials",
            "client_id": client.client_id,
            "client_secret": client.client_secret,
        },
    )["access_token"]


def reload_manifest(client: GatewayClient) -> ManifestReload:
    """Have the gateway read its manifest file again. Never retries."""

    try:
        status = _post(client, "/api/v1/manifest/reload", token=_token(client))
    except _Refused as refused:
        return refused.reload
    except OSError as error:
        return ManifestReload(GATEWAY_UNREACHABLE, str(error))
    statistics = status.get("statistics", {})
    return ManifestReload(
        RELOADED,
        "{areas} areas, {components} components, {apps} apps".format(
            areas=statistics.get("areas_count", 0),
            components=statistics.get("components_count", 0),
            apps=statistics.get("apps_count", 0),
        ),
    )
