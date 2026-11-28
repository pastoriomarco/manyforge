"""Backend snapshot contract fixtures for the strict Composer frontend parsers.

The Composer frontend parses owner snapshots with exact-key parsers, so a new
backend field that the frontend does not know closes the control socket
(4002). This module builds representative snapshots with the real backend
producers and writes them as canonical JSON under
``manyforge_composer/frontend/src/testFixtures/backendSnapshots``. The vitest
suite ``backendSnapshots.contract.test.ts`` parses every file there with the
real strict parsers; ``test_backend_snapshot_fixtures.py`` fails when a
committed file no longer matches what the producers build now.

Regenerate after an intended backend wire change, then run vitest:

    python -m manyforge_composer.tests.backend_snapshot_fixtures --write

The run itself is driven by the existing owner test doubles (the same ones
the owner tests use); every recorded field is produced by the real code.
Values that are inherently per-run (monotonic times, per-process epochs,
digests over them) are replaced by stable placeholders of the same type and
format, so the files stay byte-stable and reviewable.

The ``program_cycle`` files come from the C++ Program engine (OD-433): the
test executable ``program_engine_generate_program_cycle_fixtures`` drives the
real cycle owner on its test rig and prints each frame as the real P2 status
publication encodes it (deterministic: a fake clock and fixed inputs). With
the executable built (the engine's CMake build, in a container):

    python manyforge_composer/tests/backend_snapshot_fixtures.py --write \
        --engine-producer <build>/program_engine_generate_program_cycle_fixtures

writes them and their manifest (the producer sources' and the files'
digests); ``--engine-producer`` without ``--write`` checks them against the
producer (the engine's ``ProgramCycleSnapshotFixturesFresh`` test). Without a
build, the default check verifies the manifest: the files are unedited and
the producer sources unchanged since they were generated.
"""

from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import re
from pathlib import Path
import subprocess
import sys
from types import ModuleType
from typing import Any, Callable

_ROOT = Path(__file__).resolve().parents[2]
FIXTURE_DIR = (
    _ROOT / "manyforge_composer/frontend/src/testFixtures/backendSnapshots"
)


def _test_module(relative: str, name: str) -> ModuleType:
    """Load an owner test module by path (its ``tests`` package name is
    ambiguous across the repository's per-package import roots)."""

    # The module lives in a package of its own name (its directory), so its
    # relative imports (``from .gateway_fakes import ...``) resolve there.
    path = _ROOT / relative
    package = f"{name}_package"
    qualified = f"{package}.{path.stem}"
    loaded = sys.modules.get(qualified)
    if loaded is not None:
        return loaded
    if package not in sys.modules:
        parent = ModuleType(package)
        parent.__path__ = [str(path.parent)]
        sys.modules[package] = parent
    spec = importlib.util.spec_from_file_location(qualified, path)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    sys.modules[qualified] = module
    spec.loader.exec_module(module)
    return module


# --- Stable placeholders ---------------------------------------------------

# Per-run times; the command rows' wall-clock times (OD-214) alike.
_MONOTONIC_KEYS = frozenset({"generated_at_ns", "accepted_at_ns", "finished_at_ns"})
_DIGEST = re.compile(r"sha256:[0-9a-f]{64}")


def _stabilize(value: Any) -> Any:
    """Replace per-run values by placeholders of the same type and format.

    Monotonic times become one fixed time. Every distinct SHA-256 digest is
    renumbered in first-appearance order, so equal digests stay equal while
    unrelated content (a node catalog or example edit) does not make the
    fixtures stale.
    """

    digests: dict[str, str] = {}

    def visit(item: Any, key: str | None) -> Any:
        if isinstance(item, dict):
            return {name: visit(child, name) for name, child in item.items()}
        if isinstance(item, list):
            return [visit(child, key) for child in item]
        if key in _MONOTONIC_KEYS:
            # Preserve malformed values so normalization cannot hide a wire
            # regression from the strict frontend parser (parseNanoseconds:
            # a safe integer, or canonical text up to the int64 maximum).
            if type(item) is int and 0 <= item <= 9_007_199_254_740_991:
                return 1_000_000_000
            if (isinstance(item, str)
                    and re.fullmatch(r"0|[1-9][0-9]*", item)
                    and int(item) <= 9_223_372_036_854_775_807):
                return "1000000000"
        if isinstance(item, str) and _DIGEST.fullmatch(item):
            return digests.setdefault(item, f"sha256:{len(digests) + 1:064x}")
        return item

    return visit(value, None)



def component_overview_ready() -> dict[str, Any]:
    """``component_overview`` of the control shell: Headless's real reducer
    over the Component Overview tests' ready owner facts."""

    from manyforge_headless_api.component_overview import build_component_overview

    overview = _test_module(
        "manyforge_headless_api/tests/test_component_overview.py",
        "_contract_fixture_component_overview_tests",
    )
    result = build_component_overview(**overview._facts())
    assert result["readiness"] == "ready"
    return _stabilize(result)


FIXTURES: dict[str, Callable[[], Any]] = {
    "component-overview.ready.json": component_overview_ready,
}
# --- Program cycle: the C++ Program engine's frames (OD-433) -----------------

ENGINE_FIXTURES = (
    "program-cycle.held-failures.json",
    "program-cycle.idle.json",
)
ENGINE_MANIFEST = Path(__file__).resolve().parent / "fixtures/program_cycle_producer_manifest.json"
# What the frames depend on: the generator and its rig, the encoders of the
# frame (cycle owner, run owner, run, P2 publication) and the host's L1
# samples the generator feeds in.
ENGINE_SOURCES = (
    "manyforge_program_engine/test/generate_program_cycle_fixtures.cpp",
    "manyforge_program_engine/test/cycle_rig_support.hpp",
    "manyforge_program_engine/test/engine_test_support.hpp",
    "manyforge_program_engine/src/cycle_owner.cpp",
    "manyforge_program_engine/src/run_owner.cpp",
    "manyforge_program_engine/src/run.cpp",
    "manyforge_program_engine/src/engine_surface.cpp",
    "manyforge_program_engine/test/fixtures/real_producers/l1/reset_position_capability_pending.json",
    "manyforge_program_engine/test/fixtures/real_producers/l1/reset_position_capability_retired.json",
)
_REGENERATE_ENGINE = (
    "rebuild program_engine_generate_program_cycle_fixtures and run "
    "`backend_snapshot_fixtures.py --write --engine-producer <executable>`"
)


def _digest(data: bytes) -> str:
    return "sha256:" + hashlib.sha256(data).hexdigest()


def render(builder: Callable[[], Any]) -> str:
    return _render_value(builder())


def _render_value(value: Any) -> str:
    return json.dumps(value, indent=2, sort_keys=True, ensure_ascii=False) + "\n"


def engine_fixture_texts(producer: Path) -> dict[str, str]:
    """The ``program_cycle`` files the engine generator writes now."""

    output = subprocess.run(
        [str(producer)], check=True, capture_output=True, text=True,
    ).stdout
    texts: dict[str, str] = {}
    for line in output.splitlines():
        name, frame = line.split("\t", 1)
        if name in texts:
            raise SystemExit(f"duplicate engine fixture: {name}")
        texts[name] = _render_value(json.loads(frame))
    if sorted(texts) != sorted(ENGINE_FIXTURES):
        raise SystemExit(f"the engine generator wrote {sorted(texts)}, not {sorted(ENGINE_FIXTURES)}")
    return texts


def engine_manifest(texts: dict[str, str]) -> dict[str, Any]:
    return {
        "schema_version": "manyforge.real_producer_fixture_manifest.v1",
        "producer": "program_engine_generate_program_cycle_fixtures",
        "sources": {name: _digest((_ROOT / name).read_bytes()) for name in ENGINE_SOURCES},
        "fixtures": {name: _digest(text.encode()) for name, text in sorted(texts.items())},
    }


def engine_manifest_problems() -> list[str]:
    """Without the producer built: the committed files are the ones it wrote,
    and its sources are the ones it was built from."""

    manifest = json.loads(ENGINE_MANIFEST.read_bytes())
    problems = []
    sources = {name: _digest((_ROOT / name).read_bytes()) for name in ENGINE_SOURCES}
    if manifest["sources"] != sources:
        changed = sorted(name for name in set(sources) | set(manifest["sources"])
                         if sources.get(name) != manifest["sources"].get(name))
        problems.append(f"program_cycle producer sources changed ({', '.join(changed)}): "
                        + _REGENERATE_ENGINE)
    if sorted(manifest["fixtures"]) != sorted(ENGINE_FIXTURES):
        problems.append("the program_cycle manifest names other files")
    for name, digest in manifest["fixtures"].items():
        path = FIXTURE_DIR / name
        if not path.exists() or _digest(path.read_bytes()) != digest:
            problems.append(f"{name} differs from its producer manifest: " + _REGENERATE_ENGINE)
    return problems


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--write", action="store_true", help="rewrite the fixtures")
    parser.add_argument("--engine-producer", type=Path,
                        help="the built program_engine_generate_program_cycle_fixtures")
    parser.add_argument("--program-cycle-only", action="store_true",
                        help="only the engine's program_cycle files (no Python producers)")
    arguments = parser.parse_args(argv)
    if arguments.write and arguments.program_cycle_only and arguments.engine_producer is None:
        parser.error("--program-cycle-only --write needs --engine-producer")
    stale = []
    if not arguments.program_cycle_only:
        for name, builder in FIXTURES.items():
            path = FIXTURE_DIR / name
            text = render(builder)
            if arguments.write:
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(text, encoding="utf-8")
            elif not path.exists() or path.read_text(encoding="utf-8") != text:
                stale.append(name)
    if arguments.engine_producer is not None:
        texts = engine_fixture_texts(arguments.engine_producer)
        if arguments.write:
            for name, text in texts.items():
                (FIXTURE_DIR / name).write_text(text, encoding="utf-8")
            ENGINE_MANIFEST.write_text(_render_value(engine_manifest(texts)), encoding="utf-8")
        else:
            stale.extend(name for name, text in texts.items()
                         if not (FIXTURE_DIR / name).exists()
                         or (FIXTURE_DIR / name).read_text(encoding="utf-8") != text)
            if json.loads(ENGINE_MANIFEST.read_bytes()) != engine_manifest(texts):
                stale.append(ENGINE_MANIFEST.name)
    elif not arguments.write:
        for problem in engine_manifest_problems():
            print(problem, file=sys.stderr)
            stale.append("program_cycle")
    for name in stale:
        print(f"stale: {name}", file=sys.stderr)
    return 1 if stale else 0


if __name__ == "__main__":
    raise SystemExit(main())
