"""Map ManyForge's typed control stream to medkit ``ReportFault`` requests.

Stateless mapper: ManyForge's component-fault and alarm owners own the
lifecycle. A condition raised maps to FAILED, a condition cleared to PASSED.
The bridge keeps no latch or healing state of its own; it compares the active
conditions of one stream value with those of the value before it.

This module imports neither rclpy nor medkit types, so its tests run
hermetically. Field names and constants follow ros2_medkit 0.7.2
(``ros2_medkit_msgs/srv/ReportFault.srv``, ``msg/Fault.msg``).
"""

from __future__ import annotations

from dataclasses import dataclass
import csv
from pathlib import Path
from typing import Any, Final, Iterable, Mapping

from .ids import FAULT_CODE_PREFIX, SYSTEM_ENTITY_ID, entity_id, fault_code

# ReportFault.EVENT_FAILED / EVENT_PASSED.
EVENT_FAILED: Final = 0
EVENT_PASSED: Final = 1
# Fault.SEVERITY_INFO .. SEVERITY_CRITICAL.
SEVERITY_INFO: Final = 0
SEVERITY_WARN: Final = 1
SEVERITY_ERROR: Final = 2
SEVERITY_CRITICAL: Final = 3

# Every component fault blocks the cell (OD-522 (2)).
COMPONENT_FAULT_SEVERITY: Final = SEVERITY_CRITICAL
# The alarm catalog's `priority` (operator-alarm-catalog.v1.yaml), four
# ordered levels, onto medkit's four ordered severities.
ALARM_PRIORITY_SEVERITY: Final[Mapping[str, int]] = {
    "critical": SEVERITY_CRITICAL,
    "high": SEVERITY_ERROR,
    "medium": SEVERITY_WARN,
    "low": SEVERITY_INFO,
}
# The alarm that records a component fault in History. The component fault
# itself is reported (CRITICAL, its own code); this alarm only lends it its
# History reference, so one condition is one medkit fault.
COMPONENT_FAULT_ALARM: Final = "manyforge.runtime.component_fault"
# Statuses that are still open in medkit (Fault.msg STATUS_*).
OPEN_STATUSES: Final = ("PREFAILED", "CONFIRMED", "PREPASSED")


@dataclass(frozen=True, slots=True)
class FaultReport:
    """One ``ReportFault`` request."""

    fault_code: str
    event_type: int
    severity: int
    description: str
    source_id: str


@dataclass(frozen=True, slots=True)
class ActiveFault:
    """One raised ManyForge condition, as medkit receives it."""

    fault_code: str
    severity: int
    description: str
    source_id: str

    def failed(self) -> FaultReport:
        return FaultReport(
            self.fault_code, EVENT_FAILED, self.severity, self.description, self.source_id
        )

    def passed(self) -> FaultReport:
        return FaultReport(self.fault_code, EVENT_PASSED, SEVERITY_INFO, "", self.source_id)


class ErrorCatalog:
    """Compact texts of the error catalog (manyforge_core/resources/error_catalog.tsv)."""

    def __init__(self, texts: Mapping[str, str]) -> None:
        self._texts = dict(texts)

    @classmethod
    def load(cls, path: Path) -> "ErrorCatalog":
        with path.open(encoding="utf-8", newline="") as stream:
            return cls({row[0]: row[1] for row in csv.reader(stream, delimiter="\t") if row})

    def text(self, code: str) -> str:
        return self._texts.get(code, code)


def _history_reference(activation_id: str | None) -> str:
    return "" if activation_id is None else f" [History: {activation_id}]"


def _component_fault_activations(alarm_records: Iterable[Mapping[str, Any]]) -> dict[str, str]:
    """The History record (alarm activation) of each component's fault."""

    return {
        record["subject"]["subject_id"]: record["activation_id"]
        for record in alarm_records
        if record["definition_id"] == COMPONENT_FAULT_ALARM and record["active"]
    }


def component_faults(
    component_state: list[Mapping[str, Any]] | None,
    alarm_records: list[Mapping[str, Any]],
    catalog: ErrorCatalog,
) -> dict[str, ActiveFault] | None:
    """Each component's current fault; ``None`` while the component model is
    unavailable (unknown, not cleared)."""

    if component_state is None:
        return None
    activations = _component_fault_activations(alarm_records)
    active: dict[str, ActiveFault] = {}
    for state in component_state:
        fault = state.get("fault")
        if fault is None:
            continue
        component = state["component_id"]
        entity = entity_id(component)
        text = catalog.text(fault["code"])
        if "reason" in fault:
            text = f"{text} ({catalog.text(fault['reason'])})"
        if "cause" in fault:
            # The typed error behind the fault (C18), rendered here only.
            text = f"{text}: {catalog.text(fault['cause']['code'])}"
        code = fault_code(entity, fault["code"])
        active[code] = ActiveFault(
            code,
            COMPONENT_FAULT_SEVERITY,
            text + _history_reference(activations.get(component)),
            entity,
        )
    return active


def alarm_faults(alarms: Mapping[str, Any]) -> tuple[dict[str, ActiveFault], bool]:
    """Each active alarm, and whether the page is complete (an alarm missing
    from a truncated page is unknown, not cleared)."""

    active: dict[str, ActiveFault] = {}
    for record in alarms["alarms"]:
        if not record["active"] or record["definition_id"] == COMPONENT_FAULT_ALARM:
            continue
        subject = record["subject"]
        kind = subject["subject_kind"]
        entity = entity_id(subject["subject_id"]) if kind == "component" else SYSTEM_ENTITY_ID
        code = record["definition_id"]
        if kind not in ("component", "cell"):
            # Several conditions of one definition can be active at once
            # (one per operation); each stays its own medkit fault.
            code = f"{code}.{record['condition_id']}"
        scoped = fault_code(entity, code)
        active[scoped] = ActiveFault(
            scoped,
            ALARM_PRIORITY_SEVERITY[record["priority"]],
            f"{record['title']}: {record['message']}"
            + _history_reference(record["activation_id"]),
            entity,
        )
    return active, not alarms["truncated"]


class FaultMapper:
    """Turns successive stream values into ``ReportFault`` requests.

    It holds only the previous value's active conditions, a projection of the
    stream, never a lifecycle of its own: a raise is FAILED, a clear is
    PASSED, and medkit's thresholds are configured to follow at once.
    """

    def __init__(self, catalog: ErrorCatalog) -> None:
        self._catalog = catalog
        self._components: dict[str, ActiveFault] = {}
        self._alarms: dict[str, ActiveFault] = {}

    def _current(
        self, shell: Mapping[str, Any]
    ) -> tuple[dict[str, ActiveFault], dict[str, ActiveFault]]:
        alarms = shell["alarms"]
        components = component_faults(shell["component_state"], alarms["alarms"], self._catalog)
        alarm_active, complete = alarm_faults(alarms)
        # Unavailable is not cleared: an unknown domain keeps its faults.
        if components is None:
            components = dict(self._components)
        if not complete:
            alarm_active = {**self._alarms, **alarm_active}
        return components, alarm_active

    def reconcile(
        self, shell: Mapping[str, Any], medkit_faults: Iterable[tuple[str, str]]
    ) -> list[FaultReport]:
        """On connect: FAILED for every active condition, PASSED for every
        open ManyForge fault in medkit (``(fault_code, source_id)``) that is
        no longer active."""

        self._components, self._alarms = {}, {}
        self._components, self._alarms = self._current(shell)
        current = {**self._components, **self._alarms}
        reports = [fault.failed() for fault in current.values()]
        alarms_complete = not shell["alarms"]["truncated"]
        reports += [
            FaultReport(code, EVENT_PASSED, SEVERITY_INFO, "", source)
            for code, source in medkit_faults
            if code.startswith(FAULT_CODE_PREFIX)
            and code not in current
            and (alarms_complete or not is_alarm_code(code))
        ]
        return reports

    def update(self, shell: Mapping[str, Any]) -> list[FaultReport]:
        """The raises and clears since the previous stream value."""

        previous = {**self._components, **self._alarms}
        self._components, self._alarms = self._current(shell)
        current = {**self._components, **self._alarms}
        reports = [fault.passed() for code, fault in previous.items() if code not in current]
        reports += [
            fault.failed() for code, fault in current.items() if previous.get(code) != fault
        ]
        return reports


def is_alarm_code(code: str) -> bool:
    """Alarm codes are catalog definition ids (dotted); error codes are
    snake_case. The entity part holds no ``.``."""

    return "." in code[len(FAULT_CODE_PREFIX):].split(".", 1)[1]


def open_manyforge_faults(faults: Iterable[Any]) -> list[tuple[str, str]]:
    """``(fault_code, source_id)`` of ManyForge's faults in a ``ListFaults``
    answer (``Fault.msg``: ``fault_code``, ``reporting_sources``)."""

    return [
        (fault.fault_code, source)
        for fault in faults
        if fault.fault_code.startswith(FAULT_CODE_PREFIX)
        for source in fault.reporting_sources
    ]
