"""Per-node interrupt rules: catalog fields, condition validation, key union
and node outcome keys."""

from __future__ import annotations

from copy import deepcopy
from pathlib import Path
from typing import Any

import pytest

from manyforge_behavior.canonical_artifact import compute_content_identity, load_strict_json_yaml
from manyforge_behavior.catalog import NodeCatalog
from manyforge_behavior.catalog_schema import validate_value
from manyforge_behavior.interrupt_condition import (
    InterruptConditionError,
    check_condition_structure,
    condition_keys,
)
from manyforge_behavior.program import (
    INTERRUPT_KEY_INITIAL_REQUIRED,
    Program,
    ProgramValidationError,
    require_global_rule_keys,
    require_global_rule_operands,
    require_interrupt_key_initials,
)
from .v3_fixtures import frame, signal, target

_ROOT = Path(__file__).resolve().parents[2]
_CATALOG = NodeCatalog(_ROOT / "manyforge_behavior/resources/node_catalog.yaml")
_NODES = ("motion.move_until_signal", "motion.probe_search")
_SIGNAL = {"signal": signal("ur5_robot", "part_present")}
_GOAL = {
    "frame_ref": {"kind": "target_frame", "frame": frame("ur5_robot", "base")},
    "position_m": [0.3, 0.0, 0.2],
    "orientation": {"xyzw": [0.0, 0.0, 0.0, 1.0]},
}
_KEYS = [
    {"key": "cell.count", "type": "int64", "access": "read_write", "persistence": "run"},
    {"key": "cell.done", "type": "bool", "access": "write", "persistence": "run"},
    {"key": "cell.force", "type": "float64", "access": "read", "persistence": "run",
     "initial": 0.5},
    {"key": "cell.label", "type": "string", "access": "read_write", "persistence": "run"},
    {"key": "cell.twice", "type": "int64", "access": "read", "persistence": "run",
     "expression": "key.cell.count * 2"},
    {"key": "cell.place", "type": "stored_pose", "access": "read_write", "persistence": "run"},
]


def _compare(operand: dict[str, Any], op: str, value: Any) -> dict[str, Any]:
    return {"compare": {"operand": operand, "op": op, "value": value}}


def _key(name: str) -> dict[str, Any]:
    return {"key": name}


def _rich_condition() -> dict[str, Any]:
    return {
        "any": [
            _compare(_SIGNAL, "==", True),
            {
                "all": [
                    _compare(_key("cell.count"), ">=", 10),
                    _compare(_key("cell.force"), "<", 2),
                    _compare(_key("cell.twice"), "!=", 4.5),
                    _compare(_key("cell.done"), "==", False),
                    {"not": _compare(_key("cell.label"), "==", "skip")},
                    _compare(_key("node_outcome.probe"), "==", "signal_trip"),
                ]
            },
        ]
    }


def _document(
    condition: Any = None,
    *,
    node_id: str = "motion.move_until_signal",
    extra: dict[str, Any] | None = None,
    value_sources: dict[str, Any] | None = None,
) -> dict[str, Any]:
    document = load_strict_json_yaml(_ROOT / "examples/pick_and_place_minimal.program.yaml")
    document["catalog"] = {
        "api_version": _CATALOG.api_version,
        "content_version": _CATALOG.content_version,
    }
    document["blackboard"] = {
        "namespaces": [{"namespace_id": "cell", "owner": "program"}],
        "keys": sorted(deepcopy(_KEYS), key=lambda row: row["key"]),
    }
    parameters: dict[str, Any] = {
        "target": target("ur5_robot", "arm"),
        "base_frame": frame("ur5_robot", "base"),
        "tcp_endpoint": {"kind": "current"},  # TCP migration: old selector without kind; missing/current = own TCP
        "goal": deepcopy(_GOAL),
        "stop_mode": "soft_on_path",
        "interrupt_condition": _rich_condition() if condition is None else condition,
        **(extra or {}),
    }
    node: dict[str, Any] = {
        "node_id": node_id,
        "instance_id": "search",
        "parameters": parameters,
        "children": [],
    }
    if value_sources:
        node["value_sources"] = value_sources
    probe = {
        "node_id": "motion.move_until_signal",
        "instance_id": "probe",
        "parameters": {
            "target": target("ur5_robot", "arm"),
            "base_frame": frame("ur5_robot", "base"),
            "tcp_endpoint": {"kind": "current"},  # TCP migration: old selector without kind; missing/current = own TCP
            "goal": deepcopy(_GOAL),
            "stop_mode": "soft_on_path",
            "interrupt_condition": _compare(_SIGNAL, "==", True),
        },
        "children": [],
    }
    document["tree"]["children"] = [node, probe]
    return document


def _program(document: dict[str, Any]) -> Program:
    document["program_revision"] = compute_content_identity(
        document,
        own_field="program_revision",
        identity_domain="program-revision",
        api_version="manyforge.program.v5",
    )
    return Program.from_dict(document, _CATALOG)


# Catalog -----------------------------------------------------------------


@pytest.mark.parametrize("node_id", _NODES)
def test_catalog_declares_the_per_node_interrupt_fields(node_id: str) -> None:
    parameters = {parameter.id: parameter for parameter in _CATALOG.get(node_id).parameters}
    assert parameters["stop_mode"].required
    assert "interrupt_policy_id" not in parameters
    # The ordinary motion fields of the move (same as motion.move_to_pose).
    assert parameters["base_frame"].required
    pose = {parameter.id: parameter for parameter in _CATALOG.get("motion.move_to_pose").parameters}
    for setting in ("velocity_scale", "acceleration_scale", "joint_position_tol_rad",
                    "translation_tol_m", "rotation_tol_rad", "planning_timeout_s",
                    "execution_timeout_s", "cache_mode"):
        assert parameters[setting].default == pose[setting].default
    assert "automatic_retries" not in parameters
    condition = parameters["interrupt_condition"]
    assert condition.required and condition.schema.schema_type == "component_interrupt_condition"
    for optional in ("on_signal", "on_no_signal", "stop_entry_stage_id", "success_through_stage_id"):
        assert not parameters[optional].required and not parameters[optional].has_default
    assert parameters["on_signal"].schema.enum_values == ("success", "failure")
    assert parameters["priority"].default == 0
    assert dict(parameters["priority"].schema.constraints) == {
        "min_inclusive": 0,
        "max_inclusive": 100,
    }
    assert parameters["success_through_stage_id"].schema.schema_type == "string"
    assert "fallback_outcome" not in parameters
    registry = _CATALOG.schema_registry
    json_schema = registry.to_json_schema(condition.schema)
    assert json_schema["properties"]["not"] == {"$ref": "#"}
    assert registry.schema_hash(condition.schema)
    assert validate_value(condition.schema, _rich_condition(), registry=registry) == []
    issues = validate_value(condition.schema, {"all": []}, registry=registry)
    assert issues and "interrupt_condition_invalid" in issues[0].message
    assert issues[0].path == "$.all"


# Program validation ------------------------------------------------------


def test_a_condition_over_signals_and_every_scalar_key_kind_is_accepted() -> None:
    program = _program(_document())
    # Write-only, computed and system node_outcome keys are all eligible; the
    # computed key's dependency cell.count is named on its own here.
    assert program.interrupt_condition_keys == (
        "cell.count",
        "cell.done",
        "cell.force",
        "cell.label",
        "cell.twice",
        "node_outcome.probe",
    )
    assert condition_keys(_compare(_key("cell.twice"), "==", 2)) == {"cell.twice"}


def test_the_key_union_names_only_condition_operands() -> None:
    program = _program(_document(_compare(_key("cell.twice"), ">", 1)))
    assert program.interrupt_condition_keys == ("cell.twice",)
    assert _program(_document(_compare(_SIGNAL, "!=", False))).interrupt_condition_keys == ()


def _deep(depth: int) -> dict[str, Any]:
    condition = _compare(_SIGNAL, "==", True)
    for _ in range(depth - 1):
        condition = {"not": condition}
    return condition


@pytest.mark.parametrize(
    "condition, message",
    [
        ({"all": []}, "interrupt_condition_invalid: must be a non-empty list"),
        ({"xor": [_compare(_SIGNAL, "==", True)]}, "unknown operator 'xor'"),
        ({"compare": {"operand": _SIGNAL, "op": "==", "value": True, "x": 1}}, "unknown fields"),
        (_compare({"key": "cell.count", "signal": _SIGNAL["signal"]}, "==", 1), "exactly one operand"),
        (_compare({"signal": {"component_id": "ur5_robot"}}, "==", True), "is missing fields"),
        (_compare(_SIGNAL, "~", True), "must be one of"),
        (_compare(_key("cell.count"), "==", _key("cell.count")), "no operand-to-operand"),
        (_deep(9), "exceeds the depth bound 8"),
        ({"any": [_compare(_SIGNAL, "==", True)] * 65}, "exceeds the bound of 64 nodes"),
        (_compare({"param": "speed"}, "==", 1), "interrupt_condition_key_refused: a parameter operand"),
        (_compare(_key("cell.missing"), "==", 1), "interrupt_condition_key_refused: 'cell.missing'"),
        (_compare(_key("cell.place"), "==", 1), "compares only bool, int64, float64 or string"),
        (_compare(_SIGNAL, "<", True), "io_signal_type_mismatch: a bool operand accepts only"),
        (_compare(_key("cell.label"), ">=", "a"), "a string operand accepts only"),
        (_compare(_key("cell.done"), "==", 1), "io_signal_type_mismatch: a int64 literal"),
        (_compare(_key("cell.count"), "==", True), "a bool literal does not compare"),
        (_compare(_key("cell.label"), "==", 3), "no coercion"),
    ],
)
def test_invalid_conditions_are_refused_with_their_reason(condition, message) -> None:
    with pytest.raises(ProgramValidationError, match=message.replace("(", r"\(")):
        _program(_document(condition))


@pytest.mark.parametrize("reference", [signal("unknown_component", "x"), signal("ur5_robot", "unknown_signal")])
def test_direct_signal_identity_is_retained_for_deployment_validation(reference) -> None:
    condition = _compare({"signal": reference}, "==", True)
    program = _program(_document(condition))
    assert program.to_dict()["tree"]["children"][0]["parameters"]["interrupt_condition"] == condition


@pytest.mark.parametrize("literal", [2**53, -(2**53), float(2**60)])
def test_integer_literals_beyond_the_safe_range_are_refused(literal) -> None:
    # Whole documents already refuse them (I-JSON); the grammar refuses too.
    with pytest.raises(InterruptConditionError, match="outside the exact range"):
        check_condition_structure(_compare(_key("cell.count"), "==", literal))


def test_seventeen_distinct_operands_are_accepted() -> None:
    # No separate input limit; only the node and depth bounds.
    signals = [{"signal": signal("ur5_robot", f"in{index}")} for index in range(17)]
    check_condition_structure({"any": [_compare(signal, "==", True) for signal in signals]}, direct_references=True)
    keys = [f"cell.k{index}" for index in range(17)]
    check_condition_structure({"any": [_compare(_key(key), "==", 1) for key in keys]})


def test_largest_legal_tree_passes_and_one_more_node_is_refused() -> None:
    # Root + 63 compares = 64 nodes, each on a distinct input (the 63 maximum).
    compares = [_compare(_key(f"cell.k{index}"), "==", 1) for index in range(64)]
    check_condition_structure({"any": compares[:63]})
    with pytest.raises(InterruptConditionError, match="exceeds the bound of 64 nodes"):
        check_condition_structure({"any": compares})


def test_repeated_operand_uses_are_accepted() -> None:
    names = ["cell.count", "cell.force", "cell.twice"]
    condition = {"any": [_compare(_key(names[index % 3]), ">", index) for index in range(17)]}
    assert _program(_document(condition)).interrupt_condition_keys == tuple(sorted(names))


@pytest.mark.parametrize(
    "extra, message",
    [
        ({"priority": 101}, "priority"),
        ({"success_through_stage_id": 3}, "must be a string"),
        ({"fallback_outcome": "fail_node"}, "unknown catalog parameters"),
        ({"on_signal": "maybe"}, "success, failure"),
        ({"stop_entry_stage_id": 3}, "must be a string"),
    ],
)
def test_rule_settings_are_validated(extra, message) -> None:
    with pytest.raises(ProgramValidationError, match=message):
        _program(_document(extra=extra))


def test_rule_settings_are_accepted() -> None:
    _program(
        _document(
            extra={
                "on_signal": "failure",
                "on_no_signal": "success",
                "priority": 100,
                "stop_entry_stage_id": "controller_goal_cancel",
                "success_through_stage_id": "software_hard_stop",
            }
        )
    )


@pytest.mark.parametrize(
    "mutate, message",
    [
        (lambda bb: bb["namespaces"].append({"namespace_id": "interrupt_state", "owner": "program"}),
         "interrupt_state is reserved"),
        (lambda bb: bb["keys"].append({"key": "interrupt_state.guard", "type": "string",
                                       "access": "read", "persistence": "run"}),
         "reserved interrupt_state namespace"),
    ],
)
def test_the_interrupt_state_namespace_is_reserved(mutate, message) -> None:
    document = _document()
    mutate(document["blackboard"])
    document["blackboard"]["keys"].sort(key=lambda row: row["key"])
    with pytest.raises(ProgramValidationError, match=message):
        _program(document)


def test_a_node_rule_references_no_deployment_policy() -> None:
    with pytest.raises(ProgramValidationError, match="unknown catalog parameters"):
        _program(_document(extra={"interrupt_policy_id": "guard"}))


@pytest.mark.parametrize(
    "parameter",
    [
        "interrupt_condition",
        "interrupt_condition.not",
        "priority",
        "on_signal",
        "stop_entry_stage_id",
        "success_through_stage_id",
    ],
)
def test_interrupt_rule_fields_stay_literal(parameter: str) -> None:
    with pytest.raises(ProgramValidationError, match="cannot dynamically select"):
        _program(
            _document(
                value_sources={parameter: {"kind": "blackboard_key", "reference": "cell.label"}}
            )
        )


# Node outcome keys -------------------------------------------------------


# Runner mapping ----------------------------------------------------------


# Compact BB evidence ----------------------------------------------------------


# ---- Interrupt condition keys declare `initial:` ----


def _key_rule(rule_id: str, key: str, value: Any) -> dict[str, Any]:
    return {"rule_id": rule_id, "scope": "all_motion", "condition": _compare(_key(key), "==", value)}


def test_node_rule_keys_without_initial_are_refused_where_the_deployment_is_known() -> None:
    program = _program(_document(_compare(_key("cell.count"), ">=", 1)))
    with pytest.raises(ProgramValidationError, match=INTERRUPT_KEY_INITIAL_REQUIRED) as caught:
        require_interrupt_key_initials(program)
    assert "cell.count (read by a node rule)" in str(caught.value)
    # A key with initial (0.5 here; false / 0 are equally valid) passes.
    require_interrupt_key_initials(_program(_document(_compare(_key("cell.force"), "<", 2))))


def test_global_rule_keys_without_initial_are_refused_and_unused_keys_are_unchanged() -> None:
    program = _program(_document(_compare(_SIGNAL, "==", True)))
    require_interrupt_key_initials(program)  # cell.count has no initial but no rule reads it.
    with pytest.raises(ProgramValidationError, match="global rule 'armed'"):
        require_interrupt_key_initials(program, [_key_rule("armed", "cell.label", "x")])
    require_interrupt_key_initials(program, [_key_rule("ok", "cell.force", 1.0)])


def test_false_and_zero_initials_count_as_declared() -> None:
    document = _document(_compare(_key("cell.count"), ">=", 1))
    for row in document["blackboard"]["keys"]:
        if row["key"] == "cell.count":
            row["initial"] = 0
        if row["key"] == "cell.done":
            row["access"] = "read_write"
            row["initial"] = False
    program = _program(document)
    require_interrupt_key_initials(program, [_key_rule("off", "cell.done", True)])


def test_system_keys_need_no_initial_their_start_value_is_defined() -> None:
    # node_outcome.* starts at `none`, interrupt_state.* follows
    # its rule; neither needs `initial:`.
    condition = {
        "all": [
            _compare(_key("node_outcome.probe"), "!=", "completed"),
            _compare(_key("node_outcome.probe"), "!=", "none"),
            _compare(_key("interrupt_state.guard"), "==", "tripped"),
        ]
    }
    program = _program(_document(condition))
    assert not program.blackboard_keys["interrupt_state.guard"].has_initial
    require_interrupt_key_initials(program)
    require_interrupt_key_initials(program, [_key_rule("after_pick", "node_outcome.probe", "none")])


# ---- Global rules' keys against the Program and the Deployment ----


def test_a_program_missing_a_global_rule_key_is_refused_naming_rule_and_key() -> None:
    program = _program(_document(_compare(_SIGNAL, "==", True)))
    require_global_rule_keys(program, [_key_rule("ok", "cell.force", 1.0),
                                       _key_rule("pick_done", "node_outcome.probe", "completed")])
    with pytest.raises(ProgramValidationError, match="global_rule_key_undeclared") as caught:
        require_global_rule_keys(program, [_key_rule("door", "cell.door_open", True),
                                           _key_rule("gone", "node_outcome.ghost", "none")])
    assert "global rule 'door' reads cell.door_open" in str(caught.value)
    assert "global rule 'gone' reads node_outcome.ghost" in str(caught.value)


def test_global_rules_cannot_read_rule_states_but_programs_can() -> None:
    # Refused in Deployment conditions; node rules keep them
    # (test_system_keys_need_no_initial_their_start_value_is_defined).
    require_global_rule_operands([_key_rule("a", "cell.force", 1.0)])
    with pytest.raises(ProgramValidationError,
                       match="global_rule_state_operand_unsupported: .*global rule 'a' reads interrupt_state.b"):
        require_global_rule_operands([_key_rule("a", "interrupt_state.b", "tripped")])
