"""The receiver's L3 answers and requests against the L3 schema (OD-499 (62) B14).

The pybind link (``manyforge_headless_py.ModelReceiverLink``) is the
receiver's generated-codec adapter: it hands each verified request over as
today's JSON view and writes each answer through the generated reader as the
L3Result value answering the request's command. These tests hold the Python
side to the same schema with the generated JSON-view models (OD-470 (bb)):
every answer the receiver produces parses as the result table of the command
it names, and the requests the receiver tests feed it parse as the request
tables the adapter decodes (C13: a stand-in matches the real peer).
"""

from __future__ import annotations

import importlib
import os
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any

from pydantic import TypeAdapter

from manyforge_model_receiver.receiver import ModelReceiver

from .test_model_service import (
    _assistant_projection,
    _call,
    _Link,
    _LateModelTransport,
    _ModelTransport,
    _query,
    _query_parameters,
    _request,
    _run,
    _SceneTransport,
    _scene_object,
    _selected_response,
    _selection_parameters,
    _service,
    _sphere_context,
)

_ROOT = Path(__file__).resolve().parents[2]
# OD-470 (bb): the package is generated at build time, never checked in. The
# build's copy (CMake target manyforge_link_schema_python) when named, else
# one generated here.
_BUILT = os.environ.get("MANYFORGE_LINK_SCHEMA_PYTHON_DIR")
if _BUILT is None:
    _BUILT = tempfile.mkdtemp(prefix="l3-bindings-")
    subprocess.run(
        [
            sys.executable,
            str(_ROOT / "manyforge_link_schema" / "tools" / "generate_link_bindings.py"),
            "--python-out",
            _BUILT,
        ],
        check=True,
    )
sys.path.insert(0, _BUILT)
_L3 = importlib.import_module("manyforge_link_schema.l3")

# l3.fbs: the L3Request value of each command and the L3Result value of the
# same name answering it.
_TABLES = {
    "assistant.query_model": ("ModelAssistantQueryModelCommand", "ModelAssistantQueryModelResult"),
    "assistant.build_scene_selection": (
        "ModelAssistantBuildSceneSelectionCommand",
        "ModelAssistantBuildSceneSelectionResult",
    ),
    "assistant.validate_scene_selection": (
        "ModelAssistantValidateSceneSelectionCommand",
        "ModelAssistantValidateSceneSelectionResult",
    ),
    "cancel": ("ModelCancelCommand", "ModelCancelResult"),
}


def _request_fits(request: dict[str, Any]) -> None:
    table = getattr(_L3, _TABLES[request["command"]][0])
    TypeAdapter(table).validate_python(request["members"])


def _answer_fits(command: str, value: dict[str, Any]) -> None:
    table = getattr(_L3, _TABLES[command][1])
    TypeAdapter(table).validate_python(value)


def test_node_answers_are_their_commands_result_tables() -> None:
    scene = _SceneTransport(
        [
            _scene_object("sphere_part", position=(0.4, -0.14, 0.009), shape="sphere"),
            _scene_object("cube_part", position=(0.4, 0.14, 0.009)),
        ]
    )
    service = _service(_ModelTransport([_selected_response()]), scene)
    build = _call(
        "assistant.build_scene_selection",
        _selection_parameters(),
        assistant_projection=_assistant_projection(),
        attempt="l3-build",
    )
    _request_fits(_request(build, 1))
    built = _run(service, build)
    built.pop("completed_at_s", None)
    _answer_fits("assistant.build_scene_selection", built)

    query = _query(_query_parameters(built["output"]), attempt="l3-query")
    _request_fits(_request(query, 2))
    completed = _run(service, query)
    completed.pop("completed_at_s", None)
    _answer_fits("assistant.query_model", completed)

    validate = _call(
        "assistant.validate_scene_selection",
        _selection_parameters(),
        blackboard={
            "selection_context_key": built["output"],
            "selection_response_key": completed["output"],
        },
        attempt="l3-validate",
    )
    _request_fits(_request(validate, 3))


def test_cancel_answers_name_their_commands_and_fit_the_schema() -> None:
    transport = _LateModelTransport(_selected_response())
    link = _Link()
    receiver = ModelReceiver(link, _service(transport))
    try:
        call = _query(_query_parameters(_sphere_context(with_cube=True)), attempt="l3-cancel")
        receiver.dispatch(_request(call, 1))
        assert transport.started.wait(timeout=1.0)
        cancel = {"request_id": 2, "command": "cancel", "members": {"target_request_id": 1}}
        _request_fits(cancel)
        receiver.dispatch(cancel)
        kind, value = link.wait(1)
        assert kind == "result"
        assert link.wait(2) == ("result", {})
        assert link.commands == {1: "assistant.query_model", 2: "cancel"}
        _answer_fits(link.commands[1], value)
        _answer_fits(link.commands[2], {})
    finally:
        transport.release.set()
        receiver.close()
