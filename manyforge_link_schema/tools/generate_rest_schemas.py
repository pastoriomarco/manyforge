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


def arm_rules(view: View, members, definitions) -> list:
    """json_discriminator (common.fbs): a member whose value is one of a union's
    arms, chosen by the sibling member `disc`. `anyOf` over the arms alone
    would let any arm's shape through for any code; each rule pins the member
    to the arm whose `json` lists the sibling's value (an arm may list several,
    space-separated), and the arm with json "" takes every other value (none:
    every other value is refused). A null member is left to its parent. This
    is the choice the encoders and the Python runtime make. One definition per
    (union, member, discriminator), shared by every shape that has it."""
    refs = []
    for field in members:
        alias = view.aliases.get(field.ty.name) if field.disc and field.ty.k == "ref" else None
        if alias is None or alias.arm_json is None or alias.kinds is not None:
            continue
        name = PREFIX + f"{field.ty.name}_{field.json}_by_{field.disc}"
        refs.append({"$ref": "#/definitions/" + name})
        if name in definitions:
            continue
        rules = []
        arms = list(zip(alias.arm_json, alias.options, strict=True))
        # A null member carries no arm (the Python runtime skips it): the parent's
        # own presence rule alone decides it.
        present = {field.json: {"not": {"type": "null"}}}
        listed = []
        for names, option in arms:
            if not names:
                continue
            values = names.split()
            listed += values
            rules.append({"if": {"properties": {field.disc: {"enum": values}, **present},
                                 "required": [field.disc]},
                          "then": {"properties": {field.json: member_type(option)}}})
        # Any other (or no) tag: the arm with json "" takes it, else the value is
        # refused, as the Python runtime and the encoders do.
        fallback = [option for names, option in arms if not names]
        tagged = {"properties": {field.disc: {"enum": listed}}, "required": [field.disc]}
        null = {"properties": {field.json: {"type": "null"}}, "required": [field.json]}
        rules.append({"if": {"anyOf": [tagged, null]},
                      "else": {"properties": {field.json: member_type(fallback[0]) if fallback else {"not": {}}}}})
        definitions[name] = {"allOf": rules}
    return refs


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
            rules = arm_rules(view, shape.members, definitions)
            if rules:
                body["allOf"] = rules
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
