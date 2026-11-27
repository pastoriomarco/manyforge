"""Program format v5 and node catalog v4 (spec 420 §9.2, spec 440 §4.6;
industrial execution plan S2.7): the node `timing`, the Program settings and
the trigger rule of the signal motions."""

from __future__ import annotations

from pathlib import Path
from typing import Any

import pytest

from manyforge_behavior.canonical_artifact import compute_content_identity
from manyforge_behavior.catalog import NodeCatalog
from manyforge_behavior.program import (
    Program,
    ProgramNodeTimingUnsupported,
    ProgramValidationError,
    _validate_motion_triggers,
)
from .v3_fixtures import program_document, signal

_ROOT = Path(__file__).resolve().parents[2]
_CATALOG = _ROOT / "manyforge_behavior/resources/node_catalog.yaml"


def _catalog() -> NodeCatalog:
    return NodeCatalog(_CATALOG)


def _sealed(document: dict[str, Any]) -> dict[str, Any]:
    document["program_revision"] = "sha256:" + "a" * 64
    document["program_revision"] = compute_content_identity(
        document, own_field="program_revision", identity_domain="program-revision",
        api_version="manyforge.program.v5")
    return document


def _output(timing: str | None = None, **settings: Any) -> dict[str, Any]:
    tree: dict[str, Any] = {
        "node_id": "io.set_output",
        "instance_id": "glue_on",
        "parameters": {"signal": signal("cell_io", "glue_valve"), "value": True},
        "children": [],
    }
    if timing is not None:
        tree["timing"] = timing
    document = program_document(_catalog(), tree)
    document.update(settings)
    return _sealed(document)


def test_the_catalog_declares_timing_and_dependencies_per_kind() -> None:
    catalog = _catalog()
    assert catalog.api_version == "manyforge.node_catalog.v4"
    assert catalog.content_version == "5.0.0"
    output = catalog.get("io.set_output").execution
    assert output.timing_accepted == ("blocking", "in_flow")
    assert output.timing_default == "blocking"
    assert catalog.get("logic.set_value").execution.timing_default == "in_flow"
    assert catalog.get("logic.check_value").execution.timing_default == "confirm_at_blend"
    assert catalog.get("geometry.check_pose_bounds").execution.timing_default == "stop_here"
    assert catalog.get("scene.get_object_pose").execution.timing_accepted == (
        "stop_here", "decide_ahead")
    for kind in ("sequence", "retry", "motion.move_to_pose", "motion.probe_search"):
        assert catalog.get(kind).execution.timing_accepted == ()
    assert catalog.get("motion.set_tcp").execution.later_motions_depend == "tool_or_scene"
    assert catalog.get("motion.probe_search").execution.later_motions_depend == "end_position"
    assert catalog.get("sequence").runner_implementation_ids == {"program_engine": "sequence_v1"}
    move = {parameter.id for parameter in catalog.get("motion.move_to_pose").parameters}
    assert {"blend_zone_m", "triggers"} <= move
    probe = {parameter.id for parameter in catalog.get("motion.probe_search").parameters}
    assert {"triggers", "stop_pose_key"} <= probe and "blend_zone_m" not in probe


def test_an_accepted_timing_is_kept_and_the_default_is_omitted() -> None:
    catalog = _catalog()
    in_flow = Program.from_dict(_output("in_flow"), catalog)
    assert in_flow.tree.timing == "in_flow"
    assert in_flow.to_dict()["tree"]["timing"] == "in_flow"
    omitted = Program.from_dict(_output(), catalog)
    assert omitted.tree.timing is None
    assert "timing" not in omitted.to_dict()["tree"]


def test_a_timing_equal_to_the_default_is_not_the_canonical_form() -> None:
    # OD-412: the canonical form omits it, so the revision of the spelled-out
    # form does not seal the normalized Program.
    with pytest.raises(ProgramValidationError):
        Program.from_dict(_output("blocking"), _catalog())


@pytest.mark.parametrize("timing", ["stop_here", "decide_ahead", "bogus", 3])
def test_a_timing_the_kind_does_not_accept_is_refused_typed(timing: Any) -> None:
    with pytest.raises(ProgramNodeTimingUnsupported) as refused:
        Program.from_dict(_output(timing), _catalog())
    assert refused.value.code == "node_timing_unsupported"
    assert refused.value.details == {
        "node_id": "io.set_output",
        "instance_id": "glue_on",
        "timing": timing,
        "accepted": ["blocking", "in_flow"],
    }


def test_the_program_settings_default_and_are_bounded() -> None:
    catalog = _catalog()
    default = Program.from_dict(_output(), catalog)
    assert (default.look_ahead_motions, default.min_background_cycle_s) == (2, 0.01)
    set_ = Program.from_dict(_output(look_ahead_motions=0, min_background_cycle_s=1), catalog)
    assert (set_.look_ahead_motions, set_.min_background_cycle_s) == (0, 1.0)
    for settings in ({"look_ahead_motions": 6}, {"look_ahead_motions": True},
                     {"look_ahead_motions": 2.0}, {"min_background_cycle_s": 0.0005},
                     {"min_background_cycle_s": 2}, {"min_background_cycle_s": "0.01"}):
        with pytest.raises(ProgramValidationError):
            Program.from_dict(_output(**settings), catalog)


def test_signal_motions_measure_trigger_points_from_their_start() -> None:
    trigger = {"signal": signal("cell_io", "glue_valve"), "value": True,
               "point": {"from": "start", "distance_m": 0.0}}
    _validate_motion_triggers("motion.probe_search", {"triggers": [trigger]}, path="tree")
    for field in ("point", "point_if_not_blended_in", "point_if_blending_out"):
        late = {**trigger, field: {"from": "end", "time_s": 0.1}}
        with pytest.raises(ProgramValidationError, match=field):
            _validate_motion_triggers("motion.move_until_signal", {"triggers": [late]}, path="tree")
        _validate_motion_triggers("motion.move_to_pose", {"triggers": [late]}, path="tree")


def test_an_older_program_format_is_refused_with_upgrade_guidance() -> None:
    document = _output()
    document["api_version"] = "manyforge.program.v4"
    with pytest.raises(ProgramValidationError, match="Upgrade and load"):
        Program.from_dict(document, _catalog())


def test_a_value_writes_authored_timing_is_kept_even_when_it_is_the_default() -> None:
    """Its default depends on the Deployment (spec 440 §4.6), so an authored
    `in_flow` stays and the compiler cannot turn it into `blocking`."""

    catalog = _catalog()
    tree = {
        "node_id": "logic.set_value",
        "instance_id": "mark",
        "parameters": {"key": "cell.done", "value": True},
        "timing": "in_flow",
        "children": [],
    }
    document = program_document(catalog, tree)
    document["blackboard"] = {
        "namespaces": [{"namespace_id": "cell", "owner": "program"}],
        "keys": [{"key": "cell.done", "type": "bool", "access": "read_write", "persistence": "run"}],
    }
    program = Program.from_dict(_sealed(document), catalog)
    assert program.tree.timing == "in_flow"
    assert program.to_dict()["tree"]["timing"] == "in_flow"
