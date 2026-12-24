"""Manager teardown in process tests. Five seconds of silence, no total limit."""

import subprocess
from typing import BinaryIO


def wait_manager_exit(process: subprocess.Popen[bytes], log: BinaryIO | None = None) -> None:
    """Read only new shutdown milestones, ignoring unrelated output and repeats."""
    seen: set[bytes] = set()
    offset = 0
    partial = b""
    while True:
        try:
            if log is None:
                # The native-app fixture owns stderr. Drain it while waiting.
                process.communicate(timeout=5)
            else:
                process.wait(timeout=5)
            return
        except subprocess.TimeoutExpired as exc:
            if log is None:
                # communicate() returns cumulative stderr across retries.
                data = exc.stderr or b""
                chunk = data[offset:]
                offset = len(data)
            else:
                chunk = log.read()
            lines = (partial + chunk).split(b"\n")
            partial = lines.pop()
            before = len(seen)
            for line in lines:
                for marker in (b"application stop: ", b"native shutdown entering/waiting at "):
                    if marker in line:
                        seen.add(line[line.index(marker):])
            if len(seen) == before:
                raise
