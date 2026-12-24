#!/usr/bin/env python3
"""Lint-style guard test: prevent invented wire shapes in engine tests (DX-4324).

Enforces two invariants across manyforge_program_engine/test/*.cpp:
1. Banned invented-shape patterns (regression guard for previously caught bugs):
   - No test may post `reset_cycle` with a nested `"options"` object.
   - No test may answer `manager_status` with a top-level `"active"` outside `"status"`.
2. New test files that post a P1 command kind (start_run, reset_cycle,
   prepare_applied_scene, resume_motion, start_motion, resume_halt,
   apply_recovery_action, write_runtime_blackboard, stage_manual_result,
   set_persistent_value, reset_persistent_value, clear_persistent_values,
   preview_node_correction, node_availability) must include
   `"real_producer_fixtures.hpp"` and derive their payloads from the real-producer
   golden fixtures rather than hand-writing ad-hoc maps.
   Pre-existing legacy test files are explicitly allowlisted so existing unit
   tests keep passing while every newly added test file is strictly guarded.
3. New tests posting covered L1 facts through PostFact or FactOf load an L1 fixture
   (real_producer_fixtures.hpp: L1FixtureValue, LoadFixtureObject/Value("l1", ...),
   LoadL1FrameBytes).
"""

from __future__ import annotations

from pathlib import Path
import re
import sys

TEST_DIR = Path(__file__).resolve().parent

P1_COMMAND_KINDS = (
    "start_run",
    "reset_cycle",
    "prepare_applied_scene",
    "resume_motion",
    "start_motion",
    "resume_halt",
    "apply_recovery_action",
    "write_runtime_blackboard",
    "stage_manual_result",
    "set_persistent_value",
    "reset_persistent_value",
    "clear_persistent_values",
    "preview_node_correction",
    "node_availability",
)

# Frozen allowlist of pre-existing test files written before DX-4324.
# Do NOT add new files here; new tests must include "real_producer_fixtures.hpp".
LEGACY_P1_TEST_ALLOWLIST = frozenset(
    {
        "test_cycle_owner.cpp",
        "test_dx4299_node_action_shapes.cpp",
        "test_dx4306_examples_fixes.cpp",
        "test_engine_surface.cpp",
        "test_node_preview.cpp",
        "test_ref4_test_failure_release_revision.cpp",
        "test_ref4_test_runtime_controls.cpp",
        "test_ref5_test_production_ports_P1.cpp",
        "test_ref5_test_production_ports_P1b.cpp",
        "test_ref5_test_production_ports_P2b.cpp",
        "test_ref5_test_runtime_R1.cpp",
        "test_ref5_test_runtime_R1_owner.cpp",
        "test_ref6_test_failure_release_revision.cpp",
        "test_ref6_test_persistent_values.cpp",
        "test_ref6_test_runtime_b2.cpp",
        "test_ref6_test_runtime_b2_owner.cpp",
        "test_ref6_test_runtime_controls.cpp",
        "test_ref7_test_production_ports_observation.cpp",
        "test_ref7_test_production_ports_scope.cpp",
        "test_ref8_test_interrupt_state_mirror_H11.cpp",
        "test_ref8_test_program_run_owner_H19.cpp",
        "test_ref8_test_runtime_H01.cpp",
        "test_ref8_test_runtime_H02.cpp",
        "test_ref8_test_runtime_H03.cpp",
        "test_ref8_test_runtime_H04.cpp",
        "test_ref8_test_runtime_H05.cpp",
        "test_ref8_test_runtime_H06.cpp",
        "test_ref_test_bbkey_publication.cpp",
        "test_ref_test_failure_release_revision.cpp",
        "test_ref_test_gateway_calls.cpp",
        "test_ref_test_mock_simulation_runner.cpp",
        "test_ref_test_node_attempt_history.cpp",
        "test_ref_test_nodes.cpp",
        "test_ref_test_program_run_owner.cpp",
        "test_ref_test_reset_history.cpp",
        "test_ref_test_reset_persistent_keys.cpp",
        "test_ref_test_runtime.cpp",
        "test_run_owner.cpp",
        "test_stored_value_commands.cpp",
    }
)

_POST_P1_RE = re.compile(
    r'(?:Post|Command|Send|Dispatch)\s*\([^;\n]*"('
    + "|".join(re.escape(k) for k in P1_COMMAND_KINDS)
    + r')"'
)
_BANNED_RESET_OPTIONS_RE = re.compile(
    r'"reset_cycle"[^;]{0,300}"options"\s*,', re.DOTALL
)
_BANNED_FLAT_MANAGER_STATUS_RE = re.compile(
    r'AnswerManager\s*\(\s*\{\s*\{\s*"active"\s*,', re.DOTALL
)


# Existing link test doubles. New files posting a covered L1 fact use the loader.
LEGACY_L1_TEST_ALLOWLIST = frozenset(
    {
        "test_cycle_owner.cpp",
        "test_dx4306_examples_fixes.cpp",
        "test_halt_waits.cpp",
        "test_node_actions.cpp",
        "test_node_e4.cpp",
        "test_ref2_test_production_ports_b.cpp",
        "test_ref2_test_production_ports_d.cpp",
        "test_ref2_test_runtime_controls.cpp",
        "test_ref4_test_failure_release_revision.cpp",
        "test_ref4_test_runtime_controls.cpp",
        "test_ref5_test_production_ports_P1b.cpp",
        "test_ref5_test_production_ports_P2.cpp",
        "test_ref5_test_runtime_R1_owner.cpp",
        "test_ref6_edge_wait_run_starter.cpp",
        "test_ref6_test_failure_release_revision.cpp",
        "test_ref6_test_runtime_b2.cpp",
        "test_ref6_test_runtime_b2_owner.cpp",
        "test_ref6_test_runtime_controls.cpp",
        "test_ref7_test_production_ports_observation.cpp",
        "test_ref7_test_production_ports_scene.cpp",
        "test_ref7_test_production_ports_scope.cpp",
        "test_ref8_test_interrupt_state_mirror_H08.cpp",
        "test_ref8_test_interrupt_state_mirror_H09.cpp",
        "test_ref8_test_motion_automatic_retry_H12.cpp",
        "test_ref8_test_motion_automatic_retry_H13.cpp",
        "test_ref8_test_runtime_H04.cpp",
        "test_ref8_test_runtime_H05.cpp",
        "test_ref_test_failure_release_revision.cpp",
        "test_ref_test_gateway_calls.cpp",
        "test_ref_test_interrupt_state_mirror.cpp",
        "test_ref_test_io_signal_nodes.cpp",
        "test_ref_test_io_watch_transport.cpp",
        "test_ref_test_mock_simulation_runner.cpp",
        "test_ref_test_motion_automatic_retry.cpp",
        "test_ref_test_node_attempt_history.cpp",
        "test_ref_test_nodes.cpp",
        "test_ref_test_owner_calls_leave_the_tick.cpp",
        "test_ref_test_program_run_owner.cpp",
        "test_ref_test_runtime.cpp",
        "test_run_owner.cpp",
        "test_run_starter.cpp",
        "test_scene_preparation.cpp",
        "test_wake_quiescence.cpp",
    }
)
_POST_L1_RE = re.compile(
    r'(?:PostFact|FactOf)\s*\([^;]*?(?:kFact(?:RunScope|OperationAssessment|StopRecord|'
    r'WatchMatched|RuleState|SystemValue|Cell|Job|GripperStatus|ResetPositionCapability|ValueSourceReady|'
    r'BlendStatus|BlendNotPossible)\b'
    r'|"(?:run_scope|operation_assessment|stop_record|watch_matched|rule_state|system_value|cell|job|'
    r'gripper_status|reset_position_capability|value_source_ready|blend_status|blend_not_possible)")'
)

# The L1 fixture loaders of real_producer_fixtures.hpp (OD-470 (b) replaced
# `LoadL1Frame` with these; the marker followed it).
_LOADS_L1_FIXTURE_RE = re.compile(
    r'\b(?:L1FixtureValue|LoadL1FrameBytes)\(|\bLoad(?:FixtureObject|FixtureValue)\(\s*"l1"'
)
_POST_BLEND_FACT_RE = re.compile(
    r'(?:PostFact|FactOf)\s*\([^;]*?(?:kFact(?:BlendStatus|BlendNotPossible)\b'
    r'|"(?:blend_status|blend_not_possible)")[^;]*;'
)


def main() -> int:
    violations: list[str] = []
    for path in sorted(TEST_DIR.glob("test_*.cpp")):
        text = path.read_text(encoding="utf-8")
        if _BANNED_RESET_OPTIONS_RE.search(text):
            violations.append(
                f"{path.name}: banned invented reset_cycle nested 'options' shape"
            )
        if _BANNED_FLAT_MANAGER_STATUS_RE.search(text):
            violations.append(
                f"{path.name}: banned invented flat manager_status '{{active: ...}}' shape "
                "(must nest under 'status')"
            )
        if path.name not in LEGACY_P1_TEST_ALLOWLIST:
            match = _POST_P1_RE.search(text)
            if match and '#include "real_producer_fixtures.hpp"' not in text:
                violations.append(
                    f"{path.name}: posts P1 command '{match.group(1)}' without "
                    '#include "real_producer_fixtures.hpp"'
                )

        if (path.name not in LEGACY_L1_TEST_ALLOWLIST and _POST_L1_RE.search(text)
                and not _LOADS_L1_FIXTURE_RE.search(text)):
            violations.append(
                f"{path.name}: posts a covered L1 fact without a real-producer fixture"
            )
        for match in _POST_BLEND_FACT_RE.finditer(text):
            if not _LOADS_L1_FIXTURE_RE.search(match.group()):
                violations.append(f"{path.name}: posts an L1 blend fact without a real-producer fixture")

    if violations:
        for line in violations:
            print(f"LINT VIOLATION: {line}", file=sys.stderr)
        return 1

    print("OK: no invented wire shapes or unguarded P1/L1 test files found")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
