// pql-wire.ts — the part of pql that needs neither the GraphQL parser nor the
// compiler: the errors, the `variables` of a request, the values of a prepared
// query's parameters, and the frame of an answer.
//
// pql.ts (the compiler) and pql-prepared.ts (a query prepared ahead of time)
// both build on it. It imports the PSSZ codec only: a client that ships
// prepared queries links this module and pql-prepared.ts, and nothing of
// graphql-parser.ts or pql.ts. (The `Graphql*` names below are types: they
// leave no import behind.)
//
// The bytes are those of docs/pql.md.

import { PsszSchema, type IrAnyType, type IrMember, type PsszType, type PsszTypeInput } from './pssz.js';
import type { GraphqlArgument, GraphqlPos, GraphqlValue } from './graphql-parser.js';

// ── Constants (exec.rs) ─────────────────────────────────────────────────────

/** A list index in an error path (`INDEX | i`); otherwise the unit index of a field. */
const INDEX = 0x8000_0000;
/** The most bytes the values of one request take: their offsets are 16 bits. */
export const PQL_MAX_VALUE_BYTES = 0xffff;
/** A parameter table entry's flags: the variable was declared non-null. */
export const PQL_PARAM_REQUIRED = 1;
/** A parameter table entry's flags: the parameter has a default, in the heap. */
export const PQL_PARAM_DEFAULT = 2;

const U64_MASK = (1n << 64n) - 1n;
const SAFE_INTEGER = (1n << 53n) - 1n;

const OTHER_DEFINITIONS = 'the query was compiled for other definitions of the fields it uses';
const NOT_AN_ANSWER = 'the answer is not a pql response';

// ── Errors ──────────────────────────────────────────────────────────────────

/** The base of every error the pql modules throw (besides `GraphqlParseError` from `parseGraphql`). */
export class PqlError extends Error {
  constructor(message: string, options?: { cause?: unknown }) {
    super(message, options);
    this.name = 'PqlError';
  }
}

/** An answer that cannot be read. */
export class PqlAnswerError extends PqlError {
  constructor(message: string, options?: { cause?: unknown }) {
    super(message, options);
    this.name = 'PqlAnswerError';
  }
}

/** Values a prepared query cannot be sent with: one is missing, null, or not a value of its parameter's type. */
export class PqlRequestError extends PqlError {
  constructor(message: string, options?: { cause?: unknown }) {
    super(message, options);
    this.name = 'PqlRequestError';
  }
}

/** @internal */
export const describeError = (e: unknown): string => (e instanceof Error ? e.message : String(e));

/** @internal Whether two wire types are one: the same Schema IR, member for member. */
export function sameWire(a: unknown, b: unknown, depth = 0): boolean {
  if (a === b) return true;
  if (typeof a !== 'object' || typeof b !== 'object' || a === null || b === null || depth > 256) return false;
  if (Array.isArray(a) !== Array.isArray(b)) return false;
  const keys = Object.keys(a);
  if (keys.length !== Object.keys(b).length) return false;
  return keys.every(
    (key) =>
      Object.prototype.hasOwnProperty.call(b, key) &&
      sameWire((a as Record<string, unknown>)[key], (b as Record<string, unknown>)[key], depth + 1),
  );
}

// ── JSON text ───────────────────────────────────────────────────────────────

/** @internal A string as the reference writes it into JSON text. */
export function jsonString(text: string, out: string[]): void {
  let run = 0;
  out.push('"');
  for (let i = 0; i < text.length; ++i) {
    const c = text.charCodeAt(i);
    let escape: string;
    if (c === 34) escape = '\\"';
    else if (c === 92) escape = '\\\\';
    else if (c === 10) escape = '\\n';
    else if (c === 13) escape = '\\r';
    else if (c === 9) escape = '\\t';
    else if (c < 0x20) escape = `\\u${c.toString(16).padStart(4, '0')}`;
    else continue;
    out.push(text.slice(run, i), escape);
    run = i + 1;
  }
  out.push(text.slice(run), '"');
}

/** `{"errors":[{"message":...}]}`: a request that was not run. */
export function requestError(message: string): string {
  const out = ['{"errors":[{"message":'];
  jsonString(message, out);
  out.push('}]}');
  return out.join('');
}

// ── Variables ───────────────────────────────────────────────────────────────

/**
 * The `variables` of a GraphQL request: its JSON text (every number exactly
 * as written), or the parsed object (a `bigint` is an integer).
 */
export type PqlVariables = string | { readonly [name: string]: unknown } | null | undefined;

const compareCodePoints = (a: string, b: string): number => {
  const n = Math.min(a.length, b.length);
  for (let i = 0; i < n; ) {
    const x = a.codePointAt(i)!;
    const y = b.codePointAt(i)!;
    if (x !== y) return x - y;
    i += x > 0xffff ? 2 : 1;
  }
  return a.length - b.length;
};

// An object's members in ascending name order, as the Rust client has them
// (serde_json's map).
function sortedFields(fields: Map<string, GraphqlValue>): GraphqlArgument[] {
  return [...fields.keys()].sort(compareCodePoints).map((name) => ({ name, value: fields.get(name)! }));
}

// A float as serde_json writes one (the shortest text that reads back).
function floatText(n: number): string {
  const text = String(n).replace('e+', 'e');
  return /[.e]/.test(text) ? text : `${text}.0`;
}

function numberValue(token: string): GraphqlValue {
  if (/^-?[0-9]+$/.test(token) && token !== '-0') {
    const v = BigInt(token);
    if (v >= -(1n << 63n) && v <= U64_MASK) return { kind: 'Int', text: v.toString() };
  }
  const n = Number(token);
  if (!Number.isFinite(n)) throw new Error('number out of range');
  return { kind: 'Float', text: floatText(n) };
}

class VariablesReader {
  private i = 0;
  constructor(private readonly s: string) {}

  private fail(what: string): never {
    throw new Error(`${what} at offset ${this.i}`);
  }
  private space(): void {
    for (;;) {
      const c = this.s.charCodeAt(this.i);
      if (c === 32 || c === 9 || c === 10 || c === 13) ++this.i;
      else return;
    }
  }
  top(): GraphqlValue {
    const value = this.value(0);
    this.space();
    if (this.i !== this.s.length) this.fail('trailing characters');
    return value;
  }
  private literal(word: string, value: GraphqlValue): GraphqlValue {
    if (!this.s.startsWith(word, this.i)) this.fail('expected a value');
    this.i += word.length;
    return value;
  }
  private string(): string {
    const start = ++this.i;
    for (;;) {
      if (this.i >= this.s.length) this.fail('unterminated string');
      const c = this.s.charCodeAt(this.i);
      if (c === 34) break;
      if (c < 0x20) this.fail('control character in a string');
      this.i += c === 92 ? 2 : 1;
    }
    if (this.i > this.s.length) this.fail('unterminated string');
    const raw = this.s.slice(start - 1, ++this.i);
    let out: unknown;
    try {
      out = JSON.parse(raw);
    } catch {
      this.i = start;
      this.fail('invalid string');
    }
    return out as string;
  }
  private value(depth: number): GraphqlValue {
    if (depth > 127) this.fail('recursion limit exceeded');
    this.space();
    const c = this.s.charCodeAt(this.i);
    switch (c) {
      case 110:
        return this.literal('null', { kind: 'Null' });
      case 116:
        return this.literal('true', { kind: 'Boolean', value: true });
      case 102:
        return this.literal('false', { kind: 'Boolean', value: false });
      case 34:
        return { kind: 'String', value: this.string() };
      case 91: {
        ++this.i;
        const items: GraphqlValue[] = [];
        this.space();
        if (this.s.charCodeAt(this.i) === 93) ++this.i;
        else
          for (;;) {
            items.push(this.value(depth + 1));
            this.space();
            const d = this.s.charCodeAt(this.i++);
            if (d === 93) break;
            if (d !== 44) this.fail('expected , or ]');
          }
        return { kind: 'List', items };
      }
      case 123: {
        ++this.i;
        const fields = new Map<string, GraphqlValue>();
        this.space();
        if (this.s.charCodeAt(this.i) === 125) ++this.i;
        else
          for (;;) {
            this.space();
            if (this.s.charCodeAt(this.i) !== 34) this.fail('expected a member name');
            const name = this.string();
            this.space();
            if (this.s.charCodeAt(this.i++) !== 58) this.fail('expected :');
            fields.set(name, this.value(depth + 1));
            this.space();
            const d = this.s.charCodeAt(this.i++);
            if (d === 125) break;
            if (d !== 44) this.fail('expected , or }');
          }
        return { kind: 'Object', fields: sortedFields(fields) };
      }
      default: {
        const m = /^-?(?:0|[1-9][0-9]*)(?:\.[0-9]+)?(?:[eE][+-]?[0-9]+)?/.exec(this.s.slice(this.i, this.i + 400));
        if (!m) this.fail('expected a value');
        if (m[0].length === 400) this.fail('number too long');
        this.i += m[0].length;
        return numberValue(m[0]);
      }
    }
  }
}

function fromJsValue(x: unknown, depth: number): GraphqlValue {
  if (depth > 127) throw new Error('the value is nested too deeply');
  if (x === null) return { kind: 'Null' };
  switch (typeof x) {
    case 'boolean':
      return { kind: 'Boolean', value: x };
    case 'string':
      return { kind: 'String', value: x };
    case 'bigint':
      return { kind: 'Int', text: x.toString() };
    case 'number':
      if (!Number.isFinite(x)) throw new Error('a number that is not finite');
      // Only an integer a number holds exactly is an integer value. Past
      // 2^53 a number is whatever double is nearest to what was written, and
      // an integer argument given it would be sent a value its caller did
      // not write: it is a float, which an integer argument refuses. A
      // 64-bit integer beyond 2^53 is given as a bigint or a string.
      if (Number.isSafeInteger(x) && !Object.is(x, -0)) return { kind: 'Int', text: BigInt(x).toString() };
      return { kind: 'Float', text: floatText(x) };
    case 'object': {
      if (Array.isArray(x)) return { kind: 'List', items: x.map((item) => fromJsValue(item, depth + 1)) };
      const fields = new Map<string, GraphqlValue>();
      for (const [name, value] of Object.entries(x as object))
        if (value !== undefined) fields.set(name, fromJsValue(value, depth + 1));
      return { kind: 'Object', fields: sortedFields(fields) };
    }
    default:
      throw new Error(`a ${typeof x} is not a JSON value`);
  }
}

/**
 * @internal The variables of a request, by name. Throws an `Error` whose
 * message says what is wrong with them (the caller makes it its own error).
 */
export function readVariables(input: PqlVariables): Map<string, GraphqlValue> {
  const out = new Map<string, GraphqlValue>();
  if (input === undefined || input === null) return out;
  let value: GraphqlValue;
  try {
    value = typeof input === 'string' ? new VariablesReader(input).top() : fromJsValue(input, 0);
  } catch (e) {
    if (e instanceof RangeError) throw new Error('variables: nested too deeply');
    throw new Error(`variables: ${describeError(e)}`);
  }
  if (value.kind === 'Null') return out;
  if (value.kind !== 'Object') throw new Error('variables must be a JSON object');
  for (const field of value.fields) out.set(field.name, field.value);
  return out;
}

/**
 * @internal `value` as I-JSON text: what the schema-driven encoder reads.
 * `variable` writes a variable's value (it throws where one has no place).
 */
export function writeValueJson(
  value: GraphqlValue, depth: number, out: string[], fail: (message: string) => never,
  variable: (name: string, depth: number, out: string[]) => void,
): void {
  if (depth > 32) fail('The value is nested too deeply.');
  switch (value.kind) {
    case 'Variable':
      variable(value.name, depth, out);
      break;
    case 'Int': {
      // I-JSON writes an integer beyond 2^53 - 1 as a string; GraphQL has
      // it as a plain integer literal.
      const digits = value.text.replace(/^-+/, '');
      let big = false;
      if (digits.length > 15) {
        big = true;
        if (/^-?[0-9]+$/.test(value.text)) {
          const v = BigInt(value.text);
          big = (v < 0n ? -v : v) > SAFE_INTEGER;
        }
      }
      if (big) jsonString(value.text, out);
      else out.push(value.text);
      break;
    }
    case 'Float':
      out.push(value.text);
      break;
    case 'String':
      jsonString(value.value, out);
      break;
    case 'Enum':
      jsonString(value.name, out);
      break;
    case 'Boolean':
      out.push(value.value ? 'true' : 'false');
      break;
    case 'Null':
      out.push('null');
      break;
    case 'List':
      out.push('[');
      value.items.forEach((item, i) => {
        if (i > 0) out.push(',');
        writeValueJson(item, depth + 1, out, fail, variable);
      });
      out.push(']');
      break;
    case 'Object':
      out.push('{');
      value.fields.forEach((member, i) => {
        if (i > 0) out.push(',');
        jsonString(member.name, out);
        out.push(':');
        writeValueJson(member.value, depth + 1, out, fail, variable);
      });
      out.push('}');
      break;
  }
}

// ── Members a type does not have ────────────────────────────────────────────

/** What a client says when a request is asked for of a query with parameters and no values. */
export const PQL_NEEDS_VALUES = 'the query has parameters: a request needs their values';

/** @internal The type `ty` names, through aliases; `null` for a name `types` does not have. */
export function resolveWire(types: readonly IrMember[], ty: IrAnyType): IrAnyType | null {
  for (let i = 0; i <= types.length; ++i) {
    if (ty?.value?.type !== 'Type') return ty ?? null;
    const name = ty.value.value.type;
    const found = types.find((member) => member.name === name);
    if (!found) return null;
    ty = found.type;
  }
  return null;
}

/**
 * @internal The name of a member that an input object in `value` has and
 * its type does not, or `null`. The JSON a value is encoded from is read as
 * any JSON record is — unknown names are skipped — and a request must not
 * carry what the service would not be told of, so a client looks first.
 * `variable` gives the value of a variable inside `value`. A value that is
 * not of the type's shape is the encoder's to refuse.
 */
export function unknownMember(
  types: readonly IrMember[], ty: IrAnyType, value: GraphqlValue,
  variable: (name: string) => GraphqlValue | null, depth = 0,
): string | null {
  if (depth > 64) return null;
  if (value.kind === 'Variable') {
    const inner = variable(value.name);
    if (inner === null) return null;
    value = inner;
  }
  const resolved = resolveWire(types, ty);
  if (!resolved) return null;
  const node = resolved.value;
  const next = (to: IrAnyType, of: GraphqlValue) => unknownMember(types, to, of, variable, depth + 1);
  switch (node.type) {
    case 'Option':
      return next(node.value.type, value);
    case 'Custom':
      return node.value.id === 'box' ? next(node.value.type, value) : null;
    case 'Struct':
    case 'Object':
      if (value.kind !== 'Object') return null;
      for (const given of value.fields) {
        const member = node.value.members.find((m) => m.name === given.name);
        if (!member) return given.name;
        const inner = next(member.type, given.value);
        if (inner !== null) return inner;
      }
      return null;
    case 'List':
    case 'BoundedList':
    case 'Array':
      if (value.kind !== 'List') return null;
      for (const item of value.items) {
        const inner = next(node.value.type, item);
        if (inner !== null) return inner;
      }
      return null;
    case 'Tuple': {
      if (value.kind !== 'List') return null;
      const count = Math.min(node.value.members.length, value.items.length);
      for (let i = 0; i < count; ++i) {
        const inner = next(node.value.members[i], value.items[i]);
        if (inner !== null) return inner;
      }
      return null;
    }
    default:
      return null;
  }
}

// ── Values in heap form ─────────────────────────────────────────────────────

/** @internal How a value of one type is carried in a heap or in a request's values. */
export interface PqlArgCodec {
  type: PsszType;
  /** The type has a fixed size: its value is in the heap as is. */
  fixed: boolean;
  /** The size of a fixed-size type. */
  size: number;
  /** An integer of 8 to 64 bits: a literal 0..=255 is carried in the unit. */
  smallInt: boolean;
  /** The largest integer written in the unit: 127 for a signed 8-bit type. */
  smallMax: number;
}

/** @internal The heap codec of `type`. Throws a `PsszError` for a type that is not PSSZ. */
export function heapCodec(type: PsszType): PqlArgCodec {
  const { codec, ref } = type.internals;
  const node = codec.wireOf(ref).node;
  const layout = codec.layout(node);
  return {
    type,
    fixed: layout.fixed,
    size: layout.size,
    smallInt: node.kind === 'int' && node.bits >= 8 && node.bits <= 64,
    smallMax: node.kind === 'int' && node.bits === 8 && node.signed ? 127 : 255,
  };
}

/** What `packValues` needs to know of a parameter. */
export interface PqlParameterInfo {
  /** The variable's name, without the `$`. */
  name: string;
  /** Declared non-null (`$id: Int!`): a request must give it a value unless it has a default. */
  required: boolean;
  /** Null is a value a request may give it. */
  nullable: boolean;
  /** A request that gives no value uses the default, which is in the query. */
  hasDefault: boolean;
}

/**
 * @internal The values of one request (docs/pql.md 3.2): a count, one u16
 * offset per parameter (0: not given, 1: null, else from the start of the
 * block), then the values in heap form, in parameter order. `codec(i)` is
 * the heap codec of parameter `i`. Throws a `PqlRequestError`.
 */
export function packValues(
  parameters: readonly PqlParameterInfo[], codec: (index: number) => PqlArgCodec, values: PqlVariables,
  /** The named wire types, and the wire type of parameter `index`: a value with a member its type lacks is refused. */
  types: readonly IrMember[], wire: (index: number) => IrAnyType,
): Uint8Array {
  const refuse = (message: string, cause?: unknown): never => {
    throw new PqlRequestError(message, cause === undefined ? undefined : { cause });
  };
  const tooLarge = 'the parameter values are larger than a request can carry';
  let given: Map<string, GraphqlValue>;
  try {
    given = readVariables(values);
  } catch (e) {
    return refuse(describeError(e), e);
  }
  const count = parameters.length;
  if (count > 255) refuse(tooLarge);
  const head = 2 + 2 * count;
  const offsets = new Uint16Array(count);
  const parts: Uint8Array[] = [];
  let size = head;
  parameters.forEach((parameter, index) => {
    const value = given.get(parameter.name);
    if (value === undefined) {
      if (parameter.required && !parameter.hasDefault) refuse(`Variable "$${parameter.name}" is required.`);
      return;
    }
    if (value.kind === 'Null') {
      if (!parameter.nullable) refuse(`Variable "$${parameter.name}" cannot be null.`);
      offsets[index] = 1;
      return;
    }
    const text: string[] = [];
    writeValueJson(value, 0, text, refuse, () => refuse("A variable's value cannot hold a variable."));
    const json = text.join('');
    const extra = unknownMember(types, wire(index), value, () => null);
    if (extra !== null) refuse(`Variable "$${parameter.name}" has a member "${extra}" that its type does not have.`);
    let how: PqlArgCodec;
    let encoded: Uint8Array;
    try {
      how = codec(index);
    } catch (e) {
      return refuse(describeError(e), e);
    }
    try {
      encoded = how.type.jsonToPssz(json, 'ijson');
    } catch (e) {
      return refuse(`Variable "$${parameter.name}" has an invalid value: ${json}`, e);
    }
    if (size > PQL_MAX_VALUE_BYTES) refuse(tooLarge);
    offsets[index] = size;
    if (!how.fixed) {
      if (encoded.length > 0xffff) refuse(tooLarge);
      parts.push(Uint8Array.of(encoded.length & 0xff, encoded.length >> 8));
      size += 2;
    }
    parts.push(encoded);
    size += encoded.length;
  });
  if (size > PQL_MAX_VALUE_BYTES) refuse(tooLarge);
  const out = new Uint8Array(size);
  out[0] = count & 0xff;
  out[1] = count >> 8;
  for (let i = 0; i < count; ++i) {
    out[2 + 2 * i] = offsets[i] & 0xff;
    out[3 + 2 * i] = offsets[i] >> 8;
  }
  let at = head;
  for (const part of parts) {
    out.set(part, at);
    at += part.length;
  }
  return out;
}

/**
 * @internal A request body: the signature (u64, little-endian), the query,
 * and the values of its parameters. A query with parameters has no request
 * without them: throws a `PqlRequestError`.
 */
export function requestBytes(signature: bigint, pql: Uint8Array, values?: Uint8Array): Uint8Array {
  if (!values && pql.length > 3 && pql[3] !== 0) throw new PqlRequestError(PQL_NEEDS_VALUES);
  const request = new Uint8Array(8 + pql.length + (values?.length ?? 0));
  new DataView(request.buffer).setBigUint64(0, BigInt.asUintN(64, signature), true);
  request.set(pql, 8);
  if (values) request.set(values, 8 + pql.length);
  return request;
}

// ── The answer ──────────────────────────────────────────────────────────────

const U8: PsszTypeInput = { Int: { bits: 8, isSigned: false } };
const U32: PsszTypeInput = { Int: { bits: 32, isSigned: false } };
const STRING: PsszTypeInput = { Custom: { type: { List: U8 }, id: 'utf8' } };

let fieldErrors: PsszType<{ message: string; path: number[] }[]> | undefined;

function fieldErrorsType(): PsszType<{ message: string; path: number[] }[]> {
  return (fieldErrors ??= new PsszSchema({ FieldError: { Object: { message: STRING, path: { List: U32 } } } })
    .type<{ message: string; path: number[] }[]>({ List: 'FieldError' }));
}

/** @internal What of a query says where a failed field is: its response keys, their units, and their places in the text. */
export interface PqlFieldMap {
  keys: readonly string[];
  units: readonly number[];
  positions: readonly GraphqlPos[];
}

// One field error as GraphQL writes it: the path in response keys, and where
// the failed field is in the query text.
function fieldError(query: PqlFieldMap, error: { message: string; path: number[] }, out: string[]): void {
  out.push('{"message":');
  jsonString(error.message, out);
  const field = (unit: number) => query.units.indexOf(unit);
  for (let i = error.path.length - 1; i >= 0; --i) {
    if (error.path[i] >= INDEX) continue;
    const at = field(error.path[i]);
    if (at >= 0 && at < query.positions.length) {
      const pos = query.positions[at];
      out.push(`,"locations":[{"line":${pos.line},"column":${pos.column}}]`);
    }
    break;
  }
  out.push(',"path":[');
  error.path.forEach((seg, i) => {
    if (i > 0) out.push(',');
    if (seg >= INDEX) out.push(String(seg - INDEX));
    else {
      const at = field(seg);
      jsonString(at >= 0 && at < query.keys.length ? query.keys[at] : '?', out);
    }
  });
  out.push(']}');
}

/**
 * @internal The GraphQL response for what a service answered, as JSON text.
 * `dataJson` writes the response data (PSSZ, never empty) as JSON. Throws a
 * `PqlAnswerError` for an answer that cannot be read.
 */
export function readAnswerFrame(query: PqlFieldMap, answer: Uint8Array, dataJson: (data: Uint8Array) => string): string {
  try {
    if (!(answer instanceof Uint8Array) || answer.length === 0) throw new PqlAnswerError(NOT_AN_ANSWER);
    switch (answer[0]) {
      case 1: {
        let why: string;
        try {
          why = new TextDecoder('utf-8', { fatal: true, ignoreBOM: true }).decode(answer.subarray(1));
        } catch (e) {
          throw new PqlAnswerError(NOT_AN_ANSWER, { cause: e });
        }
        return requestError(why);
      }
      case 0: {
        if (answer.length < 5) throw new PqlAnswerError(NOT_AN_ANSWER);
        const length = new DataView(answer.buffer, answer.byteOffset, answer.length).getUint32(1, true);
        if (length > answer.length - 5) throw new PqlAnswerError(NOT_AN_ANSWER);
        const data = answer.slice(5, 5 + length);
        let errors: { message: string; path: number[] }[];
        try {
          errors = fieldErrorsType().decode(answer.slice(5 + length));
        } catch (e) {
          throw new PqlAnswerError(NOT_AN_ANSWER, { cause: e });
        }
        const out = ['{"data":'];
        try {
          // No data bytes: a field that cannot be null failed with nothing
          // nullable above it, and `data` is null. (A record is never
          // empty: it has its header.)
          if (data.length === 0) out.push('null');
          else out.push(dataJson(data));
        } catch (e) {
          throw new PqlAnswerError(describeError(e), { cause: e });
        }
        if (errors.length > 0) {
          out.push(',"errors":[');
          errors.forEach((error, i) => {
            if (i > 0) out.push(',');
            fieldError(query, error, out);
          });
          out.push(']');
        }
        out.push('}');
        return out.join('');
      }
      case 2:
        // Exactly that byte: anything after it is no answer a service gives.
        if (answer.length !== 1) throw new PqlAnswerError(NOT_AN_ANSWER);
        return requestError(OTHER_DEFINITIONS);
      default:
        throw new PqlAnswerError(NOT_AN_ANSWER);
    }
  } catch (e) {
    if (e instanceof PqlAnswerError) throw e;
    throw new PqlAnswerError(`${NOT_AN_ANSWER}: ${describeError(e)}`, { cause: e });
  }
}
