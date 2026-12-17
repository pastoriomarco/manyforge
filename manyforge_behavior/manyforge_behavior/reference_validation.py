"""Validation for the shared bounded Program reference diagnostics shape.

The native validator writes ``{code, diagnostics, diagnostics_total}``
(program_reference_diagnostics.hpp bounded_program_reference_refusal):
the rows of its sorted prefix that fit the output bound, and the count of
all (OD-547 (2), OD-549 (5)); fewer rows than the total says the prefix was
cut.
"""

from typing import Any


def _valid_location(location: object) -> bool:
    return (isinstance(location, dict) and set(location) == {
        "document", "path", "node_instance_id", "parameter"
    } and location["document"] == "program"
        and isinstance(location["path"], str)
        and (location["path"] == "" or location["path"].startswith("/"))
        and all(value is None or isinstance(value, str)
                for value in (location["node_instance_id"], location["parameter"])))


def valid_reference_notices(rows: object, total: object) -> bool:
    return (isinstance(rows, list) and type(total) is int and total >= len(rows)
            and all(isinstance(row, dict) and set(row) == {"code", "location"}
                    and row["code"] in ("loop_without_wait", "element_commanded_by_two_branches")
                    and _valid_location(row["location"]) for row in rows))


def validate_reference_refusal(value: object, *, allow_empty: bool = False) -> dict[str, Any] | None:
    """``{diagnostics, diagnostics_total}`` when ``value`` is that shape,
    else None."""

    if not isinstance(value, dict) or set(value) != {"diagnostics", "diagnostics_total"}:
        return None
    rows, total = value["diagnostics"], value["diagnostics_total"]
    if (not isinstance(rows, list) or type(total) is not int
            or total < (0 if allow_empty else 1)
            or total < len(rows)):
        return None
    for row in rows:
        if (not isinstance(row, dict) or set(row) != {"code", "location", "payload"}
                or not isinstance(row["code"], str) or not row["code"]
                or not isinstance(row["payload"], dict)):
            return None
        if not _valid_location(row["location"]):
            return None
    return {"diagnostics": rows, "diagnostics_total": total}
