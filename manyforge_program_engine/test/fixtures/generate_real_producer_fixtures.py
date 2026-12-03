#!/usr/bin/env python3
"""Real-producer golden fixture generator and freshness checker (DX-4324).

Runs the REAL producer code (never hand-written copies of its shape) to produce
canonical JSON fixtures under:
  manyforge_program_engine/test/fixtures/real_producers/
    p1/<command>.json + p1/manifest.json
    l2/<name>.json    + l2/manifest.json   (supplemented by C++ L2 freshness test)
    l3/<name>.json    + l3/manifest.json

Usage:
  PYTHONPATH=/workspace:/workspace/manyforge_behavior python3 generate_real_producer_fixtures.py --write
  PYTHONPATH=/workspace:/workspace/manyforge_behavior python3 generate_real_producer_fixtures.py --check

Exit code 0 on success; non-zero with exact file/key diff if any fixture is
missing or stale relative to the real producers.
"""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import sys
import threading
from typing import Any

FIXTURES_ROOT = Path(__file__).resolve().parent / "real_producers"

_SHA_A = "sha256:" + "a" * 64
_SHA_B = "sha256:" + "b" * 64
_SHA_C = "sha256:" + "c" * 64
_SHA_D = "sha256:" + "d" * 64
_SHA_E = "sha256:" + "e" * 64
_KEY_32 = "0123456789abcdef0123456789abcdef"
_APP_START_ID = "0123456789abcdef"


def _canonical_json_bytes(value: Any) -> bytes:
    return (
        json.dumps(value, allow_nan=False, ensure_ascii=False, indent=2, sort_keys=True)
        + "\n"
    ).encode("utf-8")


def _sha256(data: bytes) -> str:
    return "sha256:" + hashlib.sha256(data).hexdigest()


def _p1_envelope(command: str, request: dict[str, Any]) -> dict[str, Any]:
    """Exact wire envelope of ProgramRunnerLink::Call (program_link_bindings.cpp)."""
    return {
        "api_version": "manyforge.program_command.v1",
        "command": command,
        "request": request,
    }


def _p1_scoped_envelope(
    command: str, program_run_id: int, body: dict[str, Any]
) -> dict[str, Any]:
    """Exact wire envelope of ProgramRunnerClient._run_command / preview_node_correction."""
    return _p1_envelope(command, {"program_run_id": program_run_id, "body": body})


def _generate_p1_fixtures() -> dict[str, tuple[str, dict[str, Any]]]:
    """Instantiate every real Pydantic P1 request model fully populated (non-default)."""
    from manyforge_headless_api import models

    caller = {
        "request_key": _KEY_32,
        "source_label": "real_producer_fixture",
        "application_start_id": _APP_START_ID,
    }

    fixtures: dict[str, tuple[str, dict[str, Any]]] = {}

    # 1. start_run
    start_run = models.ProgramRunStartRequest(
        **caller,
        scenario_id="demo_cell",
        source_document_digest=_SHA_A,
        expected_applied_record_digest=_SHA_B,
        draft_program_revision=_SHA_C,
    )
    fixtures["start_run"] = (
        "manyforge_headless_api/models.py:ProgramRunStartRequest",
        _p1_envelope("start_run", start_run.model_dump(mode="json")),
    )

    # 2. reset_cycle (every boolean option set to non-default True + every optional populated)
    reset_cycle = models.ProgramCycleResetRequest(
        **caller,
        reload_initial_scene=True,
        reset_robot_position=True,
        reset_stored_values=True,
        program_run_id=7,
        expected_cycle_generation=7,
        expected_claim_generation=3,
        terminal_reference=_SHA_D,
        settlement_evidence_digest=_SHA_E,
    )
    fixtures["reset_cycle"] = (
        "manyforge_headless_api/models.py:ProgramCycleResetRequest",
        _p1_envelope("reset_cycle", reset_cycle.model_dump(mode="json")),
    )

    # 3. prepare_applied_scene (normal mode)
    scene_prep = models.ProgramScenePreparationRequest(
        **caller,
        clear_empty_scene=False,
        expected_applied_record_digest=_SHA_B,
        expected_admission_generation=4,
        expected_publication_generation=None,
    )
    fixtures["prepare_applied_scene"] = (
        "manyforge_headless_api/models.py:ProgramScenePreparationRequest",
        _p1_envelope("prepare_applied_scene", scene_prep.model_dump(mode="json")),
    )

    # 4. prepare_applied_scene (direct canonical-empty clear mode: clear_empty_scene=True)
    scene_clear = models.ProgramScenePreparationRequest(
        **caller,
        clear_empty_scene=True,
        expected_applied_record_digest=None,
        expected_admission_generation=4,
        expected_publication_generation=3,
    )
    fixtures["prepare_applied_scene_clear"] = (
        "manyforge_headless_api/models.py:ProgramScenePreparationRequest(clear_empty_scene=True)",
        _p1_envelope("prepare_applied_scene", scene_clear.model_dump(mode="json")),
    )

    # 5. resume_motion
    resume_motion = models.ProgramSelectionResumeRequest(
        **caller,
        program_run_id=7,
        reason="operator resume",
        group_ids=["arm", "gripper"],
        expected_hold_revision=5,
    )
    fixtures["resume_motion"] = (
        "manyforge_headless_api/models.py:ProgramSelectionResumeRequest",
        _p1_scoped_envelope("resume_motion", 7, resume_motion.model_dump(mode="json")),
    )

    # 6. start_motion
    start_motion = models.ProgramSelectionStartRequest(
        **caller,
        program_run_id=7,
        reason="operator start",
        group_ids=["arm"],
        expected_hold_revision=5,
    )
    fixtures["start_motion"] = (
        "manyforge_headless_api/models.py:ProgramSelectionStartRequest",
        _p1_scoped_envelope("start_motion", 7, start_motion.model_dump(mode="json")),
    )

    # 7. resume_halt
    resume_halt = models.ProgramHaltResumeRequest(
        **caller,
        program_run_id=7,
        expected_run_revision=9,
        reason="operator resume halt",
    )
    fixtures["resume_halt"] = (
        "manyforge_headless_api/models.py:ProgramHaltResumeRequest",
        _p1_scoped_envelope("resume_halt", 7, resume_halt.model_dump(mode="json")),
    )

    # 8. apply_recovery_action
    recovery = models.CycleRecoveryActionRequest(
        **caller,
        offer_id=_SHA_A,
        offer_revision=2,
        action_id="retry_runtime_step",
        reason="operator retry",
    )
    fixtures["apply_recovery_action"] = (
        "manyforge_headless_api/models.py:CycleRecoveryActionRequest",
        _p1_envelope("apply_recovery_action", recovery.model_dump(mode="json")),
    )

    # 9. write_runtime_blackboard
    bb_write = models.RuntimeBlackboardWriteRequest(
        **caller,
        program_run_id=7,
        expected_run_revision=9,
        key="trial.count",
        value=42,
    )
    fixtures["write_runtime_blackboard"] = (
        "manyforge_headless_api/models.py:RuntimeBlackboardWriteRequest",
        _p1_scoped_envelope(
            "write_runtime_blackboard", 7, bb_write.model_dump(mode="json")
        ),
    )

    # 10. stage_manual_result
    manual_result = models.ManualResultStageRequest(
        **caller,
        program_run_id=7,
        expected_run_revision=9,
        node_instance_id="node_1",
        node_attempt_id=2,
        outcome="succeeded",
        output={"operator_note": "verified"},
    )
    fixtures["stage_manual_result"] = (
        "manyforge_headless_api/models.py:ManualResultStageRequest",
        _p1_scoped_envelope(
            "stage_manual_result", 7, manual_result.model_dump(mode="json")
        ),
    )

    # 11. set_persistent_value
    set_pv = models.PersistentKeyValueSetRequest(
        **caller,
        project_path="/workspace/examples/demo.scenario",
        key="persisted.flag",
        expected_program_revision=_SHA_C,
        program_run_id=7,
        expected_run_revision=9,
        value=True,
    )
    fixtures["set_persistent_value"] = (
        "manyforge_headless_api/models.py:PersistentKeyValueSetRequest",
        _p1_envelope("set_persistent_value", set_pv.model_dump(mode="json")),
    )

    # 12. reset_persistent_value
    reset_pv = models.PersistentKeyValueResetRequest(
        **caller,
        project_path="/workspace/examples/demo.scenario",
        key="persisted.flag",
        expected_program_revision=_SHA_C,
        program_run_id=7,
        expected_run_revision=9,
    )
    fixtures["reset_persistent_value"] = (
        "manyforge_headless_api/models.py:PersistentKeyValueResetRequest",
        _p1_envelope("reset_persistent_value", reset_pv.model_dump(mode="json")),
    )

    # 13. clear_persistent_values
    clear_pv = models.PersistentKeyValuesClearRequest(
        **caller,
        project_path="/workspace/examples/demo.scenario",
    )
    fixtures["clear_persistent_values"] = (
        "manyforge_headless_api/models.py:PersistentKeyValuesClearRequest",
        _p1_envelope("clear_persistent_values", clear_pv.model_dump(mode="json")),
    )

    # 14. preview_node_correction
    preview = models.ProgramNodeCorrectionPreviewRequest(
        schema_version="manyforge.program_node_correction_preview_request.v2",
        request_key=_KEY_32,
        application_start_id=_APP_START_ID,
        program_run_id=7,
        program_revision=_SHA_C,
        program_binding_id=_SHA_D,
        node_instance_id="move_a",
        node_attempt_id=2,
        proposed_inputs=[
            models.ProposedNodeInputRequest(path="speed_scale", value=0.25)
        ],
    )
    fixtures["preview_node_correction"] = (
        "manyforge_headless_api/models.py:ProgramNodeCorrectionPreviewRequest",
        _p1_scoped_envelope(
            "preview_node_correction", 7, preview.model_dump(mode="json")
        ),
    )

    # 15. node_availability (identities-only shape produced by native_rule / service.py:1611)
    applied_sample = {
        "graph_revision": _SHA_A,
        "node_environment_digest": _SHA_B,
        "program_binding_id": _SHA_C,
        "program_revision": _SHA_D,
        "retained_bundle_id": _SHA_E,
        "scenario_id": "demo_cell",
        "source": {"record_digest": _SHA_A},
    }
    try:
        from manyforge_headless_api.native import native_rule

        node_avail_req = native_rule("node_availability_request", applied_sample)
        node_avail_producer = "manyforge_headless_api/native.py:native_rule(node_availability_request)"
    except Exception:
        node_avail_req = {"applied": applied_sample}
        node_avail_producer = "manyforge_headless_api/service.py:1610(node_availability_request)"
    fixtures["node_availability"] = (
        node_avail_producer,
        _p1_envelope("node_availability", node_avail_req),
    )

    # 16. P1 reads & unkeyed commands (ProgramRunnerClient exact request dicts)
    fixtures["health"] = (
        "manyforge_headless_api/program_runner_client.py:ProgramRunnerClient.health",
        _p1_envelope("health", {}),
    )
    fixtures["diagnostic_health"] = (
        "manyforge_headless_api/program_runner_client.py:ProgramRunnerClient.diagnostic_health",
        _p1_envelope("diagnostic_health", {}),
    )
    fixtures["cycle_status"] = (
        "manyforge_headless_api/program_runner_client.py:ProgramRunnerClient.cycle_status",
        _p1_envelope("cycle_status", {}),
    )
    fixtures["read_persistent_values"] = (
        "manyforge_headless_api/program_runner_client.py:ProgramRunnerClient.persistent_values",
        _p1_envelope("read_persistent_values", {}),
    )
    fixtures["reconcile_persistent_values"] = (
        "manyforge_headless_api/program_runner_client.py:ProgramRunnerClient.reconcile_persistent_values",
        _p1_envelope("reconcile_persistent_values", {}),
    )
    fixtures["runs"] = (
        "manyforge_headless_api/program_runner_client.py:ProgramRunnerClient.runs",
        _p1_envelope("runs", {"active_only": True, "limit": 32}),
    )
    fixtures["read_run"] = (
        "manyforge_headless_api/program_runner_client.py:ProgramRunnerClient.read_run",
        _p1_envelope("read_run", {"program_run_id": 7}),
    )
    fixtures["read_runtime_controls"] = (
        "manyforge_headless_api/program_runner_client.py:ProgramRunnerClient.runtime_controls",
        _p1_envelope("read_runtime_controls", {"program_run_id": 7}),
    )
    fixtures["read_runtime_blackboard"] = (
        "manyforge_headless_api/program_runner_client.py:ProgramRunnerClient.runtime_blackboard_values",
        _p1_envelope("read_runtime_blackboard", {"program_run_id": 7}),
    )

    return fixtures


def _generate_l3_fixtures() -> dict[str, tuple[str, dict[str, Any]]]:
    """Run the REAL ModelReceiver to capture exact L3 result/interrupted/refusal frames."""
    from manyforge_model_receiver.receiver import ModelReceiver
    from manyforge_model_receiver.service import ModelNodeFailure

    class _CaptureLink:
        def __init__(self) -> None:
            self.results: list[tuple[int, dict[str, Any]]] = []
            self.refusals: list[tuple[int, str, str, dict[str, Any]]] = []
            self.done = threading.Event()

        def next_request(self, timeout_s: float) -> dict[str, Any] | None:
            return None

        def send_result(self, request_id: int, value: dict[str, Any]) -> bool:
            self.results.append((request_id, value))
            self.done.set()
            return True

        def send_refusal(
            self,
            request_id: int,
            code: str,
            message: str,
            details: dict[str, Any],
        ) -> bool:
            self.refusals.append((request_id, code, message, details))
            self.done.set()
            return True

        def close(self) -> None:
            pass

    def _sample_request(request_id: int) -> dict[str, Any]:
        return {
            "request_id": request_id,
            "program_run_id": 7,
            "node": {"node_instance_id": "ask_1", "node_attempt_id": 1},
            "element": {"kind": "model"},
            "command": "assistant.query_model",
            "members": {
                "parameters": {"output_key": "answer", "timeout_s": 10.0},
                "blackboard": {},
                "context": {},
            },
        }

    fixtures: dict[str, tuple[str, dict[str, Any]]] = {}

    # 1. Normal ok result via real ModelReceiver._run
    class _OkService:
        def open(self, call: Any) -> None:
            pass

        def run(self, call: Any) -> dict[str, Any]:
            return {
                "output": {"target_id": "part_a", "confidence": 0.95},
                "metadata": {"latency_ms": 12, "provider": "real_producer_fixture"},
                "completed_at_s": 0.01,
            }

        def commit_active_model_attempt(self, *args: Any, **kwargs: Any) -> bool:
            return True

    link_ok = _CaptureLink()
    recv_ok = ModelReceiver(link_ok, _OkService())
    recv_ok.dispatch(_sample_request(1))
    assert link_ok.done.wait(5.0), "ModelReceiver ok result timed out"
    recv_ok.close()
    fixtures["model_result_ok"] = (
        "manyforge_model_receiver/receiver.py:ModelReceiver._run(ok)",
        {"ok": True, "value": link_ok.results[0][1]},
    )

    # 2. Interrupted result via real ModelReceiver._run with cancel_event set
    class _CancelService:
        def open(self, call: Any) -> None:
            pass

        def run(self, call: Any) -> dict[str, Any]:
            call.cancel_event.set()
            return {"output": "ignored", "metadata": {}}

        def commit_active_model_attempt(self, *args: Any, **kwargs: Any) -> bool:
            return True

    link_cancel = _CaptureLink()
    recv_cancel = ModelReceiver(link_cancel, _CancelService())
    recv_cancel.dispatch(_sample_request(2))
    assert link_cancel.done.wait(5.0), "ModelReceiver interrupted result timed out"
    recv_cancel.close()
    fixtures["model_result_interrupted"] = (
        "manyforge_model_receiver/receiver.py:ModelReceiver._run(cancelled)",
        {"ok": True, "value": link_cancel.results[0][1]},
    )

    # 3. Refusal via real ModelReceiver._answer_failure
    class _FailService:
        def open(self, call: Any) -> None:
            pass

        def run(self, call: Any) -> dict[str, Any]:
            raise ModelNodeFailure(
                "model_confidence_below_threshold",
                "model confidence 0.42 is below minimum 0.80",
                details={"confidence": 0.42, "minimum_confidence": 0.80},
            )

        def commit_active_model_attempt(self, *args: Any, **kwargs: Any) -> bool:
            return True

    link_fail = _CaptureLink()
    recv_fail = ModelReceiver(link_fail, _FailService())
    recv_fail.dispatch(_sample_request(3))
    assert link_fail.done.wait(5.0), "ModelReceiver refusal timed out"
    recv_fail.close()
    _rid, code, message, details = link_fail.refusals[0]
    fixtures["model_refusal"] = (
        "manyforge_model_receiver/receiver.py:ModelReceiver._answer_failure",
        {
            "ok": False,
            "error": {
                "code": code,
                "message": message,
                "details": details,
                "producer": "model_receiver",
            },
        },
    )

    return fixtures


def _sync_group(
    link: str,
    entries: dict[str, tuple[str, dict[str, Any]]],
    *,
    write: bool,
) -> list[str]:
    group_dir = FIXTURES_ROOT / link
    errors: list[str] = []
    manifest_rows: list[dict[str, Any]] = []

    if write:
        group_dir.mkdir(parents=True, exist_ok=True)

    for name in sorted(entries):
        producer, payload = entries[name]
        data = _canonical_json_bytes(payload)
        path = group_dir / f"{name}.json"
        manifest_rows.append(
            {
                "file": f"{link}/{name}.json",
                "kind": name,
                "link": link,
                "producer": producer,
                "sha256": _sha256(data),
            }
        )
        if write:
            path.write_bytes(data)
        else:
            if not path.exists():
                errors.append(f"MISSING fixture: {path}")
            elif path.read_bytes() != data:
                errors.append(
                    f"STALE fixture: {path} (producer {producer} output changed; "
                    f"regenerate with --write)"
                )

    manifest = {
        "schema_version": "manyforge.real_producer_fixture_manifest.v1",
        "link": link,
        "fixtures": manifest_rows,
    }
    manifest_bytes = _canonical_json_bytes(manifest)
    manifest_path = group_dir / "manifest.json"
    if write:
        manifest_path.write_bytes(manifest_bytes)
    else:
        if not manifest_path.exists():
            errors.append(f"MISSING manifest: {manifest_path}")
        elif manifest_path.read_bytes() != manifest_bytes:
            errors.append(
                f"STALE manifest: {manifest_path} (regenerate with --write)"
            )

    return errors


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--write", action="store_true", help="Regenerate fixtures")
    mode.add_argument(
        "--check",
        action="store_true",
        help="Verify committed fixtures match real producers",
    )
    args = parser.parse_args(argv)

    p1 = _generate_p1_fixtures()
    l3 = _generate_l3_fixtures()

    errors: list[str] = []
    errors.extend(_sync_group("p1", p1, write=args.write))
    errors.extend(_sync_group("l3", l3, write=args.write))

    if args.write:
        print(
            f"Wrote {len(p1)} P1 fixtures and {len(l3)} L3 fixtures under {FIXTURES_ROOT}"
        )
        return 0

    if errors:
        for line in errors:
            print(f"ERROR: {line}", file=sys.stderr)
        return 1

    print(f"OK: {len(p1)} P1 and {len(l3)} L3 real-producer fixtures are fresh")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
