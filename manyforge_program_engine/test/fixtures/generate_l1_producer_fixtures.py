#!/usr/bin/env python3
"""Write or verify L1 fixtures emitted by the native host test binary."""

import argparse
import hashlib
import json
from pathlib import Path
import subprocess

FIXTURES = Path(__file__).parent / "real_producers" / "l1"
ROOT = Path(__file__).resolve().parents[3]
PRODUCERS = (
    "manyforge_roboplan/test/generate_l1_producer_fixtures.cpp",
    "manyforge_roboplan/src/execution_host_engine_elements.cpp",
    "manyforge_roboplan/src/execution_host_engine_facts.cpp",
    "manyforge_roboplan/src/execution_host_engine_routing.cpp",
    "manyforge_roboplan/src/execution_host_motion_triggers.cpp",
    "manyforge_roboplan/src/execution_host_typed_values.cpp",
    "manyforge_roboplan/src/execution_host_surface.cpp",
    "manyforge_roboplan/src/execution_host_surface_engine.cpp",
    "manyforge_roboplan/src/execution_host_planning_jobs.cpp",
    "manyforge_roboplan/src/execution_host_simulation_requests.cpp",
    "manyforge_roboplan/src/execution_host_perception.cpp",
    "manyforge_roboplan/src/cell_admission_command_codec.cpp",
    "manyforge_private_stream/src/engine_link.cpp",
    "manyforge_private_stream/src/engine_link_connection.cpp",
)


def digest(data: bytes) -> str:
    return "sha256:" + hashlib.sha256(data).hexdigest()


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_mutually_exclusive_group(required=True)
    modes.add_argument("--check", action="store_true")
    modes.add_argument("--write", action="store_true")
    modes.add_argument("--manifest-only", action="store_true")
    parser.add_argument("--producer", type=Path)
    args = parser.parse_args()

    sources = {name: digest((ROOT / name).read_bytes()) for name in PRODUCERS}
    manifest_file = FIXTURES / "manifest.json"
    if args.manifest_only:
        manifest = json.loads(manifest_file.read_bytes())
        if manifest["sources"] != sources:
            raise SystemExit("L1 producer source changed. Rebuild the host generator and regenerate.")
        expected = {"manifest.json"}
        for row in manifest["fixtures"]:
            fixture = FIXTURES.parent / row["file"]
            expected.add(fixture.name)
            if digest(fixture.read_bytes()) != row["sha256"]:
                raise SystemExit(f"L1 fixture differs from its producer manifest: {fixture}")
        if {path.name for path in FIXTURES.glob("*.json")} != expected:
            raise SystemExit("L1 fixture file set differs from the producer manifest")
        return

    if args.producer is None:
        parser.error("--check and --write require --producer")
    output = subprocess.check_output([args.producer.resolve()])
    files: dict[str, bytes] = {}
    records = []
    for row in sorted(output.splitlines()):
        kind, producer, frame = row.split(b"\t", 2)
        name = kind.decode()
        filename = name + ".json"
        json.loads(frame)
        if filename in files:
            raise SystemExit(f"Duplicate L1 fixture: {name}")
        files[filename] = frame + b"\n"
        records.append(
            dict(file="l1/" + filename, kind=name, link="l1", producer=producer.decode(),
                 sha256=digest(files[filename]))
        )
    if not records:
        raise SystemExit("Native host emitted no L1 fixtures")
    manifest = dict(schema_version="manyforge.real_producer_fixture_manifest.v1",
                    link="l1", sources=sources, fixtures=records)
    files["manifest.json"] = (json.dumps(manifest, indent=2, sort_keys=True) + "\n").encode()
    if args.write:
        FIXTURES.mkdir(parents=True, exist_ok=True)
        if manifest_file.is_file():
            previous = json.loads(manifest_file.read_bytes())
            for row in previous["fixtures"]:
                name = Path(row["file"]).name
                if name not in files:
                    (FIXTURES / name).unlink(missing_ok=True)
        for name, contents in files.items():
            (FIXTURES / name).write_bytes(contents)
        return
    if {path.name for path in FIXTURES.glob("*.json")} != files.keys():
        raise SystemExit("L1 fixture file set differs from the real producer")
    for name, contents in files.items():
        if (FIXTURES / name).read_bytes() != contents:
            raise SystemExit(f"L1 fixture is stale: {name}")


if __name__ == "__main__":
    main()
