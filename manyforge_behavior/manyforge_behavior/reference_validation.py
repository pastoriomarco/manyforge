"""Validation for the shared bounded Program reference diagnostics shape.

The native validator writes ``{code, diagnostics, diagnostics_total}``
(program_reference_diagnostics.hpp bounded_program_reference_refusal):
the rows of its sorted prefix that fit the output bound, and the count of
all (OD-547 (2), OD-549 (5)); fewer rows than the total says the prefix was
cut.
"""

from typing import Any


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
        location = row["location"]
        if (not isinstance(location, dict) or set(location) != {
                "document", "path", "node_instance_id", "parameter"
            } or location["document"] != "program"
                or not isinstance(location["path"], str)
                or (location["path"] != "" and not location["path"].startswith("/"))
                or any(value is not None and not isinstance(value, str)
                       for value in (location["node_instance_id"], location["parameter"]))):
            return None
    return {"diagnostics": rows, "diagnostics_total": total}
