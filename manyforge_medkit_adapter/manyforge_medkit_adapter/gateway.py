"""The medkit gateway's process, owned by the bridge.

The gateway reads its manifest file only at start (ros2_medkit 0.7.2), so the
bridge starts it again after it rewrote the file. The fault manager is a
process of its own and keeps its faults meanwhile. A gateway that ends by
itself ends the bridge, and with it the container, whose restart policy
starts everything again.
"""

from __future__ import annotations

from collections.abc import Callable, Sequence
import logging
import subprocess
import threading
from typing import Final

_LOGGER = logging.getLogger("manyforge_medkit_bridge")
# The gateway holds nothing that a kill would lose: one that has not ended
# by then (a client still connected) is killed.
STOP_GRACE_S: Final = 2.0


class GatewayProcess:
    def __init__(self, command: Sequence[str], ended: Callable[[int], None]) -> None:
        self._command = list(command)
        self._ended = ended
        self._lock = threading.Lock()
        self._process: subprocess.Popen[bytes] | None = None

    def start(self) -> None:
        with self._lock:
            self._start_locked()

    def restart(self) -> None:
        """Ends the running gateway and starts one that reads the file again."""

        with self._lock:
            self._stop_locked()
            self._start_locked()

    def stop(self) -> None:
        with self._lock:
            self._stop_locked()

    def _start_locked(self) -> None:
        process = subprocess.Popen(self._command)
        self._process = process
        threading.Thread(target=self._watch, args=(process,), name="medkit-gateway", daemon=True).start()

    def _stop_locked(self) -> None:
        process, self._process = self._process, None
        if process is None:
            return
        process.terminate()
        try:
            process.wait(STOP_GRACE_S)
        except subprocess.TimeoutExpired:
            _LOGGER.info("the gateway did not end in %s s: killed", STOP_GRACE_S)
            process.kill()
            process.wait()

    def _watch(self, process: subprocess.Popen[bytes]) -> None:
        code = process.wait()
        with self._lock:
            by_itself = process is self._process
        if by_itself:
            self._ended(code)
