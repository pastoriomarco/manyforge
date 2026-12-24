"""The control dispatch called as the ingress calls it (W5, OD-470 (z))."""

from __future__ import annotations

from typing import Any, Mapping

from manyforge_headless_api.control_dispatch import HeadlessExecutionControlDispatch
from manyforge_headless_api.control_protocol import (
    ExecutionCommandRequestDTO,
    ExecutionIngressResult,
    ExecutionIngressStamp,
    is_stop_command,
)


class IngressFedDispatch(HeadlessExecutionControlDispatch):
    """Each ordinary command gets its one Program status read, a Stop none,
    exactly as :class:`ExecutionControlIngress` passes them."""

    def __call__(  # type: ignore[override]
        self,
        request: ExecutionCommandRequestDTO,
        stamp: ExecutionIngressStamp,
    ) -> tuple[ExecutionIngressResult, Mapping[str, Any] | None]:
        stop = is_stop_command(request.command_envelope.command_kind)
        return super().__call__(request, stamp, None if stop else self.control_cycle())
