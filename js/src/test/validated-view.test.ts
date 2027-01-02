import assert from 'node:assert/strict';
import test from 'node:test';
import {
  array, boundedList, bytes, custom, field, fixedBytes, i64, list, nested, optional,
  PsszError, PsszSchema, record, tuple, u32, u64, variant, type ListView, type RecordView,
} from '../index.js';

const Line = record('ViewLine', { id: fixedBytes(16), key: optional(fixedBytes(33)), body: bytes });
const Batch = record('ViewBatch', { ids: boundedList(u64, 32), lines: boundedList(Line, 16) });
const value = {
  ids: [0n, 1n << 63n, (1n << 64n) - 1n],
  lines: Array.from({ length: 16 }, (_, i) => ({
    id: new Uint8Array(16).fill(i), key: i % 2 ? null : new Uint8Array(33), body: new Uint8Array(560).fill(i),
  })),
};

test('validatedView reads a shifted packet repeatedly without re-parsing any headers, offsets or payloads', (t) => {
  const type = Batch.type();
  const data = type.encodeChecked(value);
  const frame = new Uint8Array(data.length + 13).subarray(7, -6);
  frame.set(data);
  const codec = type.internals.codec;
  const frames = t.mock.method(codec, 'recordSpans');
  const offsets = t.mock.method(codec, 'readOffset');
  const copies = t.mock.method(Uint8Array.prototype, 'slice');
  const v = type.validatedView(frame, { rejectUnknown: true });
  const reads = offsets.mock.callCount();
  assert.ok(reads > 0);
  assert.equal(frames.mock.callCount(), 17);
  const lines = v.get('lines');
  assert.equal(lines.length, 16);
  assert.deepEqual([...v.get('ids')], value.ids);
  for (const i of [15, 0, 3, 2, 15]) {
    const row = lines.at(i);
    assert.equal(row.get('id')[0], i);
    assert.equal(row.get('key')?.length ?? null, i % 2 ? null : 33);
    assert.equal(row.get('body').buffer, frame.buffer);
    assert.equal(row.get('body')[0], i);
  }
  assert.equal(copies.mock.calls.filter(c => (c.this as Uint8Array).buffer === frame.buffer).length, 0);
  assert.equal(offsets.mock.callCount(), reads);
  assert.equal(frames.mock.callCount(), 17);
  assert.throws(() => lines.at(-1), /out of range/);
  assert.throws(() => lines.at(16), /out of range/);
  t.mock.restoreAll();
  assert.deepEqual(v.toValue(), value);
});

test('subviews keep independent indices across calls and rejected inputs', () => {
  const first = Batch.validatedView(Batch.encode(value));
  const last = first.get('lines').at(15);
  const empty = Batch.validatedView(Batch.encode({ ids: [], lines: [] }));
  assert.equal(empty.get('lines').length, 0);
  assert.throws(() => Batch.validatedView(Uint8Array.of(0)), PsszError);
  assert.equal(first.get('lines').length, 16);
  assert.equal(last.get('id')[0], 15);
  assert.equal(first.get('ids').at(2), value.ids[2]);
});

test('whole-frame validation enforces constraints on unread fields and nested unknown slots', () => {
  const Ordered = record('OrderedView', { ids: field(list(u32), { sorted: true, max: 2 }) });
  assert.throws(() => Ordered.validatedView(Ordered.encode({ ids: [2, 1] })), PsszError);
  const Current = record('NewView', { a: u64, b: optional(bytes) });
  const Old = record('OldView', { a: u64 });
  // Hold the offset width constant as the newer schema adds unbounded bytes.
  const reader = list(Old).type({ width: 4 });
  const payload = list(Current).type({ width: 4 }).encode([{ a: 3n, b: Uint8Array.of(2) }]);
  assert.ok(reader.validatedView(payload).at(0).hasUnknown);
  assert.throws(() => reader.validatedView(payload, { rejectUnknown: true }), /unknown fields/);
});

test('nested, variant, optional and tuple frames share an index through all width profiles', () => {
  const union = variant({ current: nested(Batch), dummy: u64 });
  const Root = tuple(list(optional(union)), array(i64, 2));
  for (const width of ['auto', 1, 2, 4] as const) {
    const type = Root.type({ width });
    const data = type.encodeChecked([[null, { type: 'current', value: { ids: [123n], lines: [] } }], [-1n, 9n]]);
    const root = type.validatedView(data);
    assert.equal(root.at(0).at(0), null);
    const selected = root.at(0).at(1)!;
    assert.equal(selected.type, 'current');
    const item = selected.value;
    assert.ok(typeof item !== 'bigint');
    assert.equal(item.get('ids').at(0), 123n);
    assert.equal(root.at(1).at(0), -1n);
  }
});

test('custom invariants run once before returning the view, isolated from the input', () => {
  let checks = 0;
  const guarded = custom('CheckedRow', Line, { check(row) {
    ++checks;
    if (!row.body.length) return 'missing body';
    row.body.fill(7);
  } });
  const group = list(guarded);
  const data = group.encode(value.lines);
  const view = group.validatedView(data);
  assert.equal(checks, value.lines.length);
  assert.equal(view.at(0).get('body')[0], 0);
  assert.equal(view.at(0).get('body')[0], 0);
  assert.equal(checks, value.lines.length);
  assert.throws(() => group.validatedView(group.encode([{ ...value.lines[0], body: new Uint8Array() }])), /missing body/);
});

test('zero-width composite arrays share one span and charge each element to the read limit', () => {
  const schema = new PsszSchema({ Empty: { Struct: {} }, Group: { Array: { type: 'Empty', len: 20 } } });
  const type = schema.type<unknown, ListView<unknown, RecordView>>('Group');
  const limits = { zeroSizeElements: 20 };
  const view = type.validatedView(new Uint8Array(), { limits });
  assert.equal(limits.zeroSizeElements, 0);
  assert.equal(view.at(19).hasUnknown, false);
  assert.deepEqual(view.at(0).fields, []);
  assert.throws(() => type.validatedView(new Uint8Array(), { limits }), (err) => err instanceof PsszError && err.kind === 'limit');
});
