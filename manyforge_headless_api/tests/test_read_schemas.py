"""Public GETs and generated MCP reads share one closed reference graph."""

from jsonschema import Draft202012Validator
import pytest

from manyforge_headless_api.read_schemas import response_schema
from manyforge_headless_api.tests.test_app import _client


def _references(schema):
    if isinstance(schema, dict):
        if "$ref" in schema:
            yield schema["$ref"]
        for value in schema.values():
            yield from _references(value)
    elif isinstance(schema, list):
        for value in schema:
            yield from _references(value)


def _assert_resolvable(root, definitions, prefix):
    pending = list(_references(root))
    visited = set()
    while pending:
        reference = pending.pop()
        assert reference.startswith(prefix), reference
        name = reference.removeprefix(prefix)
        assert name in definitions, reference
        if name not in visited:
            visited.add(name)
            pending.extend(_references(definitions[name]))


def test_every_public_read_names_a_resolvable_success_body() -> None:
    client, _, _ = _client()
    with client:
        document = client.get("/openapi.json").json()
    schemas = document["components"]["schemas"]
    for path, operations in document["paths"].items():
        if "get" not in operations:
            continue
        read = operations["get"]
        identifier = read["x-schema-id"]
        content = read["responses"]["200"]["content"]
        if path.startswith("/api/viewer-model/"):
            assert identifier == "binary"
            assert content == {
                "application/octet-stream": {"schema": {"type": "string", "format": "binary"}}
            }
            continue
        assert identifier.startswith("manyforge.link."), path
        name = identifier.removesuffix("[]").replace(".", "_")
        reference = {"$ref": f"#/components/schemas/{name}"}
        expected = (
            {"type": "array", "items": reference}
            if path in {"/api/io", "/api/components"}
            else reference
        )
        assert content == {"application/json": {"schema": expected}}, path
        assert schemas[name]["type"] == "object", path
        _assert_resolvable(expected, schemas, "#/components/schemas/")
        standalone = response_schema(identifier)
        _assert_resolvable(standalone, standalone["definitions"], "#/definitions/")


def test_standalone_read_resolves_nested_types_without_unrelated_tables() -> None:
    schema = response_schema("manyforge.link.VersionsRead")
    assert set(schema["properties"]) == {"schema_version", "software_version", "image"}
    assert "manyforge_link_RestImage" in schema["definitions"]
    assert "manyforge_link_HistoryRead" not in schema["definitions"]
    image = schema["definitions"]["manyforge_link_RestImage"]
    assert set(image["properties"]) == {"version", "revision", "base_image"}


def test_versions_get_satisfies_rest_and_standalone_read_contracts() -> None:
    client, _, _ = _client()
    with client:
        document = client.get("/openapi.json").json()
        response = client.get("/api/versions")
    assert response.status_code == 200
    read = document["paths"]["/api/versions"]["get"]
    body = read["responses"]["200"]["content"]["application/json"]["schema"]
    versions = response.json()
    for schema in (
        {**body, "components": document["components"]},
        response_schema(read["x-schema-id"]),
    ):
        Draft202012Validator.check_schema(schema)
        validator = Draft202012Validator(schema)
        validator.validate(versions)
        validator.validate({**versions, "image": None})
        validator.validate({
            **versions, "image": {"version": None, "revision": "abc", "base_image": None},
        })
        assert not validator.is_valid({**versions, "image": {"revision": "abc"}})
        assert not validator.is_valid({**versions, "unpublished_field": None})


@pytest.mark.parametrize(("name", "field", "valid", "invalid"), [
    (
        "ComponentState[]", None,
        [{"activity": "idle", "capabilities": [], "component_id": "arm",
          "lifecycle": "prepared", "observed_at_ns": 0, "streams": []}],
        [{"activity": "idle", "capabilities": [], "component_id": "arm",
          "lifecycle": "prepared", "observed_at_ns": -1, "streams": []}],
    ),
    (
        "ReadinessRead", None,
        {"can_execute": False, "can_resume": False, "motion_clear": False,
         "blocked_reasons": [
             {"code": "rule_holds", "message": "Rule held", "scope": "all_motion"},
             {"code": "component_unhealthy", "message": "Component unavailable"},
         ]},
        {"can_execute": False, "can_resume": False, "motion_clear": False,
         "blocked_reasons": [{"code": "rule_holds", "message": "Rule held", "scope": None}]},
    ),
    ("ManagerDiffRead", "converged", None, "false"),
    ("P2RunStatus", "node_statuses", {"pick": "running"}, {"pick": {"status": "running"}}),
    ("ProgramHeldNode", None, [0, 2**64 - 1], [0, 2**64]),
    ("ProgramHeldNode", None, [1, 2], {"node_index": 1, "stopped_by_node_index": 2}),
    (
        "CollisionRule", "a",
        [{"kind": "component", "component_id": "arm"}, {"kind": "scene_objects"}],
        [{"kind": "component", "link": "link1"}],
    ),
])
def test_generated_read_schema_distinguishes_canonical_values(name, field, valid, invalid) -> None:
    schema = response_schema(f"manyforge.link.{name}")
    if field is not None:
        schema = {**schema["properties"][field], "definitions": schema["definitions"]}
    Draft202012Validator.check_schema(schema)
    validator = Draft202012Validator(schema)
    validator.validate(valid)
    assert not validator.is_valid(invalid)


def _alarm_record() -> dict:
    """One alarm as the owner publishes it (every member of the record)."""
    return {
        "acknowledged": False,
        "acknowledged_at_ns": None,
        "acknowledged_at_wall": None,
        "acknowledgement_attribution": None,
        "acknowledgement_reason": None,
        "acknowledgement_required": True,
        "activated_at_ns": 1_000,
        "activated_at_wall": "2026-01-01T00:00:00.000000Z",
        "activation_count": 1,
        "activation_id": "activation-1",
        "active": True,
        "alarm_class": "runtime_health",
        "catalog_descriptor_digest": "0" * 64,
        "catalog_schema_version": "manyforge.operator_alarm_catalog.v1",
        "catalog_version": "1",
        "condition_id": "condition-1",
        "consequence": "The Program receives the failed exchange outcome.",
        "correlations": {},
        "definition_id": "exchange_failed",
        "definition_version": 1,
        "details": {"code": "x"},
        "display_args": {},
        "evidence_refs": [],
        "first_seen_at_ns": 1_000,
        "first_seen_at_wall": "2026-01-01T00:00:00.000000Z",
        "last_seen_at_ns": 2_000,
        "last_seen_at_wall": "2026-01-01T00:00:00.000001Z",
        "lifecycle_state": "active_unacknowledged",
        "message": "The exchange failed.",
        "occurrence_count": 1,
        "operator_response": "Read the exchange record.",
        "priority": "low",
        "record_revision": 1,
        "requires_motion_attention": False,
        "returned_at_ns": None,
        "returned_at_wall": None,
        "source_epoch": "epoch-1",
        "source_id": "source-1",
        "source_quality": "good",
        "source_sequence": 1,
        "subject": {"resource_ids": ["robot"], "subject_id": "robot", "subject_kind": "component"},
        "title": "Exchange failed",
    }


def test_alarm_items_have_a_typed_schema() -> None:
    schema = response_schema("manyforge.link.AlarmsRead")
    assert schema["properties"]["alarms"]["items"] != {}
    record = _alarm_record()
    caller = {
        "assurance": "attributed", "request_key": "0" * 32,
        "source_label": "operator", "transport": "http",
    }
    acknowledged = {
        **record, "acknowledged": True, "acknowledged_at_ns": 3_000,
        "acknowledged_at_wall": "2026-01-01T00:00:00.000002Z",
        "acknowledgement_attribution": {**caller, "client_address": "127.0.0.1"},
        "acknowledgement_reason": "seen",
    }
    alarms = Draft202012Validator(
        {**schema["properties"]["alarms"], "definitions": schema["definitions"]}
    )
    alarms.validate([record, acknowledged])
    assert not alarms.is_valid([{**record, "priority": 3}])
    assert not alarms.is_valid([{key: value for key, value in record.items() if key != "title"}])


def test_error_catalog_read_serves_every_catalog_text() -> None:
    from manyforge_headless_api.error_codes import ERROR_TEXT

    client, _, _ = _client()
    with client:
        document = client.get("/openapi.json").json()
        response = client.get("/api/error-catalog")
    assert response.status_code == 200
    body = response.json()
    assert body["schema_version"] == "manyforge.error_catalog.v1"
    assert {row["code"]: (row["compact"], row["full"]) for row in body["rows"]} == dict(ERROR_TEXT)
    assert [row["code"] for row in body["rows"]] == sorted(ERROR_TEXT)
    read = document["paths"]["/api/error-catalog"]["get"]
    Draft202012Validator(response_schema(read["x-schema-id"])).validate(body)


def test_runtime_initial_scene_failure_has_the_typed_error_schema() -> None:
    import json
    from pathlib import Path

    schema = response_schema("manyforge.link.RuntimeRead")
    failure = Draft202012Validator({
        **schema["properties"]["initial_scene_failure"], "definitions": schema["definitions"],
    })
    # The failure Headless produces (the Composer parser's fixture of it).
    produced = json.loads((Path(__file__).resolve().parents[2] / "manyforge_composer/frontend/src"
                           "/testFixtures/backendSnapshots/initial-scene-failure.cause.json").read_text())
    failure.validate(produced)
    failure.validate(None)
    # The details are the arm of the error's code (json_discriminator), not any arm's.
    reason = produced["reason"]
    assert reason["details"] == {"claim_generation": None, "program_run_id": None}
    assert not failure.is_valid({**produced, "reason": {**reason, "details": {}}})
    assert not failure.is_valid({**produced, "reason": {**reason, "details": {**reason["details"], "x": 1}}})
    assert not failure.is_valid({**produced, "reason": {**reason, "details": {"apply_id": 1}}})
    # A code without members takes no arm's details.
    memberless = {**reason, "code": "absolute_motion_has_reference"}
    memberless.pop("reason")
    assert failure.is_valid({**produced, "reason": {**memberless, "details": {}}})
    assert not failure.is_valid({**produced, "reason": {**memberless, "details": reason["details"]}})
    assert not failure.is_valid({**produced, "state": "lost"})
    assert not failure.is_valid({**produced, "reason": {"code": produced["reason"]["code"]}})
    # A cause is one level deep: it carries no details.
    with_cause_details = {**produced["reason"], "cause": {**produced["reason"]["cause"], "details": {}}}
    assert not failure.is_valid({**produced, "reason": with_cause_details})


def _discriminated(definition: str, member: str, stub_arms: tuple[str, ...] = (), **instance):
    """The errors of `instance` (an object of `definition`) that concern `member`."""
    import json
    from pathlib import Path

    definitions = json.loads((Path(__file__).resolve().parents[1] / "rest_schemas.json").read_text())["definitions"]
    definitions.update({"manyforge_link_" + arm: {"type": "object"} for arm in stub_arms})
    validator = Draft202012Validator({"$ref": "#/definitions/manyforge_link_" + definition,
                                      "definitions": definitions})

    def concerns(error) -> bool:
        paths = [list(error.absolute_path)] + [list(c.absolute_path) for c in error.context]
        return any(p[:1] == [member] for p in paths) or (
            error.validator == "required" and f"'{member}'" in error.message)

    return [e for e in validator.iter_errors(instance) if concerns(e)]


def test_a_null_discriminated_member_is_left_to_its_parent() -> None:
    # P2RecoveryOffer.details is null on an operator Stop (it has no code's details).
    assert not _discriminated("P2RecoveryOffer", "details", reason_code="x", details=None)
    # A typed error's details (arm by code) are checked when present.
    assert _discriminated("P2RecoveryOffer", "details", reason_code="program_scene_preparation_failed", details={})
    assert not _discriminated("P2RecoveryOffer", "details", reason_code="program_scene_preparation_failed",
                              details={"claim_generation": None, "program_run_id": None})
    # ExecutionTarget.command is nullable and discriminated by `presentation`.
    assert not _discriminated("ExecutionTarget", "command", presentation="motion", command=None)


def test_a_union_without_a_fallback_arm_refuses_an_unlisted_tag() -> None:
    # ExecutionTarget.command has only the motion and gripper arms (stubbed as
    # any object here, so only the choice of arm is under test).
    arms = ("MotionTargetCommand", "GripperTargetCommand")
    assert not _discriminated("ExecutionTarget", "command", arms, presentation="motion", command={})
    assert not _discriminated("ExecutionTarget", "command", arms, presentation="gripper", command={})
    assert _discriminated("ExecutionTarget", "command", arms, presentation="unsupported", command={})
    assert _discriminated("ExecutionTarget", "command", arms, command={})
    # The arm with json "" takes an unlisted code's details: none.
    assert not _discriminated("LinkError", "details", code="absolute_motion_has_reference", details={})
    assert _discriminated("LinkError", "details", code="absolute_motion_has_reference",
                          details={"claim_generation": None, "program_run_id": None})


def test_every_shared_discriminated_rule_leaves_a_null_member_to_its_parent() -> None:
    import json
    from pathlib import Path

    definitions = json.loads((Path(__file__).resolve().parents[1] / "rest_schemas.json").read_text())["definitions"]
    shared = {name: body for name, body in definitions.items() if "_by_" in name and "allOf" in body}
    assert shared
    for name, body in shared.items():
        member = next(iter(body["allOf"][-1]["else"]["properties"]))
        checker = Draft202012Validator({"$ref": "#/definitions/" + name, "definitions": definitions})
        for rule in body["allOf"][:-1]:
            tag = next(iter(next(v for k, v in rule["if"]["properties"].items() if k != member)["enum"]))
            disc = next(k for k in rule["if"]["properties"] if k != member)
            assert checker.is_valid({disc: tag, member: None}), name
            assert not checker.is_valid({disc: tag, member: 7}), name
        assert checker.is_valid({member: None}), name


def test_the_cycle_read_reaches_the_recovery_offer_whose_details_are_null_on_stop() -> None:
    import json
    from pathlib import Path

    definitions = json.loads((Path(__file__).resolve().parents[1] / "rest_schemas.json").read_text())["definitions"]
    reached, todo = set(), ["manyforge_link_CycleRead"]
    while todo:
        name = todo.pop()
        if name in reached:
            continue
        reached.add(name)
        todo += [ref.rsplit("/", 1)[1] for ref in _refs(definitions[name])]
    assert "manyforge_link_P2RecoveryOffer" in reached
    assert "manyforge_link_ErrorDetails_details_by_reason_code" in reached
    # The offer of an operator Stop (details null): no error concerns `details`.
    assert not _discriminated("P2RecoveryOffer", "details", reason_code="operator_stop", details=None)


def _refs(node):
    if isinstance(node, dict):
        for key, value in node.items():
            if key == "$ref":
                yield value
            else:
                yield from _refs(value)
    elif isinstance(node, list):
        for value in node:
            yield from _refs(value)


def test_attempt_facts_name_the_motion_a_blend_joined_into() -> None:
    """A joined blend's motion row names B (`blend_joined_into`); absent: no join."""
    schema = response_schema("manyforge.link.ManagerHistoryAttemptFacts")
    validator = Draft202012Validator(schema)
    facts = {
        "program_run_id": 3, "node_instance_id": "move_to_drop_approach", "node_attempt_id": 7,
        "started_at_utc_ns": 1, "finished_at_ns": "2", "finished_at_utc_ns": 2,
        "duration_ms": 1.0, "scene_operation": None, "scene_resource_id": None,
        "caused_by": None, "ended_by": "commit", "assessment": None,
    }
    assert "blend_joined_into" not in schema["required"]
    assert list(validator.iter_errors(facts)) == []
    assert list(validator.iter_errors({**facts, "blend_joined_into": "move_to_drop"})) == []
    assert list(validator.iter_errors({**facts, "blend_joined_into": None})) != []


def test_motion_attempt_trigger_rows_are_optional_and_bounded() -> None:
    schema = response_schema("manyforge.link.ManagerHistoryAttemptFacts")
    validator = Draft202012Validator(schema)
    facts = {
        "program_run_id": 3, "node_instance_id": "move", "node_attempt_id": 7,
        "started_at_utc_ns": 1, "finished_at_ns": "2", "finished_at_utc_ns": 2,
        "duration_ms": 1.0, "scene_operation": None, "scene_resource_id": None,
        "caused_by": None, "ended_by": "target", "assessment": None,
    }
    trigger = {
        "index": 0, "fired": True, "fired_at_ns": 1, "point_used": "point",
        "lag_s": 0.0, "fired_at_start_by_lag": False, "outcome": None, "error": None,
    }
    assert validator.is_valid(facts)
    assert validator.is_valid({**facts, "triggers": [dict(trigger, index=i) for i in range(8)]})
    assert not validator.is_valid({**facts, "triggers": [trigger] * 9})
    assert not validator.is_valid({**facts, "triggers": [dict(trigger, outcome="interrupted")]})
