"""The shipped systemd unit starts the product through the launcher, once, and never restarts it."""

from __future__ import annotations

import configparser
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
UNIT = ROOT / "examples/systemd/manyforge.service"


def _unit() -> configparser.ConfigParser:
    parser = configparser.ConfigParser(strict=False, interpolation=None)
    parser.optionxform = str  # type: ignore[assignment]
    parser.read(UNIT, encoding="utf-8")
    return parser


def test_unit_runs_the_launcher_after_docker_and_stops_it_cleanly() -> None:
    unit = _unit()
    service = unit["Service"]
    assert service["Type"] == "oneshot" and service["RemainAfterExit"] == "yes"
    assert "run --project " in service["ExecStart"]
    assert service["ExecStart"].split()[0].endswith("/manyforge")
    assert service["ExecStop"].endswith("/manyforge stop")
    assert service["TimeoutStopSec"] == "infinity"
    # State goes to a directory the service user owns, not the (root-owned) kit.
    assert service["StateDirectory"] == "manyforge"
    assert service["Environment"] == "MANYFORGE_DATA_DIR=/var/lib/manyforge"
    assert int(service["TimeoutStartSec"]) >= 3600
    assert "docker.service" in unit["Unit"]["After"]
    assert unit["Unit"]["Requires"] == "docker.service"
    assert unit["Install"]["WantedBy"] == "multi-user.target"


def test_unit_never_restarts_the_application_by_itself() -> None:
    assert "Restart" not in _unit()["Service"]
    # The launcher is the one start path; a Docker restart policy would bring back the old session.
    launcher = (ROOT / "scripts/compose-dev.sh").read_text(encoding="utf-8")
    assert "--restart" not in launcher


def test_the_launcher_command_the_unit_calls_exists() -> None:
    wrapper = (ROOT / "manyforge").read_text(encoding="utf-8")
    assert "run [--project <folder>]" in wrapper
    assert "run | status | stop" in wrapper
