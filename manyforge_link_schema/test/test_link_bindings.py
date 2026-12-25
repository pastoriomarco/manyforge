"""The generated Pydantic bindings of the link schemas (OD-470 (ag)).

Round-trips the real-producer fixtures (the ones test_link_schema_fixtures.cpp
reads, P1 included) and a few whole messages through the generated models: parse, then
dump, gives the same canonical JSON value; unknown members, nulls in
omittable members and wrong `api_version`s are refused. Pure Python
(pydantic v2); run with `python3 -m pytest manyforge_link_schema/test/test_link_bindings.py`.
"""

from __future__ import annotations

import ast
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
    "apply_operation_recovery_accepted": ("L1Result", "target_apply_operation_recovery"),
    "apply_operation_recovery_refused": ("L1Result", "target_apply_operation_recovery"),
    "cell_admission_acquire_claim": ("L1Result", "run_cell_admission_acquire"),
    "cell_admission_release": ("L1Result", "run_cell_admission_release"),
    "close_operation_accepted": ("L1Result", "target_close_operation"),
    "close_operation_refused": ("L1Result", "target_close_operation"),
    "motion_interrupted_resident": ("L1Result", "target_submit"),
    "motion_interrupted_retired": ("L1Result", "target_submit"),
    "motion_succeeded": ("L1Result", "target_submit"),
    "open_run_waits_for_scope": ("L1Result", "run_open_run"),
    "open_run_with_scope": ("L1Result", "run_open_run"),
    "perception_mark_part": ("L1Result", "perception_mark_part"),
    "perception_observe_empty": ("L1Result", "perception_observe"),
    "perception_observe_interrupted": ("L1Result", "perception_observe"),
    "perception_observe_observed": ("L1Result", "perception_observe"),
    "perception_select_part": ("L1Result", "perception_select_part"),
    "plan_pick_accepted": ("L1Accepted", "planner_plan_pick"),
    "plan_place_failed": ("L1Result", "planner_plan_place"),
    "query_target_io_fresh": ("L1Result", "io_query_target"),
    "query_target_io_stale": ("L1Result", "io_query_target"),
    "read_manual_handover_clear": ("L1Result", "run_read_manual_handover"),
    "read_manual_handover_held": ("L1Result", "run_read_manual_handover"),
    "target_reset_accepted": ("L1Accepted", "target_reset"),
    "target_reset_retained": ("L1Result", "target_reset"),
    "target_reset_succeeded": ("L1Result", "target_reset"),
    "target_reset_superseded": ("L1Result", "target_reset"),
    "target_reset_unknown": ("L1Result", "target_reset"),
    "set_io_output_succeeded": ("L1Result", "io_set_io_output"),
    "set_io_output_unknown": ("L1Result", "io_set_io_output"),
    "set_io_outputs_mixed": ("L1Result", "io_set_io_outputs"),
    "simulation_reset_interrupted": ("L1Result", "simulator_simulation_reset"),
    "simulation_reset_succeeded": ("L1Result", "simulator_simulation_reset"),
    "simulation_set_entity_pose_succeeded": ("L1Result", "simulator_simulation_set_entity_pose"),
    "simulation_set_state_succeeded": ("L1Result", "simulator_simulation_set_state"),
    "simulation_step_failed": ("L1Result", "simulator_simulation_step"),
    "simulation_step_succeeded": ("L1Result", "simulator_simulation_step"),
    "stop_program_selection_accepted": ("L1Accepted", "run_stop_program_selection"),
    "stop_result_contained": ("L1Result", "target_stop"),
    "stop_result_uncontained": ("L1Result", "target_stop"),
}
# Fixtures that disagree with their real producer (test_link_schema_fixtures.cpp kKnownDefects).
KNOWN_DEFECTS: set[str] = set()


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
    (COMMAND, "ExecutionCommand", {"api_version": "manyforge.execution_command.v6",
                                   "schema_version": COMMAND_SCHEMA_VERSION,
                                   "command": "cell_admission_get"}),
    # Refusals (test_link_schema_roundtrip.cpp EveryExecutionCommandAndReply).
    (REPLY, "ExecutionReply", {"api_version": "manyforge.execution_command_response.v8", "ok": False,
                               "schema_version": REPLY_SCHEMA_VERSION, "error": ERROR}),
    (REPLY, "ExecutionReply", {"api_version": "manyforge.execution_command_response.v8", "ok": False,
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
    for obsolete in ("manyforge.execution_command.v4", "manyforge.execution_command.v5"):
        with pytest.raises(ValidationError):
            COMMAND.parse_ExecutionCommand({**message, "api_version": obsolete})


def test_wide_integers_are_text_beyond_the_safe_range():
    message = {**MESSAGES[1][2], "admission_generation": "9007199254740993"}
    parsed = REPLY.parse_ExecutionReply(message)
    assert parsed.admission_generation == 9007199254740993
    assert REPLY.dump_ExecutionReply(parsed) == message
    with pytest.raises(ValidationError):  # text only beyond 2^53 - 1
        REPLY.parse_ExecutionReply({**message, "admission_generation": "5"})
    assert REPLY.dump_ExecutionReply(REPLY.parse_ExecutionReply({**message, "admission_generation": 5}))[
        "admission_generation"] == 5


OBSERVATION = {"api_version": "manyforge.execution_command.v6", "schema_version": COMMAND_SCHEMA_VERSION,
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


@pytest.fixture
def canonical_rest_schema(tmp_path):
    from generate_link_bindings import View
    from generate_rest_schemas import canonical_definitions

    source = tmp_path / "example.fbs"
    text = '''namespace manyforge.link;
attribute "omittable";
attribute "nullable";
attribute "absent_or_null";
attribute "json_tag";
attribute "json_map";
attribute "json_tuple";
attribute "capacity";
/// Internal enum note.
/// @public Available modes.
enum Mode : ubyte { enabled = 1 }
table Rename { name:string (required); }
table SetCount { count:uint; }
union Change { rename:Rename, set_count:SetCount }
table Pair (json_tuple) { label:string (required); rank:uint; }
table PairEntry { key:Mode; value:Pair (nullable); }
/// @public Keep = null in the documentation.
/// Internal table note.
table Example {
  mode:Mode = null (omittable);
  ready:bool = null (nullable);
  count:uint = null (omittable);
  /// @public Total visible to the reader.
  /// Internal field note.
  total:uint = 7;
  cursor:string (absent_or_null);
  changes:[Change] (required, json_tag: "op", capacity: 2);
  pairs:[PairEntry] (required, json_map);
}
'''
    source.write_text(text, encoding="utf-8")
    view = View(load([source]))
    view.build()
    schema = canonical_definitions(view)
    assert source.read_text(encoding="utf-8") == text
    return schema


def test_rest_view_preserves_json_presence_and_public_descriptions(canonical_rest_schema):
    definitions = canonical_rest_schema["definitions"]
    body = definitions["manyforge_link_Example"]
    props = body["properties"]
    assert body["required"] == ["ready", "total", "changes", "pairs"]
    assert props["ready"] == {"anyOf": [{"type": "boolean"}, {"type": "null"}]}
    assert props["mode"] == {"$ref": "#/definitions/manyforge_link_Mode"}
    assert props["count"] == {"type": "integer", "minimum": 0, "maximum": 2**32 - 1}
    assert props["total"] == {**props["count"], "description": "Total visible to the reader."}
    assert props["cursor"] == {"anyOf": [{"type": "string"}, {"type": "null"}]}
    assert body["description"] == "Keep = null in the documentation."
    assert definitions["manyforge_link_Mode"] == {
        "type": "string", "enum": ["enabled"], "description": "Available modes."
    }
    assert "Internal" not in json.dumps(canonical_rest_schema)


def test_rest_view_preserves_tagged_union_vectors_and_typed_maps(canonical_rest_schema):
    definitions = canonical_rest_schema["definitions"]
    props = definitions["manyforge_link_Example"]["properties"]
    assert props["changes"] == {
        "type": "array", "items": {"$ref": "#/definitions/manyforge_link_Change"}, "maxItems": 2
    }
    assert definitions["manyforge_link_Change"] == {
        "anyOf": [{"$ref": "#/definitions/manyforge_link_Change_rename"},
                  {"$ref": "#/definitions/manyforge_link_Change_set_count"}]
    }
    for arm, field in (("rename", "name"), ("set_count", "count")):
        body = definitions[f"manyforge_link_Change_{arm}"]
        assert body["required"] == ["op", field]
        assert body["properties"]["op"] == {"const": arm}
        assert body["additionalProperties"] is False
    assert props["pairs"] == {
        "type": "object",
        "propertyNames": {"$ref": "#/definitions/manyforge_link_Mode"},
        "additionalProperties": {"anyOf": [{"$ref": "#/definitions/manyforge_link_Pair"}, {"type": "null"}]},
    }
    assert definitions["manyforge_link_Pair"] == {
        "type": "array", "prefixItems": [{"type": "string"}, props["count"]], "minItems": 2, "maxItems": 2
    }


def test_rest_view_validates_examples_in_the_mcp_dialect(canonical_rest_schema):
    jsonschema = pytest.importorskip("jsonschema")
    schema = {**canonical_rest_schema, "$ref": "#/definitions/manyforge_link_Example"}
    jsonschema.Draft202012Validator.check_schema(schema)
    validator = jsonschema.Draft202012Validator(schema)
    rename = {"op": "rename", "name": "new"}
    count = {"op": "set_count", "count": 2**32 - 1}
    valid = {"ready": None, "total": 7, "changes": [rename, count], "pairs": {"enabled": ["ranked", 0]}}
    validator.validate(valid)
    validator.validate({**valid, "ready": True, "mode": "enabled", "cursor": None, "pairs": {"enabled": None}})
    validator.validate({**valid, "count": 0, "changes": [], "pairs": {}})
    bad_records = [
        {key: value for key, value in valid.items() if key != "ready"},
        {**valid, "mode": None},
        {**valid, "count": None},
        {**valid, "total": 2**32},
        {**valid, "changes": [rename, count, rename]},
        {**valid, "changes": [{"name": "missing tag"}]},
        {**valid, "changes": [{"op": "unknown", "name": "wrong tag"}]},
        {**valid, "changes": [{"op": "set_count", "name": "crossed arms"}]},
        {**valid, "changes": [{**rename, "count": 0}]},
        {**valid, "changes": [{"op": "set_count", "count": -1}]},
        {**valid, "pairs": {"unknown": ["ranked", 0]}},
        {**valid, "pairs": {"enabled": [0, "wrong order"]}},
        {**valid, "pairs": {"enabled": ["too short"]}},
        {**valid, "pairs": {"enabled": ["too long", 0, 0]}},
        {**valid, "pairs": [{"key": "enabled", "value": ["wire entry", 0]}]},
    ]
    for record in bad_records:
        assert not validator.is_valid(record), record


def test_rest_schema_full_output_is_stable_and_all_roots_resolve():
    from generate_rest_schemas import render

    files = sorted((PACKAGE / "schema").glob("*.fbs"))
    first = render(files)
    assert render(files) == first
    definitions = json.loads(first)["definitions"]
    runtime = definitions["manyforge_link_RuntimeRead"]
    assert runtime["description"] == "Snapshot of the active cell's runtime state."
    assert runtime["properties"]["unavailable_sections"]["description"] == (
        "Sections whose data is unavailable in this snapshot."
    )
    manager = definitions["manyforge_link_ManagerStatusProjection"]
    assert "description" not in manager["properties"]["status"]
    assert "/// @public" not in first

    def refs(value):
        if isinstance(value, dict):
            if "$ref" in value:
                yield value["$ref"]
            for member in value.values():
                yield from refs(member)
        elif isinstance(value, list):
            for member in value:
                yield from refs(member)

    references = set(refs(definitions))
    assert references
    dangling = {ref for ref in references
                if not ref.startswith("#/definitions/") or ref.removeprefix("#/definitions/") not in definitions}
    assert not dangling

    # Read the literal route registries without importing either web service.
    for relative_path, registry in (
        ("manyforge_headless_api/read_schemas.py", "_READS"),
        ("manyforge_composer/backend/read_schemas.py", "COMPOSER_READS"),
    ):
        module = ast.parse((PACKAGE.parent / relative_path).read_text(encoding="utf-8"))
        (routes,) = [statement.value for statement in module.body
                     if (isinstance(statement, ast.Assign)
                         and any(isinstance(target, ast.Name) and target.id == registry
                                 for target in statement.targets))
                     or (isinstance(statement, ast.AnnAssign)
                         and isinstance(statement.target, ast.Name) and statement.target.id == registry)]
        roots = {f"manyforge_link_{name.removesuffix('[]')}" for name in ast.literal_eval(routes).values()
                 if name not in ("binary", "image")}
        assert roots
        assert roots <= definitions.keys()
