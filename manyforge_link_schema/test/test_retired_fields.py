"""Wire offsets must survive removal of settings from generated views."""
import sys
from pathlib import Path

PACKAGE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(PACKAGE / "tools"))

from fbs_model import load  # noqa: E402

SCHEMA = load(sorted((PACKAGE / "schema").glob("*.fbs")))


def test_retired_fields_keep_offsets_and_capacity_without_exposing_settings(tmp_path):
    from generate_link_schema import descriptor_model, table_bytes

    source = tmp_path / "retired.fbs"
    source.write_text("""
        table Part { name:string; }
        union Choice { Part }
        table Record {
            old:string (deprecated);
            value:Choice;
            prior:double (deprecated);
            current:bool;
            unused:int (deprecated);
        }
    """, encoding="utf-8")
    schema = load([source])
    table = schema.tables["Record"]
    assert table.wire_slots == 6
    assert table_bytes(schema, table) == 15 + 25 * 6
    assert [(row.json, row.voffset) for row in descriptor_model(schema).rows["Record"]] == [
        ("value", 8), ("current", 12),
    ]


def test_released_scene_field_positions():
    expected = {
        "ErrorDetailsScenePose": ("stop_motion", 25),
        "GraspLostResponse": ("raise_alarm", 1),
        "CarriedObjectAttachment": ("on_grasp_lost", 10),
        "AttachCarriedObjectOperation": ("on_grasp_lost", 8),
        "SceneAttachCarriedObjectOnGraspLost": ("detach_on_overclose", 4),
        "SceneAttachCarriedObjectDefaults": ("on_grasp_lost", 2),
        "SceneAttachCarriedObjectParameters": ("on_grasp_lost", 7),
        "RuntimeConfigRos2ControlExecutionV1PoseSourcesItemSimulationEntitiesItem":
            ("source_coordinate_frame_id", 9),
        "RuntimeConfigPoseSourceV2Simulation": ("source_coordinate_frame_id", 3),
    }
    for table, (member, position) in expected.items():
        fields = SCHEMA.tables[table].fields
        assert {f.name: f.slot for f in fields}[member] == position
        assert all("deprecated" not in f.attrs for f in fields)
    for name in ("GraspLostBound", "GraspLostCheck", "RuntimeConfigPoseSourceV2SimulationRelativeReference"):
        assert name not in SCHEMA.tables
        assert name not in SCHEMA.order
    # The former simulator-with-references tag cannot identify a new payload.
    assert 3 not in {v.value for v in SCHEMA.enums["PoseObservationKind"].values}
