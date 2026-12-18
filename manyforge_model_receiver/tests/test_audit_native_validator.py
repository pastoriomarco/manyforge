"""The receiver's real records against the native History validator
(``ProgramModelAttemptEvent``), through the Manager's own History service and
the C++ audit client: producer and validator agree on the model attempt v3
and the scene-selection build summary v1 (OD-642)."""

from __future__ import annotations

from copy import deepcopy
import json
from pathlib import Path
import shutil
import tempfile
import time
from typing import Any, Iterator, Mapping

import pytest
import rfc8785

from manyforge_model_receiver.audit import (
    ManagerModelAttemptAuditSink,
    ModelAttemptAuditCommitError,
)
from manyforge_model_receiver.receiver import ModelReceiver
from manyforge_model_receiver.service import ModelNodeService
from manyforge_model_receiver.tests.test_model_service import (
    SCENE_SELECTION_BUILD_SCHEMA,
    _APPLICATION_START_ID,
    _assistant_projection,
    _call,
    _selection_parameters,
    _sphere_scene,
    _Link,
    _LateModelTransport,
    _LongFailureModelTransport,
    _ModelTransport,
    _SceneTransport,
    _failure,
    _keep_sphere_manifests,
    _query,
    _query_parameters,
    _request,
    _run,
    _selected_response,
    _sphere_context,
)
from manyforge_behavior.assistant_program_port import HeadlessProgramSceneSource

native = pytest.importorskip("manyforge_headless_py")


class _RecordingSink(ManagerModelAttemptAuditSink):
    def __init__(self, root: Path) -> None:
        super().__init__(root)
        self.records: list[dict[str, Any]] = []

    def commit(self, record: Mapping[str, Any]) -> str:
        self.records.append(deepcopy(dict(record)))
        return super().commit(record)


@pytest.fixture
def history() -> Iterator[tuple[Path, _RecordingSink]]:
    # A short path: the History socket lives under the run root.
    root = Path(tempfile.mkdtemp(prefix="mfh"))
    (root / "h").mkdir()
    service = native.HistoryService(str(root), str(root / "h"), _APPLICATION_START_ID)
    try:
        yield root, _RecordingSink(root)
    finally:
        service.close()
        shutil.rmtree(root, ignore_errors=True)


def _service(
    transport: _ModelTransport, sink: _RecordingSink, scene: _SceneTransport | None = None
) -> ModelNodeService:
    return _keep_sphere_manifests(
        ModelNodeService(
            transport,
            HeadlessProgramSceneSource(scene or _SceneTransport()),
            sink,
            application_start_id=_APPLICATION_START_ID,
        )
    )


def test_a_success_record_is_accepted(history: Any) -> None:
    _root, sink = history
    service = _service(_ModelTransport([_selected_response()]), sink)
    _run(service, _query(_query_parameters(_sphere_context()), attempt="native-ok"))
    (record,) = sink.records
    assert record["schema_version"] == "manyforge.program_model_attempt.v3"
    assert record["error"] is None and record["error_code"] is None
    assert "error_message" not in record


def test_a_transport_failure_with_outside_text_is_accepted(history: Any) -> None:
    _root, sink = history
    failure = _failure(
        _service(_LongFailureModelTransport(), sink),
        _query(_query_parameters(_sphere_context()), attempt="native-fail"),
    )
    assert failure.reason_code == "model_request_failed"
    (record,) = sink.records
    assert record["error_code"] == record["error"]["code"] == "model_request_failed"
    assert record["error"]["producer"] == "model_receiver"
    assert record["error"]["external_text"] == {"text": "x" * 6_000, "cut": False}
    assert failure.history_event_id is not None


def test_a_cancellation_record_is_accepted(history: Any) -> None:
    _root, sink = history
    transport = _LateModelTransport(_selected_response())
    link = _Link()
    receiver = ModelReceiver(link, _service(transport, sink))
    try:
        call = _query(_query_parameters(_sphere_context()), attempt="native-cancel")
        receiver.dispatch(_request(call, 1))
        assert transport.started.wait(timeout=1.0)
        receiver.dispatch({"request_id": 2, "command": "cancel", "members": {"target_request_id": 1}})
        assert link.wait(1)[0] == "result"
        transport.release.set()
        time.sleep(0.01)
    finally:
        transport.release.set()
        receiver.close()
    (record,) = sink.records
    assert record["outcome"] == "cancelled"
    # ManyForge's own prose is not recorded as text (C19).
    assert record["error"] == {
        "code": "model_request_cancelled",
        "details": {},
        "producer": "model_receiver",
    }


def test_the_v2_form_is_refused(history: Any) -> None:
    _root, sink = history
    service = _service(_ModelTransport([_selected_response()]), sink)
    _run(service, _query(_query_parameters(_sphere_context()), attempt="native-v2"))
    v2 = deepcopy(sink.records[0])
    v2["schema_version"] = "manyforge.program_model_attempt.v2"
    del v2["error"]
    v2["error_message"] = ""
    v2["model_attempt_id"] = "v2" + v2["model_attempt_id"][2:]
    # The sink sends only the two records it knows ...
    with pytest.raises(ModelAttemptAuditCommitError, match="not supported"):
        ManagerModelAttemptAuditSink(_root).commit(v2)
    # ... and History's own validator refuses the v2 form as well.
    envelope = json.loads(
        native.commit_program_model_attempt(
            str(_root), rfc8785.dumps(v2).decode("utf-8")
        )
    )
    assert envelope["ok"] is False
    assert isinstance(envelope["error"]["code"], str) and envelope["error"]["code"]


def test_a_build_summary_of_a_redacted_profile_is_stored(history: Any) -> None:
    """OD-642: the redacted profile keeps no arguments or prompts; the build's
    summary is accepted and stored by History all the same."""

    _root, sink = history
    service = _service(_ModelTransport(), sink, _sphere_scene())
    _run(
        service,
        _call(
            "assistant.build_scene_selection",
            _selection_parameters(),
            assistant_projection=_assistant_projection(),
            attempt="native-build",
        ),
    )
    (summary,) = sink.records
    assert summary["schema_version"] == SCENE_SELECTION_BUILD_SCHEMA
    assert summary["candidate_object_ids"] == ["cube_part", "sphere_part"]
    assert summary["manifest_digest"].startswith("sha256:")


def test_a_build_summary_beyond_the_program_value_bound_is_refused(history: Any) -> None:
    _root, sink = history
    service = _service(_ModelTransport(), sink, _sphere_scene())
    _run(
        service,
        _call(
            "assistant.build_scene_selection",
            _selection_parameters(),
            assistant_projection=_assistant_projection(),
            attempt="native-build-over",
        ),
    )
    over = deepcopy(sink.records[0])
    over["selection_build_id"] = "f" + over["selection_build_id"][1:]
    over["selection_request_text"] = "x" * 16_385
    with pytest.raises(ModelAttemptAuditCommitError):
        ManagerModelAttemptAuditSink(_root).commit(over)
