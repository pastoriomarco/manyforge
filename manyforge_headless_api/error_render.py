"""The one Python error renderer (OD-516 (3.5), (3.6); OD-518 X-5; C19).

Errors are typed end to end: code, reason, typed details, producer, typed
cause and, only for text that entered ManyForge from outside, one bounded and
marked ``external_text``. Text is rendered here, at presentation, from the
generated catalog (``error_codes.ERROR_TEXT``), in the GUI's format.
"""

from __future__ import annotations

from collections.abc import Mapping
from copy import deepcopy
from dataclasses import dataclass, field
from typing import Any, Final, Protocol

from .error_codes import ERROR_TEXT

# ExternalText.text's capacity (manyforge_link_schema external_text.hpp
# kExternalTextBytes); a robot controller's text is cut at
# kControllerTextBytes by its producer.
EXTERNAL_TEXT_BYTES: Final = 1024
CONTROLLER_TEXT_BYTES: Final = 256


@dataclass(frozen=True, slots=True)
class ExternalText:
    """Text from outside ManyForge (controller, library, parser, OS).

    ``text`` is at most its ceiling in UTF-8 bytes, cut by ``cut_to_ceiling``;
    ``cut`` marks that something was left out, and ``history_event_id`` names
    the History record that keeps the whole text.
    """

    text: str
    cut: bool
    history_event_id: int | None = None


def cut_to_ceiling(text: str, ceiling: int = EXTERNAL_TEXT_BYTES) -> ExternalText:
    """``text`` up to ``ceiling`` UTF-8 bytes, never splitting a sequence.

    The Python twin of ``manyforge::link::CutToCeiling``: the same cut point
    on the same bytes (no normalization), and ``cut`` is true when anything
    was left out.
    """

    if ceiling < 0:
        raise ValueError("ceiling must be non-negative")
    data = text.encode("utf-8")
    if len(data) <= ceiling:
        return ExternalText(text, False)
    end = ceiling
    # Step back over continuation bytes (10xxxxxx) to the start of the
    # sequence that would be split.
    while end > 0 and data[end] & 0xC0 == 0x80:
        end -= 1
    # Never split an invalid byte's ``\xNN`` escape (OD-552): when a complete
    # escape straddles the ceiling, the cut goes before its backslash.
    for back in range(1, min(3, end) + 1):
        at = end - back
        if (data[at:at + 2] == b"\\x" and at + 4 <= len(data)
                and all(c in b"0123456789ABCDEF" for c in data[at + 2:at + 4])):
            end = at
            break
    return ExternalText(data[:end].decode("utf-8"), True)


class TypedErrorLike(Protocol):
    """One typed error as every Python carrier holds it (HeadlessApiError,
    GatewayError, HeadlessClientError)."""

    @property
    def code(self) -> str: ...

    @property
    def reason(self) -> str | None: ...

    @property
    def details(self) -> Mapping[str, Any]: ...

    @property
    def producer(self) -> str: ...

    @property
    def external_text(self) -> ExternalText | None: ...

    @property
    def cause(self) -> TypedErrorLike | None: ...


@dataclass(frozen=True, slots=True)
class TypedError:
    """One typed error as the schema's JSON form gives it (``LinkError``)."""

    code: str
    reason: str | None = None
    details: Mapping[str, Any] = field(default_factory=dict)
    producer: str = "headless_api"
    external_text: ExternalText | None = None
    cause: TypedError | None = None
    reference: Mapping[str, Any] | None = None


def _member(source: Any, name: str) -> Any:
    if isinstance(source, Mapping):
        return source.get(name)
    return getattr(source, name, None)


def typed_error(source: Any) -> TypedError:
    """``source`` as a ``TypedError``: the schema's JSON object, or any carrier
    that holds the error's members (the core's ``GatewayError``,
    ``HeadlessApiError``), whose ``external_text`` and ``cause`` are JSON
    objects or already typed."""

    external = _member(source, "external_text")
    if external is not None and not isinstance(external, ExternalText):
        external = ExternalText(
            external["text"], bool(external.get("cut", False)), external.get("history_event_id")
        )
    cause = _member(source, "cause")
    if cause is not None and not isinstance(cause, TypedError):
        cause = typed_error(cause)
    return TypedError(
        code=_member(source, "code"),
        reason=_member(source, "reason"),
        details=_member(source, "details") or {},
        producer=_member(source, "producer") or "headless_api",
        external_text=external,
        cause=cause,
        reference=_member(source, "reference"),
    )


class TypedFailure(RuntimeError):
    """The base of Headless's error carriers: one typed error's members in the
    schema's JSON form (``reason``, ``details``, ``producer``, ``cause``,
    ``external_text``). A failure without ``message`` renders its text from
    the catalog; a ``message`` is the text of an error Headless itself raises
    with prose."""

    # The producer of a failure that names none.
    default_producer: str | None = None

    def __init__(
        self,
        code: str,
        message: str | None = None,
        *,
        reason: str | None = None,
        details: Mapping[str, Any] | None = None,
        producer: str | None = None,
        cause: Mapping[str, Any] | None = None,
        external_text: Mapping[str, Any] | None = None,
        reference: Mapping[str, Any] | None = None,
    ) -> None:
        super().__init__(*(() if message is None else (message,)))
        self.code = code
        self.reason = reason
        self.details = deepcopy(dict(details or {}))
        self.producer = producer if producer is not None else self.default_producer
        # The typed error behind this one (C18), one level deep.
        self.cause = None if cause is None else deepcopy(dict(cause))
        self.external_text = None if external_text is None else deepcopy(dict(external_text))
        # The record that holds this error whole (LinkError.reference).
        self.reference = None if reference is None else deepcopy(dict(reference))
        self.message = message

    @classmethod
    def from_typed(cls, error: Any, **options: Any) -> Any:
        """The failure of a typed error (the core's ``GatewayError`` or an
        owner's refusal in the schema's JSON form), its members as they are,
        without text."""

        details = _member(error, "details")
        return cls(
            _member(error, "code"),
            reason=_member(error, "reason"),
            details=details if isinstance(details, Mapping) else None,
            producer=_member(error, "producer") or None,
            cause=_member(error, "cause"),
            external_text=_member(error, "external_text"),
            reference=_member(error, "reference"),
            **options,
        )

    def __str__(self) -> str:
        if self.message is None:
            return render_error(typed_error(self))
        return self.message


def _label(member: str) -> str:
    words = member.replace("_", " ")
    return words[:1].upper() + words[1:]


def _value(value: Any) -> str:
    if value is None:
        return "none"
    if isinstance(value, bool):
        return "yes" if value else "no"
    if isinstance(value, str):
        # An enum value that is a catalog row renders its compact text.
        row = ERROR_TEXT.get(value)
        return value if row is None else row[0]
    if isinstance(value, Mapping):
        return ", ".join(f"{_label(key).lower()} {_value(item)}" for key, item in value.items())
    if isinstance(value, (list, tuple)):
        return ", ".join(_value(item) for item in value)
    return str(value)


def _head(error: TypedErrorLike) -> tuple[str, list[str]]:
    compact, full = ERROR_TEXT[error.code]
    fulls = [full] if full else []
    if error.reason is None or error.reason == error.code:
        return compact, fulls
    reason_compact, reason_full = ERROR_TEXT[error.reason]
    if reason_full:
        fulls.append(reason_full)
    return f"{compact}: {reason_compact}", fulls


def render_error(error: TypedErrorLike, *, full: bool = False) -> str:
    """Display text of one typed error, in the GUI's format:

    ``compact(code)[: compact(reason)][ full texts][ (Label: value; ...)]
    [ — cause: compact(cause.code)[: compact(cause.reason)]]
    [ · "external text"[ (cut[, History event N])]]``

    ``full`` puts the catalog's full texts after the compact ones.
    """

    head, fulls = _head(error)
    parts = [f"{head}. {' '.join(fulls)}" if full and fulls else head]
    if error.details:
        rows = "; ".join(f"{_label(key)}: {_value(value)}" for key, value in error.details.items())
        parts.append(f"({rows})")
    if error.cause is not None:
        parts.append(f"— cause: {_head(error.cause)[0]}")
    external = error.external_text
    if external is not None:
        mark = ""
        if external.cut:
            mark = " (cut)" if external.history_event_id is None else f" (cut, History event {external.history_event_id})"
        parts.append(f'· "{external.text}"{mark}')
    return " ".join(parts)


def _external_text_json(external: ExternalText) -> dict[str, Any]:
    body: dict[str, Any] = {"text": external.text, "cut": external.cut}
    if external.history_event_id is not None:
        body["history_event_id"] = external.history_event_id
    return body


def _typed_json(
    error: TypedErrorLike, *, include_cause: bool = True, chain: bool = False
) -> dict[str, Any]:
    body: dict[str, Any] = {
        "code": error.code,
        "reason": error.reason,
        "details": dict(error.details),
        "producer": error.producer,
    }
    if error.external_text is not None:
        body["external_text"] = _external_text_json(error.external_text)
    reference = getattr(error, "reference", None)
    if reference is not None:
        body["reference"] = dict(reference)
    if include_cause and error.cause is not None:
        body["cause"] = _typed_json(error.cause, include_cause=chain, chain=chain)
    return body


def link_error_json(source: Any) -> dict[str, Any]:
    """One typed error whole in the schema's JSON form (LinkError) as a
    command row's end carries it: ``code``, ``details``, ``producer`` and,
    when set, ``reason``, ``cause``, ``external_text``; no text."""

    body = _typed_json(typed_error(source), chain=True)
    part: dict[str, Any] | None = body
    while part is not None:
        if part["reason"] is None:
            del part["reason"]
        part = part.get("cause")
    return body


def error_json(error: TypedErrorLike) -> dict[str, Any]:
    """The REST / MCP / control-WebSocket error object:
    ``{code, reason, details, producer, external_text?, cause?, message}``,
    ``message`` rendered from the catalog."""

    return {**_typed_json(error), "message": render_error(error)}
