"""Every nanosecond time member of the manager history link is a typed integer.

UTC nanoseconds are `long` on the link, never decimal text (a nullable one is
`long = null`); the decimal text of the public JSON is written where an answer
leaves for REST. Pure Python; run with
`python3 -m pytest manyforge_link_schema/test/test_history_time_members.py`.
"""

from __future__ import annotations

import sys
from pathlib import Path

PACKAGE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(PACKAGE / "tools"))

from fbs_model import load  # noqa: E402

SCHEMA = load(sorted((PACKAGE / "schema").glob("*.fbs")))


def test_nanosecond_members_of_manager_history_are_long():
    members = [(table.name, field)
               for table in SCHEMA.tables.values() if Path(table.file).name == "manager_history.fbs"
               for field in table.fields if field.name.endswith("_ns")]
    assert members, "manager_history.fbs has no nanosecond member"
    wrong = [f"{table}.{field.name}: {field.type}" for table, field in members
             if field.type != "long" or field.vector]
    assert wrong == []


def test_the_answers_time_members_are_the_ones_the_test_reads():
    tables = SCHEMA.tables
    for table, name in (("ManagerHistoryEventSummary", "occurred_at_ns"),
                        ("ManagerHistoryEventSummary", "occurred_at_utc_ns"),
                        ("ManagerHistoryRetentionPartition", "first_recorded_utc_ns"),
                        ("ManagerHistoryRetentionPartition", "last_recorded_utc_ns"),
                        ("ManagerHistoryCapture", "opened_at_utc_ns")):
        member = next((f for f in tables[table].fields if f.name == name), None)
        assert member is not None and member.type == "long", f"{table}.{name}"


def test_no_history_member_carries_wall_text():
    wall = [f"{table.name}.{field.name}"
            for table in SCHEMA.tables.values()
            if Path(table.file).name in {"p4.fbs", "manager_history.fbs", "manager_history_payloads.fbs",
                                         "manager_history_reports.fbs", "manager_history_closed.fbs"}
            for field in table.fields if field.name.endswith("_wall")]
    assert wall == []
