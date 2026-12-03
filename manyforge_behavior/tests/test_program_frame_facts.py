from copy import deepcopy

import pytest

from manyforge_behavior.program_frame_facts import ProgramFrameFacts


IDENTITY = {
    "applied_record_digest": "record",
    "program_binding_id": "binding",
    "program_revision": "revision",
    "retained_bundle_id": "bundle",
    "graph_revision": "graph",
}


def facts() -> dict:
    return {
        **IDENTITY,
        "components": ["arm"],
        "frames": [
            {"reference": {"component_id": "arm", "frame_id": "alias"}, "match_count": 1},
            {"reference": {"component_id": "arm", "frame_id": "ambiguous"}, "match_count": 2},
            {"reference": {"component_id": "arm", "frame_id": "model_base"}, "match_count": 1},
        ],
    }


def test_capture_keeps_unique_ambiguous_and_missing_distinct_and_immutable() -> None:
    wire = facts()
    captured = ProgramFrameFacts.from_capture(wire, IDENTITY)
    wire["frames"][0]["match_count"] = 2
    assert captured.match_count("arm", "alias") == 1
    assert captured.match_count("arm", "model_base") == 1
    assert captured.match_count("arm", "ambiguous") == 2
    assert captured.match_count("arm", "absent") == 0
    assert captured.match_count("derived_companion", "alias") == 0
    with pytest.raises(TypeError):
        captured.frames[("arm", "alias")] = 2


@pytest.mark.parametrize("field", list(IDENTITY))
def test_capture_refuses_every_stale_identity(field: str) -> None:
    stale = deepcopy(facts())
    stale[field] = "stale"
    with pytest.raises(ValueError, match="differs from captured Applied identity"):
        ProgramFrameFacts.from_capture(stale, IDENTITY)


def test_capture_refuses_unsorted_or_nonmember_facts() -> None:
    unsorted = facts()
    unsorted["frames"].reverse()
    with pytest.raises(ValueError, match="sorted and unique"):
        ProgramFrameFacts.from_capture(unsorted, IDENTITY)
    foreign = facts()
    foreign["frames"][0]["reference"]["component_id"] = "derived_companion"
    with pytest.raises(ValueError, match="component"):
        ProgramFrameFacts.from_capture(foreign, IDENTITY)


def test_runtime_program_checks_captured_match_and_allowed_frames() -> None:
    from manyforge_behavior.program import (
        BlackboardKeyDeclaration, Program, ProgramFrameReferenceError,
        ProgramValidationError,
    )

    program = object.__new__(Program)
    program._data = {"api_version": "manyforge.program.v5", "scene": []}
    program.blackboard_keys = {
        "pose": BlackboardKeyDeclaration("pose", "stored_pose", "read_write", "run", {}),
    }
    captured = program.with_program_frame_facts(ProgramFrameFacts.from_capture(facts(), IDENTITY))

    def pose(frame_id: str, component_id: str = "arm") -> dict:
        return {"frame_ref": {"kind": "target_frame", "frame": {
                    "component_id": component_id, "frame_id": frame_id}},
                "position_m": [0.0, 0.0, 0.0],
                "orientation": {"xyzw": [0.0, 0.0, 0.0, 1.0]}}

    captured.validate_key_value("pose", pose("alias"), path="pose")
    captured.validate_key_value("pose", pose("model_base"), path="pose")
    for frame, component, code in (("absent", "arm", "frame_missing"),
                                    ("ambiguous", "arm", "reference_ambiguous"),
                                    ("alias", "derived", "frame_missing")):
        with pytest.raises(ProgramFrameReferenceError) as error:
            captured.validate_key_value("pose", pose(frame, component), path="pose")
        assert error.value.code == code
        assert error.value.details["component_id"] == component
        assert error.value.details["reference_id"] == frame
    captured.blackboard_keys = {
        "pose": BlackboardKeyDeclaration(
            "pose", "stored_pose", "read_write", "run", {},
            allowed_frames=({"kind": "target_frame", "frame": {
                "component_id": "arm", "frame_id": "other"}},),
        ),
    }
    with pytest.raises(ProgramValidationError, match="allowed_frames"):
        captured.validate_key_value("pose", pose("alias"), path="pose")
