"""The observability index: every GET route of the public API.

``GET /api/observability`` lists what can be read (``manyforge.
observability_index.v1``). The MCP adapter generates one read tool per JSON
route from the same list, so a new GET is readable by an LLM without a second
table. The mesh routes (``.glb`` assets and the robot model's visual and
collision meshes) answer binary geometry: they are listed with ``content:
binary`` and have no read tool. The rendered snapshot and the hand-eye preview are ``content: image``;
the MCP adapter returns them as image content, so it has a read tool.
"""

from __future__ import annotations

import re
from typing import Any, Final

from fastapi import FastAPI

SCHEMA_VERSION: Final = "manyforge.observability_index.v1"
INDEX_PATH: Final = "/api/observability"
READ_TOOL_PREFIX: Final = "manyforge_read_"
_BINARY_PATH: Final = re.compile(r"\.glb$|/(collision-)?meshes/")
_IMAGE_PATHS: Final = frozenset({
    "/api/scene/snapshot/render",
    "/api/handeye/sessions/{session_id}/preview.jpg",
})
# The "no runtime" catch-all answers 503 for every unrouted path; not a read.
_CATCH_ALL: Final = re.compile(r"^/api/\{[^{}/]+\}$")


def read_tool_name(path: str) -> str:
    """``/api/execution/history/{sequence}`` -> ``manyforge_read_execution_history_sequence``."""

    words = re.findall(r"[A-Za-z0-9]+", path.removeprefix("/api/"))
    return READ_TOOL_PREFIX + "_".join(word.lower() for word in words)


def index_routes(app: FastAPI) -> list[dict[str, Any]]:
    """Every GET of the app's OpenAPI document (its generated contract), in
    path order: its path, content kind and read tool."""

    rows = []
    for path, operations in sorted(app.openapi()["paths"].items()):
        if "get" not in operations or _CATCH_ALL.match(path):
            continue
        binary = _BINARY_PATH.search(path) is not None
        rows.append({
            "path": path,
            "schema_id": operations["get"]["x-schema-id"],
            "content": "binary" if binary else "image" if path in _IMAGE_PATHS else "json",
            "mcp_tool": None if binary else read_tool_name(path),
        })
    tools = [row["mcp_tool"] for row in rows if row["mcp_tool"] is not None]
    if len(tools) != len(set(tools)):
        raise RuntimeError("two GET routes map to one MCP read tool name")
    return rows


def observability_index(app: FastAPI, *, mcp_enabled: bool) -> dict[str, Any]:
    return {
        "schema_version": SCHEMA_VERSION,
        "mcp_enabled": mcp_enabled,
        "routes": index_routes(app),
    }
