"""The live candidate wrapper is read-only and refuses incomplete closure inputs."""

import json
from pathlib import Path

import pytest

core = pytest.importorskip("manyforge_core_py")


def test_candidate_cannot_be_constructed_or_populated_by_python() -> None:
    with pytest.raises(TypeError):
        core.PreparedActivationCandidate()
    assert not hasattr(core.PreparedActivationCandidate, "publish")
    assert not hasattr(core.PreparedActivationCandidate, "set_catalog")


@pytest.mark.parametrize("cell_id", ["", "Upper", "cell/other", "x" * 129])
def test_invalid_runtime_cell_is_refused_before_materialization(
    tmp_path: Path, cell_id: str
) -> None:
    before = sorted(tmp_path.iterdir())
    with pytest.raises(core.PreparedActivationCandidateError, match="runtime_cell_id"):
        core.prepare_activation_candidate(str(tmp_path), "{}", "{}", "{}", cell_id)
    assert sorted(tmp_path.iterdir()) == before


def test_invalid_captured_closure_does_not_create_candidate_or_write(tmp_path: Path) -> None:
    # Strict JSON parsing fails before any catalog/materialization work. There
    # is no way to supply replacement candidate facts in the Python API.
    with pytest.raises(core.PreparedActivationCandidateError):
        core.prepare_activation_candidate(str(tmp_path), "{}", "{", "{}", "cell_a")
    assert list(tmp_path.iterdir()) == []


def _model_free_candidate():
    # Same real I/O-only retained materialization as Deployment's
    # ActualAuthoredModelFreePipelineProducesQualifiedCatalogArtifactsAndDomains.
    import json

    component = "station"
    signals = [
        {
            "controllable_component_id": component,
            "command_target_id": "io",
            "resource_role_id": "ready",
            "signal_name": "ready",
            "source_id": "station.ready",
            "value_type": "bool",
            "direction": "input",
            "update_mode": "change_only",
            "transition_capability": "sampled_only",
            "freshness": {"mode": "provider_validity"},
            "provider": {"profile": "mock"},
        },
        {
            "controllable_component_id": component,
            "command_target_id": "io",
            "resource_role_id": "lamp",
            "signal_name": "lamp",
            "source_id": "station.lamp",
            "value_type": "bool",
            "direction": "output",
            "provider": {"profile": "mock_output", "channel": "station.lamp"},
        },
        {
            "controllable_component_id": component,
            "command_target_id": "io",
            "resource_role_id": "horn",
            "signal_name": "horn",
            "source_id": "station.horn",
            "value_type": "bool",
            "direction": "output",
            "provider": {"profile": "mock_output", "channel": "station.horn"},
        },
    ]
    deployment = {
        "api_version": "manyforge.deployment_intent.v4",
        "collision_rules": [{"rule_id": "everything", "clearance_m": 0.001}],
        "attachments": [],
        "components": [{
            "component_id": component,
            "component_profile_id": "io_device_v0",
            "target_settings": {},
            "configuration": {
                "runtime_kind": "io_provider",
                "runtime_configuration": {
                    "io_provider_devices": [{"controllable_component_id": component}],
                    "io_signals": signals,
                },
            },
        }],
        "policies": {},
    }
    source = {"schema_version": "manyforge.activation_model_source_closure.v1", "components": []}
    prepared = {"schema_version": "manyforge.activation_prepared_model_closure.v1", "components": []}
    return core.prepare_activation_candidate(
        str(Path(__file__).resolve().parents[3]), json.dumps(deployment),
        json.dumps(source), json.dumps(prepared), "authored_io_cell",
    )


def test_real_candidate_is_immutable_and_preserves_program_format_error() -> None:
    candidate = _model_free_candidate()
    with pytest.raises(AttributeError):
        candidate.bundle = object()
    # OD-549 (1): a refusal is the checker's answer, returned typed.
    encoded, refusal = candidate.validate_program_references(
        '{"api_version":"manyforge.program.v2"}', False)
    assert encoded is None
    error = json.loads(refusal)
    assert error["code"] == "program_format_unsupported"
    assert error["details"]["actual_api_version"] == "manyforge.program.v2"
    assert error["details"]["supported_api_version"] == "manyforge.program.v5"


def test_real_candidate_returns_a_helper_refusal_typed() -> None:
    # Formerly an uncaught ValueError (the validator's `invalid` helper): the
    # checker's own code with the problem as its details.
    encoded, refusal = _model_free_candidate().validate_program_references(
        '{"api_version":"manyforge.program.v5","scene":"x","tree":{}}', False)
    assert encoded is None
    error = json.loads(refusal)
    assert error["code"] == "program_reference_validation_failed"
    assert error["details"]["problem"]["path"] == "program.scene"
    assert error["details"]["problem"]["problem"] == "wrong_type"


def test_real_candidate_selector_facts_are_stable_and_candidate_owned() -> None:
    import json

    candidate = _model_free_candidate()
    first = candidate.selector_facts_json()
    assert candidate.selector_facts_json() == first
    facts = json.loads(first)
    assert set(facts) == {"components", "targets", "signals", "frames", "bodies", "rules"}
    assert all(isinstance(rows, list) for rows in facts.values())
    assert {row["component_id"] for row in facts["components"]} >= {"station"}


def test_real_candidate_returns_only_applicable_polling_and_parallel_notices() -> None:
    def node(kind, instance, parameters=None, children=()):
        return {"node_id": kind, "instance_id": instance,
                "parameters": parameters or {}, "children": list(children)}

    def read(instance):
        return node("io.get_input", instance,
                    {"signal": {"component_id": "station", "signal_name": "ready"}, "output_key": "ready"})

    def write(signal, instance):
        return node("io.set_output", instance,
                    {"signal": {"component_id": "station", "signal_name": signal}, "value": True})

    program = {"api_version": "manyforge.program.v5", "forest": [
        node("repeat", "poll", children=[read("read_ready")]),
        node("retry", "retry", children=[read("retry_read")]),
        node("repeat", "one_iteration", {"num_cycles": 1}, [read("single_read")]),
        node("repeat", "wait_loop", children=[node("timer", "wait", {"duration_s": 0.1})]),
        node("parallel", "same_device", children=[
            node("sequence", "write_twice", children=[write("lamp", "lamp_on"), write("lamp", "lamp_again")]),
            write("horn", "horn_on"),
        ]),
        node("parallel", "read_during_write", children=[read("read_again"), write("lamp", "write_again")]),
    ]}
    encoded, refusal = _model_free_candidate().validate_program_references(json.dumps(program), True)
    assert refusal is None
    result = json.loads(encoded)
    assert result["diagnostics_total"] == 0
    assert result["notices_total"] == 3
    assert result["notices"] == [
        {"code": code, "location": {"document": "program", "path": path,
                                    "node_instance_id": instance, "parameter": None}}
        for code, path, instance in [
            ("loop_without_wait", "/forest/0", "poll"),
            ("loop_without_wait", "/forest/1", "retry"),
            ("element_commanded_by_two_branches", "/forest/4", "same_device"),
        ]
    ]


def test_real_candidate_notices_a_scene_check_loop_without_wait() -> None:
    # OD-608: scene.check_object reads once; a loop over it alone polls.
    program = {"api_version": "manyforge.program.v5", "forest": [
        {"node_id": "repeat", "instance_id": "poll_part", "parameters": {}, "children": [
            {"node_id": "scene.check_object", "instance_id": "part_gone", "children": [],
             "parameters": {"scene_resource_id": "part", "succeed_when": ["absent"]}},
        ]},
    ]}
    encoded, refusal = _model_free_candidate().validate_program_references(json.dumps(program), True)
    assert refusal is None
    notices = json.loads(encoded)["notices"]
    assert {"code": "loop_without_wait",
            "location": {"document": "program", "path": "/forest/0",
                         "node_instance_id": "poll_part", "parameter": None}} in notices


def test_real_candidate_reports_node_parameter_for_unavailable_target_capability() -> None:
    """A direct target is checked against the retained candidate before Apply."""
    import json
    from manyforge_behavior.canonical_artifact import compute_content_identity
    from manyforge_behavior.catalog import NodeCatalog

    root = Path(__file__).resolve().parents[3]
    catalog = NodeCatalog(root / "manyforge_behavior/resources/node_catalog.yaml")
    program = {
        "api_version": "manyforge.program.v5",
        "program_revision": "sha256:" + "a" * 64,
        "program_profile": "manyforge-cell-v1",
        "catalog": {"api_version": catalog.api_version, "content_version": catalog.content_version},
        "tree": {"node_id": "motion.set_tcp", "instance_id": "set_tcp", "children": [],
                 "parameters": {"target": {"component_id": "station", "command_target_id": "io"},
                                "tcp": {"kind": "current"}}},
    }
    program["program_revision"] = compute_content_identity(
        program, own_field="program_revision", identity_domain="program-revision",
        api_version="manyforge.program.v5")
    encoded, refused = _model_free_candidate().validate_program_references(json.dumps(program), False)
    assert refused is None
    refusal = json.loads(encoded)
    rows = [row for row in refusal["diagnostics"]
            if row["location"]["node_instance_id"] == "set_tcp"
            and row["location"]["parameter"] == "target"]
    assert len(rows) == 1
    assert rows[0]["code"] == "capability_missing"
    assert rows[0]["location"]["path"] == "/tree/parameters/target"
    assert rows[0]["payload"]["capability_id"] == "execution.trajectory.execute"
