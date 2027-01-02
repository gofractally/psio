// A synchronous, reusable reader. A cursor is a borrowed position within
// one invocation of read(). Only accessed paths acquire cursor objects.
import {
  Codec, Node, PsszError, ViewIndex, validating, type DecodeContext, type PsszReadLimits,
} from './pssz-core.js';

export interface PsszCursor {
  /** Lookup by schema name. Use optional() for an optional field. */
  get(name: string): PsszCursor;
  /** List, array or tuple length. */
  readonly length: number;
  at(index: number): PsszCursor;
  /** Return null for an absent optional, including a pruned field. */
  optional(): PsszCursor | null;
  /** The selected variant name. */
  readonly tag: string;
  /** The selected variant value or the inside of a typed nested encoding. */
  inner(): PsszCursor;
  /** Length of this value's encoding in the input. */
  readonly byteLength: number;
  byte(offset: number): number;
  /** Read one little-endian 16-bit word entirely within this span. */
  uint16(offset: number): number;
  /** Read one little-endian 32-bit word entirely within this span. */
  uint32(offset: number): number;
  /** A 64-bit integer, interpreted according to the schema. */
  bigint(): bigint;
  equals(bytes: Uint8Array): boolean;
  /** Creates a new subarray. Copy explicitly before retaining its bytes. */
  bytes(): Uint8Array;
}

type SyncVisit<R> = (root: PsszCursor) => R extends PromiseLike<unknown> ? never : R;

export interface PsszReader {
  /**
   * Validate before invoking visit. All cursors are valid only for this
   * synchronous callback. Do not retain any of them, even across an await.
   * For independently held views use validatedView instead.
   */
  read<R>(bytes: Uint8Array, visit: SyncVisit<R>, limits?: PsszReadLimits): R;
}

function invalid(message: string): never {
  throw new PsszError('value', 'pssz reader: ' + message);
}

class Frame {
  readonly index = new ViewIndex(0);
  input?: Uint8Array;
  epoch = 0;
}

// Each parent has an independent cache by field or element number. Thus
// siblings stay distinct, even with nested and out-of-order reads.
class Cursor implements PsszCursor {
  private epoch = -1;
  private codec!: Codec;
  private node!: Node;
  private start = 0;
  private stop = 0;
  private pos = 0;
  private children?: Cursor[];

  constructor(private readonly frame: Frame) {}

  bind(codec: Codec, node: Node, start: number, stop: number, pos: number): this {
    this.epoch = this.frame.epoch;
    this.codec = codec;
    this.node = node;
    this.start = start;
    this.stop = stop;
    this.pos = pos;
    return this;
  }

  private input(): Uint8Array {
    if (!this.frame.input || this.epoch !== this.frame.epoch) invalid('expired cursor');
    return this.frame.input;
  }

  private child(i: number): Cursor {
    const children = this.children ??= [];
    return children[i] ??= new Cursor(this.frame);
  }

  private member(i: number): Cursor {
    const slots = this.frame.index.slots;
    const at = this.pos + 1 + 3 * i;
    const start = slots[at];
    const child = this.child(i);
    const node = this.node.members[i].node;
    if (start < 0) return child.bind(this.codec, node, -1, -1, -1);
    return child.bind(this.codec, node, start, slots[at + 1], slots[at + 2]);
  }

  get(name: string): Cursor {
    this.input();
    if (this.node.kind !== 'record') invalid('expected a record');
    const i = this.node.byName!.get(name);
    if (i === undefined) invalid('unknown field ' + name);
    return this.member(i);
  }

  get length(): number {
    this.input();
    if (this.node.kind === 'tuple') return this.node.members.length;
    if (this.node.kind !== 'list' && this.node.kind !== 'array') invalid('expected a sequence');
    return this.frame.index.slots[this.pos];
  }

  at(index: number): Cursor {
    if (!Number.isInteger(index) || index < 0 || index >= this.length) invalid('index out of range');
    if (this.node.kind === 'tuple') return this.member(index);
    const slots = this.frame.index.slots;
    const size = slots[this.pos + 1];
    const base = this.pos + 2;
    const child = this.child(index);
    if (size >= 0) {
      const at = this.start + index * size;
      const pos = this.node.indexedChild ? slots[base + (size ? index : 0)] : 0;
      return child.bind(this.codec, this.node.child, at, at + size, pos);
    }
    const at = base + index * 2;
    return child.bind(this.codec, this.node.child, slots[at], slots[at + 2], slots[at + 1]);
  }

  optional(): Cursor | null {
    this.input();
    if (this.node.kind !== 'option') invalid('expected an optional');
    const start = this.pos < 0 ? -1 : this.frame.index.slots[this.pos];
    if (start < 0) return null;
    return this.child(0).bind(this.codec, this.node.child, start, this.stop, this.pos + 1);
  }

  get tag(): string {
    this.input();
    if (this.node.kind !== 'variant') invalid('expected a variant');
    return this.node.members[this.frame.index.slots[this.pos]].name;
  }

  inner(): Cursor {
    this.input();
    if (this.node.kind === 'variant') {
      const selected = this.frame.index.slots[this.pos];
      return this.child(selected).bind(this.codec, this.node.members[selected].node, this.start + 1, this.stop, this.pos + 1);
    }
    if (this.node.kind !== 'nested' || this.codec.isOpaque(this.node)) invalid('expected a variant or typed nested value');
    return this.child(0).bind(this.codec.auto, this.node.child, this.start, this.stop, this.pos);
  }

  get byteLength(): number {
    this.input();
    return this.stop - this.start;
  }

  byte(offset: number): number {
    const input = this.input();
    if (!Number.isInteger(offset) || offset < 0 || offset >= this.stop - this.start) invalid('byte out of range');
    return input[this.start + offset];
  }

  uint16(offset: number): number {
    const input = this.input();
    if (!Number.isInteger(offset) || offset < 0 || offset + 2 > this.stop - this.start) invalid('word out of range');
    return this.codec.readOffset(input, this.start + offset, 2);
  }

  uint32(offset: number): number {
    const input = this.input();
    if (!Number.isInteger(offset) || offset < 0 || offset + 4 > this.stop - this.start) invalid('word out of range');
    return this.codec.readOffset(input, this.start + offset, 4);
  }

  bigint(): bigint {
    const input = this.input();
    if (this.node.kind !== 'int' || this.node.bits !== 64) invalid('expected a 64-bit integer');
    return this.frame.index.read64(input, this.start, this.node.signed);
  }

  equals(bytes: Uint8Array): boolean {
    const input = this.input();
    if (bytes.length !== this.stop - this.start) return false;
    for (let i = 0; i < bytes.length; ++i) if (input[this.start + i] !== bytes[i]) return false;
    return true;
  }

  bytes(): Uint8Array {
    const input = this.input();
    return input.subarray(Math.max(0, this.start), Math.max(0, this.stop));
  }
}

/** @internal One independent validation workspace per reader. */
export function createReader(
  codec: Codec, root: Node, allowUnknown: boolean, discard: boolean,
  validate: (input: Uint8Array, ctx: DecodeContext) => void,
  asBytes: (input: unknown) => Uint8Array,
): PsszReader {
  const frame = new Frame();
  const cursor = new Cursor(frame);
  const ctx: DecodeContext = { index: frame.index, allowUnknown, discard, borrowBytes: true, hasUnknown: false };
  let busy = false;
  let input: Uint8Array | undefined;
  const run = () => {
    try {
      validate(input!, ctx);
    } catch (e) {
      if (e instanceof PsszError) throw e;
      throw new PsszError('internal', e instanceof Error ? e.message : String(e));
    }
  };
  return {
    read<R>(bytes: Uint8Array, visit: SyncVisit<R>, limits?: PsszReadLimits): R {
      if (busy) invalid('reentrant read');
      busy = true;
      try {
        input = asBytes(bytes);
        ctx.hasUnknown = false;
        ctx.limits = limits;
        validating(run);
        ++frame.epoch;
        frame.input = input;
        const result: R = visit(cursor.bind(codec, root, 0, input.length, 0));
        if (result && typeof (result as { then?: unknown }).then === 'function')
          invalid('visit must be synchronous');
        return result;
      } finally {
        input = frame.input = undefined;
        ctx.words = ctx.limits = undefined;
        frame.index.reset();
        busy = false;
      }
    },
  };
}
