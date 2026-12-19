"""The generated History tables keep their members in declaration order.

A FlatBuffers member's implicit id is its position, so a member inserted
mid-table moves every later one (OD-650 (3)). The generator therefore never
sorts: the data files' order is the schema's order, and a new member is
appended. Pure Python; run with
`python3 -m pytest manyforge_link_schema/test/test_history_member_order.py`.
"""

from __future__ import annotations

import sys
from pathlib import Path

PACKAGE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(PACKAGE / "tools"))

from fbs_model import load  # noqa: E402
from generate_history_schema import Generator  # noqa: E402


def _members(*names: str) -> dict:
    return {name: {"type": "string"} for name in names}


def _generator() -> Generator:
    return Generator(load([PACKAGE / "schema" / "common.fbs"]), {})


def test_members_keep_the_order_the_data_declares_them_in():
    generator = _generator()
    generator.table(_members("zulu", "alpha", "mike"), "HistOrderProbe", "probe")
    assert [f.name for f in generator.decls["HistOrderProbe"].fields] == ["zulu", "alpha", "mike"]


def test_an_appended_member_leaves_the_earlier_positions_unchanged():
    before, after = _generator(), _generator()
    before.table(_members("zulu", "alpha"), "HistOrderProbe", "probe")
    after.table(_members("zulu", "alpha", "beta"), "HistOrderProbe", "probe")
    old = [f.name for f in before.decls["HistOrderProbe"].fields]
    new = [f.name for f in after.decls["HistOrderProbe"].fields]
    assert new[:len(old)] == old and new[len(old):] == ["beta"]



def _union_arms(prefix: str, *keys: str) -> list[tuple[str, str]]:
    """(arm name, json discriminator) of a probe family declared in this order."""
    shapes = {f"{prefix}{key}": {"members": _members("m")} for key in keys}
    generator = Generator(load([PACKAGE / "schema" / "common.fbs"]), shapes)
    generator.keyed_union(prefix, "Hist" + prefix.strip(".").title() + "Union", [], keyless="none")
    (union,) = [d for d in generator.decls.values() if hasattr(d, "arms")]
    return [(arm[0], arm[2]["json"]) for arm in union.arms]


def test_appending_a_key_after_the_fallback_leaves_every_arm_index_unchanged():
    # Both History families (alarm_details, alarm_correlations) select one
    # keyless shape as the fallback (json "").
    for prefix in ("alarm_details.", "alarm_correlations."):
        before = _union_arms(prefix, "zulu", "none", "alpha")
        after = _union_arms(prefix, "zulu", "none", "alpha", "beta")
        assert before == [("zulu", "zulu"), ("fallback", ""), ("alpha", "alpha")]
        assert after[:len(before)] == before and after[len(before):] == [("beta", "beta")]


def test_each_keyed_family_is_declared_in_one_data_file():
    # Data files are read in name order; a family split over files would take
    # that order, not one file's declaration order.
    import yaml
    from generate_history_schema import DATA_DIR, ERRORS_DATA

    homes: dict[str, set[str]] = {}
    for path in sorted(DATA_DIR.glob("*.yaml")):
        if path == ERRORS_DATA:
            continue
        for name in (yaml.safe_load(path.read_text(encoding="utf-8")).get("shapes") or {}):
            for prefix in ("alarm_details.", "alarm_correlations."):
                if name.startswith(prefix):
                    homes.setdefault(prefix, set()).add(path.name)
    assert {prefix: len(files) for prefix, files in homes.items()} == {
        "alarm_details.": 1, "alarm_correlations.": 1}
