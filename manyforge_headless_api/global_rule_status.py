"""Global interrupt rule wire of the existing ``events`` reply.

The one parser of ``interrupt_rule_catalog`` and
``interrupt_rule_state_baseline`` (see the Runner's ``interrupt_state_mirror``
for their meaning), shared by the Runner mirror and the Headless GUI
projection, plus that projection: one row per Applied global rule with its
live state for the operator. Journal ``interrupt_rule_state_changed`` rows are
History only; current states come from the baseline.
"""

from __future__ import annotations

from collections.abc import Mapping
from dataclasses import dataclass
from typing import Any, Final

from .error_render import render_error, typed_error


STATE_EVENT_KIND: Final = "interrupt_rule_state_changed"
# `inactive | clear | tripped`; `unknown` is an active rule
# that can't watch its signals (its state key is withdrawn; it gates its scope).
RULE_STATES: Final = frozenset({"inactive", "clear", "tripped", "unknown"})

_MAX_SAFE: Final = 9_007_199_254_740_991
_MAX_UINT64: Final = 2**64 - 1
_CONTEXT_FIELDS: Final = (
    "catalog_generation",
    "active_publication_generation",
    "retained_bundle_id",
    "graph_revision",
)


class InterruptStateWireError(ValueError):
    pass


@dataclass(frozen=True, slots=True)
class RuleStateContext:
    catalog_generation: str
    active_publication_generation: int
    retained_bundle_id: str
    graph_revision: str


@dataclass(frozen=True, slots=True)
class RuleStateBaseline:
    context: RuleStateContext
    states: Mapping[str, str]
    unavailable_reasons: Mapping[str, Mapping[str, Any]]


def _closed(value: Any, fields: set[str]) -> Mapping[str, Any]:
    if not isinstance(value, Mapping) or set(value) != fields:
        raise InterruptStateWireError("interrupt rule state object is not closed")
    return value


def _text(value: Any) -> str:
    if type(value) is not str or not value:
        raise InterruptStateWireError("identity must be nonempty text")
    return value


def _uint64(value: Any, *, minimum: int = 0) -> str:
    if (
        type(value) is not str
        or not value.isascii()
        or not value.isdigit()
        or value != str(int(value))
        or not minimum <= int(value) <= _MAX_UINT64
    ):
        raise InterruptStateWireError("counter must be a canonical uint64 decimal")
    return value


def _acquisition(value: Any) -> None:
    if value is None:
        return
    row = _closed(value, {"source_id", "source_epoch", "source_sequence", "source_cursor"})
    _text(row["source_id"])
    _text(row["source_epoch"])
    _uint64(row["source_sequence"])
    cursor = _closed(
        row["source_cursor"], {"catalog_generation", "source_id", "record_sequence"}
    )
    _uint64(cursor["catalog_generation"], minimum=1)
    _text(cursor["source_id"])
    _uint64(cursor["record_sequence"])


def _state(value: Any) -> str:
    if value not in RULE_STATES:
        raise InterruptStateWireError("unknown interrupt rule state")
    return value


def _context(value: Mapping[str, Any]) -> RuleStateContext:
    generation = value["active_publication_generation"]
    if type(generation) is not int or not 1 <= generation <= _MAX_SAFE:
        raise InterruptStateWireError("publication generation must be a positive safe integer")
    return RuleStateContext(
        catalog_generation=_uint64(value["catalog_generation"], minimum=1),
        active_publication_generation=generation,
        retained_bundle_id=_text(value["retained_bundle_id"]),
        graph_revision=_text(value["graph_revision"]),
    )


_CATALOG_FIELDS: Final = frozenset(
    {
        "catalog_generation",
        "active_publication_generation",
        "bundle",
        "graph",
        "rule_ids",
        "referenced_program_blackboard_keys",
    }
)


_EMPTY_CATALOG_FIELDS: Final = frozenset(
    {"status", "active_publication_generation", "bundle", "graph"}
)
_WAITING_CATALOG_FIELDS: Final = _EMPTY_CATALOG_FIELDS | {"rule_ids", "waiting_for_program"}


@dataclass(frozen=True, slots=True)
class RuleCatalog:
    # None for a verified-empty catalog (no installed rule catalog).
    catalog_generation: str | None
    active_publication_generation: int
    bundle: str
    graph: str
    rule_ids: tuple[str, ...]
    referenced_program_blackboard_keys: tuple[str, ...]
    # Rules waiting for a Program that declares their keys:
    # (rule_id, keys) rows sorted by rule id; all rules of a waiting catalog.
    waiting_for_program: tuple[tuple[str, tuple[str, ...]], ...] = ()

    @property
    def waiting_rule_ids(self) -> frozenset[str]:
        return frozenset(rule_id for rule_id, _keys in self.waiting_for_program)

    @property
    def context(self) -> tuple[int, str, str]:
        """The full context a source compares."""

        return (self.active_publication_generation, self.bundle, self.graph)


def catalog_proves(catalog: RuleCatalog, context: RuleStateContext) -> bool:
    """The catalog names exactly this state context."""

    return (
        catalog.catalog_generation == context.catalog_generation
        and catalog.active_publication_generation == context.active_publication_generation
        and catalog.bundle == context.retained_bundle_id
        and catalog.graph == context.graph_revision
    )


def _sorted_names(value: Any) -> tuple[str, ...]:
    if not isinstance(value, list):
        raise InterruptStateWireError("catalog names must be a list")
    names = tuple(_text(item) for item in value)
    if list(names) != sorted(set(names)):
        raise InterruptStateWireError("catalog names are not sorted and unique")
    return names


def _nonempty_sorted_names(value: Any) -> tuple[str, ...]:
    names = _sorted_names(value)
    if not names:
        raise InterruptStateWireError("catalog names must be a nonempty list")
    return names


def _waiting_rows(
    value: Any, rule_ids: tuple[str, ...]
) -> tuple[tuple[str, tuple[str, ...]], ...]:
    """The closed per-rule rows, sorted by unique rule id among the catalog's
    rules, each with its nonempty sorted unique keys (canonical like every
    other list of this wire)."""

    if not isinstance(value, list):
        raise InterruptStateWireError("waiting_for_program must be a list")
    rows: list[tuple[str, tuple[str, ...]]] = []
    for item in value:
        row = _closed(item, {"rule_id", "keys"})
        rule_id = _text(row["rule_id"])
        if rule_id not in rule_ids or (rows and rule_id <= rows[-1][0]):
            raise InterruptStateWireError("waiting rule is unknown, repeated or not sorted")
        rows.append((rule_id, _nonempty_sorted_names(row["keys"])))
    return tuple(rows)


def _state_row(value: Any, fields: set[str]) -> Mapping[str, Any]:
    unknown = isinstance(value, Mapping) and value.get("state") == "unknown"
    row = _closed(value, fields | ({"unavailable_reason"} if unknown else set()))
    _state(row["state"])
    _acquisition(row["triggering_acquisition"])
    if unknown:
        if row["triggering_acquisition"] is not None:
            raise InterruptStateWireError("unknown state has an acquisition")
        reason = row["unavailable_reason"]
        if (not isinstance(reason, Mapping) or not {"code", "details"} <= set(reason)
                or not set(reason) <= {"code", "reason", "details", "producer", "cause",
                                       "external_text"}):
            raise InterruptStateWireError("invalid unavailable reason")
        _text(reason["code"])
        if not isinstance(reason["details"], Mapping):
            raise InterruptStateWireError("invalid unavailable reason details")
    return row


def _unavailable_reason(row: Mapping[str, Any]) -> Mapping[str, Any] | None:
    if row["state"] != "unknown":
        return None
    reason = row["unavailable_reason"]
    # The REST projection renders its message from the catalog (C19).
    return {
        "code": reason["code"],
        "message": render_error(typed_error(reason)),
        "details": dict(reason["details"]),
    }


def parse_catalog(value: Any) -> RuleCatalog | None:
    """None (unknown or pending), a verified-empty, a waiting-for-Program or
    the installed catalog."""

    if value is None:
        return None
    if isinstance(value, Mapping) and value.get("status") == "waiting_for_program":
        row = _closed(value, set(_WAITING_CATALOG_FIELDS))
    elif isinstance(value, Mapping) and "status" in value:
        row = _closed(value, set(_EMPTY_CATALOG_FIELDS))
        if row["status"] != "verified_empty":
            raise InterruptStateWireError("unknown interrupt rule catalog status")
    elif isinstance(value, Mapping) and "waiting_for_program" in value:
        row = _closed(value, set(_CATALOG_FIELDS | {"waiting_for_program"}))
    else:
        row = _closed(value, set(_CATALOG_FIELDS))
    generation = row["active_publication_generation"]
    if type(generation) is not int or not 1 <= generation <= _MAX_SAFE:
        raise InterruptStateWireError("publication generation must be a positive safe integer")
    if row.get("status") == "waiting_for_program":
        # Every rule of this product waits: exact coverage.
        rule_ids = _nonempty_sorted_names(row["rule_ids"])
        waiting = _waiting_rows(row["waiting_for_program"], rule_ids)
        if tuple(rule_id for rule_id, _keys in waiting) != rule_ids:
            raise InterruptStateWireError("a waiting catalog must name every rule as waiting")
        return RuleCatalog(
            catalog_generation=None,
            active_publication_generation=generation,
            bundle=_text(row["bundle"]),
            graph=_text(row["graph"]),
            rule_ids=rule_ids,
            referenced_program_blackboard_keys=(),
            waiting_for_program=waiting,
        )
    if "status" in row:
        return RuleCatalog(
            catalog_generation=None,
            active_publication_generation=generation,
            bundle=_text(row["bundle"]),
            graph=_text(row["graph"]),
            rule_ids=(),
            referenced_program_blackboard_keys=(),
        )
    rule_ids = _sorted_names(row["rule_ids"])
    return RuleCatalog(
        catalog_generation=_uint64(row["catalog_generation"], minimum=1),
        active_publication_generation=generation,
        bundle=_text(row["bundle"]),
        graph=_text(row["graph"]),
        rule_ids=rule_ids,
        referenced_program_blackboard_keys=_sorted_names(row["referenced_program_blackboard_keys"]),
        waiting_for_program=_waiting_rows(row.get("waiting_for_program", []), rule_ids),
    )


def parse_baseline(value: Any) -> RuleStateBaseline | str | None:
    """None (no catalog), "projection_pending" (a rule waits for a Program)
    or the ready baseline."""

    if value is None:
        return None
    if isinstance(value, Mapping) and value.get("status") == "projection_pending":
        _closed(value, {"status"})
        return "projection_pending"
    ready = _closed(value, {"status", "snapshot"})
    if ready["status"] != "ready":
        raise InterruptStateWireError("unknown interrupt rule baseline status")
    snapshot = _closed(ready["snapshot"], {*_CONTEXT_FIELDS, "states"})
    rows = snapshot["states"]
    if not isinstance(rows, list):
        raise InterruptStateWireError("baseline states must be a list")
    states: dict[str, str] = {}
    unavailable_reasons: dict[str, Mapping[str, Any]] = {}
    for row in rows:
        row = _state_row(row, {"rule_id", "state", "triggering_acquisition"})
        rule_id = _text(row["rule_id"])
        if states and rule_id <= max(states):
            raise InterruptStateWireError("baseline states are not sorted and unique")
        states[rule_id] = _state(row["state"])
        reason = _unavailable_reason(row)
        if reason is not None:
            unavailable_reasons[rule_id] = reason
    return RuleStateBaseline(_context(snapshot), states, unavailable_reasons)


# The GUI state of a rule with no known current state: no ready baseline of
# the catalog's context (another rule of the catalog waits for a Program).
PENDING_STATE: Final = "pending"
WAITING_FOR_PROGRAM_STATE: Final = "waiting_for_program"


class GlobalRuleStatusModel:
    """The operator view of the Kernel's global rule states (Headless GUI).

    Folds the catalog and baseline of each ``events`` page the Headless
    event pump already reads, with the Runner mirror's rule: states are
    current only while the page's catalog proves the ready baseline's full
    context. ``rows()`` is None while the catalog is unknown (never empty),
    otherwise one row per catalog rule: inactive/clear/tripped/unknown,
    ``waiting_for_program`` with the keys no Program declares, or ``pending``
    while no state is known.
    """

    def __init__(self) -> None:
        self.reset()

    def reset(self) -> None:
        """Forget everything (a new Kernel owner)."""

        self.unknown()

    def unknown(self) -> None:
        """Unknown until the next page (unreadable wire)."""

        self._catalog: RuleCatalog | None = None
        self._baseline: RuleStateBaseline | None = None

    def observe(self, catalog: Any, baseline: Any) -> None:
        """Fold one page. A wire error makes the states unknown and is
        raised."""

        try:
            parsed_catalog = parse_catalog(catalog)
            parsed_baseline = parse_baseline(baseline)
        except Exception:
            self.unknown()
            raise
        if not isinstance(parsed_baseline, RuleStateBaseline) or parsed_catalog is None or (
            not catalog_proves(parsed_catalog, parsed_baseline.context)
        ):
            parsed_baseline = None
        self._catalog = parsed_catalog
        self._baseline = parsed_baseline

    def rows(self) -> list[dict[str, Any]] | None:
        catalog = self._catalog
        if catalog is None:
            return None
        baseline = self._baseline
        states: dict[str, str] = {}
        unavailable_reasons: dict[str, Mapping[str, Any]] = {}
        if baseline is not None:
            states = dict(baseline.states)
            unavailable_reasons = dict(baseline.unavailable_reasons)
        waiting = dict(catalog.waiting_for_program)
        rows: list[dict[str, Any]] = []
        for rule_id in catalog.rule_ids:
            state = (
                WAITING_FOR_PROGRAM_STATE if rule_id in waiting
                else states.get(rule_id, PENDING_STATE)
            )
            row: dict[str, Any] = {
                "rule_id": rule_id,
                "state": state,
                "keys": list(waiting.get(rule_id, ())),
            }
            if state == "unknown":
                reason = unavailable_reasons.get(rule_id)
                if reason is None:
                    raise InterruptStateWireError("unknown rule state has no unavailable reason")
                row["unavailable_reason"] = dict(reason)
            rows.append(row)
        return rows


__all__ = [
    "GlobalRuleStatusModel",
    "InterruptStateWireError",
    "PENDING_STATE",
    "RULE_STATES",
    "RuleCatalog",
    "RuleStateBaseline",
    "RuleStateContext",
    "STATE_EVENT_KIND",
    "WAITING_FOR_PROGRAM_STATE",
    "catalog_proves",
    "parse_baseline",
    "parse_catalog",
]
