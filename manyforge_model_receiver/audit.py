"""The model-attempt audit on the Manager's History (M5; OD-425 (4)).

Each terminal model-attempt record is committed with the Manager's
``commit_model_attempt`` on ``manager-history.sock`` (S1.10b) before the
receiver answers the engine; a refusal or a failed commit raises, which is
the node's typed failure ``model_audit_commit_failed``. The transport is the
C++ client (``manyforge_headless_py.commit_program_model_attempt``).
"""

from __future__ import annotations

from collections.abc import Callable, Mapping
import json
from pathlib import Path
from typing import Any, Final

import rfc8785


RECEIPT_SCHEMA: Final = "manyforge.program_model_attempt_commit.v1"


# The members of a typed error's cause (ErrorCause, C18; OD-511 (d)): one
# level, no details, no cause of its own.
CAUSE_MEMBERS: Final = frozenset({"code", "reason", "producer", "external_text", "reference"})


def cause_of(error: object) -> dict[str, Any] | None:
    """A peer's typed ``error`` as the cause of ours: its ErrorCause members,
    or None when it is not a typed error (no code or producer)."""

    if (
        not isinstance(error, Mapping)
        or not isinstance(error.get("code"), str)
        or not isinstance(error.get("producer"), str)
    ):
        return None
    return {
        name: value
        for name, value in error.items()
        if name in CAUSE_MEMBERS and value is not None
    }


class ModelAttemptAuditCommitError(RuntimeError):
    """The Manager's History refused or did not take an attempt record.

    ``cause``: the History owner's typed refusal (C18), when it is one."""

    def __init__(self, message: str, cause: Mapping[str, Any] | None = None) -> None:
        super().__init__(message)
        self.cause = None if cause is None else dict(cause)


def _native_commit() -> Callable[[str, str], str]:
    import manyforge_headless_py  # type: ignore[import-not-found]

    return manyforge_headless_py.commit_program_model_attempt


class ManagerModelAttemptAuditSink:
    """Commit every terminal model attempt before its node may advance."""

    def __init__(
        self,
        manager_run_root: Path,
        *,
        commit: Callable[[str, str], str] | None = None,
    ) -> None:
        self._root = str(manager_run_root)
        self._commit = commit or _native_commit()

    def commit(self, record: Mapping[str, Any]) -> str:
        """Commits ``record``; the History record's ``event_id`` (the record
        that keeps the attempt's whole failure text, OD-501 (3))."""

        model_attempt_id = record.get("model_attempt_id")
        if not isinstance(model_attempt_id, str) or not model_attempt_id:
            raise ModelAttemptAuditCommitError("Program model-attempt identity is absent")
        # RFC 8785 canonical JSON, as the Manager requires: an integral float
        # such as ``latency_ms: 0.0`` is written ``0`` (I-266).
        text = rfc8785.dumps(dict(record)).decode("utf-8")
        envelope = json.loads(self._commit(self._root, text))
        if envelope.get("ok") is not True:
            error = envelope.get("error") or {}
            reason = error.get("reason")
            raise ModelAttemptAuditCommitError(
                error.get("code", "historian_owner_unavailable") + (f": {reason}" if reason else ""),
                cause_of(error),
            )
        receipt = envelope.get("value")
        if (
            not isinstance(receipt, Mapping)
            or set(receipt) != {"event_id", "model_attempt_id", "schema_version", "status"}
            or receipt.get("schema_version") != RECEIPT_SCHEMA
            or receipt.get("model_attempt_id") != model_attempt_id
            or receipt.get("status") not in {"stored", "duplicate"}
            or not isinstance(receipt.get("event_id"), str)
            or not receipt["event_id"]
        ):
            raise ModelAttemptAuditCommitError(
                "History returned an invalid Program model-attempt receipt"
            )
        return receipt["event_id"]


__all__ = [
    "ManagerModelAttemptAuditSink",
    "ModelAttemptAuditCommitError",
    "RECEIPT_SCHEMA",
]
