import { test } from 'node:test';
import assert from 'node:assert/strict';
import {
  bitlist, boundedBytes, boundedList, bytes, custom, fixedBytes, i64, list,
  nested, optional, rawString, record, u64,
} from '../types.js';

const Entry = record('Entry', { id: fixedBytes(16), data: boundedBytes(2500), tag: optional(rawString) });
const Batch = record('Batch', { ids: boundedList(u64, 32), entries: boundedList(Entry, 16) });
const packet = Batch.encodeChecked({
  ids: [0n, 1n << 63n, (1n << 64n) - 1n],
  entries: [{ id: new Uint8Array(16), tag: Uint8Array.of(1, 2), data: new Uint8Array(1000) }],
});

test('validate and an opt-in borrowed decode take no payload slices', (t) => {
  const input = new Uint8Array(packet.length + 17).subarray(7, -10);
  input.set(packet);
  const spy = t.mock.method(Uint8Array.prototype, 'slice');
  const valid = Batch.validate(input);
  const borrowed = Batch.decode(input, { borrowBytes: true, rejectUnknown: true });
  const copies = spy.mock.calls.filter((c) => (c.this as Uint8Array).buffer === input.buffer);
  spy.mock.restore();
  assert.deepEqual(valid, { ok: true, hasUnknown: false });
  assert.equal(copies.length, 0);
  const owned = Batch.decode(input);
  assert.deepEqual(borrowed, owned);
  for (const value of Object.values(borrowed.entries[0])) assert.equal(value!.buffer, input.buffer);
  for (const value of Object.values(owned.entries[0])) assert.notEqual(value!.buffer, input.buffer);
  assert.equal(Batch.view(input).toValue({ borrowBytes: true }).entries[0].data.buffer, input.buffer);
  assert.deepEqual(Batch.encodeChecked(borrowed), input);
});

test('validate still enforces nested bounds, canonical options and lossless integer widths', () => {
  const inputs = [packet, ...[...packet.keys()].map(i => packet.subarray(0, i))];
  for (let i = 0; i < packet.length; ++i) {
    const changed = packet.slice();
    changed[i] ^= 0xff;
    inputs.push(changed);
  }
  for (const input of inputs) {
    let accepted = true;
    try { Batch.decode(input); } catch { accepted = false; }
    assert.equal(Batch.validate(input).ok, accepted);
  }
  for (const [type, values] of [
    [list(i64), [-(1n << 63n), -1n, (1n << 63n) - 1n]],
    [list(u64), [0n, 1n << 63n, (1n << 64n) - 1n]],
  ] as const) {
    const data = type.encodeChecked([...values]);
    assert.deepEqual(type.decode(data), values);
    assert.throws(() => type.encodeChecked([values[0] - 1n]));
    assert.throws(() => type.encodeChecked([values[2] + 1n]));
    assert.equal(type.validate(data.subarray(1)).ok, false);
  }
});

test('a custom checker gets an isolated value and cannot modify the input', () => {
  const checked = custom('Guard', Entry, { check(item) {
    if (item.data[0] === 9) return 'rejected';
    item.data.fill(7);
  } });
  for (const n of [1, 9]) {
    const frame = Entry.encodeChecked({ id: new Uint8Array(16), tag: null, data: Uint8Array.of(n) });
    const before = frame.slice();
    assert.equal(checked.validate(frame).ok, n !== 9);
    if (n === 9) assert.throws(() => checked.decode(frame, { borrowBytes: true }));
    else assert.notEqual(checked.decode(frame, { borrowBytes: true }).data.buffer, frame.buffer);
    assert.deepEqual(frame, before);
  }
});

test('opaque bytes can be borrowed, bitlist delimiter removal never changes the input', () => {
  const boxed = nested(bytes, { deferred: true });
  const frame = boxed.encodeChecked(Uint8Array.of(1, 2, 3));
  assert.equal(boxed.decode(frame, { borrowBytes: true }).buffer, frame.buffer);
  const bits = bitlist(12);
  const wire = bits.encodeChecked({ bytes: Uint8Array.of(5), bitCount: 3 });
  const before = wire.slice();
  assert.ok(bits.validate(wire).ok);
  assert.deepEqual(bits.decode(wire, { borrowBytes: true }).bytes, Uint8Array.of(5));
  assert.deepEqual(wire, before);
});
