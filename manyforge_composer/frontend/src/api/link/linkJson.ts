/**
 * The link schemas' canonical-JSON view of a FlatBuffers table, in the
 * browser: the TypeScript port of the production writer
 * manyforge_link_schema/src/schema_json.cpp (ToJsonAt), driven by the same
 * generated field descriptors (OD-470 (bb), (br); C7). A table read here is
 * today's JSON member for member (common.fbs "Mapping to today's canonical
 * JSON"), so the browser's existing parsers read the relayed Program status
 * unchanged.
 *
 * Kinds, presences and flags are the numeric values of schema_json.hpp's
 * FieldKind, Presence and FieldFlag.
 */

import type { ByteBuffer } from 'flatbuffers';
import type { JsonValue } from '../../types/api';
import { LINK_ENUMS, LINK_TABLES } from '../../generated/fbs/link_descriptors.generated';

export type JsonObject = { [key: string]: JsonValue };

interface FieldDesc {
  json: string;
  kind: number;
  ref: number;
  voffset: number;
  presence: number;
  defaultValue: number;
  tag: string;
  flags: number;
  discriminator: string;
  spread: string;
  spreadKey: string;
  spreadMember: string;
}
interface TableDesc {
  name: string;
  fields: readonly FieldDesc[];
  tuple: boolean;
  bare: boolean;
}
interface EnumValueDesc { json: string; value: number; table: number }
interface EnumDesc { name: string; underlying: number; values: readonly EnumValueDesc[] }

const TABLES: readonly TableDesc[] = LINK_TABLES;
const ENUMS: readonly EnumDesc[] = LINK_ENUMS;

// schema_json.hpp FieldKind.
const BOOL = 0, I8 = 1, U8 = 2, I16 = 3, U16 = 4, I32 = 5, U32 = 6, I64 = 7, U64 = 8,
  F32 = 9, F64 = 10, STRING = 11, TABLE = 12, ENUM = 13, UNION = 14;
// Presence.
const REQUIRED = 0, NULLABLE = 1, OMITTABLE = 2, ABSENT_OR_NULL = 3;
// FieldFlag. kLeanCut (128) only shapes the C++ JSON reader; the writer
// ignores it, as here.
const INLINE = 1, MAP = 2, OPTIONAL_SCALAR = 4, VECTOR = 8, BARE = 16, JSON_TEXT = 32,
  OUTER_TAG = 64;
const SCALAR_BYTES: Record<number, number> = {
  [BOOL]: 1, [I8]: 1, [U8]: 1, [I16]: 2, [U16]: 2, [I32]: 4, [U32]: 4,
  [I64]: 8, [U64]: 8, [F32]: 4, [F64]: 8,
};
const SAFE_INTEGER = 9007199254740991n;

/** error_details.fbs ProblemKind: the typed reason of a refusal (as C++ SchemaJsonError::kind). */
export type ProblemKindName = 'missing' | 'wrong_type' | 'invalid_value' | 'unsupported' | 'unknown_reference' | 'unavailable';

/**
 * A table or value the schema cannot write (schema_json SchemaJsonError, OD-491,
 * C19): the typed reason and where it happened (`table`, `member`; '' when the
 * refusal has none). It carries no text.
 */
export class LinkJsonError extends Error {
  readonly problem: ProblemKindName;
  readonly table: string;
  readonly member: string;

  constructor(problem: ProblemKindName, table: string, member: string) {
    super(`${problem} at ${table}.${member}`);
    this.problem = problem;
    this.table = table;
    this.member = member;
  }
}

function fail(problem: ProblemKindName, table = '', member = ''): never {
  throw new LinkJsonError(problem, table, member);
}

/** Sets a member as an own property (a key such as `__proto__` stays data). */
function put(object: JsonObject, key: string, value: JsonValue): void {
  Object.defineProperty(object, key, { value, enumerable: true, writable: true, configurable: true });
}

function putAll(target: JsonObject, source: JsonValue): void {
  if (source === null || typeof source !== 'object' || Array.isArray(source)) fail('wrong_type');
  for (const [key, value] of Object.entries(source)) put(target, key, value);
}

function firstMember(value: JsonValue): JsonValue {
  if (value === null || typeof value !== 'object' || Array.isArray(value)) fail('wrong_type');
  const values = Object.values(value);
  return values.length === 0 ? fail('missing') : values[0]!;
}

/** An integer as JSON: a number up to 2^53 - 1, decimal text beyond. */
function integerJson(value: number | bigint): JsonValue {
  if (typeof value === 'number') return value;
  return value > SAFE_INTEGER || value < -SAFE_INTEGER ? value.toString() : Number(value);
}

function storageKind(f: FieldDesc): number {
  return f.kind === ENUM ? ENUMS[f.ref]!.underlying : f.kind;
}

function isScalarKind(kind: number): boolean {
  return kind !== STRING && kind !== TABLE && kind !== UNION;
}

function readRaw(bb: ByteBuffer, at: number, kind: number): number | bigint {
  switch (kind) {
    case BOOL: case U8: return bb.readUint8(at);
    case I8: return bb.readInt8(at);
    case I16: return bb.readInt16(at);
    case U16: return bb.readUint16(at);
    case I32: return bb.readInt32(at);
    case U32: return bb.readUint32(at);
    case I64: return bb.readInt64(at);
    case U64: return bb.readUint64(at);
    case F32: return bb.readFloat32(at);
    case F64: return bb.readFloat64(at);
    default: return fail('unsupported');
  }
}

function scalarJson(f: FieldDesc, raw: number | bigint): JsonValue {
  if (f.kind === ENUM) {
    const e = ENUMS[f.ref]!;
    const found = e.values.find((v) => v.value === Number(raw));
    return found === undefined ? fail('invalid_value', '', f.json) : found.json;
  }
  switch (storageKind(f)) {
    case BOOL: return Number(raw) !== 0;
    case F32: case F64: return Number(raw);
    default: return integerJson(raw);
  }
}

/** A scalar field; undefined when an optional scalar is absent. */
function readScalar(bb: ByteBuffer, pos: number, f: FieldDesc): JsonValue | undefined {
  const offset = bb.__offset(pos, f.voffset);
  if (offset === 0) return (f.flags & OPTIONAL_SCALAR) !== 0 ? undefined : scalarJson(f, f.defaultValue);
  return scalarJson(f, readRaw(bb, pos + offset, storageKind(f)));
}

/** A present vector field's element positions (offset-sized elements). */
function elements(bb: ByteBuffer, pos: number, voffset: number): number[] {
  const offset = bb.__offset(pos, voffset);
  if (offset === 0) return [];
  const start = bb.__vector(pos + offset);
  const length = bb.__vector_len(pos + offset);
  return Array.from({ length }, (_, i) => start + i * 4);
}

function unionType(bb: ByteBuffer, pos: number, f: FieldDesc): number {
  const offset = bb.__offset(pos, f.voffset - 2);
  return offset === 0 ? 0 : bb.readUint8(pos + offset);
}

let memberTable = -1;

/** The schema's `Value` (any JSON). */
function readAny(bb: ByteBuffer, pos: number, table: number): JsonValue {
  const fields = TABLES[table]!.fields;
  const at = (i: number) => bb.__offset(pos, fields[i]!.voffset);
  const kind = at(0) === 0 ? 0 : bb.readUint8(pos + at(0));
  switch (kind) {
    case 0: return null;
    case 1: return at(1) === 0 ? false : bb.readUint8(pos + at(1)) !== 0;
    case 2: return at(2) === 0 ? 0 : bb.readFloat64(pos + at(2));
    case 3: return at(3) === 0 ? '' : bb.__string(pos + at(3)) as string;
    case 4: return elements(bb, pos, fields[4]!.voffset).map((e) => readAny(bb, bb.__indirect(e), table));
    default: {
      if (memberTable < 0) memberTable = tableIndex('Member');
      const member = TABLES[memberTable]!.fields;
      const out: JsonObject = {};
      for (const e of elements(bb, pos, fields[5]!.voffset)) {
        const m = bb.__indirect(e);
        const name = bb.__string(m + bb.__offset(m, member[0]!.voffset)) as string;
        put(out, name, readAny(bb, bb.__indirect(m + bb.__offset(m, member[1]!.voffset)), table));
      }
      return out;
    }
  }
}

function elementJson(bb: ByteBuffer, f: FieldDesc, item: number): JsonValue {
  const t = TABLES[f.ref]!;
  if (t.name === 'Value') return readAny(bb, item, f.ref);
  if (t.bare) return firstMember(toJsonAt(bb, item, f.ref));
  if (!t.tuple) return toJsonAt(bb, item, f.ref);
  const object = toJsonAt(bb, item, f.ref);
  return t.fields.map((field) => object[field.json] ?? null);
}

function unionJson(bb: ByteBuffer, f: FieldDesc, type: number, value: number, tagged: boolean): JsonValue {
  const u = ENUMS[f.ref]!;
  for (let i = 1; i < u.values.length; i += 1) {
    const arm = u.values[i]!;
    if (arm.value !== type) continue;
    const json = toJsonAt(bb, value, arm.table);
    const armTable = TABLES[arm.table]!;
    if ((f.flags & BARE) !== 0) return armTable.fields.length === 1 ? firstMember(json) : json;
    if (armTable.bare) return firstMember(json);
    if (!tagged) return json;
    put(json, f.tag, arm.json);
    return json;
  }
  return fail('invalid_value', '', f.json);
}

/** A present reference field's JSON. */
function readReference(bb: ByteBuffer, pos: number, f: FieldDesc): JsonValue {
  const offset = bb.__offset(pos, f.voffset);
  if ((f.flags & VECTOR) !== 0) {
    if ((f.flags & MAP) !== 0) {
      const entry = TABLES[f.ref]!.fields;
      const out: JsonObject = {};
      for (const e of elements(bb, pos, f.voffset)) {
        const row = toJsonAt(bb, bb.__indirect(e), f.ref);
        put(out, row[entry[0]!.json] as string, row[entry[1]!.json] ?? null);
      }
      return out;
    }
    switch (f.kind) {
      case STRING: return elements(bb, pos, f.voffset).map((e) => bb.__string(e) as string);
      case TABLE: return elements(bb, pos, f.voffset).map((e) => elementJson(bb, f, bb.__indirect(e)));
      case UNION: {
        const typesOffset = bb.__offset(pos, f.voffset - 2);
        const types = bb.__vector(pos + typesOffset);
        return elements(bb, pos, f.voffset).map((e, i) => (
          unionJson(bb, f, bb.readUint8(types + i), bb.__indirect(e), true)));
      }
      default: break;
    }
    const kind = storageKind(f);
    const size = SCALAR_BYTES[kind] ?? fail('unsupported', '', f.json);
    const start = bb.__vector(pos + offset);
    const length = bb.__vector_len(pos + offset);
    return Array.from({ length }, (_, i) => scalarJson(f, readRaw(bb, start + i * size, kind)));
  }
  switch (f.kind) {
    case STRING: {
      const text = bb.__string(pos + offset) as string;
      return (f.flags & JSON_TEXT) !== 0 ? JSON.parse(text) as JsonValue : text;
    }
    case TABLE: return elementJson(bb, f, bb.__indirect(pos + offset));
    case UNION: return unionJson(bb, f, unionType(bb, pos, f), bb.__indirect(pos + offset), f.tag !== '');
    default: return fail('unsupported', '', f.json);
  }
}

/** `value` at path[i..] with `fields`' members written into the target
 * elements (json_spread). */
function spreadInto(value: JsonValue, path: string[], i: number, f: FieldDesc, fields: JsonObject): JsonValue {
  const give = (key: string, element: JsonValue): JsonValue => {
    if (!Object.hasOwn(fields, key) || element === null || typeof element !== 'object' || Array.isArray(element)) {
      return element;
    }
    const out: JsonObject = { ...element };
    put(out, f.spreadMember, fields[key]!);
    return out;
  };
  if (i === path.length) {
    if (f.spreadKey !== '') {
      if (!Array.isArray(value)) fail('wrong_type', '', f.json);
      return value.map((element) => {
        const key = element !== null && typeof element === 'object' && !Array.isArray(element)
          ? element[f.spreadKey] : undefined;
        return typeof key === 'string' ? give(key, element) : element;
      });
    }
    if (value === null || typeof value !== 'object' || Array.isArray(value)) fail('wrong_type', '', f.json);
    const out: JsonObject = {};
    for (const [key, member] of Object.entries(value)) put(out, key, give(key, member));
    return out;
  }
  if (value === null || typeof value !== 'object' || Array.isArray(value)) fail('missing', '', f.json);
  const out: JsonObject = {};
  for (const [key, member] of Object.entries(value)) {
    put(out, key, key === path[i] ? spreadInto(member, path, i + 1, f, fields) : member);
  }
  return out;
}

function toJsonAt(bb: ByteBuffer, pos: number, table: number): JsonObject {
  const t = TABLES[table]!;
  if (t.name === 'Value') return readAny(bb, pos, table) as JsonObject;
  let out: JsonObject = {};
  const spreads: [FieldDesc, JsonValue][] = [];
  for (const f of t.fields) {
    if ((f.flags & VECTOR) === 0 && isScalarKind(f.kind)) {
      const value = readScalar(bb, pos, f);
      if (value !== undefined) put(out, f.json, value);
      else if (f.presence !== OMITTABLE && f.presence !== ABSENT_OR_NULL) put(out, f.json, null);
      continue;
    }
    if (bb.__offset(pos, f.voffset) === 0) {
      if (f.presence === NULLABLE && (f.flags & INLINE) === 0) put(out, f.json, null);
      else if (f.presence === REQUIRED) fail('missing', t.name, f.json);
      continue;
    }
    const value = readReference(bb, pos, f);
    if ((f.flags & INLINE) !== 0) {
      putAll(out, value);
      continue;
    }
    if (f.spread !== '') {
      spreads.push([f, value]);
      continue;
    }
    put(out, f.json, value);
    if ((f.flags & OUTER_TAG) !== 0) {
      const type = unionType(bb, pos, f);
      const arm = ENUMS[f.ref]!.values.find((v, k) => k > 0 && v.value === type);
      if (arm !== undefined) put(out, f.discriminator, arm.json);
    }
  }
  for (const [f, value] of spreads) out = spreadInto(out, f.spread.split('.'), 0, f, value as JsonObject) as JsonObject;
  return out;
}

const tableIndexes = new Map<string, number>();

function tableIndex(name: string): number {
  if (tableIndexes.size === 0) TABLES.forEach((t, i) => tableIndexes.set(t.name, i));
  return tableIndexes.get(name) ?? fail('unknown_reference', name);
}

/** One table, read at `pos` of `bb` (a generated reader's `bb`/`bb_pos`), as today's JSON. */
export function tableJson(bb: ByteBuffer, pos: number, name: string): JsonObject {
  return toJsonAt(bb, pos, tableIndex(name));
}
