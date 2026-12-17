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
