// pssz-view.ts — read views over PSSZ bytes.
//
// A view reads a value in place: a record view finds one field from the
// record's header and slots, a list view one element from its offset table,
// and nothing else is touched or allocated. Scalars and text are returned as
// values; bytes and raw strings as subarrays of the input (no copy); records,
// tuples, lists and variants as further views. A pair is a tuple; a map is
// the list of its [key, value] entries and a set the list of its elements
// (`ListView`, in wire order: ascending by key); a nested value is the view
// of its inner value over the inner bytes; a transparent or custom type is
// its member's / wire type's view.
//
// A validatedView checks the full frame first and carries the index computed
// by that walk. Accessing a field consults the saved offsets. A plain
// view checks what it reads and nothing more: every frame on the path to
// an accessed value (header, slot, offset, selector, span) and the value
// itself, with the same errors as `decode`. It does not see the fields it is
// not asked for, so rules that need the whole value (trailing optionals
// pruned, member length bounds, unknown-field policy) are those of
// `validate` / `decode`; `toValue()` applies them to the subtree it decodes.
// The same goes for the order of a map / set and for the invariants of
// custom types (the `check` of a handler): a view does not run them,
// `toValue()` does.
//
// PSSZ has no in-place mutation: an encoding is canonical, offset widths are
// derived from the type, and trailing absent optionals are pruned, so
// changing a value means decode -> modify -> encode.
//
// This file is internal. The public API is `pssz.ts`.

import { Codec, Node, PsszError, boundCount, wrapSome, type DecodeContext, type ViewIndex } from './pssz-core.js';
import type { PsszDecodeOptions } from './pssz.js';

function bytesError(message: string): never {
  throw new PsszError('bytes', message);
}
function valueError(message: string): never {
  throw new PsszError('value', message);
}

/** A composite value read in place. `T` is the type of the decoded value. */
export abstract class PsszView<T = unknown> {
  /** @internal */
  constructor(
    /** @internal */ protected readonly codec: Codec,
    /** @internal */ protected readonly node: Node,
    /** @internal */ protected readonly input: Uint8Array,
    /** @internal */ protected readonly start: number,
    /** @internal */ protected readonly end: number,
    /** @internal */ protected readonly depth: number,
    /** @internal The type as written: `node` under its custom wrappers. */ protected readonly ref: Node = node,
    /**
     * @internal The position cap of the value (docs/pssz-spec.md 3.6): the
     * explicit cap of the nearest enclosing record, which selects the offset
     * widths of the lists, maps, sets and tuples beneath it.
     */
    protected readonly cap: bigint | null = null,
    /** @internal The `lengthBound` count of the record member this value is. */
    protected readonly memberCount: bigint | null = null,
    /** @internal Only a validated view has an index. All its subviews share it. */
    protected readonly indexData?: ViewIndex,
    /** @internal Position of this frame in the index. */
    protected readonly position = 0,
  ) {}

  /** The encoding of this value: a subarray of the input, not a copy. */
  get bytes(): Uint8Array {
    return this.input.subarray(this.start, this.end);
  }

  /**
   * Decodes this value in full, with everything `decode` checks. Unknown
   * appended optional fields are dropped unless `rejectUnknown`.
   */
  toValue(options?: PsszDecodeOptions): T {
    const ctx: DecodeContext = {
      allowUnknown: !options?.rejectUnknown, hasUnknown: false,
      limits: options?.limits, borrowBytes: options?.borrowBytes,
    };
    return guarded(() => this.codec.decodeAt(
      this.ref, this.input, this.start, this.end, this.depth, ctx, this.cap, this.memberCount,
    )) as T;
  }
}

function guarded<R>(run: () => R): R {
  try {
    return run();
  } catch (e) {
    if (e instanceof PsszError) throw e;
    throw new PsszError('internal', e instanceof Error ? `${e.name}: ${e.message}` : String(e));
  }
}

abstract class MembersView<T> extends PsszView<T> {
  private spans?: number[];

  /** @internal The record frame, parsed once. */
  protected frame(): number[] {
    if (this.indexData) return this.indexData.slots;
    if (this.spans) return this.spans;
    return guarded(() => {
      const { codec, node } = this;
      const record = node.kind === 'record';
      if (record && codec.overCap(node, this.end - this.start))
        bytesError('pssz IR: encoded size exceeds maxDynamicData cap');
      const w = codec.widthOf(node, this.cap);
      const spans: number[] = [];
      codec.recordSpans(this.input, this.start, this.end, w, record && node.stable, codec.fieldLayouts(node, w), spans);
      return (this.spans = spans);
    });
  }

  /** @internal Member `i`: null when the writer did not store it. */
  protected member(i: number): unknown {
    const spans = this.indexData?.slots ?? this.frame();
    const pos = this.position + 1 + 3 * i;
    if (spans[pos] < 0) return null;
    const member = this.node.members[i];
    if (this.indexData && (member.node.kind === 'hex' || (member.node.kind === 'string' && member.node.raw)))
      return this.input.subarray(spans[pos], spans[pos + 1]);
    // A record's members lie beneath its cap, or beneath none.
    return viewAt(
      this.codec, member.text, this.input, spans[pos], spans[pos + 1], this.depth + 1,
      this.codec.capBeneath(this.node, this.cap), boundCount(member.bound), this.indexData, spans[pos + 2],
    );
  }
}

/**
 * A record read in place. `F` maps each field name to what `get` returns for
 * it: a value for a scalar or text, a view for a composite.
 */
export class RecordView<T = unknown, F = Record<string, unknown>> extends MembersView<T> {
  /** One field. Only the record's header and this field are read. */
  get<K extends keyof F & string>(name: K): F[K] {
    const index = this.node.byName!.get(name);
    if (index === undefined) return valueError(`pssz view: no field "${name}"`);
    return this.member(index) as F[K];
  }

  /** The field names of the type, in declaration order. */
  get fields(): string[] {
    return this.node.members.map((m) => m.name);
  }

  /** The writer appended optional fields this type does not know. */
  get hasUnknown(): boolean {
    return this.frame()[this.position] !== 0;
  }
}

/** A tuple read in place. `E` is the tuple of what `at` returns per position. */
export class TupleView<T = unknown, E extends readonly unknown[] = unknown[]> extends MembersView<T> {
  /** The number of elements of the type. */
  get length(): number {
    return this.node.members.length;
  }

  /** One element. */
  at<I extends number>(index: I): E[I] {
    if (!Number.isInteger(index) || index < 0 || index >= this.node.members.length)
      return valueError('pssz view: tuple index out of range');
    return this.member(index) as E[I];
  }
}

/** A list or array read in place. `E` is what `at` returns for an element. */
export class ListView<T = unknown, E = unknown> extends PsszView<T> {
  private count = -1;
  private elementSize = -1; // fixed element size; -1: offset table
  private w = 0;

  private measure(): number {
    if (this.indexData) return this.indexData.slots[this.position];
    if (this.count >= 0) return this.count;
    return guarded(() => {
      const { codec, node } = this;
      const size = this.end - this.start;
      const w = codec.widthOf(node, this.cap, this.memberCount);
      const info = codec.layout(node.child);
      let count: number;
      if (node.exact) {
        if (!Number.isFinite(node.countNum)) bytesError('pssz IR: array count overflow');
        count = node.countNum;
      } else if (size === 0) count = 0;
      else if (info.fixed) {
        if (!info.size || size % info.size) bytesError('pssz IR: fixed list span mismatch');
        count = size / info.size;
      } else {
        if (w > size) bytesError('pssz IR: offset underrun');
        const first = codec.readOffset(this.input, this.start, w);
        if (!first || first % w || first > size) bytesError('pssz IR: invalid list offset table');
        count = first / w;
      }
      if (node.bounded && (node.exact ? count !== node.countNum : count > node.countNum))
        bytesError('pssz IR: sequence bound exceeded');
      if (info.fixed) {
        if (count * info.size !== size) bytesError('pssz IR: fixed sequence span mismatch');
      } else if (count > Math.floor(size / w) || (!count && size)) bytesError('pssz IR: list table span mismatch');
      this.w = w;
      this.elementSize = info.fixed ? info.size : -1;
      return (this.count = count);
    });
  }

  /** The number of elements, from the frame (no element is read). */
  get length(): number {
    return this.measure();
  }

  /** One element. Only its offset-table entries and the element are read. */
  at(index: number): E {
    const count = this.indexData ? this.indexData.slots[this.position] : this.measure();
    if (!Number.isInteger(index) || index < 0 || index >= count)
      return valueError('pssz view: list index out of range');
    if (this.indexData) {
      const { slots } = this.indexData;
      const size = slots[this.position + 1];
      const base = this.position + 2;
      const element = this.node.textChild;
      if (size >= 0) {
        const at = this.start + index * size;
        if (element.kind === 'int' && element.bits === 64)
          return this.indexData.read64(this.input, at, element.signed) as E;
        const child = this.node.indexedChild ? slots[base + (size ? index : 0)] : 0;
        return viewAt(this.codec, element, this.input, at, at + size, this.depth + 1, this.cap, null,
          this.indexData, child) as E;
      }
      const pos = base + 2 * index;
      return viewAt(this.codec, element, this.input, slots[pos], slots[pos + 2], this.depth + 1, this.cap, null,
        this.indexData, slots[pos + 1]) as E;
    }
    return this.lazyAt(index, count);
  }

  private lazyAt(index: number, count: number): E {
    return guarded(() => {
      const { codec, input, start, w } = this;
      const element = this.node.textChild;
      if (this.elementSize >= 0) {
        const at = start + index * this.elementSize;
        return viewAt(codec, element, input, at, at + this.elementSize, this.depth + 1, this.cap) as E;
      }
      const size = this.end - start;
      const begin = codec.readOffset(input, start + index * w, w);
      const stop = index + 1 < count ? codec.readOffset(input, start + (index + 1) * w, w) : size;
      if (begin < count * w || begin > stop || stop > size) bytesError('pssz IR: invalid list offsets');
      return viewAt(codec, element, input, start + begin, start + stop, this.depth + 1, this.cap) as E;
    });
  }

  *[Symbol.iterator](): IterableIterator<E> {
    const count = this.measure();
    for (let i = 0; i < count; ++i) yield this.at(i);
  }
}

/**
 * A variant read in place: `type` is the name of the stored alternative,
 * `value` what it holds (a value or a view).
 */
export class VariantView<T = unknown, K extends string = string, V = unknown> extends PsszView<T> {
  private selector(): number {
    if (this.indexData) return this.indexData.slots[this.position];
    if (this.end === this.start) bytesError('pssz IR: variant selector missing');
    const selector = this.input[this.start];
    if (selector >= this.node.members.length) bytesError('pssz IR: variant selector out of range');
    return selector;
  }

  /** The index of the stored alternative. */
  get index(): number {
    return this.selector();
  }

  get type(): K {
    return this.node.members[this.selector()].name as K;
  }

  get value(): V {
    const member = this.node.members[this.selector()];
    return viewAt(this.codec, member.text, this.input, this.start + 1, this.end, this.depth + 1, this.cap) as V;
  }
}

/**
 * What a view returns for the value of `ref` (a type as written) at
 * `[start, end)`.
 */
export function viewAt(
  codec: Codec, ref: Node, bytes: Uint8Array, start: number, end: number, n: number,
  cap: bigint | null = null, count: bigint | null = null, index?: ViewIndex, pos = 0,
): unknown {
  try {
    return readAt(codec, ref, bytes, start, end, n, cap, count, index, index ? pos : 0);
  } catch (e) {
    if (e instanceof PsszError) throw e;
    throw new PsszError('internal', e instanceof Error ? e.message : String(e));
  }
}

function readAt(
  codec: Codec, ref: Node, bytes: Uint8Array, start: number, end: number, n: number,
  cap: bigint | null, count: bigint | null, index?: ViewIndex, pos = 0,
): unknown {
  if (!index) codec.checkDepth(n, bytesError);
  // A custom type, a box: the view of the wire type.
  const node = ref.kind === 'custom' ? codec.wireOf(ref).node : ref;
  switch (node.kind) {
    case 'int':
      if (index && node.size === 8) return index.read64(bytes, start, node.signed);
      break;
    case 'record':
      return new RecordView(codec, node, bytes, start, end, n, ref, cap, count, index, pos);
    case 'tuple':
      return new TupleView(codec, node, bytes, start, end, n, ref, cap, count, index, pos);
    case 'list':
    case 'array':
      return new ListView(codec, node, bytes, start, end, n, ref, cap, count, index, pos);
    case 'variant':
      return new VariantView(codec, node, bytes, start, end, n, ref, cap, count, index, pos);
    case 'nested':
      // The view of the inner value over the inner bytes (the automatic
      // profile, one node level below, a root of its own: no position
      // cap reaches into it); opaque: the bytes.
      if (codec.isOpaque(node)) {
        if (!index && end > start) codec.checkDepth(n + 1, bytesError);
        return bytes.subarray(start, end);
      }
      return viewAt(codec.auto, node.textChild, bytes, start, end, n + 1, null, null, index, pos);
    case 'option': {
      if (index) {
        const at = index.slots[pos];
        return at < 0 ? null : wrapSome(node, viewAt(codec, node.textChild, bytes, at, end, n + 1, cap, count, index, pos + 1));
      }
      const size = end - start;
      if (codec.canBeEmpty(node.child)) {
        if (size === 0) bytesError('pssz IR: optional selector missing');
        if (bytes[start] === 0) {
          if (size !== 1) bytesError('pssz IR: trailing None bytes');
          return null;
        }
        if (bytes[start] !== 1) bytesError('pssz IR: invalid optional selector');
        ++start;
      } else if (size === 0) return null;
      return wrapSome(node, viewAt(codec, node.textChild, bytes, start, end, n + 1, cap, count));
    }
    case 'hex':
      if (!index) codec.boundBytes(node.child, end - start, bytesError);
      if (!index && end > start) codec.checkDepth(n + 1, bytesError);
      return bytes.subarray(start, end);
    case 'string':
      if (node.raw) {
        if (!index) codec.boundBytes(node.child, end - start, bytesError);
        return bytes.subarray(start, end);
      }
      break;
    default:
      break;
  }
  // Scalars, text and bit types: the value itself (no handler runs).
  return scalar(codec, node, bytes, start, end, n);
}

function scalar(codec: Codec, node: Node, bytes: Uint8Array, start: number, end: number, n: number) {
  return codec.quietly(() => codec.decodeAt(node, bytes, start, end, n, { allowUnknown: true, hasUnknown: false }));
}
