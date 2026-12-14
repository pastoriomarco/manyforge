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
    render_error,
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


def test_cut_to_ceiling_matches_shared_cpp_vectors() -> None:
    doc = json.loads(VECTORS_PATH.read_text(encoding="utf-8"))
    vectors = doc["vectors"]
    assert vectors
    for row in vectors:
        text = bytes.fromhex(row["input_hex"]).decode("utf-8")
        kept = cut_to_ceiling(text, row["ceiling"])
        assert kept.text.encode("utf-8").hex() == row["expected_hex"], row["name"]
        assert kept.cut is row["expected_cut"], row["name"]
        assert kept.history_event_id is None


def test_cut_to_ceiling_constants_and_negative_ceiling() -> None:
    assert EXTERNAL_TEXT_BYTES == 1024
    assert CONTROLLER_TEXT_BYTES == 256
    with pytest.raises(ValueError):
        cut_to_ceiling("abc", -1)


def test_render_error_from_catalog_code_reason_and_full() -> None:
    code = "program_run_admission_failed"
    reason = "typed_refusal_over_link_answer_bound"
    err = _Error(code=code, reason=reason, details={"link": "L2"})
    compact_code, full_code = ERROR_TEXT[code]
    compact_reason, full_reason = ERROR_TEXT[reason]

    short = render_error(err)
    assert short == f"{compact_code}: {compact_reason} (Link: L2)"

    long_text = render_error(err, full=True)
    expected_fulls = " ".join(x for x in (full_code, full_reason) if x)
    assert long_text == f"{compact_code}: {compact_reason}. {expected_fulls} (Link: L2)"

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
        external_text=ExternalText(text="controller fault", cut=True, history_event_id=42),
    )
    rendered = render_error(outer)
    assert f"— cause: {ERROR_TEXT['component_not_ready'][0]}: {ERROR_TEXT['owner_closing'][0]}" in rendered
    assert '· "controller fault" (cut, History event 42)' in rendered

    cut_no_id = _Error(code="execution_rejected", external_text=ExternalText(text="oops", cut=True))
    assert '· "oops" (cut)' in render_error(cut_no_id)

    uncut = _Error(code="execution_rejected", external_text=ExternalText(text="ok", cut=False))
    assert '· "ok"' in render_error(uncut)
    assert "(cut" not in render_error(uncut)


def test_error_json_shape_and_one_level_cause() -> None:
    grandchild = _Error(code="invalid_request", producer="deployment")
    child = _Error(code="component_not_ready", reason="owner_closing", producer="kernel", cause=grandchild)
    outer = _Error(
        code="execution_rejected",
        reason=None,
        details={"component_id": "arm_1"},
        producer="execution_host",
        external_text=ExternalText(text="err", cut=True, history_event_id=7),
        cause=child,
    )
    body = error_json(outer)
    assert set(body.keys()) == {"code", "reason", "details", "producer", "external_text", "cause", "message"}
    assert body["code"] == "execution_rejected"
    assert body["reason"] is None
    assert body["details"] == {"component_id": "arm_1"}
    assert body["producer"] == "execution_host"
    assert body["external_text"] == {"text": "err", "cut": True, "history_event_id": 7}
    assert body["message"] == render_error(outer)
    # C18 / OD-511 (d): cause is strictly one level deep.
    assert body["cause"]["code"] == "component_not_ready"
    assert "cause" not in body["cause"]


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
