import { test } from 'node:test';
import assert from 'node:assert/strict';
import {
  bytes, custom, field, i64, list, nested, optional, PsszError, PsszSchema, record, tuple, u32, u64,
  variant, type PsszCursor,
} from '../index.js';

const Item = record('Item', { id: u64, body: bytes, tag: optional(bytes) });
const Batch = record('Batch', { values: list(Item), signed: i64 });
const a = { id: 0xff00112233445566n, body: Uint8Array.of(1, 2, 3, 255), tag: Uint8Array.of(0) };
const b = { id: 42n, body: Uint8Array.of(9), tag: null };
const first = Batch.encodeChecked({ values: [a, b], signed: -2n });
const second = Batch.encodeChecked({ values: [b], signed: -8n });

test('reader reuses paths and resets list offsets and integer views for different buffers and subarrays', () => {
  const reader = Batch.validatedReader({ rejectUnknown: true });
  let path: PsszCursor | undefined, old: PsszCursor | undefined;
  for (let i = 0; i < 20; ++i) {
    const frame = i % 2 ? second : first;
    const shifted = new Uint8Array(frame.length + 7).subarray(i % 7, frame.length + i % 7);
    shifted.set(frame);
    const bytesRead = reader.read(shifted, (root) => {
      const values = root.get('values');
      assert.equal(values.length, i % 2 ? 1 : 2);
      const row = values.at(0);
      if (path) assert.equal(row, path);
      path = row;
      if (i % 2) {
        assert.throws(() => old!.byteLength, /expired/);
        assert.throws(() => values.at(1), /range/);
        assert.equal(row.get('tag').optional(), null);
        assert.ok(row.get('body').equals(b.body));
        assert.equal(row.get('id').bigint(), b.id);
        assert.equal(root.get('signed').bigint(), -8n);
      } else {
        old = values.at(1);
        assert.notEqual(old, row);
        assert.equal(old.get('id').bigint(), b.id);
        assert.equal(row.get('id').bigint(), a.id);
        assert.equal(root.get('signed').bigint(), -2n);
        assert.equal(row.get('tag').optional()!.byte(0), 0);
        assert.equal(row.get('body').uint16(1), 0x0302);
        assert.equal(row.get('body').uint32(0), 0xff030201);
        assert.equal(row.get('body').bytes().buffer, shifted.buffer);
      }
      return row.get('body').byteLength;
    });
    assert.equal(bytesRead, i % 2 ? 1 : 4);
    assert.throws(() => path!.get('id'), /expired/);
  }
});

test('failed validation, exceptions and reentrant reads leave no open frame', () => {
  const reader = Batch.validatedReader();
  let calls = 0;
  const visit = (root: PsszCursor) => { ++calls; return root.byteLength; };
  assert.equal(reader.read(first, visit), first.length);
  assert.throws(() => reader.read(first.subarray(0, 3), visit), PsszError);
  assert.equal(calls, 1);
  let escaped!: PsszCursor;
  assert.throws(() => reader.read(first, (root) => {
    escaped = root;
    assert.throws(() => reader.read(second, visit), /reentrant/);
    assert.equal(root.get('values').length, 2);
    throw new Error('visitor exception');
  }), /visitor exception/);
  assert.throws(() => escaped.byteLength, /expired/);
  // @ts-expect-error Keep the runtime check for untyped callers too.
  assert.throws(() => reader.read(first, () => Promise.resolve(42)), /synchronous/);
  assert.equal(reader.read(second, visit), second.length);
  assert.equal(calls, 2);
});

test('raw access cannot cross the field or use absent data', () => {
  Item.validatedReader().read(Item.encodeChecked(b), (row) => {
    const v = row.get('body');
    assert.equal(v.byte(0), 9);
    for (const i of [-1, 0.5, NaN, Infinity, 1, 2 ** 32]) assert.throws(() => v.byte(i), /range/);
    assert.throws(() => v.uint16(0), /range/);
    assert.throws(() => v.uint32(0), /range/);
    assert.throws(() => v.bigint(), /64-bit/);
    assert.throws(() => v.get('id'), /record/);
    assert.throws(() => v.at(1), /sequence/);
    assert.throws(() => row.get('nope'), /unknown field/);
    assert.throws(() => row.get('tag').byte(0), /range/);
    assert.equal(row.get('tag').bytes().length, 0);
    assert.equal(row.get('tag').optional(), null);
  });
});

test('nested variants and tuples keep their encoding widths and selected alternatives', () => {
  const Root = tuple(u32, variant({ item: nested(Item), counter: u64 }));
  for (const width of ['auto', 1, 2, 4] as const) {
    const type = Root.type({ width });
    const reader = type.validatedReader();
    reader.read(type.encodeChecked([77, { type: 'item', value: a }]), (root) => {
      assert.equal(root.length, 2);
      assert.equal(root.at(0).uint32(0), 77);
      const selected = root.at(1);
      assert.equal(selected.tag, 'item');
      assert.equal(selected.inner().inner().get('id').bigint(), a.id);
    });
    reader.read(type.encodeChecked([0, { type: 'counter', value: 5n }]), (root) => {
      assert.equal(root.at(1).tag, 'counter');
      assert.equal(root.at(1).inner().bigint(), 5n);
    });
  }
});

test('reader checks unknown fields, unread constraints and callbacks before visiting', () => {
  const current = record('Current', { id: u64, extra: optional(bytes) }).type({ width: 4 });
  const old = record('Old', { id: u64 }).type({ width: 4 });
  const frame = current.encodeChecked({ id: 1n, extra: Uint8Array.of(1) });
  const fail = () => assert.fail('visited an invalid frame');
  assert.throws(() => old.validatedReader({ rejectUnknown: true }).read(frame, fail), /unknown fields/);
  const ordered = record('Ordered', { ids: field(list(u32), { sorted: true }) });
  assert.throws(() => ordered.validatedReader().read(ordered.encode({ ids: [2, 1] }), fail), PsszError);
  const checked = custom('CheckItem', Item, { check(row) {
    if (row.id === b.id) return 'bad item';
    row.body.fill(99);
  } });
  const reader = checked.validatedReader();
  assert.throws(() => reader.read(Item.encode(b), fail), /bad item/);
  assert.equal(reader.read(Item.encode(a), root => root.get('body').byte(0)), 1);
});

test('read limits are counted once per frame and reset for the next read', () => {
  const schema = new PsszSchema({ Empty: { Struct: {} }, Group: { Array: { type: 'Empty', len: 3 } } });
  const reader = schema.type('Group').validatedReader();
  const frame = new Uint8Array();
  const limits = { zeroSizeElements: 3 };
  assert.equal(reader.read(frame, r => r.at(2).byteLength, limits), 0);
  assert.equal(limits.zeroSizeElements, 0);
  assert.throws(() => reader.read(frame, () => 3, limits), /limit/);
  assert.equal(reader.read(frame, r => r.length), 3);
});
