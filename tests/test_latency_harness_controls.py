"""ensure_running keeps the last two distinct runtime-controls responses and
writes them once on timeout (tests/latency/latency_harness.py)."""

from __future__ import annotations

import json
from pathlib import Path
import sys
from types import SimpleNamespace
from typing import Any

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tests/latency"))
import latency_harness as lh  # noqa: E402


class FakeSoak:
    ACTIVE_RUN = {"running"}

    def __init__(self, controls: list[tuple[int, Any]]) -> None:
        self.controls = controls
        self.gets: list[str] = []

    def get(self, path: str) -> tuple[int, Any]:
        self.gets.append(path)
        if path.endswith("/runtime-controls"):
            return self.controls[min(len(self.gets) // 2 - 1, len(self.controls) - 1)]
        return 200, {"state": "running", "reason_code": None}

    def reset_cycle(self) -> None:
        pass

    def motion_start(self, *a: Any) -> None:
        pass


def _rig(tmp_path: Path, controls: list[tuple[int, Any]]) -> Any:
    rig = object.__new__(lh.Rig)
    rig.args = SimpleNamespace(out=tmp_path)
    rig.soak = FakeSoak(controls)
    rig.api = SimpleNamespace(start_run=lambda: 7)
    rig.run_id = None
    rig.motion_since = 0
    return rig


def _groups(state: str) -> dict[str, Any]:
    return {"execution_selections": {"hold_revision": 1, "groups": [
        {"group_id": "g", "state": state, "start_allowed": False, "resume_allowed": False}]}}


def test_timeout_writes_the_last_two_distinct_controls_once(tmp_path: Path) -> None:
    rig = _rig(tmp_path, [(200, _groups("held")), (200, _groups("held")), (200, _groups("stopping")),
                          (200, _groups("stopping"))])
    with pytest.raises(lh.SampleError) as error:
        rig.ensure_running(timeout_s=1.0)
    written = json.loads((tmp_path / "last_controls.json").read_text())
    assert len(written) == 2
    assert written[0]["controls"] == _groups("held") and written[1]["controls"] == _groups("stopping")
    assert "keys (previous, current)" in str(error.value) and "stopping" in str(error.value)


def test_a_failed_read_is_a_distinct_key_and_success_writes_nothing(tmp_path: Path) -> None:
    rig = _rig(tmp_path, [(500, {"detail": "x"})])
    with pytest.raises(lh.SampleError):
        rig.ensure_running(timeout_s=0.5)
    written = json.loads((tmp_path / "last_controls.json").read_text())
    assert len(written) == 1 and written[0]["controls"] is None and written[0]["key"][3] == 500
    ok = tmp_path / "ok"
    ok.mkdir()
    rig = _rig(ok, [(200, _groups("running"))])
    rig.ensure_running(timeout_s=2.0)
    assert not (ok / "last_controls.json").exists()
