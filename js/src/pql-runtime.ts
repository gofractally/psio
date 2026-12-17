// pql-runtime.ts — what a page needs to USE a prepared query, and nothing
// else: the request from typed variables, and the answer's packed bytes read
// as typed values. No GraphQL parser, no compiler, no schema, no JSON text of
// an answer in between. This module (`psio/pql-runtime`) imports its four
// error classes (pql-errors.ts) and nothing else.
//
//   // when the page is built: tools/pql-prepare.mjs --module me.pql.ts
//   import { me } from './me.pql.js';           // PqlTypedQuery<MeVariables, MeData>
//
//   const answer = me.read(await post(me.request()));
//   if (answer.kind === 'data') show(answer.data?.me?.unsavedPicture?.image);   // a Uint8Array
//
// What a value is, read from the packed answer (docs/pql.md, section 12):
//
//   an integer of 32 bits or fewer     number
//   an integer of 64 bits or more      bigint   (a typed cursor is its scalar's)
//   a float                            number
//   Boolean                            boolean
//   text                               string
//   bytes (a list of unsigned bytes,   Uint8Array: a VIEW into the answer, not
//     a raw string)                      a copy (`read(answer, { copy: true })`
//                                        copies each)
//   an enum                            the name of its value (the number, for a
//                                        value the schema does not name)
//   a nullable position                null
//   a list                             a plain array, built when the answer is read
//   a selection set                    an object, its members in query order
//   a union                            what is selected on the member it is
//
// The artifact (`pqlQuery`) is what `typedArtifact` / pql-prepare made when the
// page was built: the query's bytes as bytes, and a plan of the types it
// selects and takes, with every width and size already decided. Reading
// checks everything the PSSZ reader checks (docs/pssz-spec.md): an answer that
// is not a value of the type the query selects throws a `PqlAnswerError`.

// ── Errors ──────────────────────────────────────────────────────────────────

import { PqlAnswerError, PqlArtifactError, PqlRequestError } from './pql-errors.js';

export { PqlAnswerError, PqlArtifactError, PqlError, PqlRequestError } from './pql-errors.js';

// ── The plan ────────────────────────────────────────────────────────────────

/**
 * One type of a plan. A `t` is the index of another node of the same plan.
 * Every width and size is decided when the plan is made (`typedPlan`, which
 * has the PSSZ codec); this module only follows it.
 *
 *   i  an integer of `s` bytes, signed when `g`; `e`: an enum's values and names
 *   f  a float of `s` bytes (4 or 8)
 *   b  a boolean
 *   s  text (UTF-8); y  bytes: at least `lo`, at most `hi` of them
 *   o  an optional of `t`; `z`: with a selector byte. (An optional of an
 *      optional is null when either is absent: a position is null or it is not.)
 *   l  a list of `t`: offsets of `w` bytes, or elements of `f` bytes each
 *      (`f` >= 0); `x`: exactly that many (an array); else `lo` .. `hi`
 *   r  a record or a tuple: offsets of `w` bytes, a header when `h`, at most
 *      `c` bytes; `a`: its value is the array of its members. A member is
 *      [name, t, its size in the fixed part (-1: an offset), 1 when optional]
 *   v  a variant: [name, t] per alternative; `u`: its value is the
 *      alternative's alone (a GraphQL union)
 *   c  a scalar of the service's own, `i` its id, on the wire `t`
 *   n  a value nested as bytes: `t`, a root of its own, of `lo` .. `hi` bytes
 */
export type PqlPlanNode =
  | { k: 'i'; s: number; g?: 1; e?: [number | string, string][] }
  | { k: 'f'; s: number }
  | { k: 'b' }
  | { k: 's' | 'y'; lo?: number; hi?: number }
  | { k: 'o'; t: number; z?: 1 }
  | { k: 'l'; t: number; w: number; f: number; x?: number; lo?: number; hi?: number }
  | { k: 'r'; w: number; h?: 1; c?: number; a?: 1; m: [string, number, number, 0 | 1][] }
  | { k: 'v'; u?: 1; m: [string, number][] }
  | { k: 'c'; i: string; t: number }
  | { k: 'n'; t: number; lo?: number; hi?: number };

/** What an artifact holds beside the query's bytes and signature. */
export interface PqlPlan {
  /** The response key of each field unit, in order. */
  k: string[];
  /** The unit index of each field, in the same order. */
  u: number[];
  /** Where each field is in the text: line, column, line, column, … */
  p: number[];
  /** The parameters: [name, 1 required | 2 nullable | 4 has a default, t, its size when fixed else -1]. */
  v: [string, number, number, number][];
  /** The types. */
  n: PqlPlanNode[];
  /** The type of the answer's data. */
  d: number;
  /** `pqlSchemaHash` of the published schema the query was prepared against. */
  h: number;
}

/** The first bytes of an artifact: `pqla`, then its version. */
export const PQL_TYPED_MAGIC = [0x70, 0x71, 0x6c, 0x61, 1] as const;

// ── What an answer is ───────────────────────────────────────────────────────

/** A field that failed: it is null in the data (or the nearest nullable position above it is). */
export interface PqlFieldError {
  message: string;
  /** Where, in response keys and list indices: `['page', 'edges', 2, 'node']`. */
  path: (string | number)[];
  /** Where the field is in the text the query was prepared from. */
  locations?: { line: number; column: number }[];
}

/** What a service answered (Rust: `psio::graphql::prepared::Answer`). */
export type PqlAnswer<Data> =
  /**
   * The query ran. `data` is null when a field that cannot be null failed
   * with nothing nullable above it; a field that failed is null in `data`
   * and has its reason in `errors`.
   */
  | { kind: 'data'; data: Data | null; errors: PqlFieldError[] }
  /** The request was refused, and nothing ran: why. */
  | { kind: 'refused'; reason: string }
  /**
   * The query was prepared for other definitions of the fields it uses than
   * the service has now: the page must be built again against the
   * service's schema.
   */
  | { kind: 'otherDefinitions' };

/** A GraphQL response as an object (`readJson`). */
export interface PqlJsonResponse {
  data?: unknown;
  errors?: { message: string; locations?: { line: number; column: number }[]; path?: (string | number)[] }[];
}

/**
 * How a scalar of the service's own is read and given, by its Custom id.
 * Without one it is the value of its wire type (an account number: a bigint).
 */
export interface PqlScalar {
  /** The value handed to the page, from the value of the wire type. */
  read?(wire: unknown): unknown;
  /** The value of the wire type, from what the page gives. */
  write?(value: unknown): unknown;
}

export interface PqlTypedOptions {
  scalars?: { readonly [id: string]: PqlScalar };
}

const OTHER_DEFINITIONS = 'the query was compiled for other definitions of the fields it uses';
const NOT_AN_ANSWER = 'the answer is not a pql response';
const NOT_THE_TYPE = 'the answer is not a value of the type the query selects';
const TOO_LARGE = 'the parameter values are larger than a request can carry';
const MAX_DEPTH = 64;
/** A list index in an error path (`INDEX | i`); otherwise the unit index of a field. */
const INDEX = 0x8000_0000;

const text = /* @__PURE__ */ new TextDecoder('utf-8', { fatal: true, ignoreBOM: true });
const utf8 = /* @__PURE__ */ new TextEncoder();

// The field errors of an answer: `[{ message: String, path: [u32] }]`.
const ERRORS: PqlPlanNode[] = [
  { k: 'l', t: 1, w: 4, f: -1 },
  { k: 'r', w: 4, h: 1, m: [['message', 2, -1, 0], ['path', 3, -1, 0]] },
  { k: 's' },
  { k: 'l', t: 4, w: 4, f: 4 },
  { k: 'i', s: 4 },
];

function bad(why: string): never {
  throw new Error(why);
}

function offset(b: Uint8Array, at: number, w: number): number {
  let out = 0;
  for (let i = 0; i < w; ++i) out += b[at + i] * 2 ** (8 * i);
  return out;
}

function inBounds(node: { lo?: number; hi?: number }, count: number): void {
  if (count < (node.lo ?? 0) || count > (node.hi ?? Infinity)) bad('a length outside its bound');
}

// ── Reading ─────────────────────────────────────────────────────────────────

class Reader {
  constructor(
    private readonly nodes: readonly PqlPlanNode[],
    private readonly b: Uint8Array,
    private readonly copy: boolean,
    private readonly scalars: { readonly [id: string]: PqlScalar } | undefined,
  ) {}

  private bytes(start: number, end: number): Uint8Array {
    return this.copy ? this.b.slice(start, end) : this.b.subarray(start, end);
  }

  /** Whether the optional `t` at `[start, end)` is absent. */
  private absent(t: number, start: number, end: number): boolean {
    let node = this.nodes[t];
    while (node.k === 'c') node = this.nodes[node.t];
    return node.k === 'o' && (node.z ? this.b[start] === 0 : start === end);
  }

  /** The value of node `t` at `[start, end)`; `depth` levels below the root. */
  at(t: number, start: number, end: number, depth: number): unknown {
    if (depth > MAX_DEPTH) bad('nested too deeply');
    const node = this.nodes[t];
    const b = this.b;
    const size = end - start;
    switch (node.k) {
      case 'i': {
        if (size !== node.s) bad('an integer of the wrong size');
        let value: number | bigint;
        if (size <= 4) {
          value = offset(b, start, size);
          if (node.g && b[end - 1] & 0x80) value -= 2 ** (size * 8);
        } else {
          let raw = 0n;
          for (let i = end - 1; i >= start; --i) raw = (raw << 8n) | BigInt(b[i]);
          value = node.g ? BigInt.asIntN(size * 8, raw) : raw;
        }
        if (node.e) {
          // (An enum's values are written as the page reads them: a number, or the digits of a bigint.)
          const key = typeof value === 'bigint' ? String(value) : value;
          for (const [of, name] of node.e) if (of === key) return name;
        }
        return value;
      }
      case 'f': {
        if (size !== node.s) bad('a float of the wrong size');
        const view = new DataView(b.buffer, b.byteOffset + start, size);
        return size === 4 ? view.getFloat32(0, true) : view.getFloat64(0, true);
      }
      case 'b':
        if (size !== 1 || b[start] > 1) bad('not a boolean');
        return b[start] === 1;
      case 's':
        inBounds(node, size);
        return text.decode(b.subarray(start, end));
      case 'y':
        inBounds(node, size);
        return this.bytes(start, end);
      case 'o': {
        if (node.z) {
          if (size === 0) bad('an optional without its selector');
          if (b[start] === 0) {
            if (size !== 1) bad('bytes after an absent optional');
            return null;
          }
          if (b[start] !== 1) bad('not an optional selector');
          ++start;
        } else if (size === 0) return null;
        return this.at(node.t, start, end, depth + 1);
      }
      case 'l': {
        const { w, f } = node;
        let count: number;
        if (node.x !== undefined) count = node.x;
        else if (size === 0) count = 0;
        else if (f >= 0) {
          if (!f || size % f) bad('a list that is not whole elements');
          count = size / f;
        } else {
          if (w > size) bad('a list without its offsets');
          const first = offset(b, start, w);
          if (!first || first % w || first > size) bad('not a list offset table');
          count = first / w;
        }
        if (node.x === undefined) inBounds(node, count);
        const out: unknown[] = [];
        if (f >= 0) {
          if (count * f !== size) bad('a list that is not whole elements');
          for (let i = 0; i < count; ++i) out.push(this.at(node.t, start + i * f, start + (i + 1) * f, depth + 1));
        } else {
          if (count > Math.floor(size / w) || (!count && size)) bad('not a list offset table');
          const table = count * w;
          let previous = table;
          for (let i = 0; i < count; ++i) {
            const begin = offset(b, start + i * w, w);
            const stop = i + 1 < count ? offset(b, start + (i + 1) * w, w) : size;
            if ((!i && begin !== table) || begin < previous || begin > stop || stop > size) bad('list offsets out of order');
            out.push(this.at(node.t, start + begin, start + stop, depth + 1));
            previous = begin;
          }
        }
        return out;
      }
      case 'r': {
        if (node.c !== undefined && size > node.c) bad('a record larger than its type allows');
        const { w, m } = node;
        const count = m.length;
        let known = 0;
        for (const member of m) known += member[2] < 0 ? w : member[2];
        let fixedStart = start;
        let fixed = known;
        if (node.h) {
          if (size < w) bad('a record without its header');
          fixed = offset(b, start, w);
          fixedStart += w;
        }
        const payload = end - fixedStart;
        if (fixed > payload) bad('a record cut short');
        // Slots the type does not have: the query selects exactly what it reads.
        if (fixed > known) bad('a record with members its type does not have');
        const values: unknown[] = new Array(count).fill(null);
        // The members with an offset, in order: [member, where its bytes begin].
        const spans: [number, number][] = [];
        let cursor = 0;
        let previous = fixed;
        let missing = false;
        let last = -1;
        for (let i = 0; i < count; ++i) {
          const [, type, width, optional] = m[i];
          const slot = width < 0 ? w : width;
          if (missing || slot > fixed - cursor) {
            // The writer left this member out: it, and every one after it, is an absent optional.
            if (cursor !== fixed) bad('a record header that cuts a member');
            if (!optional || !node.h) bad('a record without a member it must have');
            missing = true;
            continue;
          }
          last = i;
          if (width < 0) {
            const at = offset(b, fixedStart + cursor, w);
            if (at > payload || at < previous || (!spans.length && at !== fixed)) bad('record offsets out of order');
            spans.push([i, at]);
            previous = at;
          } else values[i] = this.at(type, fixedStart + cursor, fixedStart + cursor + width, depth + 1);
          cursor += slot;
        }
        if (!spans.length && payload !== fixed) bad('bytes after a record');
        for (let j = 0; j < spans.length; ++j) {
          const [i, at] = spans[j];
          const stop = j + 1 < spans.length ? spans[j + 1][1] : payload;
          // A writer leaves out the absent optionals a record ends with: the last member written is not one.
          if (node.h && i === last && m[i][3] && this.absent(m[i][1], fixedStart + at, fixedStart + stop)) bad('an absent optional that was not left out');
          values[i] = this.at(m[i][1], fixedStart + at, fixedStart + stop, depth + 1);
        }
        if (node.a) return values;
        const out: { [name: string]: unknown } = {};
        for (let i = 0; i < count; ++i) Object.defineProperty(out, m[i][0], { value: values[i], enumerable: true, writable: true, configurable: true });
        return out;
      }
      case 'v': {
        if (size === 0) bad('a variant without its selector');
        const member = node.m[b[start]];
        if (!member) bad('not an alternative of the variant');
        const value = this.at(member[1], start + 1, end, depth + 1);
        return node.u ? value : { type: member[0], value };
      }
      case 'c': {
        const value = this.at(node.t, start, end, depth);
        const read = this.scalars?.[node.i]?.read;
        return read ? read(value) : value;
      }
      case 'n':
        inBounds(node, size);
        return this.at(node.t, start, end, depth + 1);
    }
  }
}

// ── Writing ─────────────────────────────────────────────────────────────────

/** A member a value has and its type does not: the request would carry what the service is not told of. */
class UnknownMember extends Error {
  constructor(readonly member: string) {
    super(`a member "${member}" that its type does not have`);
  }
}

function join(parts: Uint8Array[], fixed: number[], header: boolean, w: number): Uint8Array {
  let head = 0;
  let total = 0;
  parts.forEach((part, i) => {
    if (fixed[i] < 0) {
      head += w;
      total += part.length;
    } else {
      if (part.length !== fixed[i]) bad('a value of the wrong size');
      head += fixed[i];
    }
  });
  const first = header ? w : 0;
  const out = new Uint8Array(first + head + total);
  const put = (at: number, value: number) => {
    if (value >= 2 ** (8 * w)) bad('a value larger than its type allows');
    for (let i = 0; i < w; ++i) out[at + i] = Math.floor(value / 2 ** (8 * i)) & 0xff;
  };
  if (header) put(0, head);
  let cursor = first;
  let tail = first + head;
  parts.forEach((part, i) => {
    if (fixed[i] < 0) {
      put(cursor, tail - first);
      out.set(part, tail);
      tail += part.length;
      cursor += w;
    } else {
      out.set(part, cursor);
      cursor += fixed[i];
    }
  });
  return out;
}

class Writer {
  constructor(
    private readonly nodes: readonly PqlPlanNode[],
    private readonly scalars: { readonly [id: string]: PqlScalar } | undefined,
  ) {}

  /** The bytes of `value` as node `t`. */
  of(t: number, value: unknown, depth: number): Uint8Array {
    if (depth > MAX_DEPTH) bad('nested too deeply');
    const node = this.nodes[t];
    switch (node.k) {
      case 'i': {
        if (node.e && typeof value === 'string') {
          const found = node.e.find(([, name]) => name === value);
          if (!found) bad(`"${value}" is not a value of the enum`);
          value = typeof found[0] === 'string' ? BigInt(found[0]) : found[0];
        }
        let v: bigint;
        if (typeof value === 'bigint') v = value;
        else if (typeof value === 'number' && Number.isSafeInteger(value)) v = BigInt(value);
        else return bad('not an integer (one beyond 2^53 is a bigint)');
        const bits = node.s * 8;
        if (v !== (node.g ? BigInt.asIntN(bits, v) : BigInt.asUintN(bits, v))) bad('an integer outside its type');
        const out = new Uint8Array(node.s);
        let raw = BigInt.asUintN(bits, v);
        for (let i = 0; i < node.s; ++i) {
          out[i] = Number(raw & 0xffn);
          raw >>= 8n;
        }
        return out;
      }
      case 'f': {
        if (typeof value !== 'number') return bad('not a number');
        const out = new Uint8Array(node.s);
        const view = new DataView(out.buffer);
        // (NaN is the quiet NaN, whatever bits the engine would pick.)
        if (node.s === 4) Number.isNaN(value) ? view.setUint32(0, 0x7fc00000, true) : view.setFloat32(0, value, true);
        else Number.isNaN(value) ? view.setBigUint64(0, 0x7ff8000000000000n, true) : view.setFloat64(0, value, true);
        return out;
      }
      case 'b':
        if (typeof value !== 'boolean') return bad('not a boolean');
        return Uint8Array.of(value ? 1 : 0);
      case 's': {
        // (A lone surrogate is not text: the encoder would write U+FFFD in its place.)
        if (typeof value !== 'string' || /\p{Cs}/u.test(value)) return bad('not text');
        const out = utf8.encode(value);
        inBounds(node, out.length);
        return out;
      }
      case 'y':
        if (!(value instanceof Uint8Array)) return bad('not bytes (a Uint8Array)');
        inBounds(node, value.length);
        return value;
      case 'o': {
        if (value === null || value === undefined) return node.z ? Uint8Array.of(0) : new Uint8Array(0);
        const out = this.of(node.t, value, depth + 1);
        if (!node.z) return out;
        const whole = new Uint8Array(out.length + 1);
        whole[0] = 1;
        whole.set(out, 1);
        return whole;
      }
      case 'l': {
        if (!Array.isArray(value)) return bad('not a list');
        if (node.x !== undefined ? value.length !== node.x : (inBounds(node, value.length), false)) bad('a list of the wrong length');
        if (!node.f && value.length) bad('a list of elements without bytes');
        return join(value.map((item) => this.of(node.t, item, depth + 1)), value.map(() => node.f), false, node.w);
      }
      case 'r': {
        const { m } = node;
        if (typeof value !== 'object' || value === null || Array.isArray(value) !== !!node.a) return bad(node.a ? 'not a tuple' : 'not an object');
        const given = value as { [name: string]: unknown };
        if (node.a) {
          if ((value as unknown[]).length !== m.length) bad('a tuple of the wrong length');
        } else
          for (const name of Object.keys(given))
            if (given[name] !== undefined && !m.some((member) => member[0] === name)) throw new UnknownMember(name);
        let keep = 0;
        const values = m.map(([name, , , optional], i) => {
          const own = node.a ? (value as unknown[])[i] : Object.prototype.hasOwnProperty.call(given, name) ? given[name] : undefined;
          if (own === undefined || own === null) {
            if (!optional) bad(`no value for "${name}"`);
          } else keep = i + 1;
          if (!node.h || !optional) keep = i + 1;
          return own ?? null;
        });
        // The absent optionals a record ends with are left out.
        const out = join(
          values.slice(0, keep).map((own, i) => this.of(m[i][1], own, depth + 1)), m.slice(0, keep).map((member) => member[2]),
          !!node.h, node.w,
        );
        if (node.c !== undefined && out.length > node.c) bad('a value larger than its type allows');
        return out;
      }
      case 'v': {
        const given = value as { type?: unknown; value?: unknown } | null;
        const index = typeof given === 'object' && given !== null ? node.m.findIndex(([name]) => name === given.type) : -1;
        if (index < 0) return bad('a variant is { type, value }, `type` one of its alternatives');
        const out = this.of(node.m[index][1], given!.value, depth + 1);
        const whole = new Uint8Array(out.length + 1);
        whole[0] = index;
        whole.set(out, 1);
        return whole;
      }
      case 'c': {
        const write = this.scalars?.[node.i]?.write;
        return this.of(node.t, write ? write(value) : value, depth);
      }
      case 'n': {
        const out = this.of(node.t, value, depth + 1);
        inBounds(node, out.length);
        return out;
      }
    }
  }
}

// ── A prepared query ────────────────────────────────────────────────────────

const describe = (e: unknown): string => (e instanceof Error ? e.message : String(e));

function base64(textOf: string): Uint8Array {
  let raw: string;
  try {
    raw = atob(textOf);
  } catch (e) {
    throw new PqlArtifactError('pql artifact: not base64', { cause: e });
  }
  const out = new Uint8Array(raw.length);
  for (let i = 0; i < raw.length; ++i) out[i] = raw.charCodeAt(i);
  return out;
}

/** `value` as JSON has it: a bigint its decimal digits (a string), bytes a list of numbers. */
export function pqlJson(value: unknown): unknown {
  if (typeof value === 'bigint') return String(value);
  if (value instanceof Uint8Array) return Array.from(value);
  if (Array.isArray(value)) return value.map(pqlJson);
  if (typeof value !== 'object' || value === null) return value;
  const out: { [name: string]: unknown } = {};
  for (const [name, member] of Object.entries(value)) Object.defineProperty(out, name, { value: pqlJson(member), enumerable: true, writable: true, configurable: true });
  return out;
}

/**
 * A prepared query: its request from typed variables, and its answers read
 * as typed values. `Variables` and `Data` are the types pql-prepare wrote for
 * it (`<Name>Variables`, `<Name>Data`): they say exactly what `request` takes
 * and what `read` gives.
 */
export class PqlTypedQuery<Variables extends object = { readonly [name: string]: unknown }, Data = unknown> {
  /** The bytes a service executes. */
  readonly pql: Uint8Array;
  /** What the query expects of the fields it uses. */
  readonly signature: bigint;
  /** The plan: the response keys, the parameters, the types. */
  readonly plan: PqlPlan;

  private readonly scalars: { readonly [id: string]: PqlScalar } | undefined;
  private readonly head: Uint8Array;

  /**
   * `artifact`: the bytes pql-prepare wrote (a `.pql` file), or their base64
   * (what the module it writes holds). Throws a `PqlArtifactError`.
   */
  constructor(artifact: Uint8Array | string, options?: PqlTypedOptions) {
    const b = typeof artifact === 'string' ? base64(artifact) : artifact;
    const wrong: (what: string, cause?: unknown) => never = (what, cause) => {
      throw new PqlArtifactError(`pql artifact: ${what}`, cause === undefined ? undefined : { cause });
    };
    if (!(b instanceof Uint8Array) || b.length < 9 || PQL_TYPED_MAGIC.some((byte, i) => b[i] !== byte)) wrong('not a prepared pql query (or of another version)');
    const view = new DataView(b.buffer, b.byteOffset, b.length);
    const size = view.getUint32(5, true);
    if (size < 8 || b.length - 9 < size + 12) wrong('cut short');
    const pql = b.subarray(9, 9 + size);
    if (pql[0] !== 0x70 || pql[1] !== 1 || pql[2] > 1 || size !== 8 + 2 * (pql[4] | (pql[5] << 8)) + 4 * pql[3] + (pql[6] | (pql[7] << 8)))
      wrong('the query is not a pql query');
    const planSize = view.getUint32(17 + size, true);
    if (b.length !== 21 + size + planSize) wrong('cut short');
    let plan: PqlPlan;
    try {
      plan = JSON.parse(new TextDecoder().decode(b.subarray(21 + size)));
    } catch (e) {
      wrong('the plan cannot be read', e);
    }
    // (A plan is written by `typedPlan` and by nothing else: its shape is looked at, not every member.)
    if (
      typeof plan !== 'object' || plan === null || !Array.isArray(plan.k) || !Array.isArray(plan.u) || !Array.isArray(plan.p) ||
      !Array.isArray(plan.v) || !Array.isArray(plan.n) || plan.v.length !== pql[3] || !plan.n[plan.d] || plan.k.length !== plan.u.length ||
      plan.v.some((parameter) => !Array.isArray(parameter) || !plan.n[parameter[2]])
    )
      wrong('the plan is not one');
    this.pql = pql;
    this.signature = view.getBigUint64(9 + size, true);
    this.plan = plan;
    this.scalars = options?.scalars;
    // The signature, then the query: what every request begins with.
    this.head = new Uint8Array(8 + size);
    this.head.set(b.subarray(9 + size, 17 + size));
    this.head.set(pql, 8);
  }

  /**
   * The request body for one call: the signature, the query, and the values
   * of its parameters (docs/pql.md 3.2). A variable that is `undefined` (or
   * left out) is not given: its default is used, or the argument is left
   * out; `null` is null. Throws a `PqlRequestError` for a required variable
   * with no value, null for one that is not nullable, a value that is not of
   * the variable's type, or a member its type does not have.
   */
  request(...given: {} extends Variables ? [variables?: Variables | null] : [variables: Variables]): Uint8Array {
    const parameters = this.plan.v;
    const count = parameters.length;
    if (count === 0) return this.head.slice();
    const variables = (given[0] ?? {}) as { readonly [name: string]: unknown };
    const refuse: (message: string, cause?: unknown) => never = (message, cause) => {
      throw new PqlRequestError(message, cause === undefined ? undefined : { cause });
    };
    if (typeof variables !== 'object') refuse('variables must be an object');
    const writer = new Writer(this.plan.n, this.scalars);
    const offsets: number[] = [];
    const parts: Uint8Array[] = [];
    let size = 2 + 2 * count;
    for (const [name, flags, type, fixed] of parameters) {
      const value = Object.prototype.hasOwnProperty.call(variables, name) ? variables[name] : undefined;
      if (value === undefined) {
        if ((flags & 5) === 1) refuse(`Variable "$${name}" is required.`);
        offsets.push(0);
        continue;
      }
      if (value === null) {
        if (!(flags & 2)) refuse(`Variable "$${name}" cannot be null.`);
        offsets.push(1);
        continue;
      }
      let encoded: Uint8Array;
      try {
        encoded = writer.of(type, value, 0);
      } catch (e) {
        if (e instanceof UnknownMember) return refuse(`Variable "$${name}" has a member "${e.member}" that its type does not have.`, e);
        return refuse(`Variable "$${name}" has an invalid value: ${describe(e)}`, e);
      }
      if (size > 0xffff || encoded.length > 0xffff) refuse(TOO_LARGE);
      offsets.push(size);
      // A value whose type has no fixed size follows its byte count.
      if (fixed < 0) parts.push(Uint8Array.of(encoded.length & 0xff, encoded.length >> 8));
      parts.push(encoded);
      size += encoded.length + (fixed < 0 ? 2 : 0);
    }
    if (size > 0xffff) refuse(TOO_LARGE);
    const out = new Uint8Array(this.head.length + size);
    out.set(this.head);
    let at = this.head.length;
    out[at] = count;
    offsets.forEach((where, i) => {
      out[at + 2 + 2 * i] = where & 0xff;
      out[at + 3 + 2 * i] = where >> 8;
    });
    at += 2 + 2 * count;
    for (const part of parts) {
      out.set(part, at);
      at += part.length;
    }
    return out;
  }

  /**
   * What a service answered, the data read straight from its packed bytes.
   * Bytes in the data are views into `answer` (they share its memory: keep
   * `answer` unchanged while they are used); `copy` makes each its own.
   * Throws a `PqlAnswerError` for an answer that cannot be read.
   */
  read(answer: Uint8Array, options?: { copy?: boolean }): PqlAnswer<Data> {
    const wrong: (what: string, cause?: unknown) => never = (what, cause) => {
      throw new PqlAnswerError(what, cause === undefined ? undefined : { cause });
    };
    if (!(answer instanceof Uint8Array) || answer.length === 0) wrong(NOT_AN_ANSWER);
    if (answer[0] === 1) {
      try {
        return { kind: 'refused', reason: text.decode(answer.subarray(1)) };
      } catch (e) {
        return wrong(NOT_AN_ANSWER, e);
      }
    }
    if (answer[0] === 2 && answer.length === 1) return { kind: 'otherDefinitions' };
    if (answer[0] !== 0 || answer.length < 5) wrong(NOT_AN_ANSWER);
    const length = new DataView(answer.buffer, answer.byteOffset, answer.length).getUint32(1, true);
    if (length > answer.length - 5) wrong(NOT_AN_ANSWER);
    const { k: keys, u: units, p: positions } = this.plan;
    let failed: { message: string; path: number[] }[];
    try {
      failed = new Reader(ERRORS, answer, false, undefined).at(0, 5 + length, answer.length, 0) as typeof failed;
    } catch (e) {
      return wrong(NOT_AN_ANSWER, e);
    }
    const errors = failed.map(({ message, path }): PqlFieldError => {
      const error: PqlFieldError = { message, path: path.map((at) => (at >= INDEX ? at - INDEX : keys[units.indexOf(at)] ?? '?')) };
      // The field that failed: the last one of the path.
      for (let i = path.length - 1; i >= 0; --i) {
        if (path[i] >= INDEX) continue;
        const field = units.indexOf(path[i]);
        if (field >= 0 && 2 * field + 1 < positions.length) error.locations = [{ line: positions[2 * field], column: positions[2 * field + 1] }];
        break;
      }
      return error;
    });
    // No data bytes: a field that cannot be null failed with nothing nullable above it.
    if (length === 0) return { kind: 'data', data: null, errors };
    try {
      const data = new Reader(this.plan.n, answer, options?.copy === true, this.scalars).at(this.plan.d, 5, 5 + length, 0);
      return { kind: 'data', data: data as Data, errors };
    } catch (e) {
      return wrong(e instanceof RangeError ? NOT_THE_TYPE : `${NOT_THE_TYPE}: ${describe(e)}`, e);
    }
  }

  /**
   * `read`, as the GraphQL response a JSON client expects: `{ data }`, with
   * `errors` when fields failed, or `{ errors: [{ message }] }` when the
   * request was refused or the query is for other definitions. Every integer
   * of 64 bits or more is its decimal digits in a string, whatever its
   * value (never a number that cannot hold it); bytes are a list of numbers.
   */
  readJson(answer: Uint8Array): PqlJsonResponse {
    const read = this.read(answer);
    if (read.kind === 'refused') return { errors: [{ message: read.reason }] };
    if (read.kind === 'otherDefinitions') return { errors: [{ message: OTHER_DEFINITIONS }] };
    const out: PqlJsonResponse = { data: pqlJson(read.data) };
    if (read.errors.length > 0) out.errors = read.errors.map(({ message, locations, path }) => (locations ? { message, locations, path } : { message, path }));
    return out;
  }
}

/** A prepared query, from its artifact (`new PqlTypedQuery`). Throws a `PqlArtifactError`. */
export function pqlQuery<Variables extends object = { readonly [name: string]: unknown }, Data = unknown>(
  artifact: Uint8Array | string, options?: PqlTypedOptions,
): PqlTypedQuery<Variables, Data> {
  return new PqlTypedQuery<Variables, Data>(artifact, options);
}
