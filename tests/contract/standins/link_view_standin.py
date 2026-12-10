"""Python link stand-ins through the generated bindings (C13, OD-470 (ab)).

The Python processes (Headless, Composer, the model receiver) read and write
the links through the canonical-JSON view of each message, which the
generated Pydantic bindings define (generated from schema/*.fbs at build
time into ${build}/python). A Python test's stand-in for a peer builds what it sends
and checks what it is sent with those bindings only, so a stand-in cannot
drift from the schema the real peer keeps:

    standin = ViewStandIn("P1Reply")
    reply = standin.send({...})        # refused unless the schema allows it
    request = ViewStandIn("P1Request").received(sent_by_the_product)

`ONE_SHOT` names the request and reply roots of each one-request-per-
connection socket (generate_standins.py, the same table the C++ stand-ins
use). The engine-link frames (L1, L2, L3) have no Python view: only C++
peers read them (link_standin.hpp). Test-only.
"""

from __future__ import annotations

import importlib
import os
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Callable

HERE = Path(__file__).resolve().parent
REPOSITORY = HERE.parents[2]
# OD-470 (bb): the bindings are a build output, never checked in. The build's
# copy (CMake target manyforge_link_schema_python, ${build}/python) when named,
# else one generated here (as manyforge_link_schema/test/test_link_bindings.py).
_BUILT = os.environ.get("MANYFORGE_LINK_SCHEMA_PYTHON_DIR")
if _BUILT is None:
    _BUILT = tempfile.mkdtemp(prefix="link-bindings-")
    subprocess.run([sys.executable, "-B", str(REPOSITORY / "manyforge_link_schema" / "tools" /
                                              "generate_link_bindings.py"), "--python-out", _BUILT], check=True)
sys.path.insert(0, _BUILT)
sys.path.insert(0, str(HERE))

import generate_standins  # noqa: E402  (sets the schema reader's path)
from fbs_model import load  # noqa: E402
from generate_link_schema import schema_files  # noqa: E402

ENGINE_FRAMES = frozenset(root for _, root, _ in generate_standins.ENGINE_LINKS)
ONE_SHOT = {name: (request, reply) for name, request, reply in generate_standins.ONE_SHOT}


@dataclass(frozen=True)
class _Root:
    parse: Callable[[object], Any]
    dump: Callable[[Any], dict[str, Any]]


def _roots() -> dict[str, _Root]:
    schema = load(schema_files())
    out = {}
    for root, interface in generate_standins.interfaces(schema).items():
        if root in ENGINE_FRAMES:
            continue
        module = importlib.import_module(f"manyforge_link_schema.{Path(interface.file).stem}")
        out[root] = _Root(getattr(module, f"parse_{root}"), getattr(module, f"dump_{root}"))
    return out


ROOTS = _roots()


class ViewStandIn:
    """One side of a link whose messages are `root`'s canonical-JSON view."""

    def __init__(self, root: str) -> None:
        if root not in ROOTS:
            raise KeyError(f"{root} is no interface root with a Python view")
        self._root = ROOTS[root]

    def send(self, value: dict[str, Any]) -> dict[str, Any]:
        """What the stand-in sends: `value` as the schema allows it, in its
        canonical form (pydantic.ValidationError otherwise)."""
        return self._root.dump(self._root.parse(value))

    def received(self, value: object) -> Any:
        """What the product sent, as its model (pydantic.ValidationError when
        the schema does not allow it)."""
        return self._root.parse(value)
