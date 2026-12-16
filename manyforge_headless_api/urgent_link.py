"""Headless's end of its urgent-control link to the execution host (OD-541 (1)).

The Manager creates the link (an anonymous SEQPACKET socketpair) before it
starts Headless and hands Headless its end as an inherited descriptor. This
is the one place that reads the hand-off; the gateway core owns the link from
then on (``manyforge_headless_py.UrgentLink``: Hello, the reply reader, the
speed slot, the loss settlement).
"""

from __future__ import annotations

import os
from typing import Any

from .native import HeadlessApiError

# The inherited descriptor's number (set by the Manager's supervisor at launch,
# application_process_supervisor.hpp kUrgentControlFdVariable).
URGENT_FD_ENVIRONMENT = "MANYFORGE_URGENT_FD"


def open_urgent_link(core: Any) -> Any:
    """The process's one urgent link, from the inherited descriptor; refused
    (``execution_owner_unavailable``, reason ``urgent_link_not_configured``)
    when the launch handed none over."""

    value = os.environ.pop(URGENT_FD_ENVIRONMENT, None)
    if value is None or not value.isdigit():
        raise HeadlessApiError(
            "execution_owner_unavailable", reason="urgent_link_not_configured"
        )
    # Close-on-exec again at once: no descendant inherits the link (OD-541 (1)).
    os.set_inheritable(int(value), False)
    try:
        return core.UrgentLink(int(value))
    except core.GatewayError as error:
        raise HeadlessApiError.from_typed(error) from error


__all__ = ["URGENT_FD_ENVIRONMENT", "open_urgent_link"]
