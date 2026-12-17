"""History of scene changes from the Manager's status stream (OD-400).

Every scene change outside a Program node attempt, whoever made it (Composer,
the assistant, MCP, any HTTP caller, the Program runner, the execution host),
is recorded from one source: the Manager's ``scene_change`` status stream
events, the scene commit outcomes its command lane decided, each with a
``sequence`` rising by 1 in that Manager start. A Program node's change is in
its node attempt event; a replayed retry changed nothing; neither is an
event.

The recorder runs on the status follower thread and takes one record per
``scene_change`` frame. A new subscription is sent again every record the
Manager still holds (its last 32), so a reconnect loses nothing while they are
held: a record already recorded is skipped by its sequence. Records that left
the Manager before Headless saw them, or that it could not take (oversized or
unusable, handed over as None), are one ``records_lost`` event with their
count, at the next record that arrives. Recording
is a hand-off to the historian's bounded queue (memory only, never a wait): a
full queue is the historian's own lost-records event. After a Headless
restart, the last recorded sequence of the same Manager start is read once
from History, so no change is recorded twice.
"""

from __future__ import annotations

from collections.abc import Mapping
import logging
from typing import Any, Callable, Final

from .activity_history import SCHEMA_VERSION, record_activity, scene_change_stream_record

SCENE_CHANGE_PUBLISHER: Final = "manager_scene_changes"
SCENE_CHANGE_EVENT_TYPE: Final = "scene_change_finished"

_LOGGER = logging.getLogger(__name__)


def scene_changes_lost_record(count: int) -> dict[str, Any]:
    """Scene changes that left the Manager's ring before Headless saw them."""

    return {
        "schema_version": SCHEMA_VERSION,
        "kind": "records_lost",
        "subject": SCENE_CHANGE_PUBLISHER,
        "action": None,
        "outcome": "lost",
        "error": None,
        "components": [],
        "records_lost": {"lost_count": count},
    }


def last_recorded_scene_change(
    history_export: Callable[[int | None], Mapping[str, Any]],
) -> tuple[str, int] | None:
    """The Manager start and sequence of the newest scene change History
    holds from the stream (read once at start), or None.

    ``history_export(before)`` reads one page of scene changes below the
    cursor ``before`` (None: the newest); a page can be short or empty where
    the store's scan bound ended it, so the pages are followed to the end."""

    before: int | None = None
    while True:
        page = history_export(before)
        for stored in page.get("events", []):
            facts = stored.get("event", {}).get("payload", {}).get("scene_change", {})
            start, sequence = facts.get("manager_start_id"), facts.get("sequence")
            if isinstance(start, str) and type(sequence) is int:
                return start, sequence
        before = page.get("next_before_sequence")
        if not page.get("truncated") or before is None:
            return None


class ManagerSceneChangeRecorder:
    """Records each new scene change record of the status stream once.
    Follower thread only."""

    def __init__(self, core: Any, *, last_recorded: tuple[str, int] | None) -> None:
        self._core = core
        self._last_recorded = last_recorded
        self._start: str | None = None
        self._last = 0

    def observe(self, change: Mapping[str, Any]) -> None:
        """One ``scene_change`` frame's ``{application_start_id, record}``
        (``record`` None: not delivered, counted in the next record's gap);
        never raises (a failure loses the History lines, never the stream)."""

        try:
            self._observe(change["application_start_id"], change["record"])
        except Exception:  # noqa: BLE001 - a lost History line never ends the stream
            _LOGGER.warning("scene_change_history_failed", exc_info=True)

    def _observe(self, start: str, record: Mapping[str, Any] | None) -> None:
        if start != self._start:
            self._start = start
            self._last = (
                self._last_recorded[1]
                if self._last_recorded is not None and self._last_recorded[0] == start
                else 0
            )
        if record is None or record["sequence"] <= self._last:
            return
        if (lost := record["sequence"] - self._last - 1) > 0:
            record_activity(self._core, scene_changes_lost_record(lost))
        record_activity(self._core, scene_change_stream_record(start, record))
        self._last = record["sequence"]


__all__ = [
    "SCENE_CHANGE_EVENT_TYPE",
    "SCENE_CHANGE_PUBLISHER",
    "ManagerSceneChangeRecorder",
    "last_recorded_scene_change",
    "scene_changes_lost_record",
]
