"""The model receiver's records on the Manager's History (M5; OD-425 (4)).

Two records take this path: a terminal model attempt
(``program_model_attempt.v3``) and a scene-selection build's summary
(``program_scene_selection_build.v1``, OD-642). Each is committed with the Manager's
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


RECEIPT_SCHEMA: Final = "manyforge.program_model_receiver_commit.v1"
# The two records this path takes, each with its identity member; the
# receipt's `record_id` names the committed record by it.
_IDENTITY_MEMBER: Final = {
    "manyforge.program_model_attempt.v3": "model_attempt_id",
    "manyforge.program_scene_selection_build.v1": "selection_build_id",
}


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
    """Commit every terminal model attempt and every scene-selection build
    summary before its node may advance."""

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

        member = _IDENTITY_MEMBER.get(record.get("schema_version"))
        if member is None:
            raise ModelAttemptAuditCommitError(
                "Program model-receiver record schema is not supported"
            )
        record_id = record.get(member)
        if not isinstance(record_id, str) or not record_id:
            raise ModelAttemptAuditCommitError("Program model-receiver record identity is absent")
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
            or set(receipt) != {"event_id", "record_id", "schema_version", "status"}
            or receipt.get("schema_version") != RECEIPT_SCHEMA
            or receipt.get("record_id") != record_id
            or receipt.get("status") not in {"stored", "duplicate"}
            or not isinstance(receipt.get("event_id"), str)
            or not receipt["event_id"]
        ):
            raise ModelAttemptAuditCommitError(
                "History returned an invalid Program model-receiver receipt"
            )
        return receipt["event_id"]


__all__ = [
    "ManagerModelAttemptAuditSink",
    "ModelAttemptAuditCommitError",
    "RECEIPT_SCHEMA",
]
