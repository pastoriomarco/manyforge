"""Runtime of the generated link-schema models (canonical-JSON view, OD-470).

The other modules of this package are generated from schema/*.fbs by
manyforge_link_schema/tools/generate_link_bindings.py; this module holds what
every model shares: the base class, the integer kinds and the root
parse/dump. The view's rules are common.fbs's "Mapping to today's canonical
JSON" (and the C++ test view, test/json_view.cpp):

- unknown members are refused (`extra="forbid"`), types are strict;
- a `nullable` member is always present and may be null; an `omittable`
  member may be left out but is never null (a `Value` member may be null);
  `dump` leaves out an omittable member that was not given; the one lenient
  presence, `absent_or_null` (C20: the listed 0.4.2 members only), reads null
  as absent and dumps as an omittable member;
- a 64-bit integer beyond 2^53 - 1 is decimal text on the wire (only such
  text is accepted) and an `int` in Python;
- a string `capacity` counts UTF-8 bytes, a list or map `capacity` entries.
"""

from __future__ import annotations

import re
import sys
from functools import lru_cache
from typing import Annotated, Any, ClassVar, Literal, Optional, TypeVar

from pydantic import (
    AfterValidator,
    BaseModel,
    BeforeValidator,
    ConfigDict,
    Field,
    JsonValue,
    PlainSerializer,
    TypeAdapter,
    ValidationError,
    model_serializer,
    model_validator,
)

__all__ = [
    "Int8", "UInt8", "Int16", "UInt16", "Int32", "UInt32", "Int64", "UInt64", "JsonValue", "LinkModel",
    "MaxBytes", "Omittable", "bare_choice", "bare_discriminator", "dump_root", "parse_root",
]

MAXIMUM_SAFE_INTEGER = 2**53 - 1
_DECIMAL = re.compile(r"^-?(0|[1-9][0-9]*)$")


def _integer_text(value: Any) -> Any:
    """Decimal text of a 64-bit integer beyond the JSON safe range."""
    if isinstance(value, str):
        if not _DECIMAL.match(value) or abs(int(value)) <= MAXIMUM_SAFE_INTEGER:
            raise ValueError("integer text is only for values beyond 2^53 - 1")
        return int(value)
    return value


def _integer_json(value: int) -> int | str:
    return str(value) if abs(value) > MAXIMUM_SAFE_INTEGER else value


Int8 = Annotated[int, Field(ge=-(2**7), le=2**7 - 1)]
UInt8 = Annotated[int, Field(ge=0, le=2**8 - 1)]
Int16 = Annotated[int, Field(ge=-(2**15), le=2**15 - 1)]
UInt16 = Annotated[int, Field(ge=0, le=2**16 - 1)]
Int32 = Annotated[int, Field(ge=-(2**31), le=2**31 - 1)]
UInt32 = Annotated[int, Field(ge=0, le=2**32 - 1)]
Int64 = Annotated[int, BeforeValidator(_integer_text), Field(ge=-(2**63), le=2**63 - 1),
                  PlainSerializer(_integer_json)]
UInt64 = Annotated[int, BeforeValidator(_integer_text), Field(ge=0, le=2**64 - 1),
                   PlainSerializer(_integer_json)]


def MaxBytes(maximum: int) -> AfterValidator:  # noqa: N802 (used as a type marker)
    """A string `capacity`: at most `maximum` UTF-8 bytes."""

    def check(value: str) -> str:
        if len(value.encode("utf-8")) > maximum:
            raise ValueError(f"at most {maximum} UTF-8 bytes")
        return value

    return AfterValidator(check)


def _not_null(value: Any) -> Any:
    if value is None:
        raise ValueError("an omittable member is left out, never null")
    return value


T = TypeVar("T")
# An omittable member: left out (None, not in model_fields_set) or a value.
Omittable = Annotated[Optional[T], AfterValidator(_not_null)]


class LinkModel(BaseModel):
    """A JSON object of the canonical-JSON view."""

    model_config = ConfigDict(extra="forbid", strict=True, frozen=True, protected_namespaces=(),
                              allow_inf_nan=False)

    # Generated per model: python name -> JSON name where they differ; the
    # omittable members; a json_tuple table; json_discriminator members
    # (python name -> (JSON name, sibling JSON name, the union alias's module
    # and name; the module holds <alias>_ARMS, _ARM_JSON and, json_bare, _KINDS)).
    link_names: ClassVar[dict[str, str]] = {}
    link_omittable: ClassVar[frozenset[str]] = frozenset()
    # The omittable members that are lenient (`absent_or_null`, C20): null reads
    # as absent.
    link_lenient: ClassVar[frozenset[str]] = frozenset()
    link_tuple: ClassVar[bool] = False
    link_discriminated: ClassVar[dict[str, tuple[str, str, str, str]]] = {}

    @model_validator(mode="before")
    @classmethod
    def _link_view(cls, data: Any) -> Any:
        if cls.link_tuple and isinstance(data, list):
            names = [cls.link_names.get(n, n) for n in cls.model_fields]
            if len(data) != len(names):
                raise ValueError(f"a tuple of {len(names)} values")
            data = dict(zip(names, data))
        if cls.link_lenient and isinstance(data, dict):
            data = {k: v for k, v in data.items()
                    if v is not None or k not in {cls.link_names.get(n, n) for n in cls.link_lenient}}
        if cls.link_discriminated and isinstance(data, dict):
            data = dict(data)
            for json, sibling, module, alias in cls.link_discriminated.values():
                if json in data and data[json] is not None:
                    data[json] = _discriminated(data[json], data.get(sibling), json, sibling, module, alias)
        return data

    @model_serializer(mode="wrap")
    def _link_json(self, handler: Any) -> Any:
        out = handler(self)
        given = self.model_fields_set
        for name in self.link_omittable:
            if name not in given:
                out.pop(name, None)
                out.pop(self.link_names.get(name, name), None)
        for name, json in self.link_names.items():
            if name in out:
                out[json] = out.pop(name)
        if self.link_tuple:
            return [out[self.link_names.get(n, n)] for n in type(self).model_fields]
        return out


def bare_choice(value: Any, kinds: tuple[Any, ...], arm_json: tuple[str, ...] = (),
                choice: str | None = None) -> list[int]:
    """The json_bare arms that take `value` (json_view.cpp BuildBareUnion):
    by JSON kind, an integer field first for an integral number; of several,
    the arm `choice` names; else the first, or (an object) each in turn."""
    def fit(kind: Any) -> bool:
        if isinstance(kind, tuple):  # an enum's JSON names
            return isinstance(value, str) and value in kind
        if kind == "num":
            return isinstance(value, (int, float)) and not isinstance(value, bool)
        return isinstance(value, {"bool": bool, "str": str, "list": list, "tuple": list, "object": dict}[kind])
    integral = isinstance(value, int) and not isinstance(value, bool)
    fits = [i for i, k in enumerate(kinds) if k == "int" and integral]
    fits += [i for i, k in enumerate(kinds) if k != "int" and fit(k)]
    if len(fits) > 1 and choice is not None:
        for i in fits:
            if arm_json[i] == choice:
                return [i]
    if len(fits) <= 1 or not isinstance(value, dict):
        return fits[:1]
    return fits


def bare_discriminator(kinds: tuple[Any, ...]) -> Any:
    """The Pydantic discriminator of a json_bare union: the tag of the arm the
    JSON's kind picks ("objects": several object arms, tried in order)."""
    objects = [i for i, k in enumerate(kinds) if k == "object"]

    def tag(value: Any) -> str | None:
        if isinstance(value, BaseModel):
            return "objects" if len(objects) > 1 else str(objects[0]) if objects else None
        fits = bare_choice(value, kinds)
        if not fits:
            return None
        return "objects" if len(fits) > 1 or (len(objects) > 1 and fits[0] in objects) else str(fits[0])

    return tag


def _discriminated(value: Any, sibling: Any, json: str, name: str, module: str, alias: str) -> Any:
    """json_discriminator: the arm the sibling member's string names
    (json_view.cpp BuildUnionFromJson), validated as that arm's type."""
    space = sys.modules[module]
    arm_json = getattr(space, f"{alias}_ARM_JSON")
    if not isinstance(sibling, str):
        if "" not in arm_json:  # the fallback arm takes a missing/null discriminator
            raise ValueError(f"{json}: no string {name} names the value")
        sibling = ""
    kinds = getattr(space, f"{alias}_KINDS", None)
    if kinds is not None:
        fits = bare_choice(value, kinds, arm_json, sibling)
        if len(fits) != 1:
            return value  # no fit, or objects tried in turn: the union decides
        index = fits[0]
    elif any(sibling == j or sibling in j.split() for j in arm_json):
        # An arm's json may list several names (common.fbs: an error details
        # arm lists its codes).
        index = next(i for i, j in enumerate(arm_json) if sibling == j or sibling in j.split())
    elif "" in arm_json:  # the fallback arm (json ""; common.fbs)
        index = arm_json.index("")
    else:
        raise ValueError(f"{json}: {sibling} is not a value of {alias}")
    try:
        return _arm_adapter(module, alias, index).validate_python(value)
    except ValidationError as error:
        raise ValueError(f"{json} ({sibling}): {error}") from None


@lru_cache(maxsize=None)
def _arm_adapter(module: str, alias: str, index: int) -> TypeAdapter:
    return TypeAdapter(getattr(sys.modules[module], f"{alias}_ARMS")[index])


@lru_cache(maxsize=None)
def _root_adapter(root: Any) -> TypeAdapter:
    return TypeAdapter(root)


@lru_cache(maxsize=None)
def _api_adapter(api_version: str) -> TypeAdapter:
    return TypeAdapter(Literal[api_version])  # type: ignore[valid-type]


def parse_root(root: Any, value: object, api_version: str, api_member: str = "api_version") -> Any:
    """A decoded message (json.loads) of `root`, refused with ValidationError.
    `api_version` (when the root has no such member) must be present in
    `api_member` (common.fbs `json_api_member`) and equal; it is not part of
    the model."""
    if api_version and isinstance(value, dict):
        _api_adapter(api_version).validate_python(value.get(api_member))
        value = {k: v for k, v in value.items() if k != api_member}
    return _root_adapter(root).validate_python(value)


def dump_root(message: BaseModel, api_version: str, api_member: str = "api_version") -> dict[str, JsonValue]:
    """The canonical JSON value of a message (rfc8785 gives its bytes)."""
    out = message.model_dump(mode="json")
    if api_version:
        out[api_member] = api_version
    return out
