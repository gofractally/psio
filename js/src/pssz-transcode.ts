// pssz-transcode.ts — PSSZ bytes straight to JSON / I-JSON text, for a value
// known only by its Schema IR. A port of Rust
// `psio::pssz::dynamic::transcode::JsonTranscoder`.
//
// `PsszType.psszToJson` decodes the bytes into a value tree and then writes
// the tree. A `PsszJsonTranscoder` reads the type once (the constructor) and
// then walks the bytes of each value, writing its text as it goes: no tree.
// It is meant for a client that turns many responses of one type into JSON
// (`readAnswer` of pql.ts).
//
// The text is the text `psszToJson` writes, and the bytes it accepts are the
// bytes `psszToJson` accepts (under the same options). The type is read into
// two kinds of node:
//
// * direct: integers (1 to 256 bits), floats, `bool`, `char`, enums over 8 to
//   64 bits, time values (a time point with an RFC 3339 form, a duration, a
//   monotonic time point), `string` / `utf8` (bounded or not), `hex`,
//   optionals, lists, bounded lists and arrays, tuples, records (extensible
//   or not) with no cap, no `tuple` attribute and no attribute on a member,
//   variants (tagged, and `untagged` where the writer writes them), "box"
//   and custom types with no handler (the inner type), and a custom type
//   whose handler has a text form over a fixed-size wire type of integers
//   (the codec decodes that value and runs the checks; the handler writes);
// * deferred: everything else (maps and sets, bit types, nested values,
//   "json" values, a record with a cap or with a member bound / integer
//   form / order constraint, an argument list, a list of zero-size elements,
//   a handler with a `check` and no text form, a handler with a text form
//   over anything else (a string, an extensible record), a custom type
//   under a strict registry that has no handler). A deferred node's bytes
//   are decoded and written by the codec `psszToJson` uses, so its text and
//   its errors are that function's.
//
// A type that is recursive, or nests deeper than half the codec's depth
// limit, or is read under an explicit width profile, or carries root
// constraints (a method result), is deferred whole: `toJson` is then exactly
// `psszToJson`. With that, no depth limit can be reached in a direct node,
// and a deferred node may start its own count.
//
// Every read is bounds-checked: malformed bytes are a `PsszError`.

import {
  Codec, MAX_DEPTH, Node, PsszError, defaultReadLimits, setField, utf8Decode, utf8Valid, validating,
  type DecodeContext, type PsszCustomHandler, type PsszReadLimits,
} from './pssz-core.js';
import { formatFloat, jsonKinds, valueToJson, writeString, type JsonFormat } from './pssz-json.js';
import type { PsszToJsonOptions, PsszType } from './pssz.js';
import { timeTextOf } from './time.js';

const enum Op {
  Int32, Int64, IntWide, TimePoint, Enum32, Enum64, Float, Bool, Char, Text, Hex, CustomText,
  Option, ListFixed, ListVariable, Record, Variant, Deferred,
}

// A name whose JSON string the writer refuses (a noncharacter under I-JSON).
const NO_TEXT = Symbol('no text');
type EnumText = string | typeof NO_TEXT;

interface Field {
  /** What precedes the value: `"name":` (a record) or nothing (a tuple), after a comma from the second on. */
  lead: string;
  t: T;
  /** Bytes in the fixed region: the inline size, or the width of an offset slot. */
  size: number;
  variable: boolean;
  optional: boolean;
  /** An optional member: its `None` is one zero byte (else: no bytes). */
  selector: boolean;
  /** Byte position in the fixed region. */
  at: number;
  /** The next field with an offset slot, whose offset ends this payload; -1: none. */
  next: number;
}

/** One node of the prepared type. */
class T {
  // Int*, Enum*, Float, CustomText: byte size. ListFixed: element size.
  size = 0;
  bits = 0;
  signed = false;
  // Option, List*: the payload / element.
  child: T | null = null;
  selector = false;
  // ListVariable, Record: the offset width.
  w = 0;
  // List*: `bounded` (a bounded list or an array), `exact` (an array).
  bounded = false;
  exact = false;
  count = 0;
  // Record (and tuple).
  fields: Field[] = [];
  known = 0;
  stable = false;
  open = '';
  close = '';
  // Variant: per alternative, its node and the text around it.
  members: T[] = [];
  leads: string[] = [];
  // Enum.
  names32: Map<number, EnumText> | null = null;
  names64: Map<bigint, EnumText> | null = null;
  // Text, Hex: the node (its byte container's bound). CustomText, Deferred: the node as written.
  node: Node | null = null;
  handler: PsszCustomHandler | null = null;
  // CustomText: how to read the handler's value; null: the codec reads it.
  plan: Plan | null = null;
  constructor(readonly op: Op) {}
}

/**
 * The value of a fixed-size type of integers, `bool` and `char`, read as
 * `Codec.decodeAt` reads it: for the text handler of a custom type.
 */
interface Plan {
  kind: 'int' | 'bool' | 'char' | 'array' | 'record';
  size: number;
  bits: number;
  signed: boolean;
  count: number;
  child: Plan | null;
  names: string[];
  fields: Plan[];
}

function malformed(what: string): never {
  throw new PsszError('bytes', `pssz transcode: ${what}`);
}
function noText(what: string): never {
  throw new PsszError('value', what);
}

function jsonString(s: string, nonchar: boolean): string {
  const out: string[] = [];
  writeString(out, s, nonchar);
  return out[0];
}

// ── Reading the type ────────────────────────────────────────────────────────

const RECURSIVE = Infinity;

/**
 * The deepest nesting below `node`, every node counted (a wrapper too):
 * no depth counter of the codec or of the writer advances faster. Infinity
 * for a recursive type.
 */
function heightOf(node: Node, memo: Map<Node, number>): number {
  const known = memo.get(node);
  if (known !== undefined) return known; // in progress: RECURSIVE
  memo.set(node, RECURSIVE);
  let below = -1;
  const child = (next: Node | undefined) => {
    if (next) below = Math.max(below, heightOf(next, memo));
  };
  child(node.textChild);
  child(node.inner);
  for (const member of node.members) child(member.text);
  const height = below + 1;
  memo.set(node, height);
  return height;
}

// A fixed-size type made of integers, `bool` and `char` only: decoding the
// encoding of a decoded value gives that value again.
function plainFixed(node: Node, depth: number): boolean {
  if (depth > MAX_DEPTH) return false;
  switch (node.kind) {
    case 'int':
      return !node.time;
    case 'bool':
    case 'char':
      return true;
    case 'array':
      return node.count > 0n && Number.isFinite(node.countNum) && plainFixed(node.child, depth + 1);
    case 'record':
      return node.stable && node.cap === null && node.tuple === null && node.members.length > 0 &&
        node.members.every((m) => !m.bound && !m.order && plainFixed(m.node, depth + 1));
    default:
      return false;
  }
}

// The plan of `ref` (a type as written, `plainFixed` on the wire), or null
// when a wrapper on the way has something to say about the value (a check,
// a strict registry): then the codec reads it.
function planOf(codec: Codec, ref: Node): Plan | null {
  for (let hops = 0; ref.kind === 'custom'; ++hops) {
    if (hops > 64 || !ref.inner) return null;
    if (!ref.boxed && (ref.handler ? typeof ref.handler.check === 'function' : codec.requireHandlers)) return null;
    ref = ref.inner;
  }
  const plan: Plan = {
    kind: ref.kind as Plan['kind'], size: codec.layout(ref).size, bits: ref.bits, signed: ref.signed, count: 0,
    child: null, names: [], fields: [],
  };
  if (ref.kind === 'array') {
    plan.count = ref.countNum;
    if (!(plan.child = planOf(codec, ref.textChild))) return null;
  } else if (ref.kind === 'record')
    for (const member of ref.members) {
      const field = planOf(codec, member.text);
      if (!field) return null;
      plan.names.push(member.name);
      plan.fields.push(field);
    }
  return plan;
}

// The value of `plan` in the `plan.size` bytes at `at`.
function planValue(plan: Plan, b: Uint8Array, at: number): unknown {
  switch (plan.kind) {
    case 'int': {
      const size = plan.size;
      if (size <= 4) {
        let raw = offset(b, at, size);
        if (plan.bits === 1 && raw !== 0 && raw !== (plan.signed ? 0xff : 1)) malformed('a one-bit integer out of range');
        if (plan.signed && b[at + size - 1] & 0x80) raw -= 2 ** (size * 8);
        return raw;
      }
      let raw = 0n;
      for (let i = size - 1; i >= 0; --i) raw = (raw << 8n) | BigInt(b[at + i]);
      return plan.signed ? BigInt.asIntN(size * 8, raw) : raw;
    }
    case 'bool':
      if (b[at] > 1) malformed('a bool that is not 0 or 1');
      return b[at] === 1;
    case 'char':
      return b[at];
    case 'array': {
      const child = plan.child!;
      const out: unknown[] = [];
      for (let i = 0; i < plan.count; ++i, at += child.size) out.push(planValue(child, b, at));
      return out;
    }
    case 'record': {
      const out: Record<string, unknown> = {};
      for (let i = 0; i < plan.fields.length; ++i) {
        setField(out, plan.names[i], planValue(plan.fields[i], b, at));
        at += plan.fields[i].size;
      }
      return out;
    }
  }
}

class Builder {
  direct = 0;
  deferred = 0;
  private readonly memo = new Map<Node, T>();
  constructor(
    private readonly codec: Codec, private readonly ijson: boolean, private readonly ambiguousUntagged: boolean,
  ) {}

  private defer(node: Node): T {
    ++this.deferred;
    const t = new T(Op.Deferred);
    t.node = node;
    return t;
  }

  /** The node of `ref` (a type as written). Whatever cannot be prepared is deferred. */
  node(ref: Node): T {
    const known = this.memo.get(ref);
    if (known) return known;
    const before = [this.direct, this.deferred];
    let built: T | null;
    try {
      built = this.build(ref);
    } catch (e) {
      // The codec refuses something about the type (a layout, a width), or a
      // name has no JSON text: `psszToJson` decides what that means.
      if (!(e instanceof PsszError)) throw e;
      [this.direct, this.deferred] = before;
      built = null;
    }
    if (built) ++this.direct;
    const t = built ?? this.defer(ref);
    this.memo.set(ref, t);
    return t;
  }

  // The direct node of `ref`, or null: deferred.
  private build(ref: Node): T | null {
    const codec = this.codec;
    switch (ref.kind) {
      case 'int': {
        const { bits, size } = ref;
        if (ref.time?.point) {
          // RFC 3339 text; a unit that has none is the writer's error.
          if (ref.timeDigits < 0) return null;
          const t = new T(Op.TimePoint);
          t.size = size;
          t.signed = ref.signed;
          t.node = ref;
          return t;
        }
        // (a duration or a monotonic time point is its tick count)
        if (ref.enumerators) {
          if (bits < 8 || bits > 64) return null;
          const t = new T(bits <= 32 ? Op.Enum32 : Op.Enum64);
          t.size = size;
          t.bits = bits;
          t.signed = ref.signed;
          // A listed value is its first name. The key is the value as the
          // bytes hold it: the number (32 bits and under), the 64 raw bits.
          if (bits <= 32) t.names32 = new Map();
          else t.names64 = new Map();
          for (const member of ref.enumerators) {
            let text: EnumText;
            try {
              text = jsonString(member.name, this.ijson);
            } catch (e) {
              if (!(e instanceof PsszError)) throw e;
              text = NO_TEXT;
            }
            if (bits === 64) {
              if (!t.names64!.has(member.value)) t.names64!.set(member.value, text);
              continue;
            }
            // The integer of the type whose 64 two's-complement bits are `member.value`.
            const value = ref.signed ? BigInt.asIntN(64, member.value) : member.value;
            const half = 1n << BigInt(bits - 1);
            if (ref.signed ? value < -half || value >= half : value >= 1n << BigInt(bits)) continue;
            if (!t.names32!.has(Number(value))) t.names32!.set(Number(value), text);
          }
          return t;
        }
        const t = new T(bits <= 32 ? Op.Int32 : bits === 64 ? Op.Int64 : Op.IntWide);
        t.size = size;
        t.bits = bits;
        t.signed = ref.signed;
        return t;
      }
      case 'float': {
        const t = new T(Op.Float);
        t.size = ref.size;
        return t;
      }
      case 'bool':
        return new T(Op.Bool);
      case 'char':
        return new T(Op.Char);
      case 'string':
      case 'hex': {
        if (ref.json) return null;
        const t = new T(ref.kind === 'hex' ? Op.Hex : Op.Text);
        t.node = ref;
        return t;
      }
      case 'option': {
        const t = new T(Op.Option);
        t.selector = codec.canBeEmpty(ref.child);
        t.child = this.node(ref.textChild);
        return t;
      }
      case 'list':
      case 'array': {
        if (ref.assoc) return null;
        const layout = codec.layout(ref.child);
        if (layout.fixed && layout.size === 0) return null;
        if (ref.exact && !Number.isFinite(ref.countNum)) return null;
        const t = new T(layout.fixed ? Op.ListFixed : Op.ListVariable);
        t.size = layout.size;
        t.w = layout.fixed ? 0 : codec.widthOf(ref, null, null);
        t.bounded = ref.bounded;
        t.exact = ref.exact;
        t.count = ref.countNum;
        t.child = this.node(ref.textChild);
        return t;
      }
      case 'tuple':
      case 'record': {
        const record = ref.kind === 'record';
        if (record && (ref.cap !== null || ref.tuple !== null)) return null;
        for (const member of ref.members)
          if (member.bound || member.order || member.jsonInt !== 'natural' || member.ijsonInt !== 'natural') return null;
        const t = new T(Op.Record);
        t.w = codec.widthOf(ref, null, null);
        t.stable = record && ref.stable;
        t.open = record ? '{' : '[';
        t.close = record ? '}' : ']';
        const layouts = codec.fieldLayouts(ref, t.w);
        let at = 0;
        ref.members.forEach((member, i) => {
          const layout = layouts[i];
          // An optional member is an Option on the wire.
          const selector = layout.optional && codec.canBeEmpty(member.node.child);
          const key = record ? jsonString(member.name, false) + ':' : '';
          t.fields.push({
            lead: i ? ',' + key : key, t: this.node(member.text), size: layout.fixedSize, variable: layout.variable,
            optional: layout.optional, selector, at, next: -1,
          });
          at += layout.fixedSize;
        });
        if (!Number.isSafeInteger(at)) return null;
        t.known = at;
        let next = -1;
        for (let i = t.fields.length - 1; i >= 0; --i) {
          t.fields[i].next = next;
          if (t.fields[i].variable) next = i;
        }
        return t;
      }
      case 'variant': {
        if (ref.untagged && !this.ambiguousUntagged) {
          // The writer refuses alternatives a reader could not tell apart.
          let all = 0;
          for (const member of ref.members) {
            const kinds = jsonKinds(member.text);
            if (kinds & all) return null;
            all |= kinds;
          }
        }
        const t = new T(Op.Variant);
        ref.members.forEach((member, i) => {
          t.leads.push(ref.untagged ? '' : this.ijson ? '{' + jsonString(member.name, false) + ':' : `[${i},`);
          t.members.push(this.node(member.text));
        });
        t.close = ref.untagged ? '' : this.ijson ? '}' : ']';
        return t;
      }
      case 'custom': {
        // "box", and a custom type that neither presents nor checks its
        // value: the inner type.
        if (ref.boxed) return this.through(ref.inner!);
        const handler = ref.handler;
        if (!handler) return codec.requireHandlers ? null : this.through(ref.inner!);
        // A check alone: the codec runs it, and writes the inner type.
        if (!handler.toText) return typeof handler.check === 'function' ? null : this.through(ref.inner!);
        // A text form over a fixed-size wire type of integers: the value the
        // handler is given is the value the codec decodes (the writer's
        // round trip through the encoding changes nothing), and the codec
        // runs the checks on the way.
        if (!plainFixed(codec.wireOf(ref).node, 0)) return null;
        const t = new T(Op.CustomText);
        t.node = ref;
        t.handler = handler;
        t.size = codec.layout(codec.wireOf(ref).node).size;
        t.plan = planOf(codec, ref.inner!);
        return t;
      }
      default:
        return null; // nested values, bit types
    }
  }

  // A wrapper that adds nothing to the bytes or the text: its inner node.
  // (`node` counts it; a deferred inner type is deferred as itself.)
  private through(inner: Node): T | null {
    const t = this.node(inner);
    if (t.op === Op.Deferred) {
      --this.deferred;
      return null;
    }
    --this.direct;
    return t;
  }
}

// ── Reading the bytes ───────────────────────────────────────────────────────

function offset(b: Uint8Array, at: number, w: number): number {
  if (w === 4) return (b[at] | (b[at + 1] << 8) | (b[at + 2] << 16)) + b[at + 3] * 0x1000000;
  if (w === 2) return b[at] | (b[at + 1] << 8);
  if (w === 1) return b[at];
  let out = 0;
  for (let i = 0; i < w; ++i) out += b[at + i] * 2 ** (8 * i);
  return out;
}

const HEX_UPPER = '0123456789ABCDEF';
const SAFE = (1n << 53n) - 1n;

/** One value being written. */
class Run {
  s = '';
  private view: DataView | null = null;
  private readonly ctx: DecodeContext;
  constructor(
    private readonly b: Uint8Array, private readonly codec: Codec, private readonly format: JsonFormat,
    private readonly allowUnknown: boolean, private readonly ambiguousUntagged: boolean,
    limits?: PsszReadLimits,
  ) {
    // One budget for the value: every node given to the codec reads under it.
    this.ctx = { allowUnknown, hasUnknown: false, jsonText: true, limits: limits ?? defaultReadLimits() };
  }

  // 64 bits at `at` as text: a string beyond 2^53 - 1 under I-JSON.
  private int64(at: number, signed: boolean): string {
    const b = this.b;
    const lo = (b[at] | (b[at + 1] << 8) | (b[at + 2] << 16)) + b[at + 3] * 0x1000000;
    const top = b[at + 4] | (b[at + 5] << 8) | (b[at + 6] << 16) | (b[at + 7] << 24);
    const hi = signed ? top : top >>> 0;
    // Exact as a double, and within the safe range.
    if (hi <= 0x1fffff && hi > -0x200000) return String(hi * 0x100000000 + lo);
    const value = (BigInt(hi) << 32n) | BigInt(lo);
    return this.format === 'ijson' && (value > SAFE || value < -SAFE) ? `"${value}"` : value.toString();
  }

  // A string of the bytes [start, end).
  private text(node: Node, start: number, end: number): string {
    const b = this.b;
    this.codec.boundBytes(node.child, end - start, malformed);
    let plain = true;
    for (let i = start; i < end; ++i) {
      const c = b[i];
      if (c < 0x20 || c >= 0x80 || c === 34 || c === 92) {
        plain = false;
        break;
      }
    }
    if (plain) {
      // ASCII with nothing to escape: the bytes between quotes.
      if (end - start <= 32) {
        let out = '"';
        for (let i = start; i < end; ++i) out += ASCII[b[i]];
        return out + '"';
      }
      return '"' + utf8Decode(b, start, end) + '"';
    }
    if (!utf8Valid(b, start, end)) malformed('a string that is not valid UTF-8');
    return jsonString(utf8Decode(b, start, end), this.format === 'ijson');
  }

  emit(t: T, start: number, end: number): void {
    const b = this.b;
    const size = end - start;
    switch (t.op) {
      case Op.Int32: {
        if (size !== t.size) malformed('an integer of the wrong size');
        let raw = offset(b, start, size);
        if (t.bits === 1 && raw !== 0 && raw !== (t.signed ? 0xff : 1)) malformed('a one-bit integer out of range');
        if (t.signed && b[end - 1] & 0x80) raw -= 2 ** (size * 8);
        this.s += raw;
        return;
      }
      case Op.Int64:
        if (size !== 8) malformed('an integer of the wrong size');
        this.s += this.int64(start, t.signed);
        return;
      case Op.IntWide: {
        // 128 / 256 bits: a decimal string under I-JSON, a bare number under JSON.
        if (size !== t.size) malformed('an integer of the wrong size');
        let raw = 0n;
        for (let i = end - 1; i >= start; --i) raw = (raw << 8n) | BigInt(b[i]);
        if (t.signed) raw = BigInt.asIntN(size * 8, raw);
        this.s += this.format === 'ijson' ? `"${raw}"` : raw.toString();
        return;
      }
      case Op.TimePoint: {
        if (size !== t.size) malformed('a time point of the wrong size');
        let ticks: bigint;
        if (size <= 4) {
          let raw = offset(b, start, size);
          if (t.signed && b[end - 1] & 0x80) raw -= 2 ** (size * 8);
          ticks = BigInt(raw);
        } else {
          ticks = 0n;
          for (let i = end - 1; i >= start; --i) ticks = (ticks << 8n) | BigInt(b[i]);
          if (t.signed) ticks = BigInt.asIntN(64, ticks);
        }
        const text = timeTextOf(ticks, t.node!.timeDigits);
        if (typeof text === 'string') noText(text);
        this.s += '"' + text.text + '"';
        return;
      }
      case Op.Enum32: {
        if (size !== t.size) malformed('an enum of the wrong size');
        let raw = offset(b, start, size);
        if (t.signed && b[end - 1] & 0x80) raw -= 2 ** (size * 8);
        const name = t.names32!.get(raw);
        if (name === NO_TEXT) noText('ijson: string holds a Unicode noncharacter');
        this.s += name === undefined ? String(raw) : name;
        return;
      }
      case Op.Enum64: {
        if (size !== 8) malformed('an enum of the wrong size');
        let raw = 0n;
        for (let i = end - 1; i >= start; --i) raw = (raw << 8n) | BigInt(b[i]);
        const name = t.names64!.get(raw);
        if (name === NO_TEXT) noText('ijson: string holds a Unicode noncharacter');
        this.s += name === undefined ? this.int64(start, t.signed) : name;
        return;
      }
      case Op.Float: {
        if (size !== t.size) malformed('a float of the wrong size');
        const view = (this.view ??= new DataView(b.buffer, b.byteOffset, b.length));
        const value = size === 4 ? view.getFloat32(start, true) : view.getFloat64(start, true);
        if (!Number.isFinite(value)) noText(`${this.format}: non-finite float has no JSON text`);
        this.s += formatFloat(value, size === 4);
        return;
      }
      case Op.Bool:
        if (size !== 1 || b[start] > 1) malformed('a bool that is not 0 or 1');
        this.s += b[start] === 1 ? 'true' : 'false';
        return;
      case Op.Char:
        if (size !== 1) malformed('a char of the wrong size');
        this.s += b[start];
        return;
      case Op.Text:
        this.s += this.text(t.node!, start, end);
        return;
      case Op.Hex: {
        this.codec.boundBytes(t.node!.child, size, malformed);
        if (this.format === 'ijson') {
          let text = '"';
          for (let i = start; i < end; ++i) text += HEX_UPPER[b[i] >> 4] + HEX_UPPER[b[i] & 15];
          this.s += text + '"';
          return;
        }
        let text = '[';
        for (let i = start; i < end; ++i) text += i > start ? ',' + b[i] : b[i];
        this.s += text + ']';
        return;
      }
      case Op.CustomText: {
        let value: unknown;
        const plan = t.plan;
        if (plan) {
          // Nothing below checks the value; this type's own check runs here.
          if (size !== t.size) malformed('a custom value of the wrong size');
          value = planValue(plan, b, start);
          this.codec.checkCustom(t.node!, value, (message, invariant) => {
            throw new PsszError('bytes', message, undefined, invariant);
          });
        } else value = this.codec.decodeAt(t.node!, b, start, end, 0, this.ctx);
        let text: unknown;
        try {
          text = t.handler!.toText!(value);
        } catch {
          return noText('json: custom handler has no text for the value');
        }
        if (typeof text !== 'string') return noText('json: custom handler has no text for the value');
        this.s += jsonString(text, this.format === 'ijson');
        return;
      }
      case Op.Option:
        if (t.selector) {
          if (size === 0) malformed('an optional without its selector');
          if (b[start] === 0) {
            if (size !== 1) malformed('bytes after an empty optional');
            this.s += 'null';
            return;
          }
          if (b[start] !== 1) malformed('an optional selector that is not 0 or 1');
          ++start;
        } else if (size === 0) {
          this.s += 'null';
          return;
        }
        return this.emit(t.child!, start, end);
      case Op.ListFixed: {
        const each = t.size;
        let count: number;
        if (t.exact) count = t.count;
        else {
          if (size % each) malformed('a list that is not a whole number of elements');
          count = size / each;
        }
        if (t.bounded && (t.exact ? count !== t.count : count > t.count)) malformed('a sequence past its bound');
        if (count * each !== size) malformed('an array of the wrong size');
        const child = t.child!;
        this.s += '[';
        for (let i = 0, at = start; i < count; ++i, at += each) {
          if (i) this.s += ',';
          this.emit(child, at, at + each);
        }
        this.s += ']';
        return;
      }
      case Op.ListVariable: {
        const w = t.w;
        let count: number;
        if (t.exact) count = t.count;
        else if (size === 0) count = 0;
        else {
          if (w > size) malformed('a list offset table cut short');
          const first = offset(b, start, w);
          if (!first || first % w || first > size) malformed('a malformed list offset table');
          count = first / w;
        }
        if (t.bounded && (t.exact ? count !== t.count : count > t.count)) malformed('a sequence past its bound');
        if (count > Math.floor(size / w) || (!count && size)) malformed('a malformed list offset table');
        const child = t.child!;
        const table = count * w;
        let previous = table;
        this.s += '[';
        for (let i = 0; i < count; ++i) {
          const begin = offset(b, start + i * w, w);
          const stop = i + 1 < count ? offset(b, start + (i + 1) * w, w) : size;
          if ((!i && begin !== table) || begin < previous || begin > stop || stop > size)
            malformed('list offsets out of order');
          if (i) this.s += ',';
          this.emit(child, start + begin, start + stop);
          previous = begin;
        }
        this.s += ']';
        return;
      }
      case Op.Record:
        return this.record(t, start, end);
      case Op.Variant: {
        if (size === 0) malformed('a variant without its selector');
        const selector = b[start];
        if (selector >= t.members.length) malformed('a variant selector out of range');
        this.s += t.leads[selector];
        this.emit(t.members[selector], start + 1, end);
        this.s += t.close;
        return;
      }
      case Op.Deferred: {
        const node = t.node!;
        const value = this.codec.decodeAt(node, b, start, end, 0, this.ctx);
        this.s += valueToJson(this.codec, node, this.format, value, false, this.ambiguousUntagged);
        return;
      }
    }
  }

  // A record or a tuple: `Codec.recordSpans`, a field at a time.
  private record(t: T, start: number, end: number): void {
    const b = this.b;
    const { w, fields, known, stable } = t;
    const count = fields.length;
    // `fixedSize`: the bytes of the fixed region the writer wrote.
    let fixedStart = start;
    let fixedSize = known;
    if (!stable) {
      if (end - start < w) malformed('a record header cut short');
      fixedSize = offset(b, start, w);
      fixedStart += w;
    }
    const payload = end - fixedStart;
    if (fixedSize > payload) malformed('a record header past the end of the record');
    const unknown = fixedSize > known;
    if (unknown) {
      if ((fixedSize - known) % w !== 0) malformed('a record header that cuts an unknown field');
      if (!this.allowUnknown) malformed('a record with fields its type does not list');
    }
    // Offsets ascend, and the first is the end of the fixed region.
    let previous = fixedSize;
    let seen = false;
    let cursor = 0;
    let missing = false;
    this.s += t.open;
    for (let i = 0; i < count; ++i) {
      const field = fields[i];
      this.s += field.lead;
      if (missing || field.size > fixedSize - cursor) {
        // Not written: a pruned trailing optional.
        if (cursor !== fixedSize) malformed('a record header that cuts a field');
        if (!field.optional || stable) malformed('a record without a required field');
        missing = true;
        this.s += 'null';
        continue;
      }
      if (!field.variable) {
        this.emit(field.t, fixedStart + cursor, fixedStart + cursor + field.size);
        cursor += field.size;
        continue;
      }
      const begin = offset(b, fixedStart + cursor, w);
      if (begin > payload || begin < previous || (!seen && begin !== fixedSize)) malformed('record offsets out of order');
      seen = true;
      previous = begin;
      // The payload ends where the next one starts: the next written field
      // with a slot, else the first unknown slot, else the end.
      let stop = payload;
      const next = field.next;
      if (next >= 0 && fields[next].at + w <= fixedSize) stop = offset(b, fixedStart + fields[next].at, w);
      else if (unknown) stop = offset(b, fixedStart + known, w);
      if (stop < begin || stop > payload) malformed('record offsets out of order');
      const from = fixedStart + begin;
      const to = fixedStart + stop;
      // Pruning is mandatory: the last slot a writer emits is never an
      // absent optional. A frame with unknown appended slots is not judged.
      if (
        field.optional && !stable && !unknown &&
        !(i + 1 < count && fields[i + 1].at + fields[i + 1].size <= fixedSize) &&
        (field.selector ? to - from === 1 && b[from] === 0 : to === from)
      )
        malformed('a trailing absent optional that was not pruned');
      this.emit(field.t, from, to);
      cursor += w;
    }
    if (unknown)
      for (let at = known; at < fixedSize; at += w) {
        const begin = offset(b, fixedStart + at, w);
        if (begin > payload || begin < previous || (!seen && begin !== fixedSize)) malformed('record offsets out of order');
        seen = true;
        previous = begin;
      }
    if (!seen && payload !== fixedSize) malformed('bytes after the last field of a record');
    this.s += t.close;
  }
}

const ASCII: string[] = Array.from({ length: 128 }, (_, i) => String.fromCharCode(i));

/**
 * A type prepared for `toJson`: PSSZ bytes straight to JSON / I-JSON text.
 * The text, and the bytes that are refused, are those of
 * `type.psszToJson(bytes, format, options)`; only the error messages differ.
 * Build it once per type and use it for every value.
 */
export class PsszJsonTranscoder {
  private readonly codec: Codec;
  // null: the whole type is given to `psszToJson`.
  private readonly root: T | null;
  private readonly counts: { direct: number; deferred: number };
  private readonly allowUnknown: boolean;
  private readonly ambiguousUntagged: boolean;

  constructor(
    private readonly type: PsszType, private readonly format: JsonFormat = 'ijson',
    private readonly options?: PsszToJsonOptions,
  ) {
    if (format !== 'json' && format !== 'ijson') throw new PsszError('schema', 'pssz transcode: format must be "json" or "ijson"');
    const { codec, ref, root } = type.internals;
    this.codec = codec;
    this.allowUnknown = !options?.rejectUnknown;
    this.ambiguousUntagged = options?.ambiguousUntagged ?? false;
    // The depth limits of the codec and of the writer count the levels of
    // one value. A deferred node starts that count again, so a type that
    // can nest near the limit (a recursive type) is deferred whole: then
    // the limit is `psszToJson`'s, exactly.
    if (codec.W !== 0 || root !== null || heightOf(ref, new Map()) > MAX_DEPTH / 2) {
      this.root = null;
      this.counts = { direct: 0, deferred: 1 };
      return;
    }
    const builder = new Builder(codec, format === 'ijson', this.ambiguousUntagged);
    const built = builder.node(ref);
    this.counts = { direct: builder.direct, deferred: builder.deferred };
    this.root = built.op === Op.Deferred ? null : built;
  }

  /**
   * How many nodes of the type are written directly, and how many are given
   * to the codec of `psszToJson`.
   */
  get nodes(): { direct: number; deferred: number } {
    return { ...this.counts };
  }

  /** The JSON / I-JSON text of the value `bytes`. Throws a `PsszError` for bytes `psszToJson` refuses. */
  /**
   * `limits`: what this read may do (`PsszReadLimits`, counted down in the
   * object given); absent, those of the options the transcoder was made
   * with, else the defaults, for this read alone.
   */
  toJson(bytes: Uint8Array, limits?: PsszReadLimits): string {
    const root = this.root;
    limits ??= this.options?.limits;
    if (root === null) return this.type.psszToJson(bytes, this.format, limits ? { ...this.options, limits } : this.options);
    try {
      if (!(bytes instanceof Uint8Array)) throw new PsszError('bytes', 'pssz: input must be a Uint8Array');
      // A subclass (a Node Buffer) slices into views; decoded bytes must be copies.
      const input = bytes.constructor === Uint8Array ? bytes : new Uint8Array(bytes.buffer, bytes.byteOffset, bytes.length);
      return validating(() => {
        const run = new Run(input, this.codec, this.format, this.allowUnknown, this.ambiguousUntagged, limits);
        run.emit(root, 0, input.length);
        return run.s;
      });
    } catch (e) {
      if (e instanceof PsszError) throw e;
      throw new PsszError('internal', e instanceof Error ? `${e.name}: ${e.message}` : String(e));
    }
  }
}
