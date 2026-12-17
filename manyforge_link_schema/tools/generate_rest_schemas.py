"""Generate the REST and MCP JSON schemas from the link's canonical JSON view."""

from __future__ import annotations

import argparse
import json
from pathlib import Path

from generate_link_bindings import OMITTED, SCHEMA_DIR, Ty, View, load

PREFIX = "manyforge_link_"
OUTPUT = SCHEMA_DIR.parents[1] / "manyforge_headless_api/rest_schemas.json"


def nullable(schema):
    return {"anyOf": [schema, {"type": "null"}]}


def member_type(ty: Ty):
    if ty.k == "any":
        return {}
    if ty.k in ("enum", "ref"):
        return {"$ref": "#/definitions/" + PREFIX + ty.name}
    if ty.k == "map":
        value = member_type(ty.of)
        result = {"type": "object", "additionalProperties": nullable(value) if ty.null_values else value}
        if ty.name:
            result["propertyNames"] = member_type(Ty("enum", name=ty.name))
        if ty.cap is not None:
            result["maxProperties"] = ty.cap
        return result
    if ty.k == "list":
        result = {"type": "array", "items": member_type(ty.of)}
        if ty.cap is not None:
            result["maxItems"] = ty.cap
        return result
    if ty.k == "int":
        bits = int(ty.code[1:])
        signed = ty.code.startswith("i")
        return {"type": "integer", "minimum": -(1 << (bits - 1)) if signed else 0,
                "maximum": (1 << (bits - int(signed))) - 1}
    return {"type": {"str": "string", "bool": "boolean", "num": "number"}[ty.k]}


def canonical_definitions(view: View):
    definitions = {}
    for name, (_, values) in view.enums.items():
        definitions[PREFIX + name] = {"type": "string", "enum": values}
    for name, shape in view.shapes.items():
        props = {key: {"const": value} for key, value in shape.tags}
        required = list(props)
        for field in shape.members:
            schema = member_type(field.ty)
            if field.presence in ("nullable", "absent_or_null"):
                schema = nullable(schema)
            if field.description:
                schema["description"] = field.description
            props[field.json] = schema
            if field.presence not in OMITTED:
                required.append(field.json)
        if shape.tuple_:
            body = {"type": "array", "prefixItems": list(props.values()),
                    "minItems": len(props), "maxItems": len(props)}
        else:
            body = {"type": "object", "properties": props, "required": required,
                    "additionalProperties": False}
        definitions[PREFIX + name] = body
    for name, alias in view.aliases.items():
        options = [member_type(option) for option in alias.options]
        definitions[PREFIX + name] = options[0] if len(options) == 1 else {"anyOf": options}
    for name in view.enums.keys() | view.shapes.keys() | view.aliases.keys():
        item = view.shapes.get(name) or view.aliases.get(name)
        description = view.s.descriptions.get(item.origin if item else name)
        if description:
            definitions[PREFIX + name]["description"] = description
    return {"definitions": definitions}


def render(files: list[Path]) -> str:
    view = View(load(files))
    view.build()
    return json.dumps(canonical_definitions(view), sort_keys=True, separators=(",", ":")) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    text = render(sorted(SCHEMA_DIR.glob("*.fbs")))
    if args.check:
        if not OUTPUT.exists() or OUTPUT.read_text(encoding="utf-8") != text:
            parser.error(f"{OUTPUT} needs regeneration")
    else:
        OUTPUT.write_text(text, encoding="utf-8")


if __name__ == "__main__":
    main()
