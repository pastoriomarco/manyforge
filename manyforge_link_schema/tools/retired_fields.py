"""Released fields absent from the authoring models. Reserve their vtable
positions only when rendering FlatBuffers. Indices count active declarations
before each gap, excluding earlier gaps."""
from __future__ import annotations

_ITEM = "RuntimeConfigRos2ControlExecutionV1PoseSourcesItemSimulationEntitiesItem"
_SIM = "RuntimeConfigPoseSourceV2Simulation"
_BOUNDS = ("grasp_lost_translation_m:double = null", "grasp_lost_rotation_rad:double = null")
_GAPS = {
    "HistAlarmDetailsSceneCarriedObjectLost": {2: ("full_text:string",)},
    "ErrorDetailsScenePose": {
        9: ("carrier_link:string", "reference_link:string", "holder_command_target_id:string",
            "holder_component_id:string", "gripper_link:string", "measured_entity:string",
            "measured_link:string", "frame_role_id:string", "model_instance_id:string"),
        12: ("translation_m:double = null", "rotation_rad:double = null",
             "bound_translation_m:double = null", "bound_rotation_rad:double = null"),
    },
    "SceneAttachCarriedObjectOnGraspLost": {3: ("detach:bool = null",)},
    "SceneAttachCarriedObjectDefaults": {0: _BOUNDS},
    "SceneAttachCarriedObjectParameters": {5: _BOUNDS},
    _ITEM: {8: (f"relative_references:[{_ITEM}RelativeReferencesItem]",)},
    _SIM: {1: (f"relative_reference:{_SIM}RelativeReference",
               f"relative_references:[{_SIM}RelativeReferencesItem]")},
}


def reserve_fields(lines: list[str], table: str, index: int) -> None:
    for declaration in _GAPS.get(table, {}).get(index, ()):
        lines.append(f"  {declaration} (deprecated);")


# Retired types used only by the reserved runtime configuration fields.
RETIRED_RUNTIME_TYPES = """table RuntimeConfigRos2ControlExecutionV1PoseSourcesItemSimulationEntitiesItemRelativeReferencesItem {
  command_target_id:string (deprecated);
  controllable_component_id:string (deprecated);
  entity:string (deprecated);
  gripper_link:string (deprecated);
  link:string (deprecated);
  source_header_frame_id:string (deprecated);
}
table RuntimeConfigPoseSourceV2SimulationRelativeReference {
  entity:string (deprecated);
  link:string (deprecated);
  source_header_frame_id:string (deprecated);
}
table RuntimeConfigPoseSourceV2SimulationRelativeReferencesItem {
  command_target_id:string (deprecated);
  controllable_component_id:string (deprecated);
  entity:string (deprecated);
  gripper_link:string (deprecated);
  link:string (deprecated);
  source_header_frame_id:string (deprecated);
}"""
