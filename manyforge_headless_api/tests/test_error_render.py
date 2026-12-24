"""Unit tests for the one Python error renderer (OD-516 (3.5), (3.6); OD-518 X-5)."""

from __future__ import annotations

import json
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import pytest

from manyforge_headless_api.error_codes import ERROR_TEXT
from manyforge_headless_api.error_render import (
    CONTROLLER_TEXT_BYTES,
    EXTERNAL_TEXT_BYTES,
    ExternalText,
    cut_to_ceiling,
    error_json,
    error_members,
    render_error,
    typed_error,
)

VECTORS_PATH = Path(__file__).resolve().parents[2] / "manyforge_link_schema" / "test" / "external_text_cut.vectors.json"


@dataclass(frozen=True)
class _Error:
    code: str
    reason: str | None = None
    details: dict[str, Any] = field(default_factory=dict)
    producer: str = "headless_api"
    external_text: ExternalText | None = None
    cause: _Error | None = None
    reference: dict[str, Any] | None = None


def test_cut_to_ceiling_matches_shared_cpp_vectors() -> None:
    doc = json.loads(VECTORS_PATH.read_text(encoding="utf-8"))
    vectors = doc["vectors"]
    assert vectors
    for row in vectors:
        text = bytes.fromhex(row["input_hex"]).decode("utf-8")
        kept = cut_to_ceiling(text, row["ceiling"])
        assert kept.text.encode("utf-8").hex() == row["expected_hex"], row["name"]
        assert kept.cut is row["expected_cut"], row["name"]


def test_cut_to_ceiling_constants_and_negative_ceiling() -> None:
    assert EXTERNAL_TEXT_BYTES == 1024
    assert CONTROLLER_TEXT_BYTES == 256
    with pytest.raises(ValueError):
        cut_to_ceiling("abc", -1)


def test_render_error_from_catalog_code_reason_and_full() -> None:
    code = "program_run_admission_failed"
    reason = "owner_closing"
    err = _Error(code=code, reason=reason, details={"component_id": "arm_1"})
    compact_code, full_code = ERROR_TEXT[code]
    compact_reason, full_reason = ERROR_TEXT[reason]

    short = render_error(err)
    assert short == f"{compact_code}: {compact_reason} (Component id: arm_1)"

    long_text = render_error(err, full=True)
    expected_fulls = " ".join(x for x in (full_code, full_reason) if x)
    assert long_text == f"{compact_code}: {compact_reason}. {expected_fulls} (Component id: arm_1)"

    # When reason equals code, compact text is not duplicated.
    same = _Error(code=code, reason=code)
    assert render_error(same) == compact_code


def test_render_error_typed_validation_problem() -> None:
    code = "invalid_request"
    err = _Error(
        code=code,
        details={
            "problem": {
                "path": "components[arm_1].speed_scale",
                "problem": "out_of_range",
                "expected": {"kind": "range", "min": 0.01, "max": 1.0},
            }
        },
    )
    rendered = render_error(err)
    assert ERROR_TEXT[code][0] in rendered
    assert "Problem:" in rendered
    assert "path components[arm_1].speed_scale" in rendered
    assert "problem out_of_range" in rendered
    assert "min 0.01" in rendered
    assert "max 1.0" in rendered


def test_render_error_cause_and_external_text_marks() -> None:
    inner = _Error(code="component_not_ready", reason="owner_closing", producer="kernel")
    outer = _Error(
        code="execution_rejected",
        producer="execution_host",
        cause=inner,
        external_text=ExternalText(text="controller fault", cut=True),
    )
    rendered = render_error(outer)
    assert f"— cause: {ERROR_TEXT['component_not_ready'][0]}: {ERROR_TEXT['owner_closing'][0]}" in rendered
    assert rendered.endswith('· "controller fault" (cut)')

    uncut = _Error(code="execution_rejected", external_text=ExternalText(text="ok", cut=False))
    assert '· "ok"' in render_error(uncut)
    assert "(cut" not in render_error(uncut)


def test_error_json_shape_and_lean_cause() -> None:
    grandchild = _Error(code="invalid_request", producer="deployment")
    child = _Error(
        code="component_not_ready", reason="owner_closing", producer="kernel",
        details={"component_id": "arm_1"}, cause=grandchild,
        reference={"writer_epoch": 7, "sequence": 3},
    )
    outer = _Error(
        code="execution_rejected",
        reason=None,
        details={"component_id": "arm_1"},
        producer="execution_host",
        external_text=ExternalText(text="err", cut=True),
        cause=child,
        reference={"writer_epoch": "18446744073709551615", "sequence": 9},
    )
    body = error_json(outer)
    assert set(body.keys()) == {
        "code", "details", "producer", "external_text", "cause", "reference", "message",
    }
    assert body["code"] == "execution_rejected"
    # C20: `reason` is omittable: left out when the error has none.
    assert "reason" not in body
    assert body["details"] == {"component_id": "arm_1"}
    assert body["producer"] == "execution_host"
    assert body["external_text"] == {"text": "err", "cut": True}
    assert body["reference"] == {"writer_epoch": "18446744073709551615", "sequence": 9}
    assert body["message"] == render_error(outer)
    # OD-547 (3): the cause is code, reason, producer, external text and its
    # reference: no details, no cause of its own (C18, OD-511 (d)).
    assert body["cause"] == {
        "code": "component_not_ready", "reason": "owner_closing", "producer": "kernel",
        "reference": {"writer_epoch": 7, "sequence": 3},
    }
    assert error_members(outer) == {key: value for key, value in body.items() if key != "message"}


def test_typed_failure_carries_its_reference() -> None:
    from manyforge_headless_api.native import HeadlessApiError

    reference = {"writer_epoch": 5, "sequence": 1}
    failure = HeadlessApiError.from_typed(
        {"code": "execution_rejected", "details": {}, "producer": "execution_host", "reference": reference}
    )
    assert failure.reference == reference
    assert typed_error(failure).reference == reference
    assert error_members(typed_error(failure))["reference"] == reference


def test_missing_catalog_row_raises() -> None:
    with pytest.raises(KeyError):
        render_error(_Error(code="definitely_not_a_real_catalog_code_xyz"))
    with pytest.raises(KeyError):
        render_error(_Error(code="execution_rejected", reason="definitely_not_a_real_reason_xyz"))
    with pytest.raises(KeyError):
        render_error(_Error(code="execution_rejected", cause=_Error(code="definitely_not_a_real_cause_xyz")))


def test_gateway_error_str_is_the_catalog_rendering() -> None:
    # The core's GatewayError renders through the one renderer (typed_error
    # reads its members in the schema's JSON form, external text and cause).
    core = pytest.importorskip("manyforge_headless_py")
    from manyforge_headless_api.error_render import TypedError, typed_error

    cause = {"code": "component_fault", "reason": "component_fault",
             "details": {"component_id": "robot"}, "producer": "component_manager"}
    error = core.GatewayError(
        "execution_owner_unavailable", None, {}, "headless_api",
        {"text": "socket closed", "cut": False}, cause=cause,
    )
    assert typed_error(error) == TypedError(
        "execution_owner_unavailable", None, {}, "headless_api",
        ExternalText("socket closed", False), typed_error(cause),
    )
    assert str(error) == render_error(typed_error(error))


def test_render_token_fills_placeholders_from_typed_values() -> None:
    from manyforge_headless_api.error_render import render_token

    assert render_token("history_export_written", rows=3, path="/tmp/out") == (
        "History export written. Wrote 3 History rows to /tmp/out.")
    assert render_token("previous_run_removed", item="a", max_runs=5, max_gib=2, min_free="10 GB").startswith(
        "Removed a. Oldest first.")
