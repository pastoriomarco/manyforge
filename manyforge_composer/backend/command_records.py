"""Composer's own commands in History.

Headless and the Manager record what they carry out. How a command that
Composer runs itself ended (a Load, New, Apply or Revert that did not
succeed, a Save, a setting), and the requests it refuses before any owner,
reach History through Headless. Recording never delays or changes a command:
one worker sends the records in order, and one that can't be sent is logged.
"""

from __future__ import annotations

from collections.abc import Callable, Iterator, Mapping
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from contextvars import copy_context
from functools import partial
import logging
import re
from threading import BoundedSemaphore
from typing import Any, Final

_LOGGER = logging.getLogger(__name__)
#: Records waiting to be sent; one more is logged instead.
MAXIMUM_WAITING: Final = 64
# What a log line or record keeps of an error's details: names, numbers and
# identifiers, no address with a login in it.
DETAIL_NAME: Final = re.compile(r"[a-z][a-z0-9_]{0,63}")
DETAIL_IDENTIFIER: Final = re.compile(r"(?!.*://[^/]*@)[A-Za-z0-9_.:/@,-]{0,1024}")


class CommandRecords:
    """Sends records to Headless in the background, with their caller (the
    outbound headers of the request that asked)."""

    def __init__(self, client: Any) -> None:
        self._client = client
        self._waiting = BoundedSemaphore(MAXIMUM_WAITING)
        self._worker = ThreadPoolExecutor(1, thread_name_prefix="composer-history")

    def _submit(self, subject: str, sends: list[Callable[[], Any]]) -> None:
        """Sends the records in order. One that Headless refuses is lost alone;
        when Headless is not reached, so are the ones after it. How many were
        lost is logged."""

        if not self._waiting.acquire(blocking=False):
            _LOGGER.warning(
                "history_records_not_sent", extra={"subject": subject, "lost": len(sends)})
            return

        def run() -> None:
            lost, failure = 0, None
            for index, send in enumerate(sends):
                try:
                    send()
                except Exception as error:  # noqa: BLE001 - never fails a command
                    failure = error
                    if getattr(error, "status_code", None) is None:  # not reached
                        lost += len(sends) - index
                        break
                    lost += 1
            self._waiting.release()
            if failure is not None:
                _LOGGER.warning(
                    "history_records_not_sent",
                    extra={"subject": subject, "lost": lost}, exc_info=failure,
                )

        try:
            self._worker.submit(copy_context().run, run)
        except RuntimeError:  # closed: Composer stops
            self._waiting.release()

    def command(
        self, command: str, outcome: str, error: Any = None, **facts: Any
    ) -> None:
        """How one command ended. ``error``: its typed members, or the raised
        failure (an HTTP error's detail or a typed carrier), exactly when it
        did not succeed."""

        if self._client is None:
            return
        members = None if outcome == "succeeded" else _error_members(error)
        if members is not None and members["code"].endswith("confirmation_required"):
            return  # A question to the operator: the next request answers it.
        body = {
            "command": command,
            "outcome": outcome,
            "error": members,
            "facts": {name: value for name, value in facts.items() if value not in (None, "")},
        }
        self._submit(command, [partial(self._client.record_command_outcome, body)])

    @contextmanager
    def recording(self, command: str, **facts: Any) -> Iterator[None]:
        """Records how the block ended, success included."""

        try:
            yield
        except Exception as error:
            status = getattr(error, "status_code", None)
            refused = type(status) is int and status < 500
            self.command(command, "refused" if refused else "failed", error, **facts)
            raise
        self.command(command, "succeeded", **facts)

    def request_rejections(self, records: list[dict[str, Any]]) -> None:
        """One closed window's records (``EdgeRejectionWindows``), as one job."""

        if self._client is None:
            return
        self._submit("requests_rejected", [
            partial(self._client.record_request_rejections, **record)
            for record in records
        ])

    def close(self) -> None:
        self._worker.shutdown(wait=True)


def _error_members(error: Any) -> dict[str, Any]:
    if isinstance(error, BaseException):
        detail = getattr(error, "detail", None)
        if isinstance(detail, Mapping):
            source: Any = detail
        elif isinstance(getattr(error, "code", None), str):
            source = {name: getattr(error, name, None) for name in (
                "code", "reason", "producer", "details", "cause", "external_text", "reference")}
        else:
            _LOGGER.error("command_failed", exc_info=error)
            source = {
                "code": "composer_internal_failure",
                # Its text may hold what a request carried: the log has it.
                "external_text": {"text": type(error).__name__, "cut": False},
            }
    else:
        source = error if isinstance(error, Mapping) else {}
    members = {"producer": "composer", **{
        name: value for name, value in source.items()
        if name in ("reason", "producer", "details", "cause", "external_text", "reference")
        and value
    }}
    if "details" in members and not (details := _known_details(members["details"])):
        del members["details"]
    elif "details" in members:
        members["details"] = details
    return {"code": str(source.get("code") or "composer_internal_failure"), **members}


def _known_details(value: Any) -> Any:
    """``value`` without the texts that are no identifier; None when nothing
    of it is left."""

    if isinstance(value, Mapping):
        kept = {
            name: known for name, member in value.items()
            if isinstance(name, str) and DETAIL_NAME.fullmatch(name)
            and (known := _known_details(member)) is not None
        }
        return kept or None
    if isinstance(value, (list, tuple)):
        return [known for member in value if (known := _known_details(member)) is not None] or None
    if isinstance(value, str):
        return value if DETAIL_IDENTIFIER.fullmatch(value) else None
    return value if isinstance(value, (bool, int, float)) else None


__all__ = ["DETAIL_IDENTIFIER", "DETAIL_NAME", "MAXIMUM_WAITING", "CommandRecords"]
