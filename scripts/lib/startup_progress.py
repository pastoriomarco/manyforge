#!/usr/bin/env python3
"""Start-up phases of the operator runtime (OD-485 (a)).

The server (`dev-workbench.py serve`) writes each phase to its output once,
when its status read first shows the phase reached: one line per phase,
`{"startup_phase":"<key>"}` (the Scenario phase adds `"scenario_id"`).
`compose-dev.sh` follows that output, as it does for the ready line, and
prints each phase's text (this module on stdin, one phase line) until ready.
"""

from __future__ import annotations

import json
import sys
from typing import Any

PREFIX = '{"startup_phase":'

SERVICES = (
    ("manager", "Manager ready"),
    ("headless_api", "Headless API ready"),
    ("program_runner", "Program runner ready"),
    ("composer", "Composer ready"),
)


def reached(status: dict[str, Any]) -> list[dict[str, str]]:
    """The phases reached in a workbench status (`query_operator_status`)."""

    services = status.get("services") or {}
    phases = [{"startup_phase": key} for key, _ in SERVICES if services.get(key) is True]
    scenario = status.get("scenario")
    if isinstance(scenario, dict) and scenario.get("ready") is True:
        current = scenario.get("current_scenario") or {}
        phases.append({"startup_phase": "scenario", "scenario_id": current.get("scenario_id", "")})
    return phases


def line(phase: dict[str, str]) -> str:
    """The phase's output line (`startup_phase` first: the line's prefix)."""

    return json.dumps(phase, separators=(",", ":"))


def text(phase: dict[str, Any]) -> str:
    key = phase["startup_phase"]
    if key == "scenario":
        return f"Scenario {phase.get('scenario_id', '')} loaded".replace("  ", " ")
    return dict(SERVICES)[key]


def main() -> int:
    print(text(json.loads(sys.stdin.read())))
    return 0


if __name__ == "__main__":
    sys.exit(main())
