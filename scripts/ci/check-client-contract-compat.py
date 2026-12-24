#!/usr/bin/env python3
"""Flag breaking changes to the committed client contract.

    python3 scripts/ci/check-client-contract-compat.py --base origin/main

Compares the committed operator OpenAPI document and the control-protocol
JSON Schema (docs/reference/client_contract/) with the same files at the base
revision. A breaking change fails the check unless the file's schema version
moved forward too, and then CHANGELOG.md must carry a new entry under an
"API changes" heading. Additive changes always pass. See
docs/reference/CLIENT_CONTRACT.md.

Changes are judged by direction. A client sends requests and server messages
are responses. A request that became stricter breaks a client; a response
that became looser breaks a client. A validation keyword the checker does not
know how to judge is reported when it changed, never passed silently.
"""

from __future__ import annotations

import argparse
import copy
import json
import re
import subprocess
import sys
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
CONTRACT_DIR = "docs/reference/client_contract"
OPENAPI = f"{CONTRACT_DIR}/operator_openapi.json"
CONTROL = f"{CONTRACT_DIR}/control_protocol.schema.json"
HTTP_METHODS = ("get", "put", "post", "delete", "patch", "head", "options")

REQUEST, RESPONSE = "request", "response"


class ContractError(Exception):
    """The documents cannot be compared (a dangling or cyclic reference)."""


# Keywords that describe, name or default a schema and never change what is valid.
_NEUTRAL = frozenset({
    "description", "title", "examples", "example", "default", "deprecated", "readOnly",
    "writeOnly", "externalDocs", "summary", "$comment", "$schema", "$id", "$ref", "$defs",
    "discriminator", "xml",
})
# Handled by the dedicated comparisons below.
_HANDLED = frozenset({
    "type", "enum", "const", "properties", "required", "items", "additionalProperties",
    "oneOf", "anyOf", "allOf", "format", "pattern", "multipleOf", "uniqueItems",
    "minimum", "exclusiveMinimum", "minLength", "minItems", "minProperties",
    "maximum", "exclusiveMaximum", "maxLength", "maxItems", "maxProperties",
})
_LOWER_BOUNDS = ("minimum", "exclusiveMinimum", "minLength", "minItems", "minProperties")
_UPPER_BOUNDS = ("maximum", "exclusiveMaximum", "maxLength", "maxItems", "maxProperties")
_MAXIMUM_REFERENCE_DEPTH = 64


def _types(schema: dict[str, Any]) -> set[str] | None:
    value = schema.get("type")
    if value is None:
        return None
    return set(value) if isinstance(value, list) else {value}


def _values(schema: dict[str, Any]) -> list[Any] | None:
    if "enum" in schema:
        return list(schema["enum"])
    if "const" in schema:
        return [schema["const"]]
    return None


class Walker:
    """Compares two schemas that live in two documents."""

    def __init__(self, old_root: dict[str, Any], new_root: dict[str, Any],
                 memo: dict[tuple[str, str, str], list[str]] | None = None) -> None:
        self.old_root = old_root
        self.new_root = new_root
        self.breaks: list[str] = []
        # Findings per (old ref, new ref, direction): each shared schema is
        # compared once; a cycle is assumed compatible while it is open.
        self.memo = {} if memo is None else memo

    @staticmethod
    def resolve(root: dict[str, Any], schema: Any) -> Any:
        """The schema with its references followed. Keywords next to a
        ``$ref`` are kept (they apply in addition to the target)."""
        seen: set[str] = set()
        siblings: dict[str, Any] = {}
        while isinstance(schema, dict) and isinstance(schema.get("$ref"), str):
            reference = schema["$ref"]
            if reference in seen or len(seen) >= _MAXIMUM_REFERENCE_DEPTH:
                raise ContractError(f"reference cycle at {reference}")
            seen.add(reference)
            for key, value in schema.items():
                if key != "$ref":
                    siblings.setdefault(key, value)
            node: Any = root
            try:
                for part in reference.removeprefix("#/").split("/"):
                    node = node[part]
            except (KeyError, TypeError) as error:
                raise ContractError(f"unresolved reference {reference}") from error
            schema = node
        if siblings and isinstance(schema, dict):
            schema = {**schema, **siblings}
        return schema

    @staticmethod
    def _ref(schema: Any) -> str:
        return schema.get("$ref", "") if isinstance(schema, dict) else ""

    def compare(self, old: Any, new: Any, direction: str, where: str) -> None:
        if not all(isinstance(schema, dict) and "$ref" in schema for schema in (old, new)):
            self._compare_resolved(old, new, direction, where)
            return
        key = (json.dumps(old, sort_keys=True), json.dumps(new, sort_keys=True), direction)
        if key in self.memo:
            self.breaks.extend(self.memo[key])
            return
        self.memo[key] = []
        outer, self.breaks = self.breaks, []
        try:
            self._compare_resolved(old, new, direction, where)
            found = self.breaks
        finally:
            self.breaks = outer
        self.memo[key] = found
        self.breaks.extend(found)

    def _compare_resolved(self, old: Any, new: Any, direction: str, where: str) -> None:
        old = self.resolve(self.old_root, old)
        new = self.resolve(self.new_root, new)
        if not isinstance(old, dict) or not isinstance(new, dict):
            if old != new and not (old in (True, {}) or new is True):
                self.breaks.append(f"{where}: schema changed")
            return
        self._variants(old, new, direction, where)
        if "oneOf" in old or "anyOf" in old or "oneOf" in new or "anyOf" in new:
            return
        self._constraints(old, new, direction, where)
        self._properties(old, new, direction, where)
        if "items" in old or "items" in new:
            if "items" in old and "items" in new:
                self.compare(old["items"], new["items"], direction, where + "[]")
            elif "items" in new and direction == REQUEST:
                self.breaks.append(f"{where}: items restricted in a request")
            elif "items" in old and direction == RESPONSE:
                self.breaks.append(f"{where}: items no longer described in a response")
        extra_old, extra_new = old.get("additionalProperties"), new.get("additionalProperties")
        if isinstance(extra_old, dict) and isinstance(extra_new, dict):
            self.compare(extra_old, extra_new, direction, where + "{}")
        for keyword in sorted((old.keys() | new.keys()) - _NEUTRAL - _HANDLED):
            if keyword.startswith("x-"):
                continue
            if old.get(keyword) != new.get(keyword):
                self.breaks.append(f"{where}: validation keyword {keyword!r} changed (judge by hand)")

    # -- constraints ---------------------------------------------------------

    def _tightened(self, direction: str, where: str, what: str, *, tighter: bool) -> None:
        """A constraint moved: tighter breaks a request, looser breaks a response."""
        if tighter and direction == REQUEST:
            self.breaks.append(f"{where}: {what} (stricter request)")
        elif not tighter and direction == RESPONSE:
            self.breaks.append(f"{where}: {what} (looser response)")

    def _constraints(self, old: dict, new: dict, direction: str, where: str) -> None:
        old_types, new_types = _types(old), _types(new)
        if old_types != new_types:
            universe = {"null", "boolean", "object", "array", "number", "integer", "string"}
            before, after = old_types or universe, new_types or universe
            if "number" in before:
                before = before | {"integer"}
            if "number" in after:
                after = after | {"integer"}
            if after < before:
                self._tightened(direction, where, f"type {sorted(before)} narrowed to {sorted(after)}",
                                tighter=True)
            elif after > before:
                self._tightened(direction, where, f"type {sorted(before)} widened to {sorted(after)}",
                                tighter=False)
            else:
                self.breaks.append(f"{where}: type {old.get('type')!r} became {new.get('type')!r}")
        old_values, new_values = _values(old), _values(new)
        if old_values != new_values:
            if old_values is None:
                self._tightened(direction, where, "enum or constant added", tighter=True)
            elif new_values is None:
                self._tightened(direction, where, "enum or constant removed", tighter=False)
            else:
                lost = [v for v in old_values if v not in new_values]
                gained = [v for v in new_values if v not in old_values]
                if lost:
                    self._tightened(direction, where, f"enum value removed: {lost}", tighter=True)
                if gained:
                    self._tightened(direction, where, f"enum value added: {gained}", tighter=False)
        for keyword in _LOWER_BOUNDS + _UPPER_BOUNDS:
            before, after = old.get(keyword), new.get(keyword)
            if before == after:
                continue
            lower = keyword in _LOWER_BOUNDS
            if before is None:
                tighter = True
            elif after is None:
                tighter = False
            else:
                tighter = after > before if lower else after < before
            self._tightened(direction, where, f"{keyword} {before!r} became {after!r}", tighter=tighter)
        for keyword in ("pattern", "format", "multipleOf"):
            before, after = old.get(keyword), new.get(keyword)
            if before == after:
                continue
            if before is None:
                self._tightened(direction, where, f"{keyword} added", tighter=True)
            elif after is None:
                self._tightened(direction, where, f"{keyword} removed", tighter=False)
            else:
                self.breaks.append(f"{where}: {keyword} {before!r} became {after!r}")
        if bool(old.get("uniqueItems")) != bool(new.get("uniqueItems")):
            self._tightened(direction, where, "uniqueItems changed", tighter=bool(new.get("uniqueItems")))
        closed_old = old.get("additionalProperties") is False
        closed_new = new.get("additionalProperties") is False
        if closed_old != closed_new:
            self._tightened(direction, where, "additionalProperties changed", tighter=closed_new)
        old_all, new_all = old.get("allOf", []), new.get("allOf", [])
        if old_all != new_all:
            added = [item for item in new_all if item not in old_all]
            removed = [item for item in old_all if item not in new_all]
            if added:
                self._tightened(direction, where, "allOf restriction added", tighter=True)
            if removed:
                self._tightened(direction, where, "allOf restriction removed", tighter=False)

    def _properties(self, old: dict, new: dict, direction: str, where: str) -> None:
        old_props, new_props = old.get("properties", {}), new.get("properties", {})
        old_required, new_required = set(old.get("required", [])), set(new.get("required", []))
        for name, schema in old_props.items():
            if name not in new_props:
                self.breaks.append(f"{where}.{name}: field removed or renamed")
                continue
            self.compare(schema, new_props[name], direction, f"{where}.{name}")
        for name in new_props.keys() - old_props.keys():
            if direction == REQUEST and name in new_required:
                self.breaks.append(f"{where}.{name}: new required request field")
        if direction == REQUEST:
            for name in (new_required - old_required) & old_props.keys():
                self.breaks.append(f"{where}.{name}: became required in a request")
        else:
            for name in (old_required - new_required) & new_props.keys():
                self.breaks.append(f"{where}.{name}: became optional in a response")

    # -- alternatives --------------------------------------------------------

    def _variants(self, old: dict, new: dict, direction: str, where: str) -> None:
        self._identities(old, new, direction, where)
        for keyword in ("oneOf", "anyOf"):
            if keyword not in old and keyword not in new:
                continue
            old_list = old.get(keyword, [old])
            new_list = new.get(keyword, [new])
            # The producer's values must stay inside what the consumer accepts:
            # request, every old variant is still accepted; response, every
            # new variant was already possible.
            source, target = (old_list, new_list) if direction == REQUEST else (new_list, old_list)
            for index, variant in enumerate(source):
                reasons: list[str] = []
                for other in target:
                    found = self._differences(variant, other, direction)
                    if not found:
                        break
                    if self._ref(other) == self._ref(variant):
                        reasons = found
                else:
                    side = "removed" if direction == REQUEST else "added"
                    name = self._ref(variant) or "inline"
                    detail = f": {'; '.join(reasons[:3])}" if reasons else ""
                    self.breaks.append(f"{where}: variant {index} {side} ({name}){detail}")
            return

    def _identities(self, old: dict, new: dict, direction: str, where: str) -> None:
        """Messages are told apart by their discriminator value. A server may
        not stop sending one a client waits for; a client may not lose one it
        can send."""
        old_map = (old.get("discriminator") or {}).get("mapping")
        new_map = (new.get("discriminator") or {}).get("mapping")
        if old_map is None:
            return
        if new_map is None:
            self.breaks.append(f"{where}: discriminator removed")
            return
        for kind in old_map:
            if kind not in new_map:
                side = "server message" if direction == RESPONSE else "client message"
                self.breaks.append(f"{where}: {side} {kind!r} removed")

    def _differences(self, a: Any, b: Any, direction: str) -> list[str]:
        probe = Walker(self.old_root, self.new_root, self.memo)
        old, new = (a, b) if direction == REQUEST else (b, a)
        probe.compare(old, new, direction, "")
        return probe.breaks


def _hoist_inline_defs(document: dict[str, Any], target: str) -> dict[str, Any]:
    """Move the ``$defs`` carried by inline schemas into the document's own
    schema table under names made from their place, so every reference is
    resolved from the root. The names depend only on the place, so they match
    between two versions of a document."""
    hoisted: dict[str, Any] = {}

    def rewrite(node: Any, mapping: dict[str, str]) -> Any:
        if isinstance(node, dict):
            result = {}
            for key, value in node.items():
                if key == "$ref" and isinstance(value, str) and value.startswith("#/$defs/"):
                    name = value.split("/", 2)[2]
                    result[key] = f"#/{target}/{mapping.get(name, name)}"
                elif key != "$defs":
                    result[key] = rewrite(value, mapping)
            return result
        if isinstance(node, list):
            return [rewrite(item, mapping) for item in node]
        return node

    def walk(node: Any, place: str) -> Any:
        if isinstance(node, dict):
            defs = node.get("$defs")
            if isinstance(defs, dict) and place:
                slug = "inline_" + re.sub(r"[^A-Za-z0-9_.-]", "_", place)
                mapping = {name: f"{slug}__{name}" for name in defs}
                for name, schema in defs.items():
                    hoisted[mapping[name]] = walk(rewrite(schema, mapping), f"{place}/{name}")
                node = rewrite(node, mapping)
            return {key: walk(value, f"{place}/{key}") for key, value in node.items()}
        if isinstance(node, list):
            return [walk(item, f"{place}/{index}") for index, item in enumerate(node)]
        return node

    result = walk(document, "/")
    schemas = result
    for part in target.split("/"):
        schemas = schemas.setdefault(part, {})
    schemas.update(hoisted)
    return result


def _parameters(operation: dict, path_item: dict) -> dict[tuple[str, str], dict]:
    rows = list(path_item.get("parameters", [])) + list(operation.get("parameters", []))
    return {(row["in"], row["name"]): row for row in rows}


def _new_status_breaks(where: str, old_responses: dict, new_responses: dict) -> list[str]:
    """A status code an old client never saw. 422 (a request the client sent
    badly) is always possible and never counts."""
    return [f"{where}: new response status {status}"
            for status in new_responses.keys() - old_responses.keys() if status != "422"]


def compare_openapi(old: dict[str, Any], new: dict[str, Any]) -> list[str]:
    old = _hoist_inline_defs(copy.deepcopy(old), "components/schemas")
    new = _hoist_inline_defs(copy.deepcopy(new), "components/schemas")
    walker = Walker(old, new)
    for path, old_item in old.get("paths", {}).items():
        new_item = new.get("paths", {}).get(path)
        if new_item is None:
            walker.breaks.append(f"{path}: route removed or renamed")
            continue
        for method in HTTP_METHODS:
            if method not in old_item:
                continue
            where = f"{method.upper()} {path}"
            if method not in new_item:
                walker.breaks.append(f"{where}: operation removed")
                continue
            old_op, new_op = old_item[method], new_item[method]
            if old_op.get("operationId") != new_op.get("operationId"):
                walker.breaks.append(
                    f"{where}: operationId {old_op.get('operationId')!r} became "
                    f"{new_op.get('operationId')!r} (generated clients name methods by it)")
            old_params = _parameters(old_op, old_item)
            new_params = _parameters(new_op, new_item)
            for key, row in old_params.items():
                if key not in new_params:
                    walker.breaks.append(f"{where}: parameter {key[1]} ({key[0]}) removed")
                    continue
                walker.compare(row.get("schema", {}), new_params[key].get("schema", {}),
                               REQUEST, f"{where} parameter {key[1]}")
            for key, row in new_params.items():
                if key not in old_params and row.get("required"):
                    walker.breaks.append(f"{where}: new required parameter {key[1]} ({key[0]})")
            old_body, new_body = old_op.get("requestBody"), new_op.get("requestBody")
            if old_body is not None:
                if new_body is None:
                    walker.breaks.append(f"{where}: request body removed")
                else:
                    if new_body.get("required") and not old_body.get("required"):
                        walker.breaks.append(f"{where}: request body became required")
                    for media, content in old_body.get("content", {}).items():
                        other = new_body.get("content", {}).get(media)
                        if other is None:
                            walker.breaks.append(f"{where}: request media type {media} removed")
                        else:
                            walker.compare(content.get("schema", {}), other.get("schema", {}),
                                           REQUEST, f"{where} body")
            elif new_body is not None and new_body.get("required"):
                walker.breaks.append(f"{where}: new required request body")
            old_responses, new_responses = old_op.get("responses", {}), new_op.get("responses", {})
            walker.breaks.extend(_new_status_breaks(where, old_responses, new_responses))
            for status, response in old_responses.items():
                other = new_responses.get(status)
                if other is None:
                    if status.startswith("2"):
                        walker.breaks.append(f"{where}: response {status} removed")
                    continue
                for media, content in response.get("content", {}).items():
                    target = other.get("content", {}).get(media)
                    if target is None:
                        walker.breaks.append(f"{where}: response {status} media type {media} removed")
                    else:
                        walker.compare(content.get("schema", {}), target.get("schema", {}),
                                       RESPONSE, f"{where} -> {status}")
                for media in other.get("content", {}).keys() - response.get("content", {}).keys():
                    walker.breaks.append(f"{where}: response {status} media type {media} added")
    return list(dict.fromkeys(walker.breaks))


def compare_control(old: dict[str, Any], new: dict[str, Any]) -> list[str]:
    walker = Walker(old, new)
    for name, direction in (("ClientMessage", REQUEST), ("ServerMessage", RESPONSE)):
        walker.compare({"$ref": f"#/$defs/{name}"}, {"$ref": f"#/$defs/{name}"}, direction, name)
    return list(dict.fromkeys(walker.breaks))


def schema_version(kind: str, document: dict[str, Any]) -> str:
    if kind == "openapi":
        return document.get("info", {}).get("version", "")
    return document.get("x-manyforge-schema-version", "")


def version_moved_forward(old: str, new: str) -> bool:
    """A version is ``<name>.vN``; it moved forward when the name is the same
    and N is larger."""
    before, after = re.fullmatch(r"(.+)\.v(\d+)", old), re.fullmatch(r"(.+)\.v(\d+)", new)
    if before is None or after is None:
        return False
    return before[1] == after[1] and int(after[2]) > int(before[2])


def _git(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(["git", *args], cwd=ROOT, text=True, capture_output=True, check=False)


def _show(base: str, path: str) -> str | None:
    """The file at the base revision; None when the base has no such file."""
    if _git("ls-tree", "--name-only", base, "--", path).stdout.strip() == "":
        return None
    shown = _git("show", f"{base}:{path}")
    if shown.returncode != 0:
        raise ContractError(f"cannot read {path} at {base}: {shown.stderr.strip()}")
    return shown.stdout


def api_change_entries(changelog: str) -> set[str]:
    """The bullets under every heading that names "API changes"."""
    entries: set[str] = set()
    inside = False
    for line in changelog.splitlines():
        if line.startswith("#"):
            inside = "api changes" in line.lower()
        elif inside and re.match(r"\s*[-*] \S", line):
            entries.add(line.strip())
    return entries


def changelog_has_new_api_entry(base: str) -> bool:
    old = _show(base, "CHANGELOG.md") or ""
    new = (ROOT / "CHANGELOG.md").read_text(encoding="utf-8")
    return bool(api_change_entries(new) - api_change_entries(old))


def check(base: str) -> int:
    if _git("rev-parse", "--verify", "--quiet", f"{base}^{{commit}}").returncode != 0:
        print(f"ERROR: base revision {base!r} does not exist here (fetch it, or give a "
              "different --base)", file=sys.stderr)
        return 2
    failed = False
    changed_version = False
    for kind, path, compare in (("openapi", OPENAPI, compare_openapi),
                                ("control", CONTROL, compare_control)):
        old_text = _show(base, path)
        if old_text is None:
            print(f"{path}: first introduced after {base}; nothing to compare")
            continue
        old = json.loads(old_text)
        new = json.loads((ROOT / path).read_text(encoding="utf-8"))
        breaks = compare(old, new)
        old_version, new_version = schema_version(kind, old), schema_version(kind, new)
        bumped = new_version != old_version
        if bumped and not version_moved_forward(old_version, new_version):
            failed = True
            print(f"ERROR {path}: schema version {old_version!r} became {new_version!r}, "
                  "which is not a later version of the same contract", file=sys.stderr)
        changed_version |= bumped and bool(breaks)
        if breaks and not bumped:
            failed = True
            print(f"ERROR {path}: breaking changes without a schema version change "
                  f"({new_version}):", file=sys.stderr)
            for line in breaks[:50]:
                print(f"  - {line}", file=sys.stderr)
            if len(breaks) > 50:
                print(f"  ... and {len(breaks) - 50} more", file=sys.stderr)
        elif breaks:
            print(f"{path}: {len(breaks)} breaking change(s), version {old_version} -> {new_version}")
        else:
            print(f"{path}: no breaking change")
    if changed_version and not changelog_has_new_api_entry(base):
        failed = True
        print('ERROR: a breaking client-contract change needs a new entry under an "API changes" '
              "heading in CHANGELOG.md", file=sys.stderr)
    if failed:
        print("See docs/reference/CLIENT_CONTRACT.md.", file=sys.stderr)
    return 1 if failed else 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    parser.add_argument("--base", required=True, help="the revision to compare with (a git ref)")
    try:
        return check(parser.parse_args(argv).base)
    except ContractError as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
