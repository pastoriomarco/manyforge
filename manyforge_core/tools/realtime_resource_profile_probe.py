#!/usr/bin/env python3
"""Read the applied scheduler state of a running Linux process from /proc.

Qualification-only NRT tooling. It reads an already-running Composer or
controller_manager process and reports each thread's scheduler policy,
priority, CPU affinity and the process's locked memory, as the OS applied
them. It judges nothing and records no pass or fail.
"""

from __future__ import annotations

from dataclasses import dataclass
import os
from pathlib import Path
from typing import Any


@dataclass(frozen=True)
class ThreadObservation:
    tid: int
    name: str
    policy: str
    priority: int
    affinity: tuple[int, ...]


@dataclass(frozen=True)
class ProcessObservation:
    pid: int
    command_line: str
    locked_memory_bytes: int
    main_policy: str
    main_priority: int
    main_affinity: tuple[int, ...]
    threads: tuple[ThreadObservation, ...]


def _scheduler_name(policy: int) -> str:
    names = {
        getattr(os, "SCHED_OTHER", object()): "SCHED_OTHER",
        getattr(os, "SCHED_FIFO", object()): "SCHED_FIFO",
        getattr(os, "SCHED_RR", object()): "SCHED_RR",
        getattr(os, "SCHED_BATCH", object()): "SCHED_BATCH",
        getattr(os, "SCHED_IDLE", object()): "SCHED_IDLE",
    }
    return str(names.get(policy, f"policy_{policy}"))


def _locked_memory_bytes(status_path: Path) -> int:
    for line in status_path.read_text(encoding="utf-8").splitlines():
        if line.startswith("VmLck:"):
            fields = line.split()
            if len(fields) >= 2:
                return int(fields[1]) * 1024
    raise RuntimeError(f"VmLck is absent from {status_path}")


def _read_optional_text(path: Path) -> str | None:
    try:
        return path.read_text(encoding="utf-8").strip()
    except OSError:
        return None


def host_resource_envelope() -> dict[str, Any]:
    """Record host-wide facts that per-thread affinity cannot establish.

    A thread's applied scheduler state does not imply a PREEMPT_RT kernel,
    exclusive cpusets, IRQ isolation, or full-tickless CPUs. Keep those facts
    in the same record so simulation evidence cannot be promoted into a
    hard-RT deployment claim.
    """
    uname = os.uname()
    kernel_realtime = _read_optional_text(Path("/sys/kernel/realtime"))
    isolated_cpus = _read_optional_text(
        Path("/sys/devices/system/cpu/isolated")
    )
    nohz_full_cpus = _read_optional_text(
        Path("/sys/devices/system/cpu/nohz_full")
    )
    return {
        "kernel_release": uname.release,
        "kernel_version": uname.version,
        "kernel_realtime_flag": kernel_realtime,
        "preempt_rt_reported": (
            kernel_realtime == "1" or "PREEMPT_RT" in uname.version
        ),
        "kernel_command_line": _read_optional_text(Path("/proc/cmdline")),
        "online_cpus": _read_optional_text(
            Path("/sys/devices/system/cpu/online")
        ),
        "isolated_cpus": isolated_cpus,
        "nohz_full_cpus": nohz_full_cpus,
        "exclusive_rt_cpu_isolation_reported": bool(
            isolated_cpus or nohz_full_cpus
        ),
        "cgroup_effective_cpus": _read_optional_text(
            Path("/sys/fs/cgroup/cpuset.cpus.effective")
        ),
    }


def _observe_thread(pid: int, tid: int, *, proc_root: Path) -> ThreadObservation:
    task_root = proc_root / str(pid) / "task" / str(tid)
    name = (task_root / "comm").read_text(encoding="utf-8").strip()
    policy = _scheduler_name(os.sched_getscheduler(tid))
    priority = int(os.sched_getparam(tid).sched_priority)
    affinity = tuple(sorted(os.sched_getaffinity(tid)))
    return ThreadObservation(tid, name, policy, priority, affinity)


def observe_process(pid: int, *, proc_root: Path = Path("/proc")) -> ProcessObservation:
    process_root = proc_root / str(pid)
    command_line = (
        (process_root / "cmdline")
        .read_bytes()
        .replace(b"\0", b" ")
        .decode("utf-8", errors="replace")
        .strip()
    )
    thread_ids = sorted(
        int(path.name)
        for path in (process_root / "task").iterdir()
        if path.name.isdigit()
    )
    threads = tuple(
        _observe_thread(pid, tid, proc_root=proc_root) for tid in thread_ids
    )
    return ProcessObservation(
        pid=pid,
        command_line=command_line,
        locked_memory_bytes=_locked_memory_bytes(process_root / "status"),
        main_policy=_scheduler_name(os.sched_getscheduler(pid)),
        main_priority=int(os.sched_getparam(pid).sched_priority),
        main_affinity=tuple(sorted(os.sched_getaffinity(pid))),
        threads=threads,
    )


def _ancestor_pids(pid: int, *, proc_root: Path) -> set[int]:
    ancestors: set[int] = set()
    current = pid
    while current > 1:
        status_path = proc_root / str(current) / "status"
        try:
            lines = status_path.read_text(encoding="utf-8").splitlines()
        except OSError:
            break
        parent = 0
        for line in lines:
            if line.startswith("PPid:"):
                parent = int(line.split()[1])
                break
        if parent <= 0 or parent in ancestors:
            break
        ancestors.add(parent)
        current = parent
    return ancestors


def find_process(
    command_line_token: str,
    *,
    proc_root: Path = Path("/proc"),
    caller_pid: int | None = None,
) -> int:
    matches: list[int] = []
    caller = os.getpid() if caller_pid is None else caller_pid
    excluded = {caller, *_ancestor_pids(caller, proc_root=proc_root)}
    for path in proc_root.iterdir():
        if not path.name.isdigit():
            continue
        if int(path.name) in excluded:
            continue
        try:
            command_line = (
                (path / "cmdline")
                .read_bytes()
                .replace(b"\0", b" ")
                .decode("utf-8", errors="replace")
            )
        except OSError:
            continue
        if command_line_token in command_line:
            matches.append(int(path.name))
    if len(matches) != 1:
        raise RuntimeError(
            f"expected one process containing {command_line_token!r}; "
            f"found {matches}"
        )
    return matches[0]
