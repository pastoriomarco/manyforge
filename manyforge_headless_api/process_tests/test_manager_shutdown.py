"""Exercise the Manager exit wait without launching the stack."""

from io import BytesIO
import subprocess
from unittest.mock import Mock

import pytest

from manyforge_headless_api.process_tests.manager_shutdown import wait_manager_exit


def test_progress_extends_wait_for_each_new_shutdown_step():
    process = Mock()
    log = BytesIO()
    steps = iter([b"application stop: halt complete\n",
                  b"native shutdown entering/waiting at workers workers_joined=1\n",
                  b"native shutdown entering/waiting at workers workers_joined=2\n",
                  b"application stop: manager_records written\n"])

    def wait(timeout):
        if line := next(steps, None):
            pos = log.tell()
            log.write(line)
            log.seek(pos)
            raise subprocess.TimeoutExpired("manager", timeout)

    process.wait.side_effect = wait
    wait_manager_exit(process, log)
    assert process.wait.call_count == 5


def test_repeated_progress_and_unrelated_output_do_not_extend_wait():
    process = Mock()
    line = b"application stop: halt complete\n"
    process.communicate.side_effect = [
        subprocess.TimeoutExpired("manager", 5, stderr=line),
        subprocess.TimeoutExpired("manager", 5, stderr=line + b"noise\n123 " + line),
    ]
    with pytest.raises(subprocess.TimeoutExpired):
        wait_manager_exit(process)
    assert process.communicate.call_count == 2
