"""A test-only probe of the execution host's sockets for the process tests.

``HostProbe`` is the Headless execution adapter over a real gateway core
(``manyforge_headless_py.Gateway``) plus what only these tests need: the
``events`` page read, the internal-only commands the Program runner sends,
and a one-packet exchange on any host socket (lanes and members the gateway
never sends) for the host's own refusals. The frames are encoded and decoded
by the core's codec (``encode_execution_command``/``decode_execution_reply``,
OD-470 (br)); a core refusal raises ``HeadlessApiError`` with its code, as
the adapter does (a command the schema refuses: ``execution_command_invalid``,
before anything is sent).
"""

from __future__ import annotations

from contextlib import contextmanager
from pathlib import Path
import select
import socket
from typing import Any, Iterator

import manyforge_headless_py as core  # type: ignore[import-not-found]

from manyforge_headless_api.cell_admission import (
    EXECUTION_RESPONSE_VERSION as CELL_ADMISSION_RESPONSE_VERSION,
)
from manyforge_headless_api.execution import (
    EXECUTION_COMMAND_VERSION,
    EXECUTION_OBSERVATION_SOCKET_FILE,
    EXECUTION_RESPONSE_VERSION,
    ExecutionCommandClient,
    _events_page,
    gateway_api_error,
)
from manyforge_headless_api.native import HeadlessApiError
from manyforge_headless_api.private_transport import PinnedRunRoot

# The commands the host's cell-admission codec answers
# (cell_admission_command_codec.cpp IsCommand).
CELL_ADMISSION_COMMANDS = frozenset({
    "cell_admission_get",
    "cell_admission_update_readiness",
    "cell_admission_acquire",
    "cell_admission_release",
    "cell_admission_recovery_receipt",
    "cell_admission_publish_operator_alarm_attention",
})


class HostProbe(ExecutionCommandClient):
    def __init__(
        self,
        run_root: Path,
        *,
        timeout_seconds: float = 10.0,
        attribution_transport: str = "http",
    ) -> None:
        super().__init__(
            core.Gateway(
                str(run_root), None, attribution=attribution_transport,
                connect_limit_s=timeout_seconds,
            ),
            observation_run_root=run_root,
        )
        self._probe_root = PinnedRunRoot(run_root)
        self._timeout_seconds = timeout_seconds
        self._socket_path = self._probe_root.path / "execution-command.sock"

    def events(self, after_sequence: int, *, limit: int = 16) -> dict[str, Any]:
        """One ``events`` page with the reply's facts (the pump's page shape)."""

        reply = self.require_success(
            self._host("events", {"after_sequence": after_sequence, "limit": limit})
        )
        page = reply["event_page"]
        return _events_page(
            reply, page["events"], has_more=page["has_more"],
            after_sequence=after_sequence, progress=reply["operation_progress"],
        )

    def query_operation(self, query: Any) -> dict[str, Any]:
        body = query.model_dump(mode="json") if hasattr(query, "model_dump") else dict(query)
        return self.require_success(self._host("query_operation", {"query": body}))

    def stop_program_run(self, request: Any) -> dict[str, Any]:
        from manyforge_headless_api.execution import _sparse_request_with_complete_context

        return self._host(
            "stop_program_run", {"request": _sparse_request_with_complete_context(request)}
        )

    def read_stop(self, event_id: int) -> dict[str, Any]:
        return self._host("read_stop", {"event_id": event_id})

    @contextmanager
    def waiting_view(self, application_start_id: str) -> Iterator[None]:
        """Keep a cursor request outstanding on a stationary Mock cell."""
        frame = self.observation()["observation"]
        packet = core.encode_execution_command({
            "api_version": EXECUTION_COMMAND_VERSION,
            "command": "observation",
            "after_application_start_id": application_start_id,
            "after_source_epoch": frame["source_epoch"],
            "after_source_sequence": frame["source_sequence"],
        })
        with self._probe_root.socket_address(EXECUTION_OBSERVATION_SOCKET_FILE) as address:
            with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as view:
                # One padded FlatBuffer occupies half the Linux send buffer.
                # A Unix seqpacket socket becomes writable again below a
                # quarter, so writability proves the host took this packet.
                view.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 1)
                size = view.getsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF)
                view.connect(address)
                view.sendall(packet.ljust(size // 2, b"\0"))
                readable, writable, _ = select.select([view], [view], [])
                assert writable and not readable
                yield
                assert not select.select([view], [], [], 0)[0]

    def _exchange(self, command: dict[str, Any]) -> dict[str, Any]:
        return self._exchange_on(command, self._socket_path)

    def _exchange_on(self, command: dict[str, Any], socket_path: Path) -> dict[str, Any]:
        """One command frame on ``socket_path`` and its decoded answer."""

        try:
            encoded = core.encode_execution_command(command)
        except core.GatewayError as error:
            raise gateway_api_error(error) from error
        try:
            with self._probe_root.socket_address(Path(socket_path).name) as address:
                with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as client:
                    client.setsockopt(
                        socket.SOL_SOCKET, socket.SO_RCVBUF, core.MAXIMUM_EXECUTION_RESPONSE_BYTES
                    )
                    client.settimeout(self._timeout_seconds)
                    client.connect(address)
                    client.settimeout(None)
                    client.send(encoded)
                    payload, _ancillary, flags, _address = client.recvmsg(
                        core.MAXIMUM_EXECUTION_RESPONSE_BYTES
                    )
        except OSError as error:
            raise HeadlessApiError(
                "execution_owner_unavailable", f"probe transport failed: {error}"
            ) from error
        return _decode_probe_response(payload, flags)


def _decode_probe_response(payload: bytes, flags: int) -> dict[str, Any]:
    """The host's answer to one packet, checked against the version the host
    sends for it: its cell-admission codec answers the cell-admission
    commands with the cell-admission response version
    (``kCellAdmissionResponseApiVersion``); every other answer carries the
    execution response version."""

    if flags & socket.MSG_TRUNC or not payload:
        raise HeadlessApiError(
            "execution_command_response_invalid",
            "execution response is empty or oversized",
        )
    try:
        response = core.decode_execution_reply(payload)
    except core.GatewayError as error:
        raise gateway_api_error(error) from error
    expected = (
        CELL_ADMISSION_RESPONSE_VERSION
        if response.get("command") in CELL_ADMISSION_COMMANDS
        else EXECUTION_RESPONSE_VERSION
    )
    if response["api_version"] != expected:
        raise HeadlessApiError(
            "execution_command_response_invalid",
            "execution response version is unsupported",
        )
    return response


__all__ = ["HostProbe"]
