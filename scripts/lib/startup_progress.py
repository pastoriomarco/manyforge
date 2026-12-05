#!/usr/bin/env python3
"""Start-up phases of the prebuilt image, read from `compose-dev.sh status`.

Reads the launcher's status row on stdin and prints one `<key>\t<text>` line
for each phase that is reached and not among the already shown keys (argv).
A status row without an answer yet prints nothing.
"""

from __future__ import annotations

import json
import sys

SERVICES = (
    ("manager", "Manager ready"),
    ("headless_api", "Headless API ready"),
    ("program_runner", "Program runner ready"),
    ("composer", "Composer ready"),
)


def phases(row: object) -> list[tuple[str, str]]:
    workbench = row.get("workbench") if isinstance(row, dict) else None
    if not isinstance(workbench, dict):
        return []
    services = workbench.get("services") or {}
    reached = [(key, text) for key, text in SERVICES if services.get(key) is True]
    scenario = workbench.get("scenario")
    if isinstance(scenario, dict) and scenario.get("ready") is True:
        current = scenario.get("current_scenario") or {}
        reached.append(("scenario", f"Scenario {current.get('scenario_id', '')} loaded".replace("  ", " ")))
    return reached


def main(argv: list[str]) -> int:
    shown = set(argv[1:])
    try:
        row = json.load(sys.stdin)
    except ValueError:
        return 0
    for key, text in phases(row):
        if key not in shown:
            print(f"{key}\t{text}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
