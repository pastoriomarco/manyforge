from __future__ import annotations

import asyncio
import json
import logging
from pathlib import Path
import threading
from typing import Any

import pytest
from fastapi import WebSocketDisconnect
from starlette.datastructures import Address

from manyforge_composer.backend import headless_ws
from manyforge_composer.backend.log_throttle import ThrottledLog
from manyforge_composer.backend.headless_ws import (
    HeadlessStateSource,
    serve_headless_state,
)
from manyforge_composer.backend.state import ComposerState
from manyforge_headless_api.client import CLIENT_ADDRESS_HEADER
from manyforge_headless_api.control_protocol import ExecutionControlDeltaDTO


class _Client:
    control_websocket_url = "ws://headless.test/ws/control"

    def __getattr__(self, name: str) -> Any:
        raise AssertionError(f"control proxy must not poll {name}")


class _Admission:
    application_start_id = 0x3F9A0000000000A1


def _source() -> HeadlessStateSource:
    state = ComposerState(application_start_id=0x3F9A0000000000A1)
    return HeadlessStateSource(
        _Client(),  # type: ignore[arg-type]
        admission=_Admission(),  # type: ignore[arg-type]
        workspace=state.authoring_workspace,
        apply_commands=state.apply_commands,
    )


def _owner_snapshot() -> str:
    return json.dumps(
        {
            "message_kind": "snapshot",
            "control_session_number": 1,
            "server_sequence": "1",
            "received_client_sequence": None,
            "control": {"execution_control_revision": 1},
            "shell": {"component_overview": {"readiness": "ready"}},
            "complete": True,
        }
    )


def test_source_only_enriches_owner_frames_and_performs_no_http_reads() -> None:
    source = _source()
    enriched, header = source.enrich(_owner_snapshot())
    first = json.loads(enriched)
    second_value = json.loads(_owner_snapshot())
    second_value["message_kind"] = "delta"
    second_payload = json.dumps(second_value)

    assert first["control"] == {"execution_control_revision": 1}
    assert first["shell"]["schema_version"] == (
        "manyforge.composer_headless_state.v4"
    )
    # The Apply-level rows (OD-214), none yet.
    assert first["shell"]["apply_commands"] == {"in_progress": None, "ended": []}
    # Composer's own `A` replaces the per-process snapshot epoch (D9).
    assert first["shell"]["application_start_id"] == "3f9a0000000000a1"
    assert "receiver_epoch" not in first["shell"]
    assert first["shell"]["snapshot_sequence"] == 1
    assert first["shell"]["authoring_workspace"]["program_draft_revision"] == 0
    assert first["shell"]["authoring_workspace"]["workspace_revision"] == 1
    assert first["shell"]["complete"] is True
    # The session header the local deltas copy (no state frame parsed again).
    owner = json.loads(_owner_snapshot())
    assert header == {
        name: owner[name]
        for name in ("control_session_number", "server_sequence")
    }
    assert source.enrich(second_payload) == (second_payload, None)


def test_source_forwards_receipts_without_reencoding_them() -> None:
    source = _source()
    receipt = '{ "schema_version":"manyforge.execution_control.v7", "message_kind":"command_receipt" }'

    assert source.enrich(receipt) == (receipt, None)


def test_actual_local_delta_matches_the_public_dto_without_an_owner_claim() -> None:
    source = _source()
    template = json.loads(_owner_snapshot())
    template["state_sequence"] = "7"
    template["received_client_sequence"] = "11"
    local = json.loads(source.local_delta(template))
    assert ExecutionControlDeltaDTO.model_validate(local).model_dump(mode="json") == local
    assert "state_sequence" not in local
    assert "received_client_sequence" not in local
    assert local["control"] is None
    assert local["shell"]["complete"] is False
    fixture = json.loads((Path(__file__).parents[2] / "manyforge_headless_api/tests/fixtures/control-v2-local-delta.json").read_text())
    # Only runtime identities/revisions vary. The real producer must have
    # exactly the same wire shape consumed by Python and the browser.
    expected = fixture["local_delta"]
    assert set(local) == set(expected)
    assert set(local["shell"]) == set(expected["shell"])
    for key in ("message_kind", "event_class", "control"):
        assert local[key] == expected[key]


class _Upstream:
    def __init__(self, *, wait_for_browser: bool) -> None:
        self.wait_for_browser = wait_for_browser
        self.browser_message = asyncio.Event()
        self.sent: list[str] = []
        self.yielded = False
        self.never = asyncio.Event()

    async def __aenter__(self) -> "_Upstream":
        return self

    async def __aexit__(self, *_args: Any) -> None:
        return None

    async def send(self, message: str) -> None:
        self.sent.append(message)
        self.browser_message.set()

    def __aiter__(self) -> "_Upstream":
        return self

    async def __anext__(self) -> str:
        if self.yielded:
            await self.never.wait()
            raise StopAsyncIteration
        if self.wait_for_browser:
            await self.browser_message.wait()
        self.yielded = True
        return _owner_snapshot()


class _Browser:
    def __init__(self, command: str, *, block_send: bool = False) -> None:
        self.command = command
        self.block_send = block_send
        self.accepted = False
        self.closed = False
        self.received = False
        self.send_started = asyncio.Event()
        self.release_send = asyncio.Event()
        self.sent: list[dict[str, Any]] = []
        self.never = asyncio.Event()
        # Starlette's peer address; the proxy forwards its host upstream.
        self.client = Address("192.0.2.7", 50123)

    async def accept(self) -> None:
        self.accepted = True

    async def receive_text(self) -> str:
        if not self.received:
            if self.block_send:
                await self.send_started.wait()
            self.received = True
            return self.command
        await self.never.wait()
        raise WebSocketDisconnect()

    async def send_text(self, message: str) -> None:
        self.send_started.set()
        if self.block_send:
            await self.release_send.wait()
        self.sent.append(json.loads(message))
        raise WebSocketDisconnect()

    async def close(self, *_args: Any, **_kwargs: Any) -> None:
        self.closed = True


def test_proxy_forwards_both_directions_and_releases_demand(
    monkeypatch,
) -> None:
    async def exercise() -> None:
        upstream = _Upstream(wait_for_browser=True)
        connection_options: dict[str, Any] = {}

        def connect(*_args: Any, **kwargs: Any) -> _Upstream:
            connection_options.update(kwargs)
            return upstream

        monkeypatch.setattr(
            headless_ws,
            "connect_websocket",
            connect,
        )
        source = _source()
        browser = _Browser('{"message_kind":"client_hello"}')
        await serve_headless_state(browser, source)  # type: ignore[arg-type]

        assert browser.accepted and browser.closed
        assert upstream.sent == ['{"message_kind":"client_hello"}']
        assert browser.sent[0]["message_kind"] == "snapshot"
        assert browser.sent[0]["shell"]["application_start_id"] == "3f9a0000000000a1"
        assert connection_options["compression"] is None
        assert connection_options["additional_headers"] == {CLIENT_ADDRESS_HEADER: "192.0.2.7"}
        assert not source._local_subscriptions  # noqa: SLF001

    asyncio.run(exercise())


@pytest.mark.parametrize(
    "command_kind", ["program_run", "program_resume_halt", "execution_recovery"]
)
def test_proxy_refuses_execution_start_that_bypasses_composer_admission(
    monkeypatch, command_kind: str,
) -> None:
    async def exercise() -> None:
        upstream = _Upstream(wait_for_browser=True)
        monkeypatch.setattr(
            headless_ws, "connect_websocket", lambda *_args, **_kwargs: upstream
        )
        browser = _Browser(json.dumps({
            "message_kind": "command",
            "command": {
                "command_envelope": {"command_kind": command_kind},
            },
        }))
        await asyncio.wait_for(serve_headless_state(browser, _source()), 0.5)  # type: ignore[arg-type]
        assert browser.closed
        assert upstream.sent == []

    asyncio.run(exercise())


def test_slow_browser_output_cannot_block_command_ingress(monkeypatch) -> None:
    async def exercise() -> None:
        upstream = _Upstream(wait_for_browser=False)
        monkeypatch.setattr(
            headless_ws,
            "connect_websocket",
            lambda *_args, **_kwargs: upstream,
        )
        source = _source()
        browser = _Browser("stop-command", block_send=True)
        task = asyncio.create_task(
            serve_headless_state(browser, source)  # type: ignore[arg-type]
        )
        await asyncio.wait_for(browser.send_started.wait(), 0.2)
        await asyncio.wait_for(upstream.browser_message.wait(), 0.2)
        assert upstream.sent == ["stop-command"]
        browser.release_send.set()
        await asyncio.wait_for(task, 0.5)

    asyncio.run(exercise())


def test_a_slow_browser_send_keeps_the_connection_and_is_recorded(
    monkeypatch, caplog,
) -> None:
    """A send slower than the old 0.25 s bound no longer ends the session."""

    class _SlowBrowser(_Browser):
        async def send_text(self, message: str) -> None:
            self.send_started.set()
            await self.release_send.wait()
            self.sent.append(json.loads(message))

    async def exercise() -> None:
        upstream = _Upstream(wait_for_browser=False)
        monkeypatch.setattr(
            headless_ws,
            "connect_websocket",
            lambda *_args, **_kwargs: upstream,
        )
        monkeypatch.setattr(headless_ws, "_SEND_LOG", ThrottledLog(min_interval_s=5.0))
        browser = _SlowBrowser("stop-command")
        task = asyncio.create_task(
            serve_headless_state(browser, _source())  # type: ignore[arg-type]
        )
        await asyncio.wait_for(browser.send_started.wait(), 0.2)
        await asyncio.sleep(0.4)
        assert not task.done()
        assert not browser.closed
        browser.release_send.set()
        while not browser.sent:
            await asyncio.sleep(0.01)
        assert browser.sent[0]["message_kind"] == "snapshot"
        assert not task.done()
        task.cancel()
        with pytest.raises(asyncio.CancelledError):
            await task

    assert headless_ws._SEND_TIMEOUT_SECONDS == 30.0  # noqa: SLF001
    with caplog.at_level(logging.WARNING):
        asyncio.run(exercise())
    records = [
        record.getMessage() for record in caplog.records
        if "control proxy browser send slow" in record.getMessage()
    ]
    assert len(records) == 1
    assert "control_session_number=1" in records[0]
    assert "message_kind=snapshot" in records[0]


def test_local_draft_wake_emits_one_resequenced_latest_shell(
    monkeypatch,
) -> None:
    class _TwoFrameBrowser(_Browser):
        async def send_text(self, message: str) -> None:
            self.sent.append(json.loads(message))
            if len(self.sent) == 2:
                raise WebSocketDisconnect()

    async def exercise() -> None:
        upstream = _Upstream(wait_for_browser=False)
        monkeypatch.setattr(
            headless_ws,
            "connect_websocket",
            lambda *_args, **_kwargs: upstream,
        )
        source = _source()
        browser = _TwoFrameBrowser('{"message_kind":"client_hello"}')
        task = asyncio.create_task(
            serve_headless_state(browser, source)  # type: ignore[arg-type]
        )
        # A proxy that ends before its first frame ends the wait too; awaiting
        # the task below then raises its error instead of spinning forever.
        while not browser.sent and not task.done():
            await asyncio.sleep(0)
        source.notify_local_state_change()
        await asyncio.wait_for(task, 0.5)

        identity = source._workspace.identity()  # noqa: SLF001
        assert [frame["server_sequence"] for frame in browser.sent] == ["1", "2"]
        assert browser.sent[1]["message_kind"] == "delta"
        assert browser.sent[1]["event_class"] == "cold"
        assert browser.sent[1]["control"] is None
        assert browser.sent[1]["shell"]["complete"] is False
        assert browser.sent[1]["shell"]["snapshot_sequence"] == 2
        assert browser.sent[1]["shell"] == {
            "complete": False,
            "authoring_workspace": {
                "workspace_epoch": identity.workspace_epoch,
                "workspace_revision": identity.workspace_revision,
                "program_draft_id": identity.program_draft_id,
                "program_draft_revision": identity.program_draft_revision,
                "deployment_draft_id": identity.deployment_draft_id,
                "deployment_draft_revision": identity.deployment_draft_revision,
            },
            "authoring_workspace_containment": None,
            "application_start_id": "3f9a0000000000a1",
            "apply_commands": {"in_progress": None, "ended": []},
            "schema_version": "manyforge.composer_headless_state.v4",
            "snapshot_sequence": 2,
        }
        assert not source._local_subscriptions  # noqa: SLF001

    asyncio.run(exercise())


def test_two_browsers_coalesce_wakes_and_publish_the_newest_identity(
    monkeypatch,
) -> None:
    """Two clients share one owner: each wake collapses and carries the newest identity."""

    class _StopAfterDeltas(_Browser):
        def __init__(self) -> None:
            super().__init__('{"message_kind":"client_hello"}')
            self.deltas = 0
            self.ready = asyncio.Event()
            self.first_delta = asyncio.Event()

        async def send_text(self, message: str) -> None:
            self.sent.append(json.loads(message))
            self.ready.set()
            if json.loads(message).get("message_kind") == "delta":
                self.deltas += 1
                if self.deltas == 1:
                    self.first_delta.set()
                if self.deltas == 2:
                    raise WebSocketDisconnect()

    async def exercise() -> None:
        def _connect(*_args, **_kwargs) -> _Upstream:
            # Each browser owns its own owner-side session; one shared upstream
            # would deliver the snapshot to only one of them.
            return _Upstream(wait_for_browser=False)

        monkeypatch.setattr(headless_ws, "connect_websocket", _connect)
        source = _source()
        first = _StopAfterDeltas()
        second = _StopAfterDeltas()
        tasks = [
            asyncio.create_task(serve_headless_state(first, source)),  # type: ignore[arg-type]
            asyncio.create_task(serve_headless_state(second, source)),  # type: ignore[arg-type]
        ]

        await asyncio.wait_for(
            asyncio.gather(first.ready.wait(), second.ready.wait()),
            0.5,
        )

        # Three commits raise three wakes before either browser is served. Each
        # subscription holds one pending event, so one delta is published per
        # browser per wake round instead of three.
        source.notify_local_state_change()
        source.notify_local_state_change()
        source.notify_local_state_change()
        await asyncio.wait_for(
            asyncio.gather(first.first_delta.wait(), second.first_delta.wait()),
            0.5,
        )
        source.notify_local_state_change()
        source.notify_local_state_change()
        source.notify_local_state_change()

        await asyncio.wait_for(asyncio.gather(*tasks), 0.5)

        deltas = [
            frame
            for frame in first.sent + second.sent
            if frame.get("message_kind") == "delta"
        ]
        assert len(deltas) == 4
        identities = [
            (
                frame["shell"]["authoring_workspace"]["workspace_epoch"],
                frame["shell"]["authoring_workspace"]["workspace_revision"],
            )
            for frame in deltas
        ]
        # Every delta names the shared workspace epoch, and no later frame
        # regresses the revision.
        assert all(epoch == identities[0][0] for epoch, _revision in identities)
        revisions = [revision for _epoch, revision in identities]
        assert revisions == sorted(revisions)
        assert not source._local_subscriptions  # noqa: SLF001

    asyncio.run(exercise())


def test_state_enrichment_cannot_block_command_ingress(monkeypatch) -> None:
    class _GatedBrowser(_Browser):
        def __init__(self) -> None:
            super().__init__("stop-command")
            self.command_ready = asyncio.Event()

        async def receive_text(self) -> str:
            await self.command_ready.wait()
            return await super().receive_text()

    async def exercise() -> None:
        upstream = _Upstream(wait_for_browser=False)
        monkeypatch.setattr(
            headless_ws,
            "connect_websocket",
            lambda *_args, **_kwargs: upstream,
        )
        source = _source()
        enrich_started = threading.Event()
        release_enrich = threading.Event()
        original_enrich = source.enrich

        def slow_enrich(payload: str) -> str:
            enrich_started.set()
            release_enrich.wait(timeout=1.0)
            return original_enrich(payload)

        monkeypatch.setattr(source, "enrich", slow_enrich)
        browser = _GatedBrowser()
        task = asyncio.create_task(
            serve_headless_state(browser, source)  # type: ignore[arg-type]
        )
        try:
            assert await asyncio.to_thread(enrich_started.wait, 0.2)
            browser.command_ready.set()
            await asyncio.wait_for(upstream.browser_message.wait(), 0.2)
            assert upstream.sent == ["stop-command"]
        finally:
            release_enrich.set()
        await asyncio.wait_for(task, 0.5)

    asyncio.run(exercise())


def test_oversized_browser_message_is_rejected_before_upstream_send(
    monkeypatch,
) -> None:
    async def exercise() -> None:
        upstream = _Upstream(wait_for_browser=True)
        monkeypatch.setattr(
            headless_ws,
            "connect_websocket",
            lambda *_args, **_kwargs: upstream,
        )
        source = _source()
        browser = _Browser("x" * (64 * 1024 + 1))
        await asyncio.wait_for(
            serve_headless_state(browser, source),  # type: ignore[arg-type]
            0.5,
        )
        assert upstream.sent == []
        assert browser.closed

    asyncio.run(exercise())


@pytest.mark.parametrize(
    "command_kind", ["program_motion_stop", "operation_stop", "stop_all", "halt"]
)
def test_oversized_stop_frame_is_forwarded_before_the_size_check(
    monkeypatch, command_kind: str,
) -> None:
    """PD-6: a Stop frame reaches Headless before this relay's size check;
    the relay then ends the session on the size check as before."""

    async def exercise() -> None:
        upstream = _Upstream(wait_for_browser=True)
        monkeypatch.setattr(
            headless_ws, "connect_websocket", lambda *_args, **_kwargs: upstream
        )
        frame = json.dumps({
            "message_kind": "command",
            "command": {
                "command_envelope": {"command_kind": command_kind},
                "payload": {"padding": "x" * (64 * 1024)},
            },
        })
        browser = _Browser(frame)
        await asyncio.wait_for(serve_headless_state(browser, _source()), 0.5)  # type: ignore[arg-type]
        assert upstream.sent == [frame]
        assert browser.closed

    asyncio.run(exercise())


def test_an_apply_row_change_wakes_each_browser_and_rides_the_local_shell() -> None:
    # OD-214: Apply, Load, New and Revert rows are pushed with the shell.
    async def exercise() -> None:
        source = _source()
        subscription = await source.acquire()
        source._apply_commands.rows.accept(  # noqa: SLF001
            "scenario_new", "a" * 32, step=None, step_source=None
        )
        await asyncio.wait_for(subscription.wake.wait(), 0.5)
        shell = source._local_shell(complete=False)  # noqa: SLF001
        row = shell["apply_commands"]["in_progress"]
        assert (row["kind"], row["request_key"], row["end"]) == ("scenario_new", "a" * 32, None)
        await source.release(subscription)
        await source.close()

    asyncio.run(exercise())
