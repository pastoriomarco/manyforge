"""The model receiver's request loop (L3; contract §1 "Threads and rules").

One dispatcher thread takes each request from the C++ link (the reader and
writer are the link library's) and hands it on at once: model node requests
to the model workers (no order between model nodes, contract §2), a
``cancel`` and the author's timeout to one control worker, so a running model
call never delays a cancel or the frame of another request. Each request is
answered exactly once; an answer that comes after its call was already
answered (a cancel, the timeout) is dropped, as the port suppressed a
transport that returned late.

Answers (the engine's ModelAction, model_requests.hpp):
- ``result`` ok {output, metadata}: the node succeeded;
- ``result`` ok {outcome: "interrupted", reason_code}: cancelled (the reader
  renders ``reason_code`` from the catalog);
- ``result`` ok:false, the typed error {code, reason, details, producer:
  model_receiver, external_text}: the node's failure. Text enters only as
  ``external_text`` (the model provider's or a library's own text, C19).
"""

from __future__ import annotations

from collections.abc import Mapping
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
from threading import Lock, Thread, Timer
from typing import Any, Final, Protocol

from .service import (
    MODEL_NODE_IDS,
    ModelCall,
    ModelNodeFailure,
    ModelNodeService,
)


MODEL_WORKERS: Final = 4  # The port's default worker count.
_NO_WAIT_LIMIT_S: Final = 86_400.0  # One wait call; the loop ends on close.


class ReceiverLink(Protocol):
    """``manyforge_headless_py.ModelReceiverLink``: the generated-codec adapter
    of the typed L3 link (OD-499 (62) B14). A request is today's JSON view
    {request_id, program_run_id, node, command, members}; a result names the
    request's ``command`` (its L3Result value is the one answering it)."""

    def next_request(self, timeout_s: float) -> dict[str, Any] | None: ...

    def send_result(self, request_id: int, command: str, value: dict[str, Any]) -> bool: ...

    def send_refusal(
        self,
        request_id: int,
        command: str,
        code: str,
        reason: str | None,
        details: dict[str, Any],
        external_text: dict[str, Any] | None = None,
        cause: dict[str, Any] | None = None,
    ) -> bool:
        """A typed refusal of the request's ``command``: ``external_text`` is
        ``{text, history_event_id?}``; a cut text names ``history_event_id``
        (the record keeping it whole), or the link keeps it in its own History
        record (OD-501 (3), OD-506 (77) S2). ``cause`` is the peer's typed
        error (code, reason, producer, external_text, reference; C18)."""
        ...

    def close(self) -> None: ...


@dataclass(slots=True)
class _Open:
    request_id: int
    call: ModelCall
    answered: bool = False
    timer: Timer | None = None
    lock: Lock = field(default_factory=Lock)


class ModelReceiver:
    """Serves the engine's model node requests until its link closes."""

    def __init__(
        self,
        link: ReceiverLink,
        service: ModelNodeService,
        *,
        workers: int = MODEL_WORKERS,
    ) -> None:
        self._link = link
        self._service = service
        self._workers = ThreadPoolExecutor(max_workers=workers, thread_name_prefix="mf-model")
        self._control = ThreadPoolExecutor(max_workers=1, thread_name_prefix="mf-model-control")
        self._open: dict[int, _Open] = {}
        self._lock = Lock()
        self._closed = False

    # -- Loop ---------------------------------------------------------------

    def serve(self) -> None:
        """Dispatch until the link closes (``close``)."""

        while True:
            request = self._link.next_request(_NO_WAIT_LIMIT_S)
            with self._lock:
                closed = self._closed
            if closed:
                return
            if request is not None:
                self.dispatch(request)

    def dispatch(self, request: Mapping[str, Any]) -> None:
        """Hands one request on; never waits (the dispatcher's one step)."""

        request_id = request["request_id"]
        command = request["command"]
        members = request.get("members") or {}
        if command == "cancel":
            self._control.submit(self._cancel, request_id, members.get("target_request_id"))
            return
        node = request.get("node")
        if (
            command not in MODEL_NODE_IDS
            or not isinstance(node, Mapping)
            or not isinstance(request.get("program_run_id"), int)
        ):
            self._link.send_refusal(
                request_id,
                str(command),
                "model_receiver_request_invalid",
                "model_element_only",
                {},
            )
            return
        call = ModelCall(
            node_id=command,
            program_run_id=request["program_run_id"],
            node_instance_id=node["node_instance_id"],
            node_attempt_id=node["node_attempt_id"],
            parameters=members.get("parameters") or {},
            blackboard=members.get("blackboard") or {},
            context=members.get("context"),
        )
        entry = _Open(request_id, call)
        try:
            self._service.open(call)
        except ModelNodeFailure as failure:
            self._answer_failure(entry, failure)
            return
        with self._lock:
            self._open[request_id] = entry
        if call.deadline_s is not None:
            # The author's timeout_s (NM-5), counted from the request as the
            # port counted it from its start (contract §5.10).
            delay = max(0.0, call.deadline_s - self._service.clock())
            entry.timer = Timer(delay, lambda: self._control.submit(self._timeout, entry))
            entry.timer.daemon = True
            entry.timer.start()
        self._workers.submit(self._run, entry)

    def close(self) -> None:
        """Ends the loop and the link; open calls are abandoned with the link."""

        with self._lock:
            self._closed = True
            entries = list(self._open.values())
        for entry in entries:
            entry.call.cancel_event.set()
            if entry.timer is not None:
                entry.timer.cancel()
        self._link.close()
        self._workers.shutdown(wait=False, cancel_futures=True)
        self._control.shutdown(wait=False, cancel_futures=True)

    # -- Work ---------------------------------------------------------------

    def _run(self, entry: _Open) -> None:
        call = entry.call
        try:
            answer = self._service.run(call)
        except ModelNodeFailure as failure:
            self._answer_failure(entry, failure)
            return
        completed_at = answer.pop("completed_at_s", None)
        if call.cancel_event.is_set():
            self._answer(
                entry,
                lambda: self._link.send_result(
                    entry.request_id,
                    call.node_id,
                    {"outcome": "interrupted", "reason_code": "assistant_task_cancelled"},
                ),
            )
        elif call.deadline_s is not None and completed_at is not None and completed_at > call.deadline_s:
            self._answer_failure(
                entry, ModelNodeFailure("model_request_timeout", "model request timed out")
            )
        else:
            self._answer(entry, lambda: self._link.send_result(entry.request_id, call.node_id, answer))

    def _cancel(self, request_id: int, target: Any) -> None:
        # The port's `cancel`: the open attempt's audit is committed as
        # cancelled, then the node is interrupted (E4: opened, cancelled).
        with self._lock:
            entry = self._open.get(target) if isinstance(target, int) else None
        if entry is not None and not entry.answered:
            call = entry.call
            call.cancel_event.set()
            try:
                self._service.commit_active_model_attempt(
                    call,
                    outcome="cancelled",
                    failure=ModelNodeFailure("model_request_cancelled", "model request was cancelled"),
                )
            except ModelNodeFailure as failure:
                self._answer_failure(entry, failure)
            else:
                self._answer(
                    entry,
                    lambda: self._link.send_result(
                        entry.request_id,
                        call.node_id,
                        {"outcome": "interrupted", "reason_code": "assistant_task_cancelled"},
                    ),
                )
        # A cancel of a call already answered completes with nothing to do.
        self._link.send_result(request_id, "cancel", {})

    def _timeout(self, entry: _Open) -> None:
        # The port's deadline in `_refresh`: the open attempt is audited
        # `timeout`; an attempt already terminal lets its own result settle.
        if entry.answered:
            return
        call = entry.call
        timed_out = ModelNodeFailure("model_request_timeout", "model request timed out")
        try:
            state = self._service.commit_active_model_attempt(
                call, outcome="timeout", failure=timed_out
            )
        except ModelNodeFailure as failure:
            call.cancel_event.set()
            self._answer_failure(entry, failure)
            return
        if state is False:
            return
        call.cancel_event.set()
        self._answer_failure(entry, timed_out)

    # -- Answers ------------------------------------------------------------

    def _answer(self, entry: _Open, send: Any) -> None:
        with entry.lock:
            if entry.answered:
                return
            entry.answered = True
        if entry.timer is not None:
            entry.timer.cancel()
        with self._lock:
            self._open.pop(entry.request_id, None)
        send()

    def _answer_failure(self, entry: _Open, failure: ModelNodeFailure) -> None:
        external_text = None
        if failure.outside_text:
            external_text = {"text": str(failure)}
            if failure.history_event_id is not None:
                external_text["history_event_id"] = failure.history_event_id
        self._answer(
            entry,
            lambda: self._link.send_refusal(
                entry.request_id,
                entry.call.node_id,
                failure.reason_code,
                None,
                failure.details,
                external_text,
                failure.cause,
            ),
        )


def serve_in_thread(receiver: ModelReceiver) -> Thread:
    thread = Thread(target=receiver.serve, name="mf-model-dispatch", daemon=True)
    thread.start()
    return thread


__all__ = ["MODEL_WORKERS", "ModelReceiver", "ReceiverLink", "serve_in_thread"]
