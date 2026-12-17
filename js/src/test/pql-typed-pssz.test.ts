// The typed run time (pql-runtime.ts) follows a plan where the rest of this
// package has the PSSZ codec. An answer's leaves are the service's own types
// (a scalar may be any PSSZ type: a record with a cap, a tuple, a variant, a
// bounded list with one-byte offsets, a value nested as bytes), so the plan
// and the two walks that follow it must be right for all of PSSZ, not for the
// shapes GraphQL selections happen to have.
//
// This holds them to the shared PSSZ fixture (conformance/pssz-vectors.json:
// every type and every frame the C++ implementation recorded, the malformed
// ones included): each type becomes the type of a query's answer and of its
// one variable, and for every frame of the automatic profile
//
//   reading    the typed reader gives what the codec decodes, or both refuse;
//   writing    what was read, given back as the variable, is packed to the
//              bytes the codec writes.
//
// FAULT: a width, a fixed size, a selector, a header or a bound that the plan
// decides differently from the codec (a tuple under a record's cap, an
// optional whose payload can be empty, a stable record, an array of variable
// elements), which no GraphQL corpus would show until a service used that type.

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import {
  PqlAnswerError, PqlArtifactError, PqlRequestError, PsszError, PsszNaN, PsszSchema, pqlQuery, typedArtifact,
  type PqlArtifact, type PqlPlanNode, type PqlTypedQuery, type PsszType,
} from '../index.js';

const fromHex = (hex: string) => Uint8Array.from(Buffer.from(hex, 'hex'));
const toHex = (bytes: Uint8Array) => Buffer.from(bytes).toString('hex');

interface Fixture {
  schema_ir: string;
  types: { id: string; ir: boolean }[];
  vectors: { name: string; class: string; type: string; format: string; hex: string; expect: 'canonical' | 'unknown' | 'reject' }[];
}
const fixture: Fixture = JSON.parse(readFileSync(new URL('../../../conformance/pssz-vectors.json', import.meta.url), 'utf8'));
const schema = PsszSchema.decode(fromHex(fixture.schema_ir));
const schemaJson: unknown = JSON.parse(schema.toJson('ijson'));

/** A query whose answer is a `type`, and whose one variable is one: `{ v }`. */
function artifactOf(type: string): PqlArtifact {
  const wire = { value: { Type: { type } } };
  return {
    format: 'pql-prepared', version: 1,
    // 'p', 1, a query, one parameter, no units, no heap; the parameter: REQUIRED, no default.
    query: '7001000100000000' + '01000000', signature: '0000000000000000', keys: [], units: [], positions: [],
    parameters: [{ name: 'v', type, required: true, nullable: false, hasDefault: false, wire }],
    responseType: wire, schema: schemaJson, schemaHash: 0,
  };
}

/** What the typed reader gives for node `t`, from the value the PSSZ codec decodes; `lossy`: it is told when the reader cannot tell two values apart. */
function fromCodec(nodes: readonly PqlPlanNode[], t: number, decoded: unknown, lossy: { is: boolean }): unknown {
  const node = nodes[t];
  switch (node.k) {
    case 'i': {
      // (A time value is its ticks: the codec has a bigint whatever its width.)
      const value = node.s <= 4 && typeof decoded === 'bigint' ? Number(decoded) : decoded;
      const key = typeof value === 'bigint' ? String(value) : value;
      return node.e?.find(([of]) => of === key)?.[1] ?? value;
    }
    case 'f':
      // (NaN has one value here: the bits of another NaN do not come back.)
      if (decoded instanceof PsszNaN) lossy.is = true;
      return decoded instanceof PsszNaN ? NaN : decoded;
    case 'b':
    case 's':
      // (A `json` value is the text of it.)
      return decoded;
    case 'y':
      return Array.isArray(decoded) ? Uint8Array.from(decoded) : decoded;
    case 'o': {
      if (decoded === null) return null;
      let inner = nodes[node.t];
      while (inner.k === 'c') inner = nodes[inner.t];
      if (inner.k !== 'o') return fromCodec(nodes, node.t, decoded, lossy);
      // Some(None) and None are both null here: a position is null or it is not.
      const some = (decoded as { some: unknown }).some;
      if (some === null) lossy.is = true;
      return fromCodec(nodes, node.t, some, lossy);
    }
    case 'l':
      return (decoded as unknown[]).map((item) => fromCodec(nodes, node.t, item, lossy));
    case 'r': {
      if (node.a) return node.m.map(([, type], i) => fromCodec(nodes, type, (decoded as unknown[])[i], lossy));
      const given = decoded as { [name: string]: unknown };
      return Object.fromEntries(node.m.map(([name, type]) => [name, fromCodec(nodes, type, given[name], lossy)]));
    }
    case 'v': {
      const given = decoded as { type: string; value: unknown };
      const inner = fromCodec(nodes, node.m.find(([name]) => name === given.type)![1], given.value, lossy);
      return node.u ? inner : { type: given.type, value: inner };
    }
    case 'c':
    case 'n':
      return fromCodec(nodes, node.t, decoded, lossy);
  }
}

test('pql typed: every PSSZ type of the shared fixture is read and written as the codec does', () => {
  const queries = new Map<string, { query: PqlTypedQuery; type: PsszType } | null>();
  const refused = new Map<string, number>();
  for (const { id, ir } of fixture.types) {
    if (!ir) continue;
    try {
      queries.set(id, { query: pqlQuery(typedArtifact(artifactOf(id))), type: schema.type(id) });
    } catch (e) {
      // What the reader has no value for is said when the query is prepared, and is one of these.
      assert.ok(e instanceof PqlArtifactError, `${id}: ${String(e)}`);
      const what = /no value for (a bit list|a map or a set|a list of elements without bytes|an integer of \d+ bits|a float of \d+ bytes)$/.exec(e.message);
      assert.ok(what, `${id}: ${e.message}`);
      refused.set(what[1].replace(/\d+/, 'N'), (refused.get(what[1].replace(/\d+/, 'N')) ?? 0) + 1);
      queries.set(id, null);
    }
  }
  const counts = { read: 0, both: 0, written: 0, lossy: 0, empty: 0, skipped: 0 };
  const kinds = new Set<string>();
  for (const row of fixture.vectors) {
    if (row.format !== 'auto') continue;
    const made = queries.get(row.type);
    if (!made) {
      ++counts.skipped;
      continue;
    }
    const { query, type } = made;
    const bytes = fromHex(row.hex);
    let decoded: unknown;
    let ok = true;
    try {
      decoded = type.decode(bytes, { rejectUnknown: true });
    } catch (e) {
      assert.ok(e instanceof PsszError, `${row.name}: ${String(e)}`);
      ok = false;
    }
    // (An invariant is a handler's, and a deferred nested value a typed declaration's: neither side has
    // one here. What the fixture expects is otherwise what the codec does.)
    if (row.class !== 'invariant' && row.class !== 'nested-deferred') assert.equal(ok, row.expect === 'canonical', row.name);
    const lossy = { is: false };
    const expected = ok ? fromCodec(query.plan.n, query.plan.d, decoded, lossy) : undefined;

    // Reading. (An answer's data is never empty, and none is read as "no data": a value of no bytes is written below.)
    if (bytes.length > 0) {
      const answer = new Uint8Array(5 + bytes.length);
      answer.set(bytes, 5);
      new DataView(answer.buffer).setUint32(1, bytes.length, true);
      let read;
      try {
        read = query.read(answer);
      } catch (e) {
        assert.ok(e instanceof PqlAnswerError, `${row.name}: ${String(e)}`);
        assert.equal(ok, false, `${row.name}: refused, and the codec reads it`);
        ++counts.both;
        continue;
      }
      assert.ok(ok, `${row.name}: read, and the codec refuses it`);
      assert.ok(read.kind === 'data');
      assert.deepStrictEqual(read.data, expected, row.name);
      ++counts.read;
    } else if (!ok) continue;
    else ++counts.empty;

    // Writing: what was read, as the variable.
    // (A variable that is null is a null argument, not a value of its type: section 3.2.)
    if (lossy.is || expected === null) {
      ++counts.lossy;
      continue;
    }
    let request;
    try {
      request = query.request({ v: expected });
    } catch (e) {
      assert.fail(`${row.name}: ${String(e)} ${e instanceof PqlRequestError ? '' : '(not a PqlRequestError)'}`);
    }
    // The signature and the query (20 bytes), one value (2), its offset (2), then the value in heap form.
    const fixed = query.plan.v[0][3] >= 0;
    assert.equal(toHex(request.subarray(0, 24)), `0000000000000000700100010000000001000000${'0100'}${'0400'}`, row.name);
    if (!fixed) assert.equal(request[24] | (request[25] << 8), bytes.length, row.name);
    assert.equal(toHex(request.subarray(fixed ? 24 : 26)), toHex(type.encode(decoded)), row.name);
    assert.equal(toHex(type.encode(decoded)), row.hex, row.name);
    ++counts.written;
    for (const node of query.plan.n) kinds.add(node.k === 'r' ? `r${node.h ? '' : ' stable'}${node.a ? ' array' : ''}${node.c !== undefined ? ' capped' : ''}` : node.k === 'l' ? `l w${node.w}${node.x !== undefined ? ' exact' : ''}${node.f >= 0 ? ' fixed' : ''}` : node.k === 'v' ? `v${node.u ? ' untagged' : ''}` : node.k === 'o' ? `o${node.z ? ' selector' : ''}` : node.k === 'i' ? `i${node.s}${node.g ? ' signed' : ''}${node.e ? ' enum' : ''}` : node.k);
  }
  // Nothing is skipped silently: the types the reader has no value for, and why; the frames, and what became of each.
  assert.equal(queries.size, 360);
  assert.deepEqual(Object.fromEntries(refused), { 'a list of elements without bytes': 2, 'a bit list': 9, 'a map or a set': 27 });
  assert.deepEqual(counts, {
    read: 1066, // read by both, to the same values
    both: 479, // refused by both
    written: 1066, // written back to the codec's bytes
    lossy: 42, // not written back: null at the top, Some(None), a NaN with other bits
    empty: 42, // a value of no bytes: written, not read (an answer's data is never empty)
    skipped: 213, // frames of the types refused above
  });
  // And the fixture has every kind of node a plan can hold, at every width.
  assert.deepEqual([...kinds].sort(), [
    'b', 'c', 'f', 'i1', 'i1 enum', 'i1 signed', 'i16', 'i16 signed', 'i2', 'i2 enum', 'i2 signed', 'i32', 'i4', 'i4 signed', 'i4 signed enum',
    'i8', 'i8 enum', 'i8 signed', 'l w1', 'l w1 exact', 'l w1 exact fixed', 'l w1 fixed', 'l w2', 'l w2 exact', 'l w4', 'l w4 exact',
    'l w4 fixed', 'n', 'o', 'o selector', 'r', 'r array', 'r capped', 'r stable', 's', 'v', 'y',
  ]);
});
