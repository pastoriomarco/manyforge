"""History times at the REST/MCP edge.

History keeps every UTC time as integer nanoseconds (``*_utc_ns``). REST and
MCP publish them under the member names clients have always read, ``*_wall``,
as ISO-8601 UTC text with nine fraction digits (``utc_ns_text``). Nothing but
the rendering of the member differs: names, nesting and ``null`` stay.
"""

from __future__ import annotations

from typing import Any

from .history_export import UNKNOWN_WALL, published_payload, utc_ns_text

__all__ = [
    "UNKNOWN_WALL",
    "published_history_detail",
    "published_history_page",
    "published_payload",
    "utc_ns_text",
]

def _published_event(event: dict[str, Any]) -> dict[str, Any]:
    """A History event or event summary with its envelope time published.

    A full event carries ``occurred_at_utc_ns`` only as the nanosecond time of
    its record, published as ``occurred_at_wall``; a summary keeps its
    ``occurred_at_utc_ns`` (decimal text) beside it, as it always did.
    """

    utc_ns = event["occurred_at_utc_ns"]
    wall = UNKNOWN_WALL if utc_ns is None else utc_ns_text(utc_ns)
    if "payload" not in event:
        return {**event, "occurred_at_wall": wall}
    published = {name: member for name, member in event.items() if name != "occurred_at_utc_ns"}
    published["occurred_at_wall"] = wall
    published["payload"] = published_payload(
        event["payload"], event_type=event["event_type"]
    )
    return published


def published_history_page(page: dict[str, Any]) -> dict[str, Any]:
    """A summary or export page of stored events, as REST publishes it."""

    return {
        **page,
        "events": [
            {**stored, "event": _published_event(stored["event"])}
            for stored in page["events"]
        ],
    }


def published_history_detail(detail: dict[str, Any]) -> dict[str, Any]:
    """One event's detail (by sequence or by event id), as REST publishes it."""

    event = detail["event"]
    return {
        **detail,
        "event": _published_event(event),
        "sections": published_payload(detail["sections"], event_type=event["event_type"]),
    }
