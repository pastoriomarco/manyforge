"""Bounded transport and filesystem configuration for ManyForge Composer."""

from __future__ import annotations

import ipaddress
import os
import re
import stat
from dataclasses import dataclass, field
from pathlib import Path

from fastapi import HTTPException

# Maximum WebSocket text message size (bytes).
WS_MAX_MESSAGE_SIZE = 256


# One browser origin as a browser sends it: http or https, a lowercase host
# name, IPv4 address or bracketed IPv6 address, and a port that is not the
# scheme's default. No user information, path, query or fragment. The same
# rule is validated by the Manager (site_settings.cpp); the shared cases are
# tests/client_origin_cases.json.
_ORIGIN = re.compile(
    r"(?P<scheme>https?)://"
    r"(?P<host>\[[^\]]*\]|[^:/?#@\s\[\]]*)"
    r"(?::(?P<port>[^\s]*))?"
)
_LABEL = re.compile(r"[a-z0-9]([a-z0-9-]{0,61}[a-z0-9])?")
_DEFAULT_PORTS = {"http": "80", "https": "443"}
MAXIMUM_CLIENT_ORIGINS = 32


def is_client_origin(origin: str) -> bool:
    match = _ORIGIN.fullmatch(origin)
    if match is None:
        return False
    host, port = match["host"], match["port"]
    if host.startswith("["):
        text = host[1:-1]
        if not re.fullmatch(r"[0-9a-f:.]+", text):
            return False
        try:
            ipaddress.IPv6Address(text)
        except ValueError:
            return False
    elif re.fullmatch(r"[0-9.]+", host):
        try:
            ipaddress.IPv4Address(host)
        except ValueError:
            return False
    elif len(host) > 253 or not all(_LABEL.fullmatch(label) for label in host.split(".")):
        return False
    if port is not None:
        if not re.fullmatch(r"[1-9][0-9]{0,4}", port) or int(port) > 65535:
            return False
        if port == _DEFAULT_PORTS[match["scheme"]]:
            return False
    elif origin.endswith(":"):
        return False
    return True


def parse_client_origins(raw: str) -> list[str]:
    """The additional browser client origins of ``MANYFORGE_CLIENT_ORIGINS``
    (comma separated; the site setting ``client_origins``, set by the launcher).

    Refuses anything that is not exactly an origin, so a typo or a wildcard
    never widens what browsers may call.
    """
    origins = [item.strip() for item in raw.split(",") if item.strip()]
    if len(origins) > MAXIMUM_CLIENT_ORIGINS:
        raise ValueError(f"at most {MAXIMUM_CLIENT_ORIGINS} client origins")
    for origin in origins:
        if not is_client_origin(origin):
            raise ValueError(f"not a client origin (scheme://host[:port]): {origin!r}")
    if len(set(origins)) != len(origins):
        raise ValueError("duplicate client origin")
    return origins


@dataclass
class SecurityConfig:
    """Transport and filesystem safety settings for the Composer backend.

    Composer ingress is deliberately open and attributed. Authentication, if
    a deployment needs it, belongs in an external trusted adapter and cannot
    become ManyForge caller admission.
    """

    # CORS allowed origins, also checked for the /ws/control session.  Empty
    # list → deny all cross-origin requests.  The site setting
    # ``client_origins`` adds to the default through MANYFORGE_CLIENT_ORIGINS.
    cors_origins: list[str] = field(default_factory=lambda: ["http://localhost:3000"])

    # Used only when the optional MCP HTTP transport is explicitly enabled.
    # Remote names/IPs must be declared; binding 0.0.0.0 is not a Host allowlist.
    mcp_allowed_hosts: list[str] = field(
        default_factory=lambda: ["localhost:*", "127.0.0.1:*", "[::1]:*"]
    )

    # Filesystem roots that the file-browser endpoint is allowed to traverse.
    # Paths outside these roots (after symlink resolution) are rejected.
    allowed_fs_roots: list[str] = field(default_factory=lambda: ["/workspace"])


    @classmethod
    def from_env(cls) -> SecurityConfig:
        """Build the CORS and filesystem bounds from environment variables."""

        def _csv(var: str) -> list[str] | None:
            if var not in os.environ:
                return None
            raw = os.environ[var]
            items = [s.strip() for s in raw.split(",") if s.strip()]
            return items

        base = _csv("MANYFORGE_CORS_ORIGINS") or ["http://localhost:3000"]
        extra = parse_client_origins(os.environ.get("MANYFORGE_CLIENT_ORIGINS", ""))
        return cls(
            cors_origins=base + [origin for origin in extra if origin not in base],
            mcp_allowed_hosts=(
                _csv("MANYFORGE_MCP_ALLOWED_HOSTS")
                if "MANYFORGE_MCP_ALLOWED_HOSTS" in os.environ
                else ["localhost:*", "127.0.0.1:*", "[::1]:*"]
            ),
            allowed_fs_roots=_csv("MANYFORGE_FS_ROOTS") or ["/workspace"],
        )


# The built-in Untitled Scenario (package data): New opens it, Load may read it
# outside the allowed roots, and no write may ever land inside it.
UNTITLED_SCENARIO_PATH = Path(__file__).resolve().parent / "resources" / "Untitled.scenario"
SCENARIO_PROJECT_READ_ONLY_MESSAGE = (
    "The Untitled Scenario is read-only; use Save As to save it in a folder"
)


def inside_untitled_scenario(target: Path) -> bool:
    """Whether a write to *target* lands in the built-in Untitled Scenario.

    *target* is the destination (its parent already resolved); an existing
    symlink at the destination is followed as well.
    """
    candidates = [target]
    try:
        candidates.append(target.resolve())
    except (OSError, RuntimeError, ValueError):
        pass
    return any(
        path == UNTITLED_SCENARIO_PATH or UNTITLED_SCENARIO_PATH in path.parents
        for path in candidates
    )


def is_path_within_roots(path: Path, roots: list[str]) -> bool:
    """Return True if *path* (after resolve) is inside one of *roots*."""
    try:
        resolved = path.resolve()
    except Exception:
        return False
    for root in roots:
        try:
            root_resolved = Path(root).resolve()
        except Exception:
            continue
        try:
            resolved.relative_to(root_resolved)
            return True
        except ValueError:
            continue
    return False


def normalize_allowed_roots(roots: list[str] | None) -> list[str]:
    """Normalize configured filesystem roots into unique resolved absolute paths.

    If a root is explicitly configured, do not silently widen access by
    dropping it and falling back to `/workspace`. Non-existent roots remain
    valid allowlist entries; route handlers will surface a filesystem error
    when callers try to use them.
    """
    if roots is None:
        return ["/workspace"]

    normalized: list[str] = []
    for root in roots:
        # ``Path("")`` means the current working directory.  Treating an
        # explicitly empty configured root that way would silently widen a
        # malformed allowlist to whichever directory happens to launch the
        # server.
        if type(root) is not str or not root or "\x00" in root:
            continue
        try:
            resolved = Path(root).expanduser().resolve()
        except Exception:
            continue
        root_str = str(resolved)
        if root_str not in normalized:
            normalized.append(root_str)

    # An explicit empty or wholly invalid allowlist must not silently widen to
    # the development default. The route constructor rejects this empty result
    # before serving a filesystem request.
    return normalized


def normalize_existing_file_path(
    raw_path: str,
    allowed_roots: list[str],
    *,
    kind_label: str = "Path",
) -> Path:
    """Resolve and validate an existing readable file path within allowed roots."""
    try:
        resolved = Path(raw_path).expanduser().resolve()
    except Exception as exc:
        raise HTTPException(
            status_code=400, detail=f"Invalid {kind_label.lower()}"
        ) from exc

    if not is_path_within_roots(resolved, allowed_roots):
        raise HTTPException(
            status_code=403, detail=f"{kind_label} is outside allowed roots"
        )
    if not resolved.exists():
        raise HTTPException(status_code=404, detail=f"{kind_label} not found")
    if not resolved.is_file():
        raise HTTPException(status_code=400, detail=f"{kind_label} is not a file")
    return resolved


def normalize_writable_file_path(
    raw_path: str,
    allowed_roots: list[str],
    *,
    kind_label: str = "Path",
) -> Path:
    """Perform lexical preflight for a prospective file path.

    Existing symlinks and non-regular filesystem objects are rejected.  The
    returned ``Path`` is not a write capability: a later write must still use
    descriptor-relative no-follow creation/opening and attest the opened
    inode, because another process can replace any pathname after this check.
    """
    try:
        candidate = Path(raw_path).expanduser()
        resolved_parent = candidate.parent.resolve()
    except Exception as exc:
        raise HTTPException(
            status_code=400, detail=f"Invalid {kind_label.lower()}"
        ) from exc

    if candidate.name in {"", ".", ".."}:
        raise HTTPException(
            status_code=400, detail=f"Invalid {kind_label.lower()} filename"
        )

    if not resolved_parent.exists():
        raise HTTPException(
            status_code=404, detail=f"{kind_label} parent does not exist"
        )
    if not resolved_parent.is_dir():
        raise HTTPException(
            status_code=400, detail=f"{kind_label} parent is not a directory"
        )
    if not is_path_within_roots(resolved_parent, allowed_roots):
        raise HTTPException(
            status_code=403, detail=f"{kind_label} is outside allowed roots"
        )
    target = resolved_parent / candidate.name
    try:
        target_metadata = target.lstat()
    except FileNotFoundError:
        return target
    except PermissionError as exc:
        raise HTTPException(status_code=403, detail="Permission denied") from exc
    except OSError as exc:
        raise HTTPException(
            status_code=400,
            detail=f"Invalid {kind_label.lower()}",
        ) from exc

    if stat.S_ISLNK(target_metadata.st_mode):
        # ``lstat`` makes this include dangling symlinks, for which
        # ``Path.exists()`` would otherwise be false.
        raise HTTPException(
            status_code=400, detail=f"{kind_label} must not be a symlink"
        )
    if not stat.S_ISREG(target_metadata.st_mode):
        raise HTTPException(
            status_code=400,
            detail=f"{kind_label} must be a regular file",
        )
    try:
        resolved_target = target.resolve(strict=True)
    except FileNotFoundError as exc:
        raise HTTPException(
            status_code=409,
            detail=f"{kind_label} changed during lexical preflight",
        ) from exc
    except OSError as exc:
        raise HTTPException(
            status_code=400,
            detail=f"Invalid {kind_label.lower()}",
        ) from exc
    if not is_path_within_roots(resolved_target, allowed_roots):
        raise HTTPException(
            status_code=403, detail=f"{kind_label} is outside allowed roots"
        )

    return target
