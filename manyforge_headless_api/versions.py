"""The running software and image versions (``manyforge.versions.v1``).

The software version is the repository's ``VERSION`` file, which the image
copies to ``/workspace/VERSION`` (a source checkout reads its own). The image
facts are the build arguments the image bakes in as environment variables
(``Dockerfile.manyforge``); a container started from a source checkout has
none, so ``image`` is null there. Read once per process: neither changes while
it runs.
"""

from __future__ import annotations

from functools import cache
import os
from pathlib import Path
from typing import Any, Final

SCHEMA_VERSION: Final = "manyforge.versions.v1"
VERSION_FILE: Final = Path(__file__).resolve().parents[1] / "VERSION"
# Environment variable -> member of ``image``.
IMAGE_ENVIRONMENT: Final = {
    "MANYFORGE_IMAGE_VERSION": "version",
    "MANYFORGE_IMAGE_REVISION": "revision",
    "MANYFORGE_IMAGE_BASE": "base_image",
}


@cache
def software_version() -> str:
    """The release this process runs, from the ``VERSION`` file."""

    return VERSION_FILE.read_text(encoding="utf-8").strip()


@cache
def versions() -> dict[str, Any]:
    """Software version and, inside a built image, the image's own facts
    (each member null when its build argument was empty)."""

    image = {
        member: os.environ.get(name) or None for name, member in IMAGE_ENVIRONMENT.items()
    }
    return {
        "schema_version": SCHEMA_VERSION,
        "software_version": software_version(),
        "image": image if any(image.values()) else None,
    }
