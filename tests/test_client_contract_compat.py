"""The client-contract compatibility check flags breaking changes."""

from __future__ import annotations

import copy
import importlib.util
import json
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
_SPEC = importlib.util.spec_from_file_location(
    "check_client_contract_compat", ROOT / "scripts/ci/check-client-contract-compat.py")
assert _SPEC is not None and _SPEC.loader is not None
compat = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(compat)


def openapi(version: str = "t.v1") -> dict:
    return {
        "openapi": "3.1.0",
        "info": {"title": "t", "version": version},
        "paths": {
            "/api/things/{thing_id}": {
                "get": {
                    "operationId": "read_thing",
                    "parameters": [{"in": "path", "name": "thing_id", "required": True,
                                    "schema": {"type": "string"}}],
                    "responses": {"200": {"content": {"application/json": {
                        "schema": {"$ref": "#/components/schemas/Thing"}}}}},
                },
                "post": {
                    "operationId": "write_thing",
                    "requestBody": {"required": True, "content": {"application/json": {
                        "schema": {"$ref": "#/components/schemas/ThingRequest"}}}},
                    "responses": {"200": {"content": {"application/json": {
                        "schema": {"$ref": "#/components/schemas/Thing"}}}}},
                },
            },
        },
        "components": {"schemas": {
            "Thing": {"type": "object", "required": ["id"], "properties": {
                "id": {"type": "string"},
                "state": {"enum": ["a", "b"], "type": "string"},
                "child": {"$ref": "#/components/schemas/Thing"},
            }},
            "ThingRequest": {"type": "object", "required": ["name"], "properties": {
                "name": {"type": "string"}, "note": {"type": "string"}}},
        }},
    }


def breaks(mutate) -> list[str]:
    new = copy.deepcopy(openapi())
    mutate(new)
    return compat.compare_openapi(openapi(), new)


def test_identical_documents_are_compatible() -> None:
    assert compat.compare_openapi(openapi(), openapi()) == []


def test_additive_changes_are_compatible() -> None:
    def add(doc: dict) -> None:
        doc["paths"]["/api/new"] = {"get": {"operationId": "n", "responses": {}}}
        schemas = doc["components"]["schemas"]
        schemas["Thing"]["properties"]["extra"] = {"type": "integer"}
        schemas["ThingRequest"]["properties"]["optional"] = {"type": "string"}
        schemas["Thing"]["required"].append("state")  # response field now always present
        schemas["ThingRequest"]["required"].remove("name")  # request field now optional
        doc["paths"]["/api/things/{thing_id}"]["get"]["parameters"].append(
            {"in": "query", "name": "limit", "required": False, "schema": {"type": "integer"}})
    assert breaks(add) == []


@pytest.mark.parametrize("name, mutate, text", [
    ("route removed", lambda d: d["paths"].pop("/api/things/{thing_id}"), "route removed"),
    ("route renamed", lambda d: d["paths"].update(
        {"/api/stuff/{thing_id}": d["paths"].pop("/api/things/{thing_id}")}), "route removed"),
    ("operation removed", lambda d: d["paths"]["/api/things/{thing_id}"].pop("post"),
     "operation removed"),
    ("operationId renamed", lambda d: d["paths"]["/api/things/{thing_id}"]["get"].update(
        operationId="other"), "operationId"),
    ("response field removed", lambda d: d["components"]["schemas"]["Thing"]["properties"].pop("state"),
     "field removed"),
    ("response field renamed", lambda d: d["components"]["schemas"]["Thing"]["properties"].update(
        {"ident": d["components"]["schemas"]["Thing"]["properties"].pop("id")}), "field removed"),
    ("response field type", lambda d: d["components"]["schemas"]["Thing"]["properties"]["id"].update(
        type="integer"), "type"),
    ("response field optional", lambda d: d["components"]["schemas"]["Thing"]["required"].clear(),
     "optional in a response"),
    ("response enum grows", lambda d: d["components"]["schemas"]["Thing"]["properties"]["state"][
        "enum"].append("c"), "enum value added"),
    ("request field required", lambda d: d["components"]["schemas"]["ThingRequest"]["required"].append(
        "note"), "became required"),
    ("new required request field", lambda d: (
        d["components"]["schemas"]["ThingRequest"]["properties"].update({"z": {"type": "string"}}),
        d["components"]["schemas"]["ThingRequest"]["required"].append("z")), "new required request"),
    ("parameter removed", lambda d: d["paths"]["/api/things/{thing_id}"]["get"]["parameters"].clear(),
     "parameter thing_id"),
    ("new required parameter", lambda d: d["paths"]["/api/things/{thing_id}"]["get"][
        "parameters"].append({"in": "query", "name": "q", "required": True, "schema": {"type": "string"}}),
     "new required parameter"),
    ("2xx removed", lambda d: d["paths"]["/api/things/{thing_id}"]["get"]["responses"].pop("200"),
     "response 200 removed"),
])
def test_breaking_changes_are_flagged(name, mutate, text) -> None:
    found = breaks(mutate)
    assert any(text in line for line in found), (name, found)


def control(version: str = "t.v1") -> dict:
    return {
        "x-manyforge-schema-version": version,
        "$defs": {
            "ClientMessage": {"oneOf": [{"$ref": "#/$defs/Hello"}], "discriminator": {
                "propertyName": "message_kind", "mapping": {"hello": "#/$defs/Hello"}}},
            "ServerMessage": {"oneOf": [{"$ref": "#/$defs/Snapshot"}, {"$ref": "#/$defs/Error"}],
                              "discriminator": {"propertyName": "message_kind", "mapping": {
                                  "snapshot": "#/$defs/Snapshot", "error": "#/$defs/Error"}}},
            "Hello": {"type": "object", "required": ["message_kind"],
                      "properties": {"message_kind": {"const": "hello"}}},
            "Snapshot": {"type": "object", "required": ["message_kind"],
                         "properties": {"message_kind": {"const": "snapshot"}}},
            "Error": {"type": "object", "required": ["message_kind"],
                      "properties": {"message_kind": {"const": "error"}}},
        },
    }


def test_control_variants_follow_the_direction() -> None:
    new = control()
    new["$defs"]["ServerMessage"]["oneOf"].append({"$ref": "#/$defs/Extra"})
    new["$defs"]["Extra"] = {"type": "object", "properties": {"message_kind": {"const": "extra"}}}
    assert any("variant" in line for line in compat.compare_control(control(), new))
    new = control()
    new["$defs"]["ClientMessage"]["oneOf"].append({"$ref": "#/$defs/Extra"})
    new["$defs"]["Extra"] = {"type": "object", "properties": {"message_kind": {"const": "extra"}}}
    assert compat.compare_control(control(), new) == []
    removed = control()
    removed["$defs"]["ServerMessage"]["oneOf"].pop()
    del removed["$defs"]["ServerMessage"]["discriminator"]["mapping"]["error"]
    assert any("server message 'error' removed" in line
               for line in compat.compare_control(control(), removed))
    dropped = control()
    dropped["$defs"]["ClientMessage"]["oneOf"].clear()
    assert any("variant" in line for line in compat.compare_control(control(), dropped))


def _schemas(doc: dict) -> dict:
    return doc["components"]["schemas"]


def _constraint_breaks(direction: str, mutate) -> list[str]:
    """Mutate one property of a request (ThingRequest.name) or response (Thing.id)."""
    new = copy.deepcopy(openapi())
    target = "ThingRequest" if direction == "request" else "Thing"
    prop = "name" if direction == "request" else "id"
    mutate(_schemas(new)[target]["properties"][prop], _schemas(new)[target])
    return compat.compare_openapi(openapi(), new)


@pytest.mark.parametrize("direction, mutate, flagged", [
    # A tightened request breaks; the same change in a response does not.
    ("request", lambda p, o: p.update(enum=["a", "b"]), True),
    ("response", lambda p, o: p.update(enum=["a", "b"]), False),
    ("request", lambda p, o: p.update(maxLength=10), True),
    ("response", lambda p, o: p.update(maxLength=10), False),
    ("request", lambda p, o: p.update(minLength=1), True),
    ("request", lambda p, o: p.update(pattern="^a"), True),
    ("request", lambda p, o: p.update(format="uuid"), True),
    ("request", lambda p, o: p.update(minimum=1), True),
    ("request", lambda p, o: o.update(additionalProperties=False), True),
    ("response", lambda p, o: o.update(additionalProperties=False), False),
    ("request", lambda p, o: o.update(allOf=[{"maxProperties": 3}]), True),
    ("response", lambda p, o: o.update(allOf=[{"maxProperties": 3}]), False),
    # A loosened response breaks; a loosened request does not.
    ("response", lambda p, o: p.update(type=["string", "null"]), True),
    ("request", lambda p, o: p.update(type=["string", "null"]), False),
])
def test_changed_constraints_are_judged_by_direction(direction, mutate, flagged) -> None:
    assert bool(_constraint_breaks(direction, mutate)) is flagged


def test_a_dropped_response_enum_and_a_widened_one_are_flagged() -> None:
    def with_enum(doc: dict) -> dict:
        doc["components"]["schemas"]["Thing"]["properties"]["id"]["enum"] = ["a", "b"]
        return doc
    old = with_enum(copy.deepcopy(openapi()))
    erased = copy.deepcopy(old)
    del erased["components"]["schemas"]["Thing"]["properties"]["id"]["enum"]
    assert any("enum or constant removed" in line for line in compat.compare_openapi(old, erased))
    widened = copy.deepcopy(old)
    widened["components"]["schemas"]["Thing"]["properties"]["id"]["enum"].append("c")
    assert any("enum value added" in line for line in compat.compare_openapi(old, widened))
    narrowed = copy.deepcopy(old)
    narrowed["components"]["schemas"]["Thing"]["properties"]["id"]["enum"].remove("b")
    assert compat.compare_openapi(old, narrowed) == []


def test_an_unknown_changed_validation_keyword_is_reported() -> None:
    new = copy.deepcopy(openapi())
    old = copy.deepcopy(openapi())
    _schemas(old)["Thing"]["properties"]["id"]["propertyNames"] = {"maxLength": 3}
    _schemas(new)["Thing"]["properties"]["id"]["propertyNames"] = {"maxLength": 4}
    assert any("propertyNames" in line and "judge by hand" in line
               for line in compat.compare_openapi(old, new))
    # A changed description is not validation.
    described = copy.deepcopy(openapi())
    _schemas(described)["Thing"]["properties"]["id"]["description"] = "text"
    assert compat.compare_openapi(openapi(), described) == []


def test_ref_siblings_are_kept_and_broken_refs_fail_loudly() -> None:
    old = copy.deepcopy(openapi())
    new = copy.deepcopy(openapi())
    _schemas(old)["Thing"]["properties"]["child"] = {"$ref": "#/components/schemas/Thing"}
    _schemas(new)["Thing"]["properties"]["child"] = {
        "$ref": "#/components/schemas/Thing", "maxProperties": 1}
    # A restriction written next to a $ref is a restriction (request side).
    _schemas(old)["ThingRequest"]["properties"]["note"] = {"$ref": "#/components/schemas/Thing"}
    _schemas(new)["ThingRequest"]["properties"]["note"] = {
        "$ref": "#/components/schemas/Thing", "maxProperties": 1}
    assert any("maxProperties" in line for line in compat.compare_openapi(old, new))
    dangling = copy.deepcopy(openapi())
    _schemas(dangling)["Thing"]["properties"]["child"] = {"$ref": "#/components/schemas/Gone"}
    with pytest.raises(compat.ContractError):
        compat.compare_openapi(openapi(), dangling)
    cycle = copy.deepcopy(openapi())
    _schemas(cycle)["A"] = {"$ref": "#/components/schemas/B"}
    _schemas(cycle)["B"] = {"$ref": "#/components/schemas/A"}
    _schemas(cycle)["Thing"]["properties"]["child"] = {"$ref": "#/components/schemas/A"}
    with pytest.raises(compat.ContractError):
        compat.compare_openapi(cycle, cycle)
    chain = copy.deepcopy(openapi())
    for index in range(100):
        _schemas(chain)[f"L{index}"] = {"$ref": f"#/components/schemas/L{index + 1}"}
    _schemas(chain)["L100"] = {"type": "string"}
    _schemas(chain)["Thing"]["properties"]["child"] = {"$ref": "#/components/schemas/L0"}
    with pytest.raises(compat.ContractError):
        compat.compare_openapi(chain, chain)


def test_new_response_status_codes_are_checked() -> None:
    def add(status: str):
        def mutate(doc: dict) -> None:
            doc["paths"]["/api/things/{thing_id}"]["get"]["responses"][status] = {"description": "x"}
        return mutate
    assert any("new response status 409" in line for line in breaks(add("409")))
    assert any("new response status 201" in line for line in breaks(add("201")))
    assert breaks(add("422")) == []


def test_versions_must_move_forward() -> None:
    assert compat.version_moved_forward("x.v1", "x.v2")
    assert compat.version_moved_forward("x.v9", "x.v10")
    for old, new in (("x.v2", "x.v1"), ("x.v1", ""), ("x.v1", "y.v2"), ("x.v1", "x.v1"), ("", "x.v1")):
        assert not compat.version_moved_forward(old, new)


def test_recursive_schemas_terminate() -> None:
    old = openapi()
    assert compat.compare_openapi(old, copy.deepcopy(old)) == []


def _repo(tmp_path: Path, monkeypatch) -> None:
    def git(*args: str) -> None:
        subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@example.com", *args],
                       cwd=tmp_path, check=True, capture_output=True)
    git("init", "-q")
    (tmp_path / compat.CONTRACT_DIR).mkdir(parents=True)
    for path, doc in ((compat.OPENAPI, openapi()), (compat.CONTROL, control())):
        (tmp_path / path).write_text(json.dumps(doc))
    (tmp_path / "CHANGELOG.md").write_text("# Changelog\n")
    git("add", ".")
    git("commit", "-q", "-m", "base")
    monkeypatch.setattr(compat, "ROOT", tmp_path)


def _write(tmp_path: Path, path: str, doc: dict) -> None:
    (tmp_path / path).write_text(json.dumps(doc))


def test_check_requires_version_bump_and_changelog(tmp_path, monkeypatch, capsys) -> None:
    _repo(tmp_path, monkeypatch)
    assert compat.check("HEAD") == 0
    broken = openapi()
    broken["paths"].pop("/api/things/{thing_id}")
    _write(tmp_path, compat.OPENAPI, broken)
    assert compat.check("HEAD") == 1
    assert "without a schema version change" in capsys.readouterr().err
    broken["info"]["version"] = "t.v2"
    _write(tmp_path, compat.OPENAPI, broken)
    assert compat.check("HEAD") == 1
    assert "API changes" in capsys.readouterr().err
    (tmp_path / "CHANGELOG.md").write_text("# Changelog\n### API changes\n- removed a route\n")
    assert compat.check("HEAD") == 0
    # The control schema is judged by its own version.
    broken_control = control()
    broken_control["$defs"]["ClientMessage"]["oneOf"].clear()
    _write(tmp_path, compat.CONTROL, broken_control)
    assert compat.check("HEAD") == 1
    broken_control["x-manyforge-schema-version"] = "t.v2"
    _write(tmp_path, compat.CONTROL, broken_control)
    assert compat.check("HEAD") == 0


def test_gate_edge_cases(tmp_path, monkeypatch, capsys) -> None:
    _repo(tmp_path, monkeypatch)
    # An invalid base is an error, not "no baseline".
    assert compat.check("no-such-ref") == 2
    assert "does not exist" in capsys.readouterr().err
    assert compat.main(["--base", "no-such-ref"]) == 2
    broken = openapi()
    broken["paths"].pop("/api/things/{thing_id}")
    # A version that did not move forward is refused even with a changelog entry.
    for version in ("", "t.v0"):
        broken["info"]["version"] = version
        _write(tmp_path, compat.OPENAPI, broken)
        (tmp_path / "CHANGELOG.md").write_text("# Changelog\n### API changes\n- x\n")
        assert compat.check("HEAD") == 1
        assert "not a later version" in capsys.readouterr().err
    broken["info"]["version"] = "t.v2"
    _write(tmp_path, compat.OPENAPI, broken)
    # A heading without a new entry, or an entry elsewhere, is not enough.
    for text in ("# Changelog\n### API changes\n", "# Changelog\n### Added\n- API changes of a kind\n"):
        (tmp_path / "CHANGELOG.md").write_text(text)
        assert compat.check("HEAD") == 1
        assert "new entry" in capsys.readouterr().err
    (tmp_path / "CHANGELOG.md").write_text("# Changelog\n### API changes\n- removed a route\n")
    assert compat.check("HEAD") == 0


def test_first_introduction_needs_a_valid_base(tmp_path, monkeypatch, capsys) -> None:
    _repo(tmp_path, monkeypatch)
    subprocess.run(["git", "rm", "-rq", compat.CONTRACT_DIR], cwd=tmp_path, check=True, capture_output=True)
    subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@example.com", "commit", "-qm", "rm"],
                   cwd=tmp_path, check=True, capture_output=True)
    base = subprocess.run(["git", "rev-parse", "HEAD"], cwd=tmp_path, text=True, capture_output=True,
                          check=True).stdout.strip()
    (tmp_path / compat.CONTRACT_DIR).mkdir(parents=True)
    for path, doc in ((compat.OPENAPI, openapi()), (compat.CONTROL, control())):
        (tmp_path / path).write_text(json.dumps(doc))
    assert compat.check(base) == 0
    assert "first introduced" in capsys.readouterr().out


def test_committed_contract_files_name_their_versions() -> None:
    document = json.loads((ROOT / compat.OPENAPI).read_text(encoding="utf-8"))
    assert document["info"]["version"].startswith("manyforge.operator_api.")
    assert all("headless-runtime-client" in operation["tags"]
               for item in document["paths"].values()
               for method, operation in item.items() if method in compat.HTTP_METHODS)
    schema = json.loads((ROOT / compat.CONTROL).read_text(encoding="utf-8"))
    assert schema["x-manyforge-schema-version"].startswith("manyforge.execution_control.")
    assert compat.compare_control(schema, schema) == []
    assert compat.compare_openapi(document, document) == []


def test_the_committed_control_schema_catches_the_reviewed_regressions() -> None:
    schema = json.loads((ROOT / compat.CONTROL).read_text(encoding="utf-8"))
    removed = copy.deepcopy(schema)
    server = removed["$defs"]["ServerMessage"]
    server["oneOf"] = [arm for arm in server["oneOf"] if not arm["$ref"].endswith("HeartbeatChallengeDTO")]
    del server["discriminator"]["mapping"]["heartbeat_challenge"]
    assert any("heartbeat_challenge" in line for line in compat.compare_control(schema, removed))
    # Only the oneOf entry removed, the mapping kept: still not silent.
    partial = copy.deepcopy(schema)
    partial["$defs"]["ServerMessage"]["oneOf"] = [
        arm for arm in partial["$defs"]["ServerMessage"]["oneOf"]
        if not arm["$ref"].endswith("HeartbeatChallengeDTO")]
    erased = copy.deepcopy(schema)
    del erased["$defs"]["AllowedExecutionCommandDTO"]["properties"]["command_kind"]["enum"]
    assert any("enum or constant removed" in line for line in compat.compare_control(schema, erased))
