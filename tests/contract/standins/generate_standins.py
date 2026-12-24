#!/usr/bin/env python3
"""Generate the link stand-ins' tables from the link schemas (C7, C13; OD-470 (ab)).

    python3 tests/contract/standins/generate_standins.py --output <header>

Run at build time (tests/contract/CMakeLists.txt; OD-470 (bb): generated code
is produced at build time, the repository keeps the schemas and generators).
A stand-in replaces a real peer of a link in a test. Its message shapes, its
bounds, its file identifier and schema version, and which answer a request
may get, come from manyforge_link_schema/schema/*.fbs only, through the same
schema reader the link generator uses (manyforge_link_schema/tools/fbs_model.py):

- every interface root (`<Root>Root`): its root table and input view, its
  message union, file identifier, schema version and where it travels (in
  the Hello, in a first `schema_version` field, or not at all), and the
  largest message of either side with its encoder offset stack;
- per engine link (L1, L2, L3): the frame's members, both sides' byte bounds,
  the receiver's role, and one row per request union value naming the
  accepted and result union values it may get (the value of the same name; a
  `*_query` form shares its plain form's, as the catalog says,
  link_catalog.generated.hpp `FindL1Row`);
- per one-request-per-connection pair (ONE_SHOT): the request and reply
  roots and one row per request kind the schema pairs by name with a reply
  kind (the same name, a `*_query` form's plain form, or `<name>_ack`);
- per Hello-framed request link (HELLO_REQUEST: P1, persistent, and M1, one
  request per connection, with the same frames): one row per command naming
  the answer its `reply` attribute gives it.

Every link root (a root with a byte bound) is an engine link, one side of a
ONE_SHOT pair, or a stream that opens with a Hello; a new one that is none of
them stops the generator (the pairing of one-shot roots is the transport's, not written in
the schema). The C++ stand-ins are link_standin.hpp; the Python ones
(link_view_standin.py) read the same tables through `interfaces()`.
"""

from __future__ import annotations

import argparse
import sys
from dataclasses import dataclass
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPOSITORY = HERE.parents[2]
SCHEMA_TOOLS = REPOSITORY / "manyforge_link_schema" / "tools"
sys.dont_write_bytecode = True  # nothing written into the schema package
sys.path.insert(0, str(SCHEMA_TOOLS))

from fbs_model import Schema, load, replies  # noqa: E402
from generate_link_schema import member, schema_files  # noqa: E402

HEADER = ("// Generated at build time by tests/contract/standins/generate_standins.py\n"
          "// from manyforge_link_schema/schema/*.fbs. Do not edit.\n")

# Each engine link: (name, frame root, receiver role). Only the role is not in
# the schema (common.fbs `Role`, one value per peer).
ENGINE_LINKS = (
    ("L1", "L1Frame", "execution_host"),
    ("L2", "L2Frame", "manager"),
    ("L3", "L3Frame", "model_receiver"),
)
# One request and one reply per connection: (name, request root, reply root).
ONE_SHOT = (
    ("ExecutionSocket", "ExecutionCommand", "ExecutionReply"),
    # P3: one root both ways, a probe or heartbeat and its `_ack`.
    ("P3", "P3Frame", "P3Frame"),
    ("ManagerCommand", "ManagerCommandRequest", "ManagerCommandReply"),
    ("ManagerHistory", "ManagerHistoryRequest", "ManagerHistoryReply"),
)
# A Hello each way, then request frames and their reply frames in request order
# (name, request root, reply root): P1 program-command.sock, one persistent
# connection (OD-470 (aw) N8), and M1 manager-run.sock, one request per
# connection with the same frames (p1.fbs: M1 reuses both roots).
HELLO_REQUEST = (
    ("P1", "P1Request", "P1Reply"),
)


@dataclass(frozen=True)
class Interface:
    """One interface root as the stand-ins see it."""
    file: str
    root: str
    identifier: str
    union_field: str
    union: str
    arms: tuple[str, ...]
    version_field: bool
    hello: bool
    # The `hello` arm's table: Hello (common.fbs) on most streams; the urgent
    # links (urgent_control.fbs, OD-541) open with their own UrgentHello.
    hello_table: str | None
    bounds: tuple[str, ...]  # "Request", "Answer": the catalog bounds it has


def interfaces(schema: Schema) -> dict[str, Interface]:
    """Every link root: a root with a byte bound (C3). A root without one is a
    document, not a message on a link, and has no stand-in."""
    out = {}
    for file, (root, identifier) in sorted(schema.roots.items()):
        table = schema.tables[root]
        bounds = tuple(side for side, attr in (("Request", "request_bytes"), ("Answer", "answer_bytes"))
                       if attr in table.attrs)
        if not bounds:
            continue
        unions = [f for f in table.fields if schema.kind(f.type) == "union"]
        if len(unions) != 1:
            raise SystemExit(f"{root}: a root has one message union, not {len(unions)}")
        (union_field,) = unions
        values = schema.enums[union_field.type].values[1:]
        arms = tuple(v.name for v in values)
        hello_table = next((v.table for v in values if v.name == "hello"), None)
        out[root] = Interface(file, root, identifier, union_field.name, union_field.type, arms,
                              any(f.name == "schema_version" for f in table.fields), hello_table is not None,
                              hello_table, bounds)
    paired = {r for _, q, p in ONE_SHOT for r in (q, p)}
    engine = {root for _, root, _ in ENGINE_LINKS}
    for root, interface in out.items():
        if root not in paired | engine and not interface.hello:
            raise SystemExit(f"{root}: neither an engine link, a ONE_SHOT pair nor a Hello stream; "
                             "name its transport in generate_standins.py")
    for name, *roots in ONE_SHOT + HELLO_REQUEST:
        for root in roots:
            if root not in out:
                raise SystemExit(f"{name}: no interface root {root}")
    return out


def answer_name(request: str, answers: tuple[str, ...] | list[str], same_root: bool = False) -> str | None:
    """The answer value of a request: the same name (not on a root that
    carries both), a `*_query` form's plain form, or `<name>_ack`."""
    candidates = ([] if same_root else [request])
    if request.endswith("_query"):
        candidates.append(request.removesuffix("_query"))
    candidates.append(request + "_ack")
    return next((c for c in candidates if c in answers), None)


def union_values(schema: Schema, name: str) -> list[str]:
    return [v.name for v in schema.enums[name].values[1:]]


def message_members(schema: Schema, root: str) -> dict[str, str]:
    """The root's message union: member name -> table."""
    (message,) = [f for f in schema.tables[root].fields if schema.kind(f.type) == "union"]
    return {v.name: v.table for v in schema.enums[message.type].values[1:]}


def union_of(schema: Schema, table: str, field: str) -> str | None:
    for f in schema.tables[table].fields:
        if f.name == field:
            return f.type
    return None


def catalog_max(root: str, interface: Interface, what: str) -> str:
    names = [f"catalog::k{root}{side}{what}" for side in interface.bounds]
    return names[0] if len(names) == 1 else f"std::max({names[0]}, {names[1]})"


def root_struct(i: Interface) -> list[str]:
    field = member(i.union_field)
    out = [f"/// {i.root} ({i.file}): every interface root's shape, identity and bounds.",
           f"struct {i.root}Root {{",
           f"  using Root = link::{i.root};",
           f"  using RootIn = link::{i.root}In;",
           f"  using Kind = link::{i.union};",
           f"  static constexpr const char *kIdentifier = \"{i.identifier}\";",
           f"  static constexpr std::uint32_t kSchemaVersion = catalog::k{i.root}SchemaVersion;",
           "  /// The largest message either side sends, and its encoder offset stack.",
           f"  static constexpr std::size_t kBytes = {catalog_max(i.root, i, 'Bytes')};",
           f"  static constexpr std::size_t kOffsets = {catalog_max(i.root, i, 'Offsets')};",
           f"  static constexpr bool kReservedUpFront = catalog::k{i.root}ReservedUpFront;",
           "  /// Where the schema version travels: the Hello, the first field, or nowhere.",
           f"  static constexpr bool kVersionInHello = {'true' if i.hello else 'false'};",
           f"  static constexpr bool kVersionField = {'true' if i.version_field else 'false'};",
           f"  static Kind KindOf(const Root &r) {{ return r.{i.union_field}_type(); }}",
           f"  static Kind KindOf(const RootIn &in) {{ return in.{field}.type; }}"]
    if i.hello:
        out += ["  static constexpr Kind kHelloKind = Kind::hello;",
                f"  using Hello = link::{i.hello_table};",
                f"  static const Hello *AsHello(const Root &r) {{ return r.{i.union_field}_as_hello(); }}"]
    if i.version_field:
        out.append("  static std::uint32_t VersionOf(const Root &r) { return r.schema_version(); }")
    return out + ["};", ""]


def engine_link(schema: Schema, name: str, root: str, role: str) -> list[str]:
    members = message_members(schema, root)
    (message_field,) = [f for f in schema.tables[root].fields if schema.kind(f.type) == "union"]
    message = message_field.type
    request_frame = members["request"]
    result_frame = members["result"]
    accepted_frame = members.get("accepted")
    fact_frame = members.get("fact")
    request = union_of(schema, request_frame, "body")
    element = next(f.type for f in schema.tables[request_frame].fields if f.name == "element")
    result = union_of(schema, result_frame, "value")
    accepted = union_of(schema, accepted_frame, "value") if accepted_frame else None
    fact = union_of(schema, fact_frame, "fact") if fact_frame else None
    results = union_values(schema, result)
    accepteds = union_values(schema, accepted) if accepted else []
    rows = []
    for value in union_values(schema, request):
        a = answer_name(value, accepteds)
        r = answer_name(value, results)
        if r is None:
            raise SystemExit(f"{name}: request {value} has no result union value")
        rows.append(f"      {{link::{request}::{value}, "
                    f"{f'link::{accepted}::{a}' if a else 'std::nullopt'}, "
                    f"link::{result}::{r}}},")
    out = [f"/// {name}: {root} (file identifier and schema version from the schema).",
           f"struct {name} : {root}Root {{",
           f"  using Message = link::{message};",
           f"  using Request = link::{request};",
           f"  using Result = link::{result};",
           f"  using RequestFrame = link::{request_frame};",
           f"  using RequestFrameIn = link::{request_frame}In;",
           f"  using ResultFrame = link::{result_frame};",
           f"  using ResultFrameIn = link::{result_frame}In;",
           f"  using ElementIn = link::{element}In;"]
    if accepted:
        out += [f"  using Accepted = link::{accepted};",
                f"  using AcceptedFrame = link::{accepted_frame};",
                f"  using AcceptedFrameIn = link::{accepted_frame}In;"]
    if fact:
        out += [f"  using Fact = link::{fact};",
                f"  using FactFrame = link::{fact_frame};",
                f"  using FactFrameIn = link::{fact_frame}In;"]
    out += [f"  static constexpr std::size_t kEngineBytes = catalog::k{root}RequestBytes;",
            f"  static constexpr std::size_t kEngineOffsets = catalog::k{root}RequestOffsets;",
            f"  static constexpr std::size_t kReceiverBytes = catalog::k{root}AnswerBytes;",
            f"  static constexpr std::size_t kReceiverOffsets = catalog::k{root}AnswerOffsets;",
            f"  static constexpr link::Role kReceiverRole = link::Role::{role};"]
    for kind in ("hello", "request", "accepted", "result", "fact", "error"):
        if kind in members:
            out.append(f"  static constexpr Message k{kind.capitalize()} = Message::{kind};")
    out += ["  struct Row {",
            "    Request request;",
            "    /// The accepted value it may get first (none: it gets no `accepted`).",
            f"    std::optional<{'link::' + accepted if accepted else 'Request'}> accepted;",
            "    /// The result value of its one end (besides a refusal).",
            "    Result result;",
            "  };",
            f"  static constexpr std::array<Row, {len(rows)}U> kRows{{{{",
            *rows,
            "  }};",
            "  static const RequestFrame *AsRequest(const Root &f) { return f.message_as_request(); }",
            "  static const ResultFrame *AsResult(const Root &f) { return f.message_as_result(); }",
            "  static const link::ErrorFrame *AsError(const Root &f) { return f.message_as_error(); }"]
    if accepted:
        out.append("  static const AcceptedFrame *AsAccepted(const Root &f) { return f.message_as_accepted(); }")
    if fact:
        out.append("  static const FactFrame *AsFact(const Root &f) { return f.message_as_fact(); }")
    out += ["};", ""]
    return out


def one_shot_rows(roots: dict[str, Interface], request: str, reply: str) -> list[tuple[str, str]]:
    same = request == reply
    rows = []
    for value in roots[request].arms:
        answer = answer_name(value, roots[reply].arms, same_root=same)
        if answer is not None:
            rows.append((value, answer))
    return rows


def one_shot(roots: dict[str, Interface], name: str, request: str, reply: str) -> list[str]:
    rows = one_shot_rows(roots, request, reply)
    q, p = roots[request], roots[reply]
    return [f"/// {name}: one {request} and its one {reply} per connection.",
            f"struct {name} {{",
            f"  using Request = {request}Root;",
            f"  using Reply = {reply}Root;",
            "  /// The reply kind the schema pairs by name with a request kind (a",
            "  /// request kind with no row may get any reply kind; a refusal has none).",
            "  struct Row {",
            "    Request::Kind request;",
            "    Reply::Kind reply;",
            "  };",
            f"  static constexpr std::array<Row, {len(rows)}U> kRows{{{{",
            *[f"      {{link::{q.union}::{a}, link::{p.union}::{b}}}," for a, b in rows],
            "  }};",
            "};",
            ""]


def hello_request(schema: Schema, name: str, request: str, reply: str) -> list[str]:
    """The command of each request frame and the answers its reply may carry,
    as the schema reader pairs them (fbs_model.replies: the union's `reply`
    per value, against its `reply_union`)."""
    command = union_of(schema, message_members(schema, request)["request"], "request")
    answer, answers = replies(schema)[command]
    rows = [(c, a) for c, names in answers.items() for a in names]
    return [f"/// {name}: a Hello each way, then {request} requests and their {reply} replies.",
            f"struct {name} {{",
            f"  using Request = {request}Root;",
            f"  using Reply = {reply}Root;",
            f"  using Command = link::{command};",
            f"  using Answer = link::{answer};",
            "  /// Each answer the schema gives a command (a refusal has none).",
            "  struct Row {",
            "    Command command;",
            "    Answer answer;",
            "  };",
            f"  static constexpr std::array<Row, {len(rows)}U> kRows{{{{",
            *[f"      {{link::{command}::{c}, link::{answer}::{a}}}," for c, a in rows],
            "  }};",
            "};",
            ""]


def generate() -> str:
    schema = load(schema_files())
    roots = interfaces(schema)
    out = [HEADER, "#pragma once\n",
           "// The link stand-ins' tables (link_standin.hpp): shapes, bounds and the",
           "// answers each request may get, from the link schemas only.\n",
           *sorted({f'#include "manyforge_link_schema/{Path(i.file).stem}_encode.generated.hpp"'
                    for i in roots.values()}),
           '#include "manyforge_link_schema/link_catalog.generated.hpp"\n',
           "#include <algorithm>", "#include <array>", "#include <cstddef>", "#include <cstdint>",
           "#include <optional>\n",
           "namespace manyforge::contract::links {\n",
           "namespace link = ::manyforge::link;",
           "namespace catalog = ::manyforge::link::catalog;\n"]
    for interface in roots.values():
        out += root_struct(interface)
    for name, root, role in ENGINE_LINKS:
        out += engine_link(schema, name, root, role)
    for name, request, reply in ONE_SHOT:
        out += one_shot(roots, name, request, reply)
    for name, request, reply in HELLO_REQUEST:
        out += hello_request(schema, name, request, reply)
    out += ["}  // namespace manyforge::contract::links", ""]
    return "\n".join(out)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    text = generate()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(text, encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
