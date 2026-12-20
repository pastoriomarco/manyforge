from __future__ import annotations

import json
import fcntl
import os
from pathlib import Path
import subprocess
import sys
import uuid

import pytest

from scripts.lib import workbench_session as sessions


@pytest.fixture(autouse=True)
def roomy_disk(monkeypatch):
    """Selection checks the free-space floor first; these tests are not about it."""
    monkeypatch.setattr(sessions.run_session, "read_disk",
                        lambda _fd: sessions.run_session.DiskReading(10**15, 10**15, 10**6))


@pytest.fixture
def state(tmp_path: Path):
    root = tmp_path / "state"
    root.mkdir()
    descriptor = os.open(root, os.O_RDONLY | os.O_DIRECTORY)
    try:
        yield root, descriptor
    finally:
        os.close(descriptor)


def selected_docker(state):
    root, descriptor = state
    identity = uuid.uuid4().hex
    marker = sessions.prepare_session(root, identity, lock_fd=descriptor,
        process_boundary={"kind": "docker", "container_id": None})
    sessions.bind_container(root, identity, "a" * 64, lock_fd=descriptor)
    return root, descriptor, marker


def stopped_row(root: Path, marker: dict) -> dict:
    return {"Id": "a" * 64, "State": {"Status": "exited", "Running": False,
        "Paused": False, "Restarting": False}, "Config": {"Labels": {
            "manyforge.workbench-session": marker["session_id"]}},
        "Mounts": [{"Type": "bind", "Source": str(root),
            "Destination": "/tmp/manyforge-state"}]}


def test_killed_direct_launcher_does_not_let_compose_archive_a_live_child(state, monkeypatch):
    root, descriptor = state
    marker = sessions.prepare_session(root, uuid.uuid4().hex, lock_fd=descriptor)
    # Model a launcher killed after its child opens an owner journal: the root
    # lock disappears, while the child still owns the old file descriptor.
    fcntl.flock(descriptor, fcntl.LOCK_UN)
    journal = root / "current/program-cycle.sqlite3"
    child = subprocess.Popen([sys.executable, "-c",
        "import pathlib,sys; f=pathlib.Path(sys.argv[1]).open('wb'); "
        "f.write(b'old owner'); f.flush(); print('ready',flush=True); "
        "sys.stdin.readline(); f.close()", str(journal)],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    try:
        assert child.stdout is not None and child.stdout.readline() == "ready\n"
        inode = journal.stat().st_ino
        with pytest.raises(ValueError, match="termination is unproved"):
            sessions.prepare_docker_session(root, uuid.uuid4().hex, lock_fd=descriptor, docker_state={})
        assert child.poll() is None
        assert journal.stat().st_ino == inode
        assert journal.read_bytes() == b"old owner"
        assert not (root / "previous-runs").exists()
        assert sessions._marker(root / "current")["session_id"] == marker["session_id"]
    finally:
        child.communicate("finish\n", timeout=5)


def test_recorded_stopped_docker_occurrence_permits_selection(state, monkeypatch):
    root, descriptor, marker = selected_docker(state)
    current = sessions.prepare_docker_session(root, uuid.uuid4().hex, lock_fd=descriptor,
                                              docker_state=inspected(stopped_row(root, marker)))
    assert current["previous_session"]["session_id"] == marker["session_id"]
    assert current["process_boundary"] == {"kind": "docker", "container_id": None}


@pytest.mark.parametrize("change", ["running", "paused", "restarting", "foreign_label", "foreign_root", "foreign_id"])
def test_recorded_docker_must_be_exact_and_stopped(state, monkeypatch, change):
    root, descriptor, marker = selected_docker(state)
    row = stopped_row(root, marker)
    if change in {"running", "paused", "restarting"}:
        row["State"][{"running": "Running", "paused": "Paused", "restarting": "Restarting"}[change]] = True
    elif change == "foreign_label":
        row["Config"]["Labels"]["manyforge.workbench-session"] = uuid.uuid4().hex
    elif change == "foreign_root":
        row["Mounts"][0]["Source"] = str(root.parent / "foreign")
    else:
        row["Id"] = "b" * 64
    with pytest.raises(ValueError, match="live, changed or foreign"):
        sessions.prepare_docker_session(root, uuid.uuid4().hex, lock_fd=descriptor, docker_state=inspected(row))
    assert sessions._marker(root / "current")["session_id"] == marker["session_id"]


@pytest.mark.parametrize("inventory,permitted", [([], True), (None, False), (["a" * 64], False), (["invalid"], False)])
def test_removed_exact_occurrence_requires_successful_docker_authority(state, inventory, permitted):
    root, descriptor, marker = selected_docker(state)
    # inventory None: the listing failed; the occurrence is still listed, or the listing is malformed.
    docker_state = {} if inventory is None else {"all_container_ids": inventory}
    if permitted:
        sessions.prepare_docker_session(root, uuid.uuid4().hex, lock_fd=descriptor, docker_state=docker_state)
    else:
        with pytest.raises(ValueError, match="could not prove"):
            sessions.prepare_docker_session(root, uuid.uuid4().hex, lock_fd=descriptor, docker_state=docker_state)
        assert sessions._marker(root / "current")["session_id"] == marker["session_id"]


@pytest.mark.parametrize("captured", [False, True])
def test_removed_occurrence_warns_once_when_its_console_was_not_captured(state, monkeypatch, capsys, captured):
    root, descriptor, _ = selected_docker(state)
    # A partial capture or another container's capture is not this console.
    for name, identity in (("20261124T000000Z.partial", "a" * 64), ("20261124T000001Z", "b" * 64),
                           *((("20261124T000002Z", "a" * 64),) if captured else ())):
        (root / "evidence" / name).mkdir(parents=True)
        (root / "evidence" / name / "docker-inspect.json").write_text(json.dumps({"container_id": identity}))
    sessions.prepare_docker_session(root, uuid.uuid4().hex, lock_fd=descriptor,
                                    docker_state={"all_container_ids": []})
    warning = f"WARNING ManyForge previous container {'a' * 64} was removed without console evidence\n"
    assert capsys.readouterr().err == ("" if captured else warning)


def test_unbound_docker_crash_is_preserved(state, monkeypatch):
    root, descriptor = state
    marker = sessions.prepare_session(root, uuid.uuid4().hex, lock_fd=descriptor,
        process_boundary={"kind": "docker", "container_id": None})
    with pytest.raises(ValueError, match="termination is unproved"):
        sessions.prepare_docker_session(root, uuid.uuid4().hex, lock_fd=descriptor, docker_state={})
    assert sessions._marker(root / "current")["session_id"] == marker["session_id"]


def test_simulated_plc_settings_survive_a_session_switch(state):
    root, descriptor = state
    settings = root / "sim_plc"
    settings.mkdir()
    (settings / "plc_io.yaml").write_text("ready: false\n")
    sessions.prepare_session(root, uuid.uuid4().hex, lock_fd=descriptor)
    sessions.prepare_session(root, uuid.uuid4().hex, lock_fd=descriptor)
    assert (settings / "plc_io.yaml").read_text() == "ready: false\n"


def test_an_old_pre_session_layout_is_refused_and_preserved(state):
    root, descriptor = state
    (root / "program-cycle.sqlite3").write_bytes(b"preserved legacy")
    with pytest.raises(ValueError, match="unknown state-root entries preserved"):
        sessions.prepare_docker_session(root, uuid.uuid4().hex, lock_fd=descriptor, docker_state={})
    assert (root / "program-cycle.sqlite3").read_bytes() == b"preserved legacy"
    assert not (root / "current").exists()


def test_unmarked_current_needs_exact_stopped_capture(state):
    root, descriptor = state
    (root / "current").mkdir()
    (root / "current" / "program-cycle.sqlite3").write_bytes(b"preserved unmarked")
    with pytest.raises(ValueError, match="no exact stopped process-set proof"):
        sessions.prepare_docker_session(root, uuid.uuid4().hex, lock_fd=descriptor, docker_state={})
    receipt = root.parent / "docker-inspect.json"
    receipt.write_text(json.dumps({"container_id": "b" * 64,
        "state": {"running": False, "status": "exited"},
        "mounts": [{"Type": "bind", "Source": str(root), "Destination": "/tmp/manyforge-state"}]}))
    current = sessions.prepare_docker_session(root, uuid.uuid4().hex, lock_fd=descriptor, stopped_container_receipt=receipt, docker_state={})
    assert current["previous_session"]["shutdown"] == "unknown"
    assert (root / current["previous_session"]["archive_relative_path"] / "program-cycle.sqlite3").read_bytes() == b"preserved unmarked"


def test_direct_start_refuses_an_unclosed_previous_session(state):
    root, descriptor, marker = selected_docker(state)
    fcntl.flock(descriptor, fcntl.LOCK_UN)
    with pytest.raises(ValueError, match="cannot prove the previous unclosed process set stopped"):
        sessions.Session.direct(root)
    assert sessions._marker(root / "current")["session_id"] == marker["session_id"]


def test_direct_fresh_and_clean_closed_starts_remain_supported(state):
    root, _descriptor = state
    first = sessions.Session.direct(root)
    identity = first.marker["session_id"]
    first.stopped(verified=True)
    first.close()
    successor = sessions.Session.direct(root)
    try:
        assert successor.marker["previous_session"]["session_id"] == identity
        assert successor.marker["previous_session"]["shutdown"] == "clean"
    finally:
        successor.close()


def older_marker(state, *, container_id: str | None = "a" * 64):
    """A stopped, clean session of the earlier marker format (an older build)."""
    root, descriptor, marker = selected_docker(state)
    path = root / "current/session.json"
    older = json.loads(path.read_text())
    del older["application_end"], older["manager_exit"]
    older.update(schema_version="manyforge.workbench_session.v2", disposition="stopped",
                 shutdown="clean", process_boundary={"kind": "docker", "container_id": container_id})
    path.write_text(json.dumps(older))
    return root, descriptor, marker


def inspected(row: dict) -> dict:
    """The launcher's Docker facts when inspecting the recorded container answered ``row``."""
    return {"inspected": {"a" * 64: json.dumps(row)}}


def docker(row: dict | None, session_id: str, running_labelled: list[str] | None = None) -> dict:
    """Docker facts: inspect answers ``row`` (None: no such container, listing succeeds);
    ``running_labelled`` are the running containers carrying the session label."""
    state: dict = {"older_session_ids": {session_id: running_labelled or []}}
    if row is None:
        state["all_container_ids"] = []
    else:
        state.update(inspected(row))
    return state


@pytest.mark.parametrize("removed", [False, True])
def test_a_stopped_session_of_an_older_build_is_archived_and_the_start_proceeds(state, monkeypatch, capsys, removed):
    root, descriptor, marker = older_marker(state)
    identity = uuid.uuid4().hex
    current = sessions.prepare_docker_session(
        root, identity, lock_fd=descriptor,
        docker_state=docker(None if removed else stopped_row(root, marker), marker["session_id"]))
    assert current["session_id"] == identity
    assert sessions._marker(root / "current")["session_id"] == identity
    archive = current["previous_session"]["archive_relative_path"]
    assert (root / archive / "session.json").is_file()
    # The report names the same older marker format and archive as the line.
    assert current["previous_session"]["archived_older_marker"] == "manyforge.workbench_session.v2"
    assert f"was archived to {archive} at the upgrade." in current["previous_session"]["message"]
    line = capsys.readouterr().err.splitlines()[-1]
    assert line == ("ManyForge archived the previous session (marker manyforge.workbench_session.v2, "
                    f"an older build) to {root / archive}")


def test_an_older_session_without_a_bound_container_is_archived_when_none_of_its_containers_runs(state):
    root, descriptor, marker = older_marker(state, container_id=None)
    sessions.prepare_docker_session(root, uuid.uuid4().hex, lock_fd=descriptor,
                                    docker_state=docker(None, marker["session_id"]))


@pytest.mark.parametrize("live", ["running_container", "running_labelled", "docker_unavailable"])
def test_an_older_session_that_may_still_run_is_refused_with_guidance(state, monkeypatch, capsys, live):
    root, descriptor, marker = older_marker(state)
    row = stopped_row(root, marker)
    if live == "running_container":
        row["State"].update(Status="running", Running=True)
        facts = docker(row, marker["session_id"])
    elif live == "running_labelled":
        facts = docker(row, marker["session_id"], ["c" * 64])
    else:
        facts = {"inspected": {"a" * 64: None}, "older_session_ids": {marker["session_id"]: None}}
    before = (root / "current/session.json").read_bytes()
    with pytest.raises(sessions.SessionMarkerOutdated) as refused:
        sessions.prepare_docker_session(root, uuid.uuid4().hex, lock_fd=descriptor, docker_state=facts)
    message = str(refused.value)
    assert "manyforge.workbench_session.v2 (an older build)" in message
    assert "stop it with the build that started it" in message
    assert (root / "current/session.json").read_bytes() == before
    assert not (root / "previous-runs").exists() or not any((root / "previous-runs").iterdir())
    assert refused.value.code == "development_workbench_session_marker_outdated"


def test_an_unreadable_marker_keeps_the_proof_refusal(state, monkeypatch):
    root, descriptor, _ = selected_docker(state)
    (root / "current/session.json").write_text("{}")
    with pytest.raises(ValueError, match="no exact stopped process-set proof") as refused:
        sessions.prepare_docker_session(root, uuid.uuid4().hex, lock_fd=descriptor, docker_state={})
    assert not isinstance(refused.value, sessions.SessionMarkerOutdated)


@pytest.mark.parametrize("containers,permitted", [([], True), (None, False), (["a" * 64], False), ("missing", False)])
def test_unbound_docker_session_needs_docker_to_list_no_container_of_it(state, containers, permitted):
    # A start that failed before its container existed (for example the container
    # starter) leaves an unbound marker; Docker listing no container of the session,
    # running or stopped, proves no process of it ran.
    root, descriptor = state
    marker = sessions.prepare_session(root, uuid.uuid4().hex, lock_fd=descriptor,
        process_boundary={"kind": "docker", "container_id": None})
    docker_state = {} if containers == "missing" else {"session_containers": {marker["session_id"]: containers}}
    if permitted:
        current = sessions.prepare_docker_session(root, uuid.uuid4().hex, lock_fd=descriptor, docker_state=docker_state)
        assert current["previous_session"]["session_id"] == marker["session_id"]
    else:
        with pytest.raises(ValueError, match="termination is unproved"):
            sessions.prepare_docker_session(root, uuid.uuid4().hex, lock_fd=descriptor, docker_state=docker_state)
        assert sessions._marker(root / "current")["session_id"] == marker["session_id"]


def test_unbound_session_listing_names_only_its_own_session(state):
    root, descriptor = state
    marker = sessions.prepare_session(root, uuid.uuid4().hex, lock_fd=descriptor,
        process_boundary={"kind": "docker", "container_id": None})
    with pytest.raises(ValueError, match="termination is unproved"):
        sessions.prepare_docker_session(root, uuid.uuid4().hex, lock_fd=descriptor,
                                        docker_state={"session_containers": {uuid.uuid4().hex: []}})
    assert sessions._marker(root / "current")["session_id"] == marker["session_id"]
