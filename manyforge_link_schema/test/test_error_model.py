"""The error model's generator (tools/generate_history_schema.py
`generate_errors`, OD-516 (3.3), OD-511 (b), OD-520): ErrorReason, arms by
concept with each code's own members, and the refusals that keep the model
within its bounds."""

from __future__ import annotations

import sys
from pathlib import Path

import pytest

PACKAGE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(PACKAGE / "tools"))

import generate_history_schema as generator  # noqa: E402
from fbs_model import load  # noqa: E402


def _generate(model: dict, tmp_path: Path) -> str:
    part = tmp_path / "part.fbs"
    part.write_text('include "common.fbs";\nnamespace manyforge.link;\n', encoding="utf-8")
    (tmp_path / "common.fbs").write_text((PACKAGE / "schema/common.fbs").read_text(encoding="utf-8"),
                                         encoding="utf-8")
    gen = generator.Generator(load([part]), {})
    gen.generate_errors({"schema_version": generator.ERRORS_SCHEMA, **model})
    return generator.render(gen, ["common.fbs"], ["// test"])


def _members(count: int) -> dict:
    return {f"m{i}": {"type": "integer", "presence": "omittable"} for i in range(count)}


MODEL = {
    "reasons": ["first_reason", "second_reason"],
    "codes": {
        "example_bound_failed": {"arm": "bound", "members": ["link"],
                                 "reasons": ["second_reason", "first_reason"]},
        "example_other_bound_failed": {"arm": "bound"},
        "example_plain_failed": {"reasons": ["first_reason"]},
    },
    "arms": {"bound": {"members": {"link": {"type": "string", "enum": ["l1", "l2"]}}}},
}


def test_reasons_and_shared_arms(tmp_path: Path) -> None:
    text = _generate(MODEL, tmp_path)
    assert "enum ErrorReason : ushort {" in text
    # File order kept (append-only), each value with the codes that allow it.
    assert text.index("first_reason (error_codes:") < text.index("second_reason (error_codes:")
    assert 'first_reason (error_codes: "example_bound_failed example_plain_failed")' in text
    assert 'second_reason (error_codes: "example_bound_failed")' in text
    assert "table ErrorDetailsBound {" in text
    assert 'bound:ErrorDetailsBound (json: "example_bound_failed example_other_bound_failed")' in text
    assert 'none:ErrorDetailsNone (json: "")' in text


@pytest.mark.parametrize("change,refusal", [
    (lambda m: m["reasons"].append("first_reason"), "listed twice"),
    (lambda m: m["reasons"].append("unused_reason"), "allowed by no code"),
    (lambda m: m["codes"]["example_plain_failed"]["reasons"].append("unknown_reason"), "`reasons` lacks"),
    (lambda m: m["codes"].update({"Not_A_Code": {"reasons": ["first_reason"]}}), "not snake_case"),
    # CHANGED-BY OD-518 S-5: a code with neither an arm nor a reason is valid (code-only error).
    (lambda m: m["codes"]["example_plain_failed"].update({"arm": "missing"}), "`arms` lacks"),
    (lambda m: m["codes"]["example_bound_failed"].update({"members": ["absent"]}), "which arm bound lacks"),
    (lambda m: m["codes"]["example_plain_failed"].update({"members": ["link"]}), "names no arm"),
    (lambda m: m["arms"].update({"unused": {"members": _members(1)}}), "named by no code"),
    (lambda m: (m["arms"]["bound"].update({"members": _members(65)}),
                m["codes"]["example_bound_failed"].pop("members")), "at most 64"),
    (lambda m: (m["arms"].update({"copy": {"members": {"link": {
        "type": "string", "enum": ["l1", "l2"], "note": "another producer"}}}}),
                m["codes"]["example_plain_failed"].update({"arm": "copy"})), "share one arm"),
    (lambda m: m.update({"unknown": 1}), "unknown top-level keys"),
])
def test_the_model_is_refused_outside_its_rules(tmp_path: Path, change, refusal: str) -> None:
    import copy

    model = copy.deepcopy(MODEL)
    change(model)
    with pytest.raises(generator.Unmapped, match=refusal):
        _generate(model, tmp_path)


def test_a_union_holds_at_most_255_arms(tmp_path: Path) -> None:
    codes = {f"example_code_{i}": {"arm": f"arm_{i}"} for i in range(255)}
    arms = {f"arm_{i}": {"members": {f"own_{i}": {"type": "bool"}}}
            for i in range(255)}
    with pytest.raises(generator.Unmapped, match="a union holds 255"):
        _generate({"reasons": [], "codes": codes, "arms": arms}, tmp_path)
    del codes["example_code_254"], arms["arm_254"]
    assert "union ErrorDetails {" in _generate({"reasons": [], "codes": codes, "arms": arms}, tmp_path)
