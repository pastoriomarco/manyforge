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

The ``program_cycle`` files come from the real producers (OD-433, OD-499
(62) B9): the Headless test executable ``generate_program_cycle_fixtures``
drives the C++ engine's real cycle owner on its test rig, encodes its state
with the real P2 status publication, and prints the ``program_cycle`` the
Manager's Program status answers from it (deterministic: a fake clock and
fixed inputs). With the executable built (Headless's CMake build, in a
container):

    python manyforge_composer/tests/backend_snapshot_fixtures.py --write \
        --engine-producer <build>/generate_program_cycle_fixtures

writes them and their manifest (the producer sources' and the files'
digests); ``--engine-producer`` without ``--write`` checks them against the
producer (Headless's ``ProgramCycleSnapshotFixturesFresh`` test). Without a
build, the default check verifies the manifest: the files are unedited and
the producer sources unchanged since they were generated.

The ``history-event`` files (OD-455) are History events of the Program's
instant-node counts and flight recorder: the Headless test executable
``generate_program_history_fixtures`` builds the records with the engine's
History recorder and makes them into History events with Headless's real
P4 reader. ``--history-producer <build>/generate_program_history_fixtures``
writes or checks them (Headless's
``ProgramHistorySnapshotFixturesFresh`` test). The closed UTC-nanosecond
rows feed the link-schema byte-identity vectors; Composer gets the same rows
through Headless's production REST time projection.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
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
_CLOSED_HISTORY_DIR = _ROOT / "manyforge_link_schema/test/fixtures/history"
_HISTORY_VECTORS = _ROOT / "manyforge_link_schema/test/history_byte_identity.vectors.json"
_CLOSED_PREFIX = "closed/"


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


def initial_scene_failure_with_cause() -> dict[str, Any]:
    """``initial_scene_failure`` of the runtime snapshot: Headless's real
    service over the scene completion tests' fakes, for a typed failure with a
    reason, a cause, external texts and History references."""

    from manyforge_headless_api.program_runner_client import ProgramRunnerClientError

    app_tests = _test_module(
        "manyforge_headless_api/tests/test_app.py", "_contract_fixture_app_tests",
    )
    runner = app_tests._NotifiedRunner()
    service, _core = app_tests._scene_completion_service(runner)

    def failed(_body: Any) -> Any:
        raise ProgramRunnerClientError(
            "program_scene_preparation_failed",
            reason="link_lost",
            # The program_run arm as the engine encodes it: its nullable run members.
            details={"claim_generation": None, "program_run_id": None},
            cause={
                "code": "program_runner_unavailable", "producer": "program_runner",
                "external_text": {"text": "connection reset by peer", "cut": False},
                "reference": {"writer_epoch": 3, "sequence": 17},
            },
            external_text={"text": "scene preparation interrupted", "cut": False},
            reference={"writer_epoch": 3, "sequence": 18},
        )

    runner.prepare_applied_scene = failed
    service.notify_committed_apply()
    failure = service.initial_scene_status()["initial_scene_failure"]
    assert failure is not None and "reference" in failure["reason"]["cause"]
    return _stabilize(failure)


FIXTURES: dict[str, Callable[[], Any]] = {
    "component-overview.ready.json": component_overview_ready,
    "initial-scene-failure.cause.json": initial_scene_failure_with_cause,
}
# --- C++ producers: the Program engine's frames (OD-433) and History rows ----


@dataclass(frozen=True)
class ProducerGroup:
    """Fixture files one C++ generator writes, with their manifest."""

    label: str
    fixtures: tuple[str, ...]
    manifest: Path
    producer: str
    # The command-line option naming the built producer.
    option: str
    # What the files depend on: the generator, its rig and the encoders.
    sources: tuple[str, ...]
    closed_history: bool = False

    @property
    def outputs(self) -> tuple[str, ...]:
        if not self.closed_history:
            return self.fixtures
        return (*self.fixtures, *(_CLOSED_PREFIX + name for name in self.fixtures))

    @property
    def regenerate(self) -> str:
        return (f"rebuild {self.producer} and run "
                f"`backend_snapshot_fixtures.py --write {self.option} <executable>`")


ENGINE = ProducerGroup(
    label="program_cycle",
    fixtures=(
        "program-cycle.held-failures.json",
        "program-cycle.idle.json",
        "program-cycle.resetting-scene.json",
    ),
    manifest=Path(__file__).resolve().parent / "fixtures/program_cycle_producer_manifest.json",
    producer="generate_program_cycle_fixtures",
    option="--engine-producer",
    # The generator and its rig, the encoders of the frame (cycle owner, run
    # owner, run, P2 publication), the Manager's Program status that answers
    # `program_cycle`, and the host's L1 samples it feeds in.
    sources=(
        "manyforge_headless/test/generate_program_cycle_fixtures.cpp",
        "manyforge_headless/src/manager_program_state_internal.cpp",
        "manyforge_program_engine/src/status_stream.cpp",
        "manyforge_program_engine/test/cycle_rig_support.hpp",
        "manyforge_program_engine/test/engine_test_support.hpp",
        "manyforge_program_engine/src/cycle_owner.cpp",
        "manyforge_program_engine/src/run_owner.cpp",
        "manyforge_program_engine/src/run.cpp",
        "manyforge_program_engine/src/engine_surface.cpp",
        "manyforge_program_engine/test/fixtures/real_producers/l1/reset_position_capability_pending.json",
        "manyforge_program_engine/test/fixtures/real_producers/l1/reset_position_capability_retired.json",
    ),
)
HISTORY = ProducerGroup(
    label="history-event",
    fixtures=(
        "history-event.program-flight-recorder.json",
        "history-event.program-node-counts.json",
    ),
    manifest=Path(__file__).resolve().parent / "fixtures/program_history_producer_manifest.json",
    producer="generate_program_history_fixtures",
    option="--history-producer",
    closed_history=True,
    # The generator, the engine's History recorder (OD-455) and Headless's
    # P4 reader and History event encoder.
    sources=(
        "manyforge_headless/test/generate_program_history_fixtures.cpp",
        "manyforge_program_engine/src/history_records.cpp",
        "manyforge_headless/src/history_records.cpp",
        "manyforge_headless/src/event_historian.cpp",
        "manyforge_link_schema/schema/p4.fbs",
        "manyforge_link_schema/schema/manager_history_payloads.fbs",
        "manyforge_headless_api/history_time.py",
        "manyforge_headless_api/history_export.py",
        "manyforge_composer/tests/backend_snapshot_fixtures.py",
    ),
)
ENGINE_FIXTURES = ENGINE.fixtures
HISTORY_FIXTURES = HISTORY.fixtures


def _digest(data: bytes) -> str:
    return "sha256:" + hashlib.sha256(data).hexdigest()


def render(builder: Callable[[], Any]) -> str:
    return _render_value(builder())


def _render_value(value: Any) -> str:
    return json.dumps(value, indent=2, sort_keys=True, ensure_ascii=False) + "\n"


def producer_fixture_texts(group: ProducerGroup, producer: Path) -> dict[str, str]:
    """The files the group's generator writes now (one `<name>\\t<json>` line each)."""

    output = subprocess.run(
        [str(producer)], check=True, capture_output=True, text=True,
    ).stdout
    rows: dict[str, Any] = {}
    for line in output.splitlines():
        name, value = line.split("\t", 1)
        if name in rows:
            raise SystemExit(f"duplicate {group.label} fixture: {name}")
        rows[name] = json.loads(value)
    if sorted(rows) != sorted(group.fixtures):
        raise SystemExit(f"{group.producer} wrote {sorted(rows)}, not {sorted(group.fixtures)}")
    if not group.closed_history:
        return {name: _render_value(row) for name, row in rows.items()}

    from manyforge_headless_api.history_time import published_history_page

    texts = {_CLOSED_PREFIX + name: _render_value(row) for name, row in rows.items()}
    for name, row in rows.items():
        page = published_history_page({"events": [{"event": row}]})
        texts[name] = _render_value(page["events"][0]["event"])
    return texts


def _producer_fixture_path(name: str) -> Path:
    if name.startswith(_CLOSED_PREFIX):
        return _CLOSED_HISTORY_DIR / name.removeprefix(_CLOSED_PREFIX)
    return FIXTURE_DIR / name


def _history_vectors_text(texts: dict[str, str]) -> str:
    """Refresh the generated references without reformatting the coverage notes."""
    original = _HISTORY_VECTORS.read_text(encoding="utf-8")
    updated = original
    data = json.loads(original)
    for vector in data["vectors"]:
        name = _CLOSED_PREFIX + Path(vector["file"]).name
        path = _producer_fixture_path(name).relative_to(_ROOT).as_posix()
        updated = updated.replace(json.dumps(vector["file"]), json.dumps(path), 1)
        digest = _digest(texts[name].encode())
        updated = updated.replace(json.dumps(vector["sha256"]), json.dumps(digest), 1)
    return updated


def producer_manifest(group: ProducerGroup, texts: dict[str, str]) -> dict[str, Any]:
    return {
        "schema_version": "manyforge.real_producer_fixture_manifest.v1",
        "producer": group.producer,
        "sources": {name: _digest((_ROOT / name).read_bytes()) for name in group.sources},
        "fixtures": {name: _digest(text.encode()) for name, text in sorted(texts.items())},
    }


def producer_manifest_problems(group: ProducerGroup) -> list[str]:
    """Without the producer built: the committed files are the ones it wrote,
    and its sources are the ones it was built from."""

    manifest = json.loads(group.manifest.read_bytes())
    problems = []
    sources = {name: _digest((_ROOT / name).read_bytes()) for name in group.sources}
    if manifest["sources"] != sources:
        changed = sorted(name for name in set(sources) | set(manifest["sources"])
                         if sources.get(name) != manifest["sources"].get(name))
        problems.append(f"{group.label} producer sources changed ({', '.join(changed)}): "
                        + group.regenerate)
    if sorted(manifest["fixtures"]) != sorted(group.outputs):
        problems.append(f"the {group.label} manifest names other files")
    for name, digest in manifest["fixtures"].items():
        path = _producer_fixture_path(name)
        if not path.exists() or _digest(path.read_bytes()) != digest:
            problems.append(f"{name} differs from its producer manifest: " + group.regenerate)
    return problems


def _sync_group(group: ProducerGroup, producer: Path | None, write: bool) -> list[str]:
    """Writes or checks one group's files; without its producer, its manifest."""

    if producer is None:
        if write:
            return []
        problems = producer_manifest_problems(group)
        for problem in problems:
            print(problem, file=sys.stderr)
        return [group.label] if problems else []
    texts = producer_fixture_texts(group, producer)
    if write:
        for name, text in texts.items():
            path = _producer_fixture_path(name)
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
        if group.closed_history:
            _HISTORY_VECTORS.write_text(_history_vectors_text(texts), encoding="utf-8")
        group.manifest.write_text(_render_value(producer_manifest(group, texts)), encoding="utf-8")
        return []
    stale = []
    for name, text in texts.items():
        path = _producer_fixture_path(name)
        if not path.exists() or path.read_text(encoding="utf-8") != text:
            stale.append(name)
    if json.loads(group.manifest.read_bytes()) != producer_manifest(group, texts):
        stale.append(group.manifest.name)
    if group.closed_history and _HISTORY_VECTORS.read_text(encoding="utf-8") != _history_vectors_text(texts):
        stale.append(_HISTORY_VECTORS.name)
    return stale


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--write", action="store_true", help="rewrite the fixtures")
    parser.add_argument("--engine-producer", type=Path,
                        help="the built generate_program_cycle_fixtures (Headless)")
    parser.add_argument("--history-producer", type=Path,
                        help="the built generate_program_history_fixtures (Headless)")
    parser.add_argument("--program-cycle-only", action="store_true",
                        help="only the engine's program_cycle files (no other producers)")
    parser.add_argument("--program-history-only", action="store_true",
                        help="only the History event files (no other producers)")
    arguments = parser.parse_args(argv)
    if arguments.write and arguments.program_cycle_only and arguments.engine_producer is None:
        parser.error("--program-cycle-only --write needs --engine-producer")
    if arguments.write and arguments.program_history_only and arguments.history_producer is None:
        parser.error("--program-history-only --write needs --history-producer")
    only = arguments.program_cycle_only or arguments.program_history_only
    stale = []
    if not only:
        for name, builder in FIXTURES.items():
            path = FIXTURE_DIR / name
            text = render(builder)
            if arguments.write:
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(text, encoding="utf-8")
            elif not path.exists() or path.read_text(encoding="utf-8") != text:
                stale.append(name)
    if not only or arguments.program_cycle_only:
        stale.extend(_sync_group(ENGINE, arguments.engine_producer, arguments.write))
    if not only or arguments.program_history_only:
        stale.extend(_sync_group(HISTORY, arguments.history_producer, arguments.write))
    for name in stale:
        print(f"stale: {name}", file=sys.stderr)
    return 1 if stale else 0


if __name__ == "__main__":
    # CTest invokes the script by absolute path from the build directory.
    sys.path.insert(0, str(_ROOT))
    raise SystemExit(main())
