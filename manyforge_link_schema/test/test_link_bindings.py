"""The generated Pydantic bindings of the link schemas (OD-470 (ag)).

Round-trips the real-producer fixtures (the ones test_link_schema_fixtures.cpp
reads, P1 included) and a few whole messages through the generated models: parse, then
dump, gives the same canonical JSON value; unknown members, nulls in
omittable members and wrong `api_version`s are refused. Pure Python
(pydantic v2); run with `python3 -m pytest manyforge_link_schema/test/test_link_bindings.py`.
"""

from __future__ import annotations

import copy
import importlib
import json
import os
import pkgutil
import subprocess
import sys
from pathlib import Path

import tempfile

import pytest

PACKAGE = Path(__file__).resolve().parents[1]
TOOL = PACKAGE / "tools" / "generate_link_bindings.py"
# OD-470 (bb): the package is generated at build time, never checked in. The
# build's copy (CMake target manyforge_link_schema_python) when named, else
# one generated here.
_BUILT = os.environ.get("MANYFORGE_LINK_SCHEMA_PYTHON_DIR")
if _BUILT is None:
    _BUILT = tempfile.mkdtemp(prefix="link-bindings-")
    subprocess.run([sys.executable, str(TOOL), "--python-out", _BUILT], check=True)
sys.path.insert(0, _BUILT)
sys.path.insert(0, str(PACKAGE / "tools"))

pydantic = pytest.importorskip("pydantic", minversion="2.7")
from pydantic import TypeAdapter, ValidationError  # noqa: E402

import manyforge_link_schema  # noqa: E402
from fbs_model import load  # noqa: E402
from manyforge_link_schema._runtime import LinkModel  # noqa: E402

FIXTURES = PACKAGE.parent / "manyforge_program_engine" / "test" / "fixtures" / "real_producers"
MODULES = {m.name: importlib.import_module(f"manyforge_link_schema.{m.name}")
           for m in pkgutil.iter_modules(manyforge_link_schema.__path__)}
SCHEMA = load(sorted((PACKAGE / "schema").glob("*.fbs")))

# The request row of each L1 accepted/result fixture (test_link_schema_fixtures.cpp kL1Rows).
L1_ROWS = {
    "apply_operation_recovery_accepted": ("L1Result", "robot_apply_operation_recovery"),
    "apply_operation_recovery_refused": ("L1Result", "robot_apply_operation_recovery"),
    "cell_admission_acquire_claim": ("L1Result", "run_cell_admission_acquire"),
    "cell_admission_release": ("L1Result", "run_cell_admission_release"),
    "motion_interrupted_resident": ("L1Result", "robot_submit"),
    "motion_interrupted_retired": ("L1Result", "robot_submit"),
    "motion_succeeded": ("L1Result", "robot_submit"),
    "open_run_waits_for_scope": ("L1Result", "run_open_run"),
    "open_run_with_scope": ("L1Result", "run_open_run"),
    "plan_pick_accepted": ("L1Accepted", "planner_plan_pick"),
    "plan_place_failed": ("L1Result", "planner_plan_place"),
    "query_target_io_fresh": ("L1Result", "io_query_target"),
    "query_target_io_stale": ("L1Result", "io_query_target"),
    "read_manual_handover_clear": ("L1Result", "run_read_manual_handover"),
    "read_manual_handover_held": ("L1Result", "run_read_manual_handover"),
    "robot_reset_accepted": ("L1Accepted", "robot_reset"),
    "robot_reset_retained": ("L1Result", "robot_reset"),
    "robot_reset_succeeded": ("L1Result", "robot_reset"),
    "robot_reset_superseded": ("L1Result", "robot_reset"),
    "robot_reset_unknown": ("L1Result", "robot_reset"),
    "set_io_output_succeeded": ("L1Result", "io_set_io_output"),
    "set_io_output_unknown": ("L1Result", "io_set_io_output"),
    "simulation_reset_interrupted": ("L1Result", "simulator_simulation_reset"),
    "simulation_reset_succeeded": ("L1Result", "simulator_simulation_reset"),
    "simulation_set_entity_pose_succeeded": ("L1Result", "simulator_simulation_set_entity_pose"),
    "simulation_set_state_succeeded": ("L1Result", "simulator_simulation_set_state"),
    "simulation_step_failed": ("L1Result", "simulator_simulation_step"),
    "simulation_step_succeeded": ("L1Result", "simulator_simulation_step"),
    "stop_program_selection_accepted": ("L1Accepted", "run_stop_program_selection"),
    "stop_result_contained": ("L1Result", "robot_stop"),
    "stop_result_uncontained": ("L1Result", "robot_stop"),
}
# Fixtures that disagree with their real producer (test_link_schema_fixtures.cpp kKnownDefects).
KNOWN_DEFECTS = {"cell_pending", "cell_retired", "l3/model_result_ok"}


def generated(name: str):
    """A generated model or alias by name."""
    for module in MODULES.values():
        if name in vars(module):
            return vars(module)[name]
    raise KeyError(name)


def arm_table(union: str, arm: str, by_json: bool = False) -> str:
    for value in SCHEMA.enums[union].values[1:]:
        if (value.json if by_json else value.name) == arm:
            return value.table
    raise KeyError(f"{union}.{arm}")


def round_trip(type_, body):
    adapter = TypeAdapter(type_)
    return adapter.dump_python(adapter.validate_python(body), mode="json")


def manifest(link: str) -> list[dict]:
    return json.loads((FIXTURES / link / "manifest.json").read_text())["fixtures"]


def test_every_model_builds():
    count = 0
    for module in MODULES.values():
        for value in vars(module).values():
            if isinstance(value, type) and issubclass(value, LinkModel) and value.__module__ == module.__name__:
                value.model_rebuild()
                count += 1
    assert count > 1000


@pytest.mark.parametrize("row", manifest("l1"), ids=lambda row: Path(row["file"]).stem)
def test_l1_real_producer_bodies_round_trip(row):
    kind = Path(row["file"]).stem
    frame = json.loads((FIXTURES / row["file"]).read_text())
    if frame["type"] == "fact":
        body = {k: frame[k] for k in ("subject", "value") if k in frame}
        table = arm_table("L1Fact", frame["fact"], by_json=True)
    elif frame["type"] == "result" and not frame["ok"]:
        body, table = frame["error"], "LinkError"
    else:
        union, arm = L1_ROWS[kind]
        body, table = frame["value"], arm_table(union, arm)
    if kind in KNOWN_DEFECTS:
        with pytest.raises(ValidationError):
            round_trip(generated(table), body)
        return
    assert round_trip(generated(table), body) == body


@pytest.mark.parametrize("row", manifest("l3"), ids=lambda row: Path(row["file"]).stem)
def test_l3_real_producer_answers_round_trip(row):
    answer = json.loads((FIXTURES / row["file"]).read_text())
    if answer["ok"]:
        body, table = answer["value"], "ModelAssistantQueryModelResult"
    else:
        body, table = answer["error"], "LinkError"
    if f"l3/{Path(row['file']).stem}" in KNOWN_DEFECTS:
        with pytest.raises(ValidationError):
            round_trip(generated(table), body)
        return
    assert round_trip(generated(table), body) == body


@pytest.mark.parametrize("row", manifest("p1"), ids=lambda row: Path(row["file"]).stem)
def test_p1_real_producer_requests_round_trip(row):
    # OD-470 (aw) N8, (bb): today's P1 JSON {api_version, command, request}
    # (the `command` a view-only discriminator) round-trips unchanged.
    message = json.loads((FIXTURES / row["file"]).read_text())
    p1 = MODULES["p1"]
    assert p1.dump_P1Request(p1.parse_P1Request(message)) == message


COMMAND = MODULES["execution_command"]
REPLY = MODULES["execution_reply"]
COMMAND_SCHEMA_VERSION = int(SCHEMA.tables["ExecutionCommand"].attrs["schema_version"])
REPLY_SCHEMA_VERSION = int(SCHEMA.tables["ExecutionReply"].attrs["schema_version"])
ERROR = {"code": "c", "details": {}, "producer": "kernel"}
MESSAGES = [
    (COMMAND, "ExecutionCommand", {"api_version": "manyforge.execution_command.v5",
                                   "schema_version": COMMAND_SCHEMA_VERSION,
                                   "command": "cell_admission_get"}),
    # Refusals (test_link_schema_roundtrip.cpp EveryExecutionCommandAndReply).
    (REPLY, "ExecutionReply", {"api_version": "manyforge.execution_command_response.v7", "ok": False,
                               "schema_version": REPLY_SCHEMA_VERSION, "error": ERROR}),
    (REPLY, "ExecutionReply", {"api_version": "manyforge.execution_command_response.v7", "ok": False,
                               "schema_version": REPLY_SCHEMA_VERSION, "error": {**ERROR, "producer": "kernel"}}),
    (REPLY, "ExecutionReply", {"api_version": "manyforge.execution_command_response.v5", "ok": False,
                               "schema_version": REPLY_SCHEMA_VERSION, "command": "cell_admission_get",
                               "error": {**ERROR, "producer": "kernel"}}),
]


@pytest.mark.parametrize("module,root,message", MESSAGES)
def test_messages_round_trip(module, root, message):
    parsed = getattr(module, f"parse_{root}")(message)
    assert getattr(module, f"dump_{root}")(parsed) == message


def test_command_tag_selects_the_arm():
    parsed = COMMAND.parse_ExecutionCommand(MESSAGES[0][2])
    assert type(parsed).__name__ == "ExecutionCommand_cell_admission_get"
    assert parsed.command == "cell_admission_get"


@pytest.mark.parametrize("module,root,message", MESSAGES)
def test_unknown_members_are_refused(module, root, message):
    parse = getattr(module, f"parse_{root}")
    with pytest.raises(ValidationError):
        parse({**message, "unknown_member": 1})
    if "error" in message:
        nested = copy.deepcopy(message)
        nested["error"]["unknown_member"] = 1
        with pytest.raises(ValidationError):
            parse(nested)


def test_wrong_kinds_and_nulls_are_refused():
    message = MESSAGES[3][2]
    with pytest.raises(ValidationError):  # an omittable member is never null
        REPLY.parse_ExecutionReply({**message, "command": None})
    with pytest.raises(ValidationError):  # an enum outside its closed set
        REPLY.parse_ExecutionReply({**message, "command": "no_such_command"})
    with pytest.raises(ValidationError):  # strict: no bool for a string
        REPLY.parse_ExecutionReply({**message, "error": {**ERROR, "code": True}})
    with pytest.raises(ValidationError):  # a required member
        REPLY.parse_ExecutionReply({k: v for k, v in message.items() if k != "error"})


def test_api_version_is_checked():
    message = MESSAGES[0][2]
    with pytest.raises(ValidationError):
        COMMAND.parse_ExecutionCommand({k: v for k, v in message.items() if k != "api_version"})
    with pytest.raises(ValidationError):
        COMMAND.parse_ExecutionCommand({**message, "api_version": "manyforge.execution_command.v4"})


def test_wide_integers_are_text_beyond_the_safe_range():
    message = {**MESSAGES[1][2], "admission_generation": "9007199254740993"}
    parsed = REPLY.parse_ExecutionReply(message)
    assert parsed.admission_generation == 9007199254740993
    assert REPLY.dump_ExecutionReply(parsed) == message
    with pytest.raises(ValidationError):  # text only beyond 2^53 - 1
        REPLY.parse_ExecutionReply({**message, "admission_generation": "5"})
    assert REPLY.dump_ExecutionReply(REPLY.parse_ExecutionReply({**message, "admission_generation": 5}))[
        "admission_generation"] == 5


OBSERVATION = {"api_version": "manyforge.execution_command.v5", "schema_version": COMMAND_SCHEMA_VERSION,
               "command": "observation"}
CURSOR = ("after_application_start_id", "after_source_epoch", "after_source_sequence")


def test_the_observation_cursor_reads_absent_or_null_and_dumps_absent():
    """The lenient `absent_or_null` presence (C20, OD-492 A1/A3): a 0.4.2 sender
    wrote the cursor all-absent or all-null; both read as "no cursor"."""
    for given in ({}, {name: None for name in CURSOR}):
        parsed = COMMAND.parse_ExecutionCommand({**OBSERVATION, **given})
        assert COMMAND.dump_ExecutionCommand(parsed) == OBSERVATION
    cursor = {"after_application_start_id": "0" * 16, "after_source_epoch": "e", "after_source_sequence": 3}
    parsed = COMMAND.parse_ExecutionCommand({**OBSERVATION, **cursor})
    assert COMMAND.dump_ExecutionCommand(parsed) == {**OBSERVATION, **cursor}


def test_only_the_listed_members_are_lenient():
    lenient = {(t.name, f.name) for t in SCHEMA.tables.values() for f in t.fields
               if "absent_or_null" in f.attrs}
    assert len(lenient) == 9
    assert {name for table, name in lenient if table == "ObservationCommand"} == set(CURSOR)
    assert {name for table, name in lenient if table == "PlannerOverride"} == {
        "search", "optimize", "n", "collision_check_step_rad", "max_nodes"}
    assert ("MotionPayload", "planner") in lenient
