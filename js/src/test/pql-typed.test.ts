// The typed run time (pql-runtime.ts; docs/pql.md, section 12) against
//
//   conformance/pql/{typed-schema.bin,typed-schema.graphql,typed.json}
//
// recorded from the Rust client (rust/psio-pql-macros/tests/typed_read.rs):
// every answer there is read to the values Rust's `read` gives from the same
// bytes, value for value and type for type, and every request is made from
// the same variables to the same bytes.
//
// And against the reader that was there before (pql-prepared.ts, through the
// PSSZ codec and JSON text): every answer of the older corpora
// (`prepared.json`, `cursors.json`) reads to the same values by both, and so
// does every answer after it is damaged, or both refuse it.
//
// Each test says the fault it is there to catch. The totals are asserted, so
// no case is skipped silently.

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync, writeFileSync } from 'node:fs';
import {
  PqlAnswerError, PqlArtifactError, PqlRequestError, PsszError, PsszNaN, PsszSchema, describeSchema, fromHex, loadPrepared, loadSchema, nameToNumber,
  numberToName,
  pqlJson, pqlQuery, prepareArtifact, prepareTyped, toHex, typedArtifact, typedModule, typedPlan, typedTypes,
  type IrAnyType, type PqlArtifact, type PqlPlanNode, type PqlScalar, type PqlSchema, type PqlTypedQuery, type PsszCustomHandlers, type PsszType,
} from '../index.js';

const repo = (path: string) => new URL(`../../../${path}`, import.meta.url);
const bytesOf = (path: string) => new Uint8Array(readFileSync(repo(path)));
const textOf = (path: string) => readFileSync(repo(path), 'utf8');

// ── The corpus ──────────────────────────────────────────────────────────────

interface Read {
  kind: 'data' | 'refused' | 'otherDefinitions';
  data?: unknown;
  errors?: { message: string; path: (string | number)[] }[];
  reason?: string;
}
interface Call {
  variables: { [name: string]: unknown };
  request: string;
  answer: string;
  read: Read;
}
interface Typed {
  queries: { name: string; text: string; query: string; signature: string; calls: Call[] }[];
  requests: { name: string; query: string; request: string; answer: string; read: Read }[];
}

const corpus: Typed = JSON.parse(textOf('conformance/pql/typed.json'));
const schema = loadSchema(bytesOf('conformance/pql/typed-schema.bin'));
// (What the service says about itself: the comments of the generated types.)
describeSchema(schema, textOf('conformance/pql/typed-schema.graphql'));

/** A value as the corpus writes it (typed_read.rs), as the value the reader gives. */
function value(tagged: unknown): unknown {
  if (Array.isArray(tagged)) return tagged.map(value);
  if (typeof tagged !== 'object' || tagged === null) return tagged;
  const given = tagged as { [name: string]: unknown };
  if (typeof given.$big === 'string') return BigInt(given.$big);
  if (typeof given.$bytes === 'string') return fromHex(given.$bytes);
  if (typeof given.$float === 'string') {
    const view = new DataView(new ArrayBuffer(8));
    view.setBigUint64(0, BigInt(`0x${given.$float}`));
    return view.getFloat64(0);
  }
  return Object.fromEntries(Object.entries(given).map(([name, member]) => [name, value(member)]));
}

const prepared = new Map<string, { query: PqlTypedQuery; artifact: PqlArtifact }>();
function typed(name: string): { query: PqlTypedQuery; artifact: PqlArtifact } {
  let found = prepared.get(name);
  if (!found) {
    const made = prepareTyped(schema, corpus.queries.find((query) => query.name === name)!.text, { name });
    found = { query: pqlQuery(made.binary), artifact: made.artifact };
    prepared.set(name, found);
  }
  return found;
}

/** What `read` gave, as the corpus has a read (an error without where it is in the text). */
function asRecorded(read: ReturnType<PqlTypedQuery['read']>): unknown {
  if (read.kind !== 'data') return read;
  return { kind: 'data', data: read.data, errors: read.errors.map(({ message, path }) => ({ message, path })) };
}

// FAULT: a reader that gives another value than Rust's `read` from the same
// bytes: a 64-bit integer through a double, bytes as a list of numbers, a
// cursor as text, a float32 widened wrongly, null where there is a value.
// `deepStrictEqual` tells a bigint from a number, a Uint8Array from an array,
// -0 from 0.
test('pql typed: every answer of the corpus reads to what the Rust client reads', () => {
  let calls = 0;
  for (const recorded of corpus.queries) {
    const { query } = typed(recorded.name);
    assert.equal(toHex(query.pql), recorded.query, recorded.name);
    const signature = new Uint8Array(8);
    new DataView(signature.buffer).setBigUint64(0, query.signature, true);
    assert.equal(toHex(signature), recorded.signature, recorded.name);
    for (const call of recorded.calls) {
      const what = `${recorded.name} ${JSON.stringify(call.variables)}`;
      assert.deepStrictEqual(asRecorded(query.read(fromHex(call.answer))), value(call.read), what);
      ++calls;
    }
  }
  assert.equal(corpus.queries.length, 8);
  assert.equal(calls, 20);
  for (const request of corpus.requests)
    assert.deepStrictEqual(asRecorded(typed(request.query).query.read(fromHex(request.answer))), value(request.read), request.name);
  assert.deepEqual(corpus.requests.map((request) => request.read.kind), ['refused', 'otherDefinitions']);
});

// FAULT: a request writer that packs a typed value as other bytes than the
// Rust client does (a bigint truncated, bytes with a count they do not have,
// a variable that is not given written as null).
test('pql typed: every request of the corpus is made from the same variables', () => {
  let calls = 0;
  for (const recorded of corpus.queries)
    for (const call of recorded.calls) {
      const variables = value(call.variables) as { [name: string]: unknown };
      assert.equal(toHex(typed(recorded.name).query.request(variables)), call.request, `${recorded.name} ${JSON.stringify(call.variables)}`);
      ++calls;
    }
  assert.equal(calls, 20);
});

// FAULT: each kind of value named in gofractally/psio#32, one by one, so that
// a failure says which: these are the values the corpus was built to hold.
test('pql typed: a 64-bit integer, bytes, a typed cursor, an optional and a failed field', () => {
  const scalars = typed('Scalars').query as PqlTypedQuery<{ which: number }, { scalars: { [name: string]: unknown } }>;
  const largest = scalars.read(fromHex(corpus.queries[0].calls[0].answer));
  assert.ok(largest.kind === 'data' && largest.data);
  const s = largest.data.scalars;
  // Above 2^53, exactly: a double would say 18446744073709551616.
  assert.equal(s.u64Value, 18446744073709551615n);
  assert.equal(s.i64Value, 9223372036854775807n);
  assert.equal(s.wide, (0xffffffffffffffffn << 192n) | (2n << 128n) | (1n << 64n) | 0xffffffffffffffffn);
  assert.equal(s.account, 18446744073709551614n);
  // 32 bits and fewer are numbers.
  assert.deepStrictEqual([s.u8Value, s.u16Value, s.u32Value, s.i8Value, s.i16Value, s.i32Value], [255, 65535, 4294967295, 127, 32767, 2147483647]);
  assert.equal(s.f32Value, 3.4028234663852886e38);
  assert.ok(s.bytes instanceof Uint8Array && s.bytes.length === 256 && s.bytes[255] === 255);
  assert.deepStrictEqual(s.raw, Uint8Array.of(0xff, 0x00, 0xc3, 0x28));
  assert.equal(s.color, 'BLUE');
  // The members are in the order the query selects them.
  assert.deepEqual(Object.keys(s), [
    'u8Value', 'u16Value', 'u32Value', 'u64Value', 'i8Value', 'i16Value', 'i32Value', 'i64Value',
    'f32Value', 'f64Value', 'flag', 'text', 'raw', 'wide', 'bytes', 'color', 'account',
  ]);
  const smallest = scalars.read(fromHex(corpus.queries[0].calls[1].answer));
  assert.ok(smallest.kind === 'data' && smallest.data);
  assert.equal(smallest.data.scalars.u64Value, 9007199254740993n);
  assert.equal(smallest.data.scalars.i64Value, -9223372036854775808n);
  assert.ok(Object.is(smallest.data.scalars.f64Value, -0));

  // A cursor has the type of its scalar, and goes back as it came.
  type Page = { rows: { edges: { cursor: bigint; node: { note: string | null; payload: Uint8Array } }[]; pageInfo: { endCursor: bigint | null } } };
  const rows = typed('Rows').query as PqlTypedQuery<{ first?: number; after?: bigint }, Page>;
  const [first, next] = corpus.queries.find((query) => query.name === 'Rows')!.calls;
  const page = rows.read(fromHex(first.answer));
  assert.ok(page.kind === 'data' && page.data);
  const end = page.data.rows.pageInfo.endCursor;
  assert.equal(end, (1n << 60n) + 1n);
  assert.equal(typeof page.data.rows.edges[0].cursor, 'bigint');
  assert.equal(toHex(rows.request({ first: 3, after: end! })), next.request);
  // A nullable position is null; a list is a plain array.
  assert.equal(page.data.rows.edges[0].node.note, null);
  assert.equal(page.data.rows.edges[1].node.note, 'note 1');
  assert.ok(Array.isArray(page.data.rows.edges));

  // A field that failed is null in the data, and its reason is beside it.
  const fragile = typed('Fragile').query;
  const failed = fragile.read(fromHex(corpus.queries.find((query) => query.name === 'Fragile')!.calls[1].answer));
  assert.deepStrictEqual(failed, {
    kind: 'data',
    data: { before: 7, fragile: null, someFail: [{ depth: 1, label: null }, null, { depth: 3, label: 'third' }] },
    errors: [
      { message: 'it failed', path: ['fragile'], locations: [{ line: 3, column: 3 }] },
      { message: 'the second failed', path: ['someFail', 1], locations: [{ line: 4, column: 3 }] },
    ],
  });
  // A field that cannot be null failed with nothing nullable above it: no data, and why.
  const strict = typed('Strict').query.read(fromHex(corpus.queries.find((query) => query.name === 'Strict')!.calls[1].answer));
  assert.ok(strict.kind === 'data' && strict.data === null && strict.errors.length === 1 && strict.errors[0].path[0] === 'strict');
});

// FAULT: bytes handed over as a copy when a view was promised (a large
// picture copied on every answer), or as a view when a copy was asked for
// (the page's bytes change when the answer's buffer is used again).
test('pql typed: bytes are a view into the answer unless a copy is asked for', () => {
  const { query } = typed('Scalars');
  const answer = fromHex(corpus.queries[0].calls[0].answer);
  const view = query.read(answer) as { kind: 'data'; data: { scalars: { bytes: Uint8Array; raw: Uint8Array } } };
  assert.equal(view.data.scalars.bytes.buffer, answer.buffer);
  assert.equal(view.data.scalars.raw.buffer, answer.buffer);
  const copy = query.read(answer, { copy: true }) as typeof view;
  assert.notEqual(copy.data.scalars.bytes.buffer, answer.buffer);
  assert.deepStrictEqual(copy.data.scalars.bytes, view.data.scalars.bytes);
  const at = view.data.scalars.bytes.byteOffset;
  answer[at + 5] = 99;
  assert.equal(view.data.scalars.bytes[5], 99);
  assert.equal(copy.data.scalars.bytes[5], 5);
  // An answer that is itself a view of a larger buffer is read where it is.
  const padded = new Uint8Array(answer.length + 7);
  padded.set(fromHex(corpus.queries[0].calls[0].answer), 3);
  const inside = query.read(padded.subarray(3, 3 + answer.length)) as typeof view;
  assert.deepStrictEqual(inside.data.scalars.bytes, copy.data.scalars.bytes);
  assert.equal(inside.data.scalars.bytes.buffer, padded.buffer);
});

// FAULT: the JSON a caller asks for has a 64-bit integer as a JSON number (it
// would be the nearest double), or differs from the response the reader
// through JSON text gives in anything but how a 64-bit integer is written.
test('pql typed: readJson is the GraphQL response, a 64-bit integer always its digits', () => {
  const { query, artifact } = typed('Scalars');
  const old = loadPrepared(artifact);
  for (const call of corpus.queries[0].calls) {
    const answer = fromHex(call.answer);
    const json = query.readJson(answer) as { data: { scalars: { [name: string]: unknown } } };
    assert.equal(typeof json.data.scalars.u64Value, 'string');
    assert.equal(typeof json.data.scalars.i64Value, 'string');
    assert.equal(typeof json.data.scalars.wide, 'string');
    assert.ok(Array.isArray(json.data.scalars.bytes));
    // The reader through JSON text writes a 64-bit integer as a number
    // while a double holds it (I-JSON) and a raw string as text: those
    // members aside, the two responses are one.
    // (It has no text for raw bytes that are not UTF-8, and refuses the answer that holds some: the first.)
    if (call === corpus.queries[0].calls[0]) {
      assert.throws(() => old.read(answer), PqlAnswerError);
      continue;
    }
    const before = old.read(answer) as { data: { scalars: { [name: string]: unknown } } };
    for (const name of Object.keys(json.data.scalars)) {
      if (name === 'raw') continue;
      const [mine, theirs] = [json.data.scalars[name], before.data.scalars[name]];
      if (['u64Value', 'i64Value', 'account'].includes(name)) assert.equal(mine, String(theirs), name);
      else if (name === 'f32Value') assert.equal(mine, Math.fround(theirs as number), name);
      else assert.deepEqual(mine, theirs, name);
    }
  }
  // 7 is "7": whatever its value, never a number.
  const small = query.readJson(fromHex(corpus.queries[0].calls[2].answer)) as { data: { scalars: { account: unknown } } };
  assert.equal(small.data.scalars.account, '7');
  // Field errors, a refusal and other definitions, as GraphQL has them.
  const fragile = corpus.queries.find((recorded) => recorded.name === 'Fragile')!;
  assert.deepStrictEqual(typed('Fragile').query.readJson(fromHex(fragile.calls[1].answer)), loadPrepared(typed('Fragile').artifact).read(fromHex(fragile.calls[1].answer)));
  for (const request of corpus.requests)
    assert.deepStrictEqual(typed('Rows').query.readJson(fromHex(request.answer)), loadPrepared(typed('Rows').artifact).read(fromHex(request.answer)), request.name);
  assert.deepStrictEqual(pqlJson({ a: 1n << 64n, b: Uint8Array.of(1, 2), c: [null, -1n], d: 1.5 }), { a: '18446744073709551616', b: [1, 2], c: [null, '-1'], d: 1.5 });
});

// ── The reader through JSON text, as the oracle ─────────────────────────────

/**
 * What the typed reader gives for node `t`, from the value the reader
 * through JSON text gives for the same bytes (I-JSON, no handlers).
 */
function fromJson(nodes: readonly PqlPlanNode[], t: number, json: unknown, scalars?: { readonly [id: string]: PqlScalar }): unknown {
  const node = nodes[t];
  switch (node.k) {
    case 'i':
      if (typeof json === 'string' && node.e?.some(([, name]) => name === json)) return json;
      // (I-JSON: a 64-bit integer is a number, or its digits in a string.)
      return node.s > 4 && (typeof json !== 'string' || /^-?[0-9]+$/.test(json)) ? BigInt(json as number | string) : json;
    case 'f':
      return node.s === 4 && typeof json === 'number' ? Math.fround(json) : json;
    case 'b':
    case 's':
      return json;
    case 'y':
      if (Array.isArray(json)) return Uint8Array.from(json);
      // (Bytes given as an argument are hex in JSON; a raw string is its text.)
      return typeof json === 'string' && /^(?:[0-9a-f]{2})*$/i.test(json) ? fromHex(json) : new TextEncoder().encode(json as string);
    case 'o':
      return json === null || json === undefined ? null : fromJson(nodes, node.t, json, scalars);
    case 'l':
      return (json as unknown[]).map((item) => fromJson(nodes, node.t, item, scalars));
    case 'r': {
      if (node.a) return node.m.map(([, type], i) => fromJson(nodes, type, (json as unknown[])[i], scalars));
      const given = json as { [name: string]: unknown };
      // (A member the type does not have stays, for the writer to refuse.)
      return { ...given, ...Object.fromEntries(node.m.filter(([name]) => name in given).map(([name, type]) => [name, fromJson(nodes, type, given[name], scalars)])) };
    }
    case 'v': {
      if (!node.u) {
        const given = json as { [name: string]: unknown };
        const [name] = Object.keys(given);
        return { type: name, value: fromJson(nodes, node.m.find((member) => member[0] === name)![1], given[name], scalars) };
      }
      // A union: the member type whose selection has these keys.
      const keys = Object.keys(json as object).join();
      const member = node.m.find(([, type]) => {
        const record = nodes[type];
        return record.k === 'r' && record.m.map(([name]) => name).join() === keys;
      });
      return fromJson(nodes, member![1], json, scalars);
    }
    case 'c': {
      const inner = fromJson(nodes, node.t, json, scalars);
      return inner;
    }
    case 'n':
      return fromJson(nodes, node.t, json, scalars);
  }
}

/** JSON text with every integer kept exactly: one a double cannot hold is a bigint. */
function parseExact(text: string): unknown {
  const reviver = (_key: string, parsed: unknown, context?: { source?: string }) =>
    typeof parsed === 'number' && context?.source !== undefined && /^-?[0-9]+$/.test(context.source) && !Number.isSafeInteger(parsed)
      ? BigInt(context.source)
      : parsed;
  return JSON.parse(text, reviver as (key: string, value: unknown) => unknown);
}

interface OldCall {
  variables: string;
  sent?: boolean;
  request?: string;
  answer?: string;
}
interface OldCorpus {
  queries: { name: string; text: string; bound: string; prepares?: boolean; calls?: OldCall[] }[];
  requests?: { name: string; query: string; request: string; answer: string }[];
}

const older: { schema: PqlSchema; corpus: OldCorpus; file: string }[] = [
  { file: 'prepared.json', schema: loadSchema(bytesOf('conformance/pql/prepared-schema.bin')), corpus: JSON.parse(textOf('conformance/pql/prepared.json')) },
  { file: 'cursors.json', schema: loadSchema(bytesOf('conformance/pql/cursor-schema.bin')), corpus: JSON.parse(textOf('conformance/pql/cursors.json')) },
];

/** Every prepared query of the older corpora, with both of its readers and its answers. */
function olderQueries(): { what: string; query: PqlTypedQuery; old: ReturnType<typeof loadPrepared>; artifact: PqlArtifact; calls: OldCall[]; answers: Uint8Array[] }[] {
  const out = [];
  for (const { schema: of, corpus: recorded, file } of older)
    for (const query of recorded.queries) {
      if (query.prepares === false) continue;
      const artifact = prepareArtifact(of, query.text, { bound: query.bound });
      const answers = (query.calls ?? []).filter((call) => call.answer !== undefined).map((call) => fromHex(call.answer!));
      for (const request of recorded.requests ?? []) if (request.query === query.name) answers.push(fromHex(request.answer));
      out.push({ what: `${file} ${query.name}`, query: pqlQuery(typedArtifact(artifact)), old: loadPrepared(artifact), artifact, calls: query.calls ?? [], answers });
    }
  return out;
}

/** What the reader through JSON text gives for `answer`, as the typed reader would: or that it refuses it. */
function oracle(query: PqlTypedQuery, old: ReturnType<typeof loadPrepared>, answer: Uint8Array): unknown {
  let response;
  try {
    response = old.read(answer);
  } catch (e) {
    assert.ok(e instanceof PqlAnswerError);
    return 'refused to read';
  }
  if (response.data === undefined) return { errors: response.errors };
  return {
    data: response.data === null ? null : fromJson(query.plan.n, query.plan.d, response.data),
    errors: response.errors ?? [],
  };
}

function mine(query: PqlTypedQuery, answer: Uint8Array): unknown {
  let read;
  try {
    read = query.read(answer);
  } catch (e) {
    // Whatever the bytes, the one error a caller is told to expect.
    assert.ok(e instanceof PqlAnswerError, `${String(e)}`);
    return 'refused to read';
  }
  if (read.kind === 'refused') return { errors: [{ message: read.reason }] };
  if (read.kind === 'otherDefinitions') return { errors: [{ message: 'the query was compiled for other definitions of the fields it uses' }] };
  return { data: read.data, errors: read.errors };
}

// FAULT: the typed reader misreads a shape the Rust corpus does not have and
// the older ones do (a mutation's answer, an input object echoed, a text
// cursor beside a numeric one, a scalar of the service's own as a cursor).
test('pql typed: every answer of the older corpora reads as the reader through JSON text reads it', () => {
  let answers = 0;
  let queries = 0;
  for (const { what, query, old, answers: recorded } of olderQueries()) {
    ++queries;
    for (const answer of recorded) {
      assert.deepStrictEqual(mine(query, answer), oracle(query, old, answer), `${what} ${toHex(answer)}`);
      ++answers;
    }
  }
  assert.deepEqual([queries, answers], [20, 93]);
});

// FAULT: the request writer and the schema-driven one (through JSON text and
// the PSSZ codec) differ for values the Rust corpus does not give: defaults
// left out, explicit nulls, input objects, bounded strings, enums by name,
// and every value a client must refuse.
test('pql typed: every request of the older corpora is made, or refused, as before', () => {
  let made = 0;
  let refused = 0;
  for (const { what, query, calls } of olderQueries())
    for (const call of calls) {
      const given = parseExact(call.variables) as { [name: string]: unknown } | null;
      const variables: { [name: string]: unknown } = {};
      for (const [name, , type] of query.plan.v) {
        if (given === null || !Object.prototype.hasOwnProperty.call(given, name)) continue;
        try {
          variables[name] = given[name] === null ? null : fromJson(query.plan.n, type, given[name]);
        } catch {
          // Not a value of the type at all: given as it is, to be refused.
          variables[name] = given[name];
        }
      }
      if (call.sent === false) {
        assert.throws(() => query.request(variables), PqlRequestError, `${what} ${call.variables}`);
        ++refused;
      } else {
        assert.equal(toHex(query.request(variables)), call.request, `${what} ${call.variables}`);
        ++made;
      }
    }
  assert.deepEqual([made, refused], [64, 20]);
});

/** What the typed reader gives for node `t`, from the value the PSSZ codec decodes from the same bytes. */
function fromCodec(nodes: readonly PqlPlanNode[], t: number, decoded: unknown): unknown {
  const node = nodes[t];
  switch (node.k) {
    case 'i': {
      const key = typeof decoded === 'bigint' ? String(decoded) : decoded;
      return node.e?.find(([of]) => of === key)?.[1] ?? decoded;
    }
    case 'f':
      return decoded instanceof PsszNaN ? NaN : decoded;
    case 'b':
    case 's':
      return decoded;
    case 'y':
      return Array.isArray(decoded) ? Uint8Array.from(decoded) : decoded;
    case 'o': {
      if (decoded === null) return null;
      // (The codec tells Some(None) from None: `{ some }`. A position is null or it is not.)
      let inner = nodes[node.t];
      while (inner.k === 'c') inner = nodes[inner.t];
      return fromCodec(nodes, node.t, inner.k === 'o' ? (decoded as { some: unknown }).some : decoded);
    }
    case 'l':
      return (decoded as unknown[]).map((item) => fromCodec(nodes, node.t, item));
    case 'r': {
      if (node.a) return node.m.map(([, type], i) => fromCodec(nodes, type, (decoded as unknown[])[i]));
      const given = decoded as { [name: string]: unknown };
      return Object.fromEntries(node.m.map(([name, type]) => [name, fromCodec(nodes, type, given[name])]));
    }
    case 'v': {
      const given = decoded as { type: string; value: unknown };
      const inner = fromCodec(nodes, node.m.find(([name]) => name === given.type)![1], given.value);
      return node.u ? inner : { type: given.type, value: inner };
    }
    case 'c':
    case 'n':
      return fromCodec(nodes, node.t, decoded);
  }
}

/** The PSSZ type of an artifact's answer: the codec itself, with no JSON text. */
function answerType(artifact: PqlArtifact): PsszType {
  const anyType = PsszSchema.meta().type<IrAnyType>('AnyType');
  return PsszSchema.fromJson(JSON.stringify(artifact.schema), 'ijson').type(anyType.jsonToValue(JSON.stringify(artifact.responseType), 'ijson'));
}

/**
 * What the typed reader must give for `answer`: its frame and its field
 * errors as the reader through JSON text has them, its data as the PSSZ
 * codec decodes it (strictly: no member the type does not have).
 */
function codecOracle(query: PqlTypedQuery, old: ReturnType<typeof loadPrepared>, type: PsszType, answer: Uint8Array): unknown {
  const length = answer.length >= 5 ? new DataView(answer.buffer, answer.byteOffset, answer.length).getUint32(1, true) : 0;
  if (answer[0] !== 0 || answer.length < 5 || length === 0 || length > answer.length - 5) return oracle(query, old, answer);
  // The same answer without its data: its field errors, or that they cannot be read.
  const frame = oracle(query, old, Uint8Array.of(0, 0, 0, 0, 0, ...answer.subarray(5 + length)));
  if (frame === 'refused to read') return frame;
  let decoded;
  try {
    decoded = type.decode(answer.slice(5, 5 + length), { rejectUnknown: true });
  } catch (e) {
    assert.ok(e instanceof PsszError, String(e));
    return 'refused to read';
  }
  return { data: fromCodec(query.plan.n, query.plan.d, decoded), errors: (frame as { errors: unknown[] }).errors };
}

// FAULT: a reader that trusts the bytes: an offset past the end read as
// `undefined` and carried on with, a damaged answer handed over as data, an
// error that is not the one a caller catches. The two readers share no code
// (this one follows a plan, that one is the PSSZ codec): on every damaged
// answer they must give the same values, or both refuse.
test('pql typed: a damaged answer is refused, or read, exactly as the PSSZ codec does', () => {
  let state = 0x9e3779b9;
  const random = (below: number): number => {
    state ^= state << 13;
    state ^= state >>> 17;
    state ^= state << 5;
    return (state >>> 0) % below;
  };
  const cases: { what: string; query: PqlTypedQuery; old: ReturnType<typeof loadPrepared>; type: PsszType; answer: Uint8Array }[] = [];
  for (const recorded of corpus.queries) {
    const { query, artifact } = typed(recorded.name);
    const [old, type] = [loadPrepared(artifact), answerType(artifact)];
    for (const call of recorded.calls) cases.push({ what: recorded.name, query, old, type, answer: fromHex(call.answer) });
  }
  for (const { what, query, old, artifact, answers } of olderQueries()) {
    const type = answerType(artifact);
    for (const answer of answers) cases.push({ what, query, old, type, answer });
  }
  let mutants = 0;
  let read = 0;
  for (const { what, query, old, type, answer } of cases) {
    // (As it is: the codec and the typed reader agree before any damage.)
    assert.deepStrictEqual(mine(query, answer), codecOracle(query, old, type, answer), what);
    for (let i = 0; i < 200; ++i) {
      let mutant = answer.slice();
      const kind = random(6);
      if (kind === 0 && mutant.length > 1) mutant = mutant.slice(0, random(mutant.length));
      else if (kind === 1) mutant = Uint8Array.of(...mutant, random(256));
      else if (mutant.length > 0) {
        const at = random(mutant.length);
        mutant[at] = kind === 2 ? 0 : kind === 3 ? 0xff : kind === 4 ? mutant[at] ^ (1 << random(8)) : random(256);
      }
      const got = mine(query, mutant);
      assert.deepStrictEqual(got, codecOracle(query, old, type, mutant), `${what} ${toHex(mutant)}`);
      ++mutants;
      if (got !== 'refused to read') ++read;
    }
  }
  assert.equal(cases.length, 20 + 93);
  assert.equal(mutants, 200 * cases.length);
  assert.ok(read >= 2000 && read < mutants - 2000, `${mutants} mutants, ${read} read`);
});

// ── Requests ────────────────────────────────────────────────────────────────

// FAULT: a value the service would be given wrongly, or not told of: a
// number past 2^53 packed as whatever double it became, a member the type
// does not have dropped in silence, null where the type has none.
test('pql typed: what a request cannot be made from is refused, in the words the other clients have', () => {
  type Echo = {
    id: bigint | number; signed: bigint | number; bytes: Uint8Array; maybe?: bigint | number | null; color?: string | number | null;
    words: string[]; ids: (bigint | number)[]; account: bigint | number; ratio: number; small: number; on: boolean;
  };
  const echo = typed('Echo').query as unknown as PqlTypedQuery<Echo>;
  const good: Echo = { id: 1, signed: -1, bytes: Uint8Array.of(1), words: ['a'], ids: [1n, 2], account: 3n, ratio: 0.5, small: -2, on: true };
  const body = echo.request(good);
  // A number is taken for a 64-bit integer when it is one exactly; `undefined` is "not given".
  assert.equal(toHex(echo.request({ ...good, id: 1n, signed: -1n, maybe: undefined })), toHex(body));
  // An enum by its name, or its number.
  assert.equal(toHex(echo.request({ ...good, color: 'BLUE' })), toHex(echo.request({ ...good, color: 7 })));
  // Null is null, and is not "not given".
  assert.notEqual(toHex(echo.request({ ...good, maybe: null })), toHex(body));
  const refused = (variables: unknown, message: RegExp | string) => {
    assert.throws(() => echo.request(variables as Echo), (e: unknown) => {
      assert.ok(e instanceof PqlRequestError, String(e));
      if (typeof message === 'string') assert.equal(e.message, message);
      else assert.match(e.message, message);
      return true;
    });
  };
  refused({ ...good, id: undefined }, 'Variable "$id" is required.');
  refused({ ...good, id: null }, 'Variable "$id" cannot be null.');
  refused({ ...good, id: 2 ** 53 }, /^Variable "\$id" has an invalid value: not an integer/);
  refused({ ...good, id: -1 }, /^Variable "\$id" has an invalid value: an integer outside its type/);
  refused({ ...good, id: 1n << 64n }, /^Variable "\$id" has an invalid value/);
  refused({ ...good, id: '1' }, /^Variable "\$id" has an invalid value/);
  refused({ ...good, small: 40000 }, /^Variable "\$small" has an invalid value/);
  refused({ ...good, small: 1.5 }, /^Variable "\$small" has an invalid value/);
  refused({ ...good, bytes: [1, 2] }, /^Variable "\$bytes" has an invalid value: not bytes/);
  refused({ ...good, words: ['a', 1] }, /^Variable "\$words" has an invalid value: not text/);
  refused({ ...good, words: ['\ud800'] }, /^Variable "\$words" has an invalid value: not text/);
  refused({ ...good, color: 'MAUVE' }, /^Variable "\$color" has an invalid value: "MAUVE" is not a value of the enum/);
  refused({ ...good, on: 1 }, /^Variable "\$on" has an invalid value/);
  refused({ ...good, ratio: '1' }, /^Variable "\$ratio" has an invalid value/);
  // A query without parameters has one request, whatever it is given.
  const shapes = typed('Shapes').query;
  assert.equal(toHex(shapes.request()), toHex(shapes.request({ anything: 1 } as never)));
  assert.equal(toHex(shapes.request()), corpus.queries.find((query) => query.name === 'Shapes')!.calls[0].request);

  // An input object: a member its type does not have is refused, not dropped.
  const items = pqlQuery<{ f: { min: number; tags: string[]; color?: string | null } }>(
    typedArtifact(prepareArtifact(older[0].schema, 'query($f: Filter!) { items(filter: $f) { id } }')),
  );
  assert.equal(toHex(items.request({ f: { min: 1, tags: [], color: undefined } })), toHex(items.request({ f: { min: 1, tags: [] } })));
  assert.throws(
    () => items.request({ f: { min: 1, tags: [], limit: 3 } as never }),
    (e: unknown) => e instanceof PqlRequestError && e.message === 'Variable "$f" has a member "limit" that its type does not have.',
  );
  assert.throws(() => items.request({ f: { tags: [] } as never }), /Variable "\$f" has an invalid value: no value for "min"/);
});

// FAULT: a scalar of the service's own that a page wants as text (an account
// name) cannot be read or given as one without leaving the typed reader.
test('pql typed: a scalar of the service\'s own is read and given through the page\'s own functions', () => {
  const scalars = {
    AccountNumber: { read: (wire: unknown) => numberToName(wire as bigint), write: (name: unknown) => nameToNumber(name as string) },
  };
  const { artifact } = typed('Echo');
  const echo = pqlQuery<{ [name: string]: unknown }, { echo: { account: string; id: bigint } }>(typedArtifact(artifact), { scalars });
  const given = { id: 1n, signed: 0n, bytes: new Uint8Array(0), words: [], ids: [], ratio: 0, small: 0, on: false };
  const body = echo.request({ ...given, account: 'alice' });
  assert.equal(toHex(body), toHex(typed('Echo').query.request({ ...given, account: nameToNumber('alice') })));
  // The types say so when the generator is told (`--scalar AccountNumber=string`).
  assert.match(typedTypes(artifact, { name: 'Echo', scalars: { AccountNumber: 'string' } }), /\n {4}account: string;\n/);
  assert.match(typedTypes(artifact, { name: 'Echo' }), /\n {4}account: bigint;\n/);
  // (An answer: the first echo of the corpus, its account read as a name.)
  const answer = fromHex(corpus.queries.find((query) => query.name === 'Echo')!.calls[2].answer);
  const read = echo.read(answer);
  assert.ok(read.kind === 'data' && read.data);
  assert.equal(read.data.echo.account, numberToName(7n));
  // A handler of the reader through JSON text says the same.
  const handlers: PsszCustomHandlers = { AccountNumber: { toText: (wire) => numberToName(wire as bigint), fromText: (name) => nameToNumber(name) } };
  assert.equal((loadPrepared(artifact, { handlers }).read(answer).data as { echo: { account: string } }).echo.account, read.data.echo.account);
});

// ── The artifact ────────────────────────────────────────────────────────────

// FAULT: the query's bytes travel as text the page decodes (hex), or the
// module and the binary file are two things that can differ; a file that is
// not an artifact is taken for one.
test('pql typed: the artifact is bytes, the same in the module and in the binary file', () => {
  const recorded = corpus.queries.find((query) => query.name === 'Rows')!;
  const made = prepareTyped(schema, recorded.text, { name: 'Rows' });
  // The query is in the artifact as its bytes.
  assert.deepStrictEqual(made.binary.subarray(0, 5), Uint8Array.of(0x70, 0x71, 0x6c, 0x61, 1));
  const pql = fromHex(recorded.query);
  assert.equal(new DataView(made.binary.buffer).getUint32(5, true), pql.length);
  assert.deepStrictEqual(made.binary.subarray(9, 9 + pql.length), pql);
  assert.equal(toHex(made.binary.subarray(9 + pql.length, 17 + pql.length)), recorded.signature);
  // The module holds exactly those bytes, as base64, and imports the run time alone.
  const base64 = /export const rowsArtifact =\n {2}"([A-Za-z0-9+/=]+)";/.exec(made.module);
  assert.ok(base64);
  assert.deepStrictEqual(new Uint8Array(Buffer.from(base64[1], 'base64')), made.binary);
  assert.deepEqual([...made.module.matchAll(/^import .* from (.*);$/gm)].map((m) => m[1]), ['"psio/pql-runtime"']);
  assert.match(made.module, /export const rowsQuery: PqlTypedQuery<RowsVariables, RowsData> = \/\* @__PURE__ \*\/ pqlQuery\(rowsArtifact\);/);
  assert.equal(/[0-9a-f]{40}/.test(made.module), false, 'no hex of the query');
  // From base64 and from bytes: one query.
  const [fromText, fromBytes] = [pqlQuery(base64[1]), pqlQuery(made.binary)];
  assert.deepStrictEqual(fromText.pql, fromBytes.pql);
  assert.equal(toHex(fromText.request({ first: 3, after: (1n << 60n) + 1n })), recorded.calls[1].request);
  assert.deepStrictEqual(fromText.plan, typedPlan(made.artifact));
  // The module's types are the declarations `typedTypes` writes.
  assert.ok(made.module.includes(made.types.slice(made.types.indexOf('/** The variables'))));
  assert.equal(typedModule(made.artifact, { name: 'Rows', runtime: './rt.js' }).includes('from "./rt.js";'), true);

  // What is not an artifact, in whole or in part.
  const bad = (artifact: Uint8Array | string, message: RegExp) => assert.throws(() => pqlQuery(artifact), (e: unknown) => e instanceof PqlArtifactError && message.test(e.message), String(message));
  bad(new Uint8Array(0), /not a prepared pql query/);
  bad('not base64!', /not base64/);
  bad(Uint8Array.of(0x70, 0x71, 0x6c, 0x61, 2, 0, 0, 0, 0), /another version/);
  for (let cut = 0; cut < made.binary.length; cut += 7) bad(made.binary.subarray(0, cut), /pql artifact/);
  const damaged = made.binary.slice();
  damaged[9] ^= 0xff;
  bad(damaged, /not a pql query/);
  const plan = made.binary.slice();
  plan[plan.length - 1] = 0x20;
  bad(plan, /the plan/);
  assert.throws(() => typedArtifact({ ...made.artifact, format: 'x' } as never), PqlArtifactError);
  assert.throws(() => typedTypes(made.artifact, { name: 'not a name' }), PqlArtifactError);
});

// FAULT: a type the reader has no value for is prepared all the same, and
// fails only when an answer arrives.
test('pql typed: a type the typed reader has no value for is refused when the query is prepared', () => {
  const made = prepareTyped(schema, '{ strict(fail: false) }', { name: 'S' });
  const bits = JSON.parse(JSON.stringify(made.artifact)) as PqlArtifact;
  // The answer's type, with a bit list where the number was.
  const type = (bits.responseType as { value: { Object: { members: { type: unknown }[] } } }).value.Object.members[0];
  type.type = { value: { Custom: { type: { value: { BoundedList: { type: { value: { Int: { bits: 1, isSigned: false } } }, maxCount: '8' } } }, id: 'bitlist' } } };
  assert.throws(() => typedArtifact(bits), (e: unknown) => e instanceof PqlArtifactError && /no value for a bit list/.test(e.message));
});

// ── The generated modules of the type test ──────────────────────────────────

// FAULT: src/test/generated/*.pql.ts (which pql-typed-types.test.ts compiles
// against) are not what the generator writes now: the compile-time test would
// be holding the reader to types nobody generates any more.
// `PSIO_WRITE_FIXTURES=1` writes them (then build again).
test('pql typed: the generated modules of the type test are what the generator writes', () => {
  for (const recorded of corpus.queries) {
    const made = prepareTyped(schema, recorded.text, { name: recorded.name, runtime: '../../pql-runtime.js' });
    const file = new URL(`../../src/test/generated/${recorded.name.toLowerCase()}.pql.ts`, import.meta.url);
    if (process.env.PSIO_WRITE_FIXTURES) writeFileSync(file, made.module);
    assert.equal(readFileSync(file, 'utf8'), made.module, `${recorded.name}: PSIO_WRITE_FIXTURES=1 npm test writes it`);
  }
});
