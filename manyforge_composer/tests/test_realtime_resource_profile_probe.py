from __future__ import annotations

import importlib.util
from pathlib import Path
from typing import Any


_REPO_ROOT = Path(__file__).resolve().parents[2]
_PROBE = (
    _REPO_ROOT
    / "manyforge_core"
    / "tools"
    / "realtime_resource_profile_probe.py"
)


def _load_probe() -> Any:
    spec = importlib.util.spec_from_file_location(
        "manyforge_realtime_resource_profile_probe_test",
        _PROBE,
    )
    assert spec is not None
    assert spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    # Dataclasses resolve the module through sys.modules while decorating.
    import sys

    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def test_process_lookup_excludes_probe_and_shell_ancestor_tokens(tmp_path):
    probe = _load_probe()

    def add_process(pid: int, parent: int, command: str) -> None:
        root = tmp_path / str(pid)
        root.mkdir()
        (root / "status").write_text(
            f"Name:\ttest\nPPid:\t{parent}\n",
            encoding="utf-8",
        )
        (root / "cmdline").write_bytes(command.encode() + b"\0")

    add_process(10, 1, "bash -lc probe --command-line-token target")
    add_process(11, 10, "python probe --command-line-token target")
    add_process(20, 1, "actual target process")

    assert probe.find_process("target", proc_root=tmp_path, caller_pid=11) == 20
