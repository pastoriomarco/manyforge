"""Stable medkit names for ManyForge identities.

ManyForge identities start with a lowercase letter and may contain letters,
digits, ``_``, ``.`` and ``-``. medkit entity ids allow ``[A-Za-z0-9_-]`` and
ROS topic tokens ``[A-Za-z0-9_]``. An identity that already fits is used as
is; any other is written as ``_`` plus the hexadecimal of its UTF-8 bytes. A
ManyForge identity never starts with ``_``, so both mappings are one-to-one.
"""

from __future__ import annotations

import re
from typing import Final

_ENTITY_PLAIN: Final = re.compile(r"[A-Za-z][A-Za-z0-9_-]*")
_TOPIC_PLAIN: Final = re.compile(r"[A-Za-z][A-Za-z0-9_]*")

# The entity that holds ManyForge's own processes and the cell-wide
# conditions (alarms whose subject is not a component). Not hexadecimal, so
# no encoded identity equals it.
SYSTEM_ENTITY_ID: Final = "_manyforge"

# Every fault the bridge reports carries this prefix, so reconciliation finds
# ManyForge's faults among other reporters' faults in one fault manager.
FAULT_CODE_PREFIX: Final = "manyforge."


def _encoded(identity: str) -> str:
    return "_" + identity.encode("utf-8").hex()


def entity_id(identity: str) -> str:
    """The medkit entity id of a ManyForge identity."""

    return identity if _ENTITY_PLAIN.fullmatch(identity) else _encoded(identity)


def topic_token(identity: str) -> str:
    """The ROS topic name token of a ManyForge identity."""

    return identity if _TOPIC_PLAIN.fullmatch(identity) else _encoded(identity)


def fault_code(entity: str, code: str) -> str:
    """medkit keys a fault by its code alone, across reporters
    (ros2_medkit_msgs/srv/ReportFault.srv), so the code is scoped by the
    entity: two components raising one code stay two faults. Entity ids
    hold no ``.``, so the split is unambiguous."""

    return f"{FAULT_CODE_PREFIX}{entity}.{code}"
