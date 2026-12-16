"""OD-541: Headless's urgent-control link, end to end through the gateway core.

The host end of a SEQPACKET socketpair stands in for the execution host: it
reads Headless's frames and ends the link. The frames' content and the
acceptance path are covered in C++ (``test_gateway_core.cpp``,
GatewayUrgentLink); here the hand-off, the Python errors and the disk Halt.
"""

from __future__ import annotations

import logging
from pathlib import Path
import socket
import threading
from typing import Any

import pytest

import manyforge_headless_py as core  # type: ignore[import-not-found]

from manyforge_headless_api.disk_check import (
    EVENT_HISTORY,
    OPERATION_JOURNAL,
    DiskRecordsCheck,
    RecordFolder,
)
from manyforge_headless_api.execution import ExecutionCommandClient
from manyforge_headless_api.models import FullStopIntentRequest
from manyforge_headless_api.native import HeadlessApiError
from manyforge_headless_api.urgent_link import URGENT_FD_ENVIRONMENT, open_urgent_link
from manyforge_operator.run_session import DiskReading

_KEY = "40" + "00000000000005" + "0000000000000001"


class _Host:
    """The host end; the producer end goes to the link (which owns it)."""

    def __init__(self) -> None:
        producer, self.end = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        self.link = core.UrgentLink(producer.detach())

    def read(self) -> bytes:
        return self.end.recv(1 << 20)

    def close(self) -> None:
        self.end.close()


def _halt(link: Any) -> ExecutionCommandClient:
    return ExecutionCommandClient(
        core.Gateway(None, None, attribution="internal", urgent=link)
    )


def _request() -> FullStopIntentRequest:
    return FullStopIntentRequest.model_validate(
        {"request_context": {"request_key": _KEY, "source_label": "test"}}
    )


def test_without_the_hand_off_headless_does_not_start(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.delenv(URGENT_FD_ENVIRONMENT, raising=False)
    with pytest.raises(HeadlessApiError) as refused:
        open_urgent_link(core)
    assert refused.value.code == "execution_owner_unavailable"
    assert refused.value.reason == "urgent_link_not_configured"


def test_the_hand_off_is_read_once_from_its_descriptor(monkeypatch: pytest.MonkeyPatch) -> None:
    producer, host = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    monkeypatch.setenv(URGENT_FD_ENVIRONMENT, str(producer.detach()))
    link = open_urgent_link(core)
    try:
        # The Hello is the link's first frame, sent at once.
        assert host.recv(1 << 20)
        assert link.send_capacity_bytes() > 0
    finally:
        del link
        host.close()


def test_a_stop_sent_before_the_link_ended_settles_unknown_once() -> None:
    host = _Host()
    host.read()  # Hello
    client = _halt(host.link)
    outcome: list[Any] = []

    def stop() -> None:
        try:
            outcome.append(client.halt(_request(), trusted_principal_id=None))
        except HeadlessApiError as error:
            outcome.append(error)

    worker = threading.Thread(target=stop)
    worker.start()
    assert host.read()  # the Halt, on its way
    host.close()  # the host ends: OD-541 (5)
    worker.join(timeout=5.0)
    assert not worker.is_alive()
    (error,) = outcome
    assert isinstance(error, HeadlessApiError)
    assert error.code == "execution_control_delivery_uncertain"
    assert error.reason == "link_lost"
    # Nothing is resent; a later Stop is refused as not sent.
    with pytest.raises(HeadlessApiError) as later:
        client.halt(_request(), trusted_principal_id=None)
    assert later.value.code == "execution_owner_unavailable"
    assert later.value.reason == "link_lost"


def test_the_disk_halt_over_an_ended_link_is_logged_once_and_not_retried(
    caplog: pytest.LogCaptureFixture,
) -> None:
    host = _Host()
    host.read()
    host.close()
    client = _halt(host.link)
    halts: list[str] = []

    def halt() -> dict[str, Any]:
        halts.append("halt")
        return client.halt(_request(), trusted_principal_id=None)

    # Below the floor from the first reading: one Halt, OD-215.
    check = DiskRecordsCheck(
        folders=(
            RecordFolder(OPERATION_JOURNAL, Path("/journal")),
            RecordFolder(EVENT_HISTORY, Path("/history")),
        ),
        floor_bytes=10,
        margin_bytes=1,
        history_signals=lambda: {"queue_full": False, "storage_full": False},
        journal_signals=lambda: (False, False),
        halt=halt,
        observe_condition=lambda _condition: {"changed": True},
        reader=lambda _path: (1, DiskReading(10**6, 1, 1000)),
        clock=lambda: 0.0,
    )
    with caplog.at_level(logging.ERROR, logger="manyforge_headless_api.disk_check"):
        check.step()
        check.step()
    assert halts == ["halt"]
    assert any("not retried" in record.getMessage() for record in caplog.records)
