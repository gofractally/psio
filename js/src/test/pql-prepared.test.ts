// Prepared queries (docs/pql.md, sections 3, 4 and 6) against the shared corpus
//
//   conformance/pql/{prepared-schema.bin,prepared.json}
//
// recorded from the Rust service (rust/psio/tests/graphql_prepared.rs): every
// query prepares to the recorded bytes, signature, parameters and text; every
// call makes the recorded request (or is refused); every recorded answer reads
// to the recorded response. Twice: through the compiler (`prepareQuery`,
// `preparedRequest`, `readAnswer`) and through an artifact that went through
// JSON (`prepareArtifact`, `loadPrepared`), which must agree byte for byte.
// The totals are asserted, so no case is skipped silently.

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { mkdtempSync, readFileSync, readdirSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import {
  PqlAnswerError, PqlArtifactError, PqlCompileError, PqlError, PqlRequestError, PqlTextError, artifactTypes, compileQuery,
  deriveResponseType, fromHex, loadPrepared, loadSchema, nameToNumber, numberToName, parseGraphql, prepareArtifact,
  prepareQuery, preparedRequest, preparedValues, queryArtifact, readAnswer, toGraphql, toHex, PqlPrepared,
  type PqlArtifact, type PqlQuery, type PsszCustomHandlers,
} from '../index.js';

const repo = (path: string) => new URL(`../../../${path}`, import.meta.url);
const bytesOf = (path: string) => new Uint8Array(readFileSync(repo(path)));
const jsonOf = (path: string) => JSON.parse(readFileSync(repo(path), 'utf8'));

interface Call {
  variables: string;
  sent?: boolean;
  request?: string;
  answer?: string;
  response?: string;
}
interface Prepared {
  name: string;
  text: string;
  bound: string;
  prepares?: boolean;
  /** Why it cannot be prepared: the compiler's message. */
  message?: string;
  /** Variables with which compiling it for one request is refused too, in the same words. */
  inline?: string;
  query?: string;
  signature?: string;
  graphql?: string;
  parameters?: { name: string; type: string; required: boolean; nullable: boolean; default: boolean }[];
  calls?: Call[];
}
interface Corpus {
  queries: Prepared[];
  requests: { name: string; query: string; request: string; answer: string; response: string }[];
}

const SCHEMA = 'conformance/pql/prepared-schema.bin';
const corpus: Corpus = jsonOf('conformance/pql/prepared.json');
const schema = loadSchema(bytesOf(SCHEMA));

/** An artifact as a client gets it: through JSON text. */
const shipped = (artifact: PqlArtifact): PqlArtifact => JSON.parse(JSON.stringify(artifact));

// A deterministic generator (xorshift32).
function rng(seed: number): (n: number) => number {
  let s = seed >>> 0 || 1;
  return (n) => {
    s ^= s << 13;
    s >>>= 0;
    s ^= s >>> 17;
    s ^= s << 5;
    s >>>= 0;
    return s % n;
  };
}

// ── The corpus ──────────────────────────────────────────────────────────────

test('pql prepared conformance: conformance/pql/prepared.json through the compiler', () => {
  let prepared = 0;
  let refused = 0;
  let sent = 0;
  let notSent = 0;
  let refusedInline = 0;
  const byName = new Map<string, PqlQuery>();
  for (const q of corpus.queries) {
    if (q.prepares === false) {
      // Refused in the words every client uses ...
      const says = (e: unknown) => e instanceof PqlCompileError && e.message === q.message;
      assert.throws(() => prepareQuery(schema, q.text, { bound: q.bound }), says, `${q.name}: ${q.message}`);
      // ... and, compiled for one request, refused in the same words.
      if (q.inline !== undefined) {
        assert.throws(() => compileQuery(schema, q.text, { variables: q.inline }), says, `${q.name}: inline ${q.inline}`);
        assert.throws(() => compileQuery(schema, q.text, { variables: JSON.parse(q.inline!) }), says, `${q.name}: inline (an object)`);
        ++refusedInline;
      }
      ++refused;
      continue;
    }
    const query = prepareQuery(schema, q.text, { bound: q.bound });
    byName.set(q.name, query);
    assert.equal(toHex(query.pql), q.query, `${q.name}: query`);
    // A query with parameters has no request without their values.
    if (query.parameters.length === 0) assert.equal(toHex(query.request.subarray(0, 8)), q.signature, `${q.name}: signature`);
    else
      assert.throws(
        () => query.request,
        (e: unknown) => e instanceof PqlRequestError && e.message === 'the query has parameters: a request needs their values',
        q.name,
      );
    assert.equal(new DataView(fromHex(q.signature!).buffer).getBigUint64(0, true), query.signature);
    assert.equal(query.pql[3], query.parameters.length, `${q.name}: the header's parameter count`);
    assert.deepEqual(
      query.parameters.map(({ name, type, required, nullable, hasDefault }) => ({ name, type, required, nullable, default: hasDefault })),
      q.parameters, `${q.name}: parameters`,
    );
    for (const parameter of query.parameters) assert.equal(parameter.hasDefault, parameter.default !== null);
    // The same bound variables as a parsed object.
    assert.equal(toHex(prepareQuery(schema, q.text, { bound: JSON.parse(q.bound) }).pql), q.query, `${q.name}: bound as an object`);
    // Back to text, and from that text to the same bytes.
    const text = toGraphql(schema, query);
    assert.equal(text, q.graphql, `${q.name}: graphql`);
    const again = prepareQuery(schema, text);
    assert.equal(toHex(again.pql), q.query, `${q.name}: the text prepares to the same bytes`);
    assert.deepEqual(again.keys, query.keys);
    assert.equal(again.signature, query.signature);
    assert.deepEqual(deriveResponseType(schema, query.pql, query.keys), query.responseType);

    for (const c of q.calls!) {
      if (c.sent === false) {
        assert.throws(() => preparedRequest(schema, query, c.variables), PqlRequestError, `${q.name}: ${c.variables}`);
        assert.throws(() => preparedRequest(schema, query, JSON.parse(c.variables)), PqlRequestError, `${q.name}: ${c.variables}`);
        ++notSent;
        continue;
      }
      assert.equal(toHex(preparedRequest(schema, query, c.variables)), c.request, `${q.name}: request ${c.variables}`);
      assert.equal(
        toHex(preparedRequest(schema, query, JSON.parse(c.variables))), c.request,
        `${q.name}: request ${c.variables} (variables as an object)`,
      );
      assert.equal(readAnswer(schema, query, fromHex(c.answer!)), c.response, `${q.name}: response ${c.variables}`);
      // A prepared query and the same text with its values in it have one signature.
      const inline = compileQuery(schema, q.text, { variables: { ...JSON.parse(c.variables), ...JSON.parse(q.bound) } });
      assert.equal(inline.signature, query.signature, `${q.name}: the signature of the text compiled with ${c.variables}`);
      assert.equal(inline.pql[3], 0);
      assert.deepEqual(inline.parameters, []);
      ++sent;
    }
    ++prepared;
  }
  for (const r of corpus.requests) {
    const query = byName.get(r.query);
    assert.ok(query, `${r.name}: the query "${r.query}"`);
    assert.equal(readAnswer(schema, query, fromHex(r.answer)), r.response, r.name);
  }
  assert.equal(prepared + refused, corpus.queries.length);
  // (The corpus grows: what is asked is that every kind of row is there.)
  for (const [what, count] of Object.entries({ prepared, refused, refusedInline, sent, notSent, requests: corpus.requests.length }))
    assert.ok(count > 0, what);
});

test('pql prepared conformance: conformance/pql/prepared.json through an artifact', () => {
  let calls = 0;
  let notSent = 0;
  const byName = new Map<string, PqlPrepared>();
  for (const q of corpus.queries) {
    if (q.prepares === false) {
      assert.throws(() => prepareArtifact(schema, q.text, { bound: q.bound }), PqlCompileError, q.name);
      continue;
    }
    const query = prepareQuery(schema, q.text, { bound: q.bound });
    const artifact = prepareArtifact(schema, q.text, { bound: q.bound });
    assert.deepEqual(artifact, queryArtifact(schema, query));
    assert.deepEqual(shipped(artifact), artifact, `${q.name}: the artifact is plain JSON`);
    assert.equal(artifact.query, q.query);
    assert.equal(artifact.signature, q.signature);
    assert.equal(artifact.schemaHash, schema.hash);
    assert.deepEqual(
      artifact.parameters.map(({ name, type, required, nullable, hasDefault }) => ({ name, type, required, nullable, default: hasDefault })),
      q.parameters,
    );
    const prepared = loadPrepared(shipped(artifact));
    byName.set(q.name, prepared);
    assert.equal(toHex(prepared.pql), q.query);
    assert.equal(prepared.signature, query.signature);
    for (const c of q.calls!) {
      if (c.sent === false) {
        let compilerSays = '';
        try {
          preparedRequest(schema, query, c.variables);
        } catch (e) {
          compilerSays = (e as Error).message;
        }
        assert.throws(
          () => prepared.request(c.variables),
          (e: unknown) => e instanceof PqlRequestError && e.message === compilerSays, `${q.name}: ${c.variables}`,
        );
        assert.throws(() => prepared.request(JSON.parse(c.variables)), PqlRequestError);
        ++notSent;
        continue;
      }
      const request = toHex(preparedRequest(schema, query, c.variables));
      assert.equal(toHex(prepared.request(c.variables)), request, `${q.name}: request ${c.variables}`);
      assert.equal(toHex(prepared.request(JSON.parse(c.variables))), request, `${q.name}: request ${c.variables} (an object)`);
      assert.equal(request, c.request);
      const answer = fromHex(c.answer!);
      assert.equal(prepared.readAnswer(answer), readAnswer(schema, query, answer), `${q.name}: response ${c.variables}`);
      assert.equal(prepared.readAnswer(answer), c.response);
      assert.equal(prepared.readAnswer(answer, { plain: true }), readAnswer(schema, query, answer, { plain: true }));
      assert.deepEqual(prepared.read(answer), JSON.parse(c.response!));
      ++calls;
    }
  }
  for (const r of corpus.requests) {
    const prepared = byName.get(r.query)!;
    assert.equal(prepared.readAnswer(fromHex(r.answer)), r.response, r.name);
    assert.deepEqual(prepared.read(fromHex(r.answer)), JSON.parse(r.response), r.name);
  }
  assert.ok(calls > 0 && notSent > 0 && byName.size > 0);
});

// The other corpora: a query read through an artifact answers as it does
// through the compiler (the variables that cannot be parameters are bound).
test('pql prepared: the per-request corpora read through an artifact', () => {
  const rtokensHandlers: PsszCustomHandlers = {
    AccountNumber: {
      toText: (value) => numberToName(value as bigint),
      fromText: (text) => {
        const value = nameToNumber(text);
        if (value === 0n) throw new Error('not an account name');
        return value;
      },
    },
  };
  interface Case { name: string; text: string; variables?: string; compiles?: boolean; request?: string; answer?: string; response?: string }
  const corpora: [string, string, PsszCustomHandlers | undefined][] = [
    ['conformance/pql/schema.bin', 'conformance/pql/cases.json', undefined],
    ['rust/psio/tests/fixtures/gql_schema_rtokens.bin', 'rust/psio/tests/fixtures/pql_rust_rtokens.json', rtokensHandlers],
  ];
  let read = 0;
  let withParameters = 0;
  let unchanged = 0;
  let unbound = 0;
  for (const [schemaPath, casesPath, handlers] of corpora) {
    const published = loadSchema(bytesOf(schemaPath));
    for (const c of jsonOf(casesPath) as Case[]) {
      if (c.compiles === false) continue;
      // A text without variables prepares to exactly what it compiles to.
      if (!c.text.includes('$')) {
        const query = prepareQuery(published, c.text, { handlers });
        assert.equal(toHex(query.request), c.request, `${c.name}: prepared without variables`);
        assert.equal(toHex(preparedRequest(published, query, { anything: 1 }, { handlers })), c.request);
        assert.deepEqual(query.parameters, []);
        ++unchanged;
      }
      let artifact: PqlArtifact | undefined;
      let bound: string | undefined;
      try {
        artifact = prepareArtifact(published, c.text, { handlers });
      } catch (e) {
        assert.ok(e instanceof PqlCompileError, `${c.name}: ${String(e)}`);
        bound = c.variables;
        try {
          artifact = prepareArtifact(published, c.text, { handlers, bound });
        } catch (e2) {
          // (A variable a directive tests that the request leaves to its default: it has no value to bind here.)
          assert.ok(e2 instanceof PqlCompileError && /cannot be a parameter|inside a list/.test(e2.message), `${c.name}: ${String(e2)}`);
          ++unbound;
          continue;
        }
      }
      const prepared = loadPrepared(shipped(artifact), { handlers });
      if (prepared.parameters.length > 0) ++withParameters;
      assert.equal(prepared.readAnswer(fromHex(c.answer!)), c.response, `${c.name}: response`);
      // What the artifact sends is what the compiler's prepared query sends.
      const query = prepareQuery(published, c.text, { handlers, bound });
      let expected: string | null = null;
      try {
        expected = toHex(preparedRequest(published, query, c.variables, { handlers }));
      } catch (e) {
        assert.ok(e instanceof PqlRequestError, `${c.name}: ${String(e)}`);
      }
      if (expected === null) assert.throws(() => prepared.request(c.variables), PqlRequestError, c.name);
      else assert.equal(toHex(prepared.request(c.variables)), expected, `${c.name}: request`);
      ++read;
    }
  }
  assert.deepEqual({ read, withParameters, unchanged, unbound }, { read: 30, withParameters: 1, unchanged: 29, unbound: 1 });
});

// ── The compiler's rules (docs/pql.md, section 4) ───────────────────────────

test('pql prepared: what cannot be a parameter says why', () => {
  const refuses = (text: string, message: RegExp, bound?: string) =>
    assert.throws(
      () => prepareQuery(schema, text, { bound }),
      (e: unknown) => e instanceof PqlCompileError && message.test(e.message) && e.line >= 1 && e.column >= 1,
      text,
    );
  refuses('query($a: Int!) { sum(values: [$a, 2]) }', /^Variable "\$a" is inside a list or an input object: a parameter is a whole argument value/);
  refuses('query($m: Int!) { items(filter: {min: $m, tags: []}) { id } }', /is inside a list or an input object/);
  refuses('query($more: Boolean!) { item(id: 1) { id name @include(if: $more) } }', /^Variable "\$more" decides what is selected/);
  refuses('query($more: Boolean!) { item(id: 1) { id name @skip(if: $more) } }', /it cannot be a parameter/);
  refuses('query($id: String!) { item(id: $id) { id } }', /^Variable "\$id" is declared "String" and argument "id" of field "item" takes "Int"\.$/);
  refuses('query($id: [Int!]!) { item(id: $id) { id } }', /is declared "\[Int!\]"/);
  refuses('query($v: [Int]!) { sum(values: $v) }', /is declared "\[Int\]" and argument "values" of field "sum" takes "\[Int!\]"/);
  refuses('query($id: Int) { item(id: $id) { id } }', /may be null and argument "id" of field "item" is required: declare it "Int!" or give it a default\.$/);
  refuses('query($id: Int = null) { item(id: $id) { id } }', /may be null/);
  refuses('query($n: Int!) { pair(a: $n, b: $n) item(id: $n) { id } }', /is given to arguments of different types \("a" and "id"\): a parameter has one\.$/);
  refuses('query($a: Int!) { pair(a: $a, b: $b) }', /^Variable "\$b" is not defined\.$/);
  refuses('query($id: Int = "x") { item(id: $id) { id } }', /^Argument "id" of field "item" has an invalid value: "x"$/);
  refuses('query($id: Int!) { item(id: $id) }', /needs a selection of subfields/);
  refuses('query($id: Int! { item(id: $id) { id } }', /./);
  // Bound, each of them compiles, and is no parameter.
  for (const [text, bound] of [
    ['query($a: Int!) { sum(values: [$a, 2]) }', '{"a": 5}'],
    ['query($m: Int!) { items(filter: {min: $m, tags: []}) { id } }', '{"m": 1}'],
    ['query($more: Boolean!) { item(id: 1) { id name @include(if: $more) } }', '{"more": false}'],
  ]) {
    const query = prepareQuery(schema, text, { bound });
    assert.deepEqual(query.parameters, []);
    assert.equal(toHex(query.pql), toHex(compileQuery(schema, text, { variables: bound }).pql));
  }
  // A bound variable is compiled in even where it could be a parameter.
  const bound = prepareQuery(schema, 'query($a: Int!, $b: Int!) { pair(a: $a, b: $b) }', { bound: { a: 7 } });
  assert.deepEqual(bound.parameters.map((p) => p.name), ['b']);
  assert.equal(toGraphql(schema, bound), 'query($b: Int!) {\n  pair(a: 7, b: $b)\n}');
});

test('pql prepared: numbering, defaults and the parameter table', () => {
  // The parameters are the used variables in definition order, whatever the order of use.
  const query = prepareQuery(schema, 'query($b: Int = 300, $unused: String, $a: Int!, $s: String = "é") { pair(a: $a, b: $b) text(s: $s) }');
  assert.deepEqual(query.parameters.map((p) => [p.name, p.required, p.nullable, p.hasDefault]), [
    ['b', false, false, true], ['a', true, false, false], ['s', false, false, true],
  ]);
  assert.deepEqual(query.parameters[0].default, { kind: 'Int', text: '300' });
  const pql = query.pql;
  const units = pql[4] | (pql[5] << 8);
  assert.equal(pql[3], 3);
  assert.equal(pql.length, 8 + 2 * units + 4 * 3 + (pql[6] | (pql[7] << 8)));
  const u16 = (at: number) => pql[at] | (pql[at + 1] << 8);
  // pair: a (argument 0) is parameter 1, b (argument 1) is parameter 0; text: s is parameter 2.
  assert.deepEqual([u16(10), u16(12), u16(16)], [0x0301, 0x8700, 0x8302]);
  const table = 8 + 2 * units;
  // b: DEFAULT at heap 0 (written at its first use, after nothing); a: REQUIRED; s: DEFAULT after b's 4 bytes.
  assert.deepEqual([u16(table), u16(table + 2), u16(table + 4), u16(table + 6), u16(table + 8), u16(table + 10)], [2, 0, 1, 0, 2, 4]);
  assert.equal(toHex(pql.subarray(table + 12)), '2c010000' + '0200c3a9');
  assert.equal(toGraphql(schema, query), 'query($b: Int = 300, $a: Int!, $s: String = "é") {\n  pair(a: $a, b: $b)\n  text(s: $s)\n}');
  // `= null` is no default.
  const none = prepareQuery(schema, 'query($s: String = null) { opt(s: $s) }');
  assert.deepEqual(none.parameters.map((p) => [p.hasDefault, p.default, p.nullable]), [[false, null, true]]);
  assert.equal(toHex(none.pql.subarray(none.pql.length - 4)), '00000000');
  // Names do not reach the bytes: without them the text has $p0, $p1, …
  const text = toGraphql(schema, { pql: query.pql, keys: query.keys });
  assert.equal(text, 'query($p0: Int = 300, $p1: Int!, $p2: String = "é") {\n  pair(a: $p1, b: $p0)\n  text(s: $p2)\n}');
  assert.equal(toHex(prepareQuery(schema, text).pql), toHex(pql));
  assert.equal(toGraphql(schema, { ...query, parameters: [] }), text);
  assert.throws(() => toGraphql(schema, { ...query, parameters: query.parameters.slice(1) }), /not one per parameter/);
  assert.throws(
    () => toGraphql(schema, { ...query, parameters: [{ name: 'a b' }, { name: 'x' }, { name: 'y' }] }), /is not a GraphQL name/,
  );
  // A mutation.
  const mutation = prepareQuery(schema, 'mutation($by: Int!) { bump(by: $by) }');
  assert.equal(mutation.pql[2], 1);
  assert.equal(toGraphql(schema, mutation), 'mutation($by: Int!) {\n  bump(by: $by)\n}');
});

test('pql prepared: at most 255 parameters', () => {
  const text = (count: number) => {
    const definitions: string[] = [];
    for (let i = 0; i < count; ++i) definitions.push(`$v${i}: Int!`);
    const pairs: string[] = [];
    for (let i = 0; i + 1 < count; i += 2) pairs.push(`p${i}: pair(a: $v${i}, b: $v${i + 1})`);
    if (count % 2 === 1) pairs.push(`last: pair(a: $v${count - 1}, b: 0)`);
    return `query(${definitions.join(', ')}) { ${pairs.join(' ')} }`;
  };
  const most = prepareQuery(schema, text(255));
  assert.equal(most.parameters.length, 255);
  assert.equal(most.pql[3], 255);
  const values: Record<string, number> = {};
  for (let i = 0; i < 255; ++i) values[`v${i}`] = i - 100;
  const request = preparedRequest(schema, most, values);
  assert.equal(request.length, 8 + most.pql.length + 2 + 2 * 255 + 4 * 255);
  assert.equal(toHex(prepareQuery(schema, toGraphql(schema, most)).pql), toHex(most.pql));
  assert.equal(toHex(loadPrepared(shipped(queryArtifact(schema, most))).request(values)), toHex(request));
  assert.throws(
    () => prepareQuery(schema, text(256)),
    (e: unknown) => e instanceof PqlCompileError && /more parameters than a query can have \(255\)/.test(e.message),
  );
});

// ── Requests ────────────────────────────────────────────────────────────────

test('pql prepared: the values of a request', () => {
  const query = prepareQuery(schema, 'query($g: UInt64!, $h: Int64!, $s: String, $first: Int = 2) { ints(a: 1, b: 1, c: 1, d: 1, e: 1, f: 1, g: $g, h: $h) opt(s: $s, n: $first) }');
  const prepared = loadPrepared(shipped(queryArtifact(schema, query)));
  const both = (values: Parameters<typeof preparedRequest>[2]): string => {
    const request = toHex(preparedRequest(schema, query, values));
    assert.equal(toHex(prepared.request(values as string)), request);
    return request.slice(2 * (8 + query.pql.length));
  };
  // count, four offsets (h after g's 8 bytes; s not given; first not given), then the values.
  assert.equal(both({ g: 1, h: -1 }), '0400' + '0a00' + '1200' + '0000' + '0000' + '0100000000000000' + 'ffffffffffffffff');
  // null, a string after its byte count, and an Int.
  assert.equal(
    both({ g: 0, h: 0, s: null, first: 9 }),
    '0400' + '0a00' + '1200' + '0100' + '1a00' + '00'.repeat(16) + '09000000',
  );
  assert.equal(both({ g: 0, h: 0, s: 'né' }).slice(20 + 32), '0300' + '6ec3a9');
  // A wide integer: a number, a bigint, a string, or JSON text — one request.
  const wide = both('{"g": 18446744073709551615, "h": -9223372036854775808}');
  assert.equal(wide.slice(20), 'ffffffffffffffff' + '0000000000000080');
  assert.equal(both({ g: 18446744073709551615n, h: -9223372036854775808n }), wide);
  assert.equal(both({ g: '18446744073709551615', h: '-9223372036854775808' }), wide);
  assert.equal(both('{"g": "18446744073709551615", "h": "-9223372036854775808"}'), wide);
  // A number is an integer only where it holds every integer exactly: up to
  // 2^53 - 1. From 2^53 a number is the double nearest to what was written
  // (2^53 + 1 is 2^53), so it is refused and the value is given as a bigint
  // or a string, as for an inline argument (pql.test.ts).
  assert.equal(
    both({ g: Number.MAX_SAFE_INTEGER, h: Number.MIN_SAFE_INTEGER }),
    both({ g: 9007199254740991n, h: -9007199254740991n }),
  );
  assert.throws(() => preparedRequest(schema, query, { g: 2 ** 53, h: 0 }), /has an invalid value/);
  assert.throws(() => preparedRequest(schema, query, { g: 0, h: -(2 ** 53) }), /has an invalid value/);
  // As an inline argument has it.
  const inline = compileQuery(schema, '{ ints(a: 1, b: 1, c: 1, d: 1, e: 1, f: 1, g: 18446744073709551615, h: -9223372036854775808) }');
  assert.equal(toHex(inline.pql.subarray(inline.pql.length - 16)), wide.slice(20));
  // Names the query does not have are ignored; `undefined` is not given.
  assert.equal(both({ g: 1, h: 2, other: [1, 2], s: undefined }), both({ g: 1, h: 2 }));
  // The values alone.
  assert.equal(toHex(preparedValues(schema, query, { g: 1, h: 2 })), both({ g: 1, h: 2 }));

  const refuses = (values: Parameters<typeof preparedRequest>[2], message: RegExp) => {
    for (const make of [() => preparedRequest(schema, query, values), () => prepared.request(values as string)])
      assert.throws(make, (e: unknown) => e instanceof PqlRequestError && e instanceof PqlError && message.test(e.message), String(message));
  };
  refuses({ h: 1 }, /^Variable "\$g" is required\.$/);
  refuses(undefined, /^Variable "\$g" is required\.$/);
  refuses({ g: null, h: 1 }, /^Variable "\$g" cannot be null\.$/);
  // ($first has a default and feeds a nullable argument: null is a value of it.)
  assert.equal(both({ g: 1, h: 1, first: null }).slice(12, 20), '00000100');
  refuses({ g: -1, h: 1 }, /^Variable "\$g" has an invalid value: -1$/);
  refuses({ g: '18446744073709551616', h: 1 }, /has an invalid value/);
  refuses({ g: 1.5, h: 1 }, /^Variable "\$g" has an invalid value: 1\.5$/);
  refuses({ g: 1, h: 1, s: 5 }, /^Variable "\$s" has an invalid value: 5$/);
  refuses({ g: 1, h: 1, s: '\ud800' }, /^Variable "\$s" has an invalid value/);
  refuses({ g: 1, h: [] }, /^Variable "\$h" has an invalid value: \[\]$/);
  refuses('[1]', /^variables must be a JSON object$/);
  refuses('{"g": 1', /^variables: /);
  refuses({ g: Symbol('x') as unknown as number, h: 1 }, /^variables: /);
  // At most 65535 bytes of values.
  refuses({ g: 1, h: 1, s: 'x'.repeat(65535) }, /^the parameter values are larger than a request can carry$/);
  refuses({ g: 1, h: 1, s: 'x'.repeat(65536) }, /larger than a request can carry/);
  const fits = 0xffff - (2 + 2 * 4) - 16 - 2;
  assert.equal(both({ g: 1, h: 1, s: 'x'.repeat(fits) }).length, 2 * 0xffff);
  refuses({ g: 1, h: 1, s: 'x'.repeat(fits + 1) }, /larger than a request can carry/);
  // (A value after 65535 bytes of values has no offset.)
  refuses({ g: 1, h: 1, s: 'x'.repeat(fits), first: 1 }, /larger than a request can carry/);

  // A query without parameters: its request is the query's.
  const plain = prepareQuery(schema, '{ count }');
  assert.equal(toHex(preparedRequest(schema, plain, { a: 1 })), toHex(plain.request));
  assert.equal(toHex(loadPrepared(queryArtifact(schema, plain)).request()), toHex(plain.request));
  assert.throws(() => preparedRequest(schema, null as unknown as PqlQuery, {}), TypeError);
  assert.throws(() => preparedValues(schema, {} as unknown as PqlQuery, {}), PqlRequestError);
  assert.throws(() => preparedValues({} as unknown as typeof schema, query, {}), PqlRequestError);
});

// ── Hardening ───────────────────────────────────────────────────────────────

test('pql prepared robustness: truncated and mutated prepared pql', () => {
  const next = rng(0x2f6e2b1);
  let written = 0;
  let refused = 0;
  let typed = 0;
  const attempt = (pql: Uint8Array, query: PqlQuery, names: boolean) => {
    try {
      const text = toGraphql(schema, { pql, keys: query.keys, parameters: names ? query.parameters : undefined });
      parseGraphql(text);
      ++written;
    } catch (e) {
      assert.ok(e instanceof PqlTextError, String(e));
      assert.ok(e instanceof PqlError);
      ++refused;
    }
    try {
      deriveResponseType(schema, pql, query.keys);
      ++typed;
    } catch (e) {
      assert.ok(e instanceof PqlError, String(e));
      assert.equal(e.constructor, PqlError);
    }
  };
  for (const q of corpus.queries) {
    if (q.prepares === false) continue;
    const query = prepareQuery(schema, q.text, { bound: q.bound });
    const pql = query.pql;
    for (let n = 0; n < pql.length; ++n) attempt(pql.subarray(0, n), query, n % 2 === 0);
    for (let i = 0; i < pql.length; ++i)
      for (const value of [0, 0xff, pql[i] ^ (1 << next(8)), next(256)]) {
        const mutated = pql.slice();
        mutated[i] = value;
        attempt(mutated, query, i % 2 === 0);
      }
    for (let k = 0; k < 100; ++k) {
      const mutated = pql.slice();
      for (let m = next(4) + 1; m > 0; --m) mutated[next(mutated.length)] = next(256);
      attempt(mutated, query, k % 2 === 0);
    }
    // More bytes than the header says, and a parameter count the bytes do not have.
    const longer = new Uint8Array(pql.length + 4);
    longer.set(pql);
    attempt(longer, query, true);
    for (const count of [0, 1, pql[3] + 1, 255]) {
      const other = pql.slice();
      other[3] = count;
      attempt(other, query, false);
    }
  }
  assert.ok(written > 0 && refused > 0 && typed > 0);

  // What a table and its uses must be, one by one.
  const query = prepareQuery(schema, 'query($n: Int = 3, $s: String) { opt(n: $n, s: $s) }');
  const { pql, keys } = query;
  const table = 8 + 2 * (pql[4] | (pql[5] << 8));
  const changed = (at: number, value: number): { pql: Uint8Array; keys: string[] } => {
    const out = pql.slice();
    out[at] = value;
    return { pql: out, keys };
  };
  assert.equal(toGraphql(schema, query), 'query($n: Int = 3, $s: String) {\n  opt(n: $n, s: $s)\n}');
  assert.throws(() => toGraphql(schema, changed(table, 6)), /malformed pql/); // an unknown flag
  assert.throws(() => toGraphql(schema, changed(table + 6, 1)), /malformed pql/); // an offset without DEFAULT
  assert.throws(() => toGraphql(schema, changed(table + 2, 200)), /outside the heap/); // a default past the heap
  assert.throws(() => toGraphql(schema, changed(10, 5)), /no such parameter/); // src 3, parameter 5
  assert.throws(() => toGraphql(schema, changed(12, 0)), /different types/); // $n given to a String
  assert.throws(() => toGraphql(schema, changed(3, 3)), /the size does not match the header/);
  // A parameter no argument uses has no type to be written with.
  const unused = new Uint8Array(pql.length + 4);
  unused.set(pql.subarray(0, table + 8));
  unused.set(pql.subarray(table + 8), table + 12);
  unused[3] = 3;
  assert.throws(() => toGraphql(schema, { pql: unused, keys }), /a parameter that no argument uses/);
  // May be null, for a required argument.
  const required = prepareQuery(schema, 'query($id: Int!) { item(id: $id) { id } }');
  const nullable = required.pql.slice();
  nullable[8 + 2 * (nullable[4] | (nullable[5] << 8))] = 0;
  assert.throws(() => toGraphql(schema, { pql: nullable, keys: required.keys }), /may be null for an argument that is required/);
  assert.throws(() => toGraphql(schema, { ...query, parameters: 5 as unknown as [] }), PqlTextError);
  assert.throws(() => toGraphql(schema, { ...query, parameters: [null, null] as unknown as [] }), PqlTextError);
});

test('pql prepared robustness: an artifact with garbage in it is refused', () => {
  const text = 'query($f: Filter, $first: Int = 2, $c: Color!) { filtered(filter: $f) page(first: $first) { nodes { id color } } color(c: $c) }';
  const artifact = prepareArtifact(schema, text);
  const good = loadPrepared(shipped(artifact));
  const values = { c: 'RED', f: { min: 1, tags: ['a'] } };
  const request = toHex(good.request(values));
  const refused = (change: (a: Record<string, unknown>) => void, message: RegExp) => {
    const copy = shipped(artifact) as unknown as Record<string, unknown>;
    change(copy);
    assert.throws(
      () => loadPrepared(copy as unknown as PqlArtifact),
      (e: unknown) => e instanceof PqlArtifactError && e instanceof PqlError && message.test(e.message), String(message),
    );
  };
  for (const not of [null, undefined, 5, 'x', [], true])
    assert.throws(() => loadPrepared(not as unknown as PqlArtifact), PqlArtifactError, String(not));
  refused((a) => { a.format = 'pql'; }, /not a prepared pql query/);
  refused((a) => { a.version = 2; }, /version 2 is not version 1/);
  refused((a) => { a.query = 'zz'; }, /the query is not hex/);
  refused((a) => { a.query = `${a.query as string}00`; }, /size does not match its header/);
  refused((a) => { a.query = `71${(a.query as string).slice(2)}`; }, /not a pql query/);
  refused((a) => { a.signature = '00'; }, /the signature is not 8 bytes/);
  refused((a) => { a.signature = 5; }, /the signature is not hex/);
  refused((a) => { (a.keys as unknown[])[0] = 5; }, /the keys are not strings/);
  refused((a) => { (a.units as unknown[]).pop(); }, /one unit index per key/);
  refused((a) => { (a.units as unknown[])[0] = 1e9; }, /one unit index per key/);
  refused((a) => { (a.positions as unknown[])[0] = { line: 'x', column: 1 }; }, /the positions are not one per key/);
  refused((a) => { a.schemaHash = -1; }, /the schema hash/);
  refused((a) => { (a.parameters as unknown[]).pop(); }, /not one per parameter of the query/);
  refused((a) => { (a.parameters as unknown[])[0] = null; }, /a parameter is not an object/);
  refused((a) => { (a.parameters as { name: unknown }[])[0].name = 5; }, /no name or no type/);
  refused((a) => { (a.parameters as { nullable: unknown }[])[0].nullable = 'yes'; }, /are booleans/);
  refused((a) => { (a.parameters as { name: unknown }[])[1].name = 'f'; }, /two parameters are named "f"/);
  refused((a) => { (a.parameters as { wire: unknown }[])[0].wire = { value: { Type: { type: 'Nope' } } }; }, /the type of parameter "f"/);
  refused((a) => { (a.parameters as { wire: unknown }[])[0].wire = undefined; }, /the type of parameter "f"/);
  refused((a) => { a.responseType = { value: { Int: { bits: 32 } } }; }, /the response type/);
  refused((a) => { a.responseType = { value: { Type: { type: 'Nope' } } }; }, /the response type/);
  refused((a) => { a.schema = { types: 5 }; }, /the schema/);
  refused((a) => { delete a.schema; }, /the schema/);
  refused((a) => { (a.schema as { types: unknown[] }).types = []; }, /the (response type|type of parameter)/);

  // Anything put anywhere: it loads and works, or is refused as an artifact;
  // what loads refuses values and answers with its own errors only.
  const next = rng(0x7a3c91e5);
  const garbage: unknown[] = [null, 0, -1, 1.5, 4294967296, 'x', '', [], {}, true, [[]], { value: 1 }, '00', 'ff'.repeat(40)];
  const paths: (string | number)[][] = [];
  const walk = (value: unknown, path: (string | number)[]) => {
    paths.push(path);
    if (Array.isArray(value)) value.forEach((item, i) => walk(item, [...path, i]));
    else if (typeof value === 'object' && value !== null)
      for (const [key, member] of Object.entries(value)) walk(member, [...path, key]);
  };
  walk(artifact, []);
  const answer = fromHex('00' + '00000000' + '00000000');
  let loaded = 0;
  let turnedAway = 0;
  for (let k = 0; k < 1500; ++k) {
    const copy: unknown = shipped(artifact);
    // (Every path near the top, and a sample of the schema's many.)
    const path = k < 200 ? paths[k % Math.min(paths.length, 200)] : paths[next(paths.length)];
    const replacement = garbage[next(garbage.length)];
    let mutated: unknown = copy;
    if (path.length === 0) mutated = replacement;
    else {
      let at = copy as Record<string | number, unknown>;
      for (const step of path.slice(0, -1)) at = at[step] as Record<string | number, unknown>;
      const last = path[path.length - 1];
      if (next(4) === 0) delete at[last];
      else at[last] = replacement;
    }
    let prepared: PqlPrepared;
    try {
      prepared = loadPrepared(mutated as PqlArtifact);
      ++loaded;
    } catch (e) {
      assert.ok(e instanceof PqlArtifactError, `${JSON.stringify(path)}: ${String(e)}`);
      ++turnedAway;
      continue;
    }
    for (const use of [() => prepared.request(values), () => prepared.request({}), () => prepared.readAnswer(answer), () => prepared.read(answer)])
      try {
        use();
      } catch (e) {
        assert.ok(e instanceof PqlRequestError || e instanceof PqlAnswerError, `${JSON.stringify(path)}: ${String(e)}`);
      }
    try {
      artifactTypes(mutated as PqlArtifact);
    } catch (e) {
      assert.ok(e instanceof PqlArtifactError, `${JSON.stringify(path)}: ${String(e)}`);
    }
  }
  assert.ok(loaded > 0 && turnedAway > 100, JSON.stringify({ loaded, turnedAway }));
  assert.equal(toHex(good.request(values)), request);
  for (const not of [null, 5, {}, { format: 'pql-prepared' }])
    assert.throws(() => artifactTypes(not as unknown as PqlArtifact), PqlArtifactError);
  assert.throws(() => artifactTypes(artifact, { name: 'not a name' }), PqlArtifactError);
});

test('pql prepared robustness: truncated and mutated answers through an artifact', () => {
  const next = rng(0x9e3779b9);
  let read = 0;
  let refused = 0;
  for (const q of corpus.queries) {
    if (q.prepares === false) continue;
    const query = prepareQuery(schema, q.text, { bound: q.bound });
    const prepared = loadPrepared(shipped(queryArtifact(schema, query)));
    for (const c of q.calls!.slice(0, 3)) {
      if (c.sent === false) continue;
      const answer = fromHex(c.answer!);
      const attempt = (bytes: Uint8Array) => {
        let viaCompiler: string | null = null;
        try {
          viaCompiler = readAnswer(schema, query, bytes);
        } catch (e) {
          assert.ok(e instanceof PqlAnswerError);
        }
        try {
          const json = prepared.readAnswer(bytes);
          assert.equal(json, viaCompiler, q.name);
          JSON.parse(json);
          prepared.read(bytes);
          ++read;
        } catch (e) {
          assert.ok(e instanceof PqlAnswerError, `${q.name}: ${String(e)}`);
          assert.equal(viaCompiler, null, q.name);
          ++refused;
        }
      };
      for (let n = 0; n < answer.length; ++n) attempt(answer.subarray(0, n));
      for (let i = 0; i < answer.length; ++i) {
        const mutated = answer.slice();
        mutated[i] = [0, 0xff, answer[i] ^ (1 << next(8)), next(256)][i % 4];
        attempt(mutated);
      }
    }
    for (const not of [new Uint8Array(0), Uint8Array.of(3), Uint8Array.of(1, 0xff), 'x' as unknown as Uint8Array])
      assert.throws(() => prepared.readAnswer(not), PqlAnswerError);
    assert.equal(
      prepared.readAnswer(Uint8Array.of(2)),
      '{"errors":[{"message":"the query was compiled for other definitions of the fields it uses"}]}',
    );
    assert.deepEqual(prepared.read(Uint8Array.of(1, 0x6e, 0x6f)), { errors: [{ message: 'no' }] });
  }
  assert.ok(read > 0 && refused > 0);
  assert.equal(PqlPrepared.otherDefinitions(Uint8Array.of(2)), true);
  assert.equal(PqlPrepared.otherDefinitions(Uint8Array.of(1)), false);
});

// ── Ahead of time ───────────────────────────────────────────────────────────

/** The files of dist/ that `entry` reaches through its imports and re-exports. */
function reachable(entry: string): Set<string> {
  const dist = new URL('../', import.meta.url);
  const seen = new Set<string>();
  const visit = (file: string) => {
    if (seen.has(file)) return;
    seen.add(file);
    // (Without its comments: one shows an import in an example.)
    const text = readFileSync(new URL(file, dist), 'utf8').replace(/^\s*(?:\/\/|\/?\*).*$/gm, '');
    // Every module specifier: `from '…'`, `import '…'`, `import('…')`, `require('…')`.
    const specifiers = [
      ...text.matchAll(/\bfrom\s*['"]([^'"]+)['"]/g), ...text.matchAll(/\bimport\s*['"]([^'"]+)['"]/g),
      ...text.matchAll(/\b(?:import|require)\s*\(\s*['"]([^'"]+)['"]\s*\)/g),
    ].map((m) => m[1]);
    for (const specifier of specifiers) {
      // (A specifier that is not a file of dist/ would be a dependency: the package has none.)
      if (!specifier.startsWith('./')) continue;
      visit(specifier.slice(2));
    }
  };
  visit(entry);
  return seen;
}

test('pql prepared: pql-prepared.js reaches neither the parser nor the compiler', () => {
  const dist = readdirSync(new URL('../', import.meta.url)).filter((file) => file.endsWith('.js'));
  for (const file of ['pql-prepared.js', 'pql-wire.js', 'pql.js', 'graphql-parser.js', 'pql-artifact.js']) assert.ok(dist.includes(file), file);
  const prepared = reachable('pql-prepared.js');
  assert.ok(prepared.has('pql-wire.js') && prepared.has('pssz.js') && prepared.has('pssz-transcode.js'), [...prepared].join(' '));
  for (const file of ['graphql-parser.js', 'pql.js', 'pql-text.js', 'pql-introspection.js', 'pql-artifact.js', 'index.js'])
    assert.equal(prepared.has(file), false, `pql-prepared.js reaches ${file}`);
  // pql-wire.js is what the two halves share, and reaches less still.
  const wire = reachable('pql-wire.js');
  for (const file of wire) assert.ok(prepared.has(file), file);
  assert.equal(wire.has('pql-prepared.js'), false);
  // (The walk does find the compiler where it is imported.)
  const compiler = reachable('pql.js');
  assert.ok(compiler.has('graphql-parser.js') && compiler.has('pql-wire.js'));
  assert.ok(reachable('pql-artifact.js').has('pql.js'));
  // No module of the run-time half has an import the walk would not see.
  for (const file of prepared) {
    const text = readFileSync(new URL(`../${file}`, import.meta.url), 'utf8');
    assert.equal(/\bimport\s*\(\s*[^'")\s]/.test(text), false, `${file}: an import() of a computed name`);
  }
});

test('pql prepared: the generated types', () => {
  const artifact = prepareArtifact(
    schema,
    'query($f: Filter!, $c: Color, $g: UInt64!, $first: Int = 2, $after: String, $w: [String!]!) {\n' +
      '  items(filter: $f) { id color tags note }\n  opt(c: $c)\n  ints(a: 1, b: 1, c: 1, d: 1, e: 1, f: 1, g: $g, h: 1)\n' +
      '  page(first: $first, after: $after) { edges { cursor node { id } } pageInfo { hasNextPage endCursor } }\n' +
      '  it: item(id: 1) { __typename id }\n  join(words: $w)\n}',
  );
  assert.equal(artifactTypes(shipped(artifact), { name: 'Demo' }), [
    '// Generated from a prepared pql query (pql-prepare). Do not edit.',
    '',
    '/** The variables of the query: what `request` takes. */',
    'export interface DemoVariables {',
    '  /** `$f: Filter!` */',
    '  f: {',
    '    min: number;',
    '    tags: string[];',
    '    color?: ("RED" | "GREEN") | null;',
    '  };',
    '  /** `$c: Color` */',
    '  c?: "RED" | "GREEN" | null;',
    '  /** `$g: UInt64!` */',
    '  g: number | string | bigint;',
    '  /** `$first: Int` (has a default) */',
    '  first?: number | null;',
    '  /** `$after: String` */',
    '  after?: string | null;',
    '  /** `$w: [String!]!` */',
    '  w: string[];',
    '}',
    '',
    '/** The data of the answer: what `read` gives as `data`. */',
    'export interface DemoData {',
    '  items: {',
    '    id: number;',
    '    color: "RED" | "GREEN";',
    '    tags: string[];',
    '    note: string | null;',
    '  }[];',
    '  opt: string;',
    '  ints: string;',
    '  page: {',
    '    edges: {',
    '      cursor: string;',
    '      node: {',
    '        id: number;',
    '      };',
    '    }[];',
    '    pageInfo: {',
    '      hasNextPage: boolean;',
    '      endCursor: string | null;',
    '    };',
    '  };',
    '  it: {',
    '    __typename: string;',
    '    id: number;',
    '  } | null;',
    '  join: string;',
    '}',
    '',
  ].join('\n'));
  assert.match(artifactTypes(prepareArtifact(schema, '{ count }')), /export type QueryVariables = Record<string, never>;\n/);
  assert.match(artifactTypes(prepareArtifact(schema, '{ count }')), /export interface QueryData \{\n  count: number;\n\}\n$/);

  // 64-bit integers in an answer, and a custom scalar a handler reads.
  const rtokens = loadSchema(bytesOf('rust/psio/tests/fixtures/gql_schema_rtokens.bin'));
  const cases: { name: string; text: string }[] = jsonOf('rust/psio/tests/fixtures/pql_rust_rtokens.json');
  const text = cases.find((c) => c.name === 'userBalances')!.text;
  const handlers: PsszCustomHandlers = { AccountNumber: { toText: (v) => numberToName(v as bigint), fromText: (t) => nameToNumber(t) } };
  const balances = prepareArtifact(rtokens, text, { handlers });
  const asText = artifactTypes(balances, { name: 'Balances', scalars: { AccountNumber: 'string' } });
  const asWire = artifactTypes(balances, { name: 'Balances' });
  assert.match(asText, /export interface BalancesData \{/);
  assert.notEqual(asText, asWire);
  assert.match(asWire, /number \| string/);
});

test('pql prepared: tools/pql-prepare.mjs writes the artifact and the types', () => {
  const dir = mkdtempSync(join(tmpdir(), 'pql-prepare-'));
  try {
    const text = 'query($more: Boolean!, $first: Int = 2, $after: String) {\n  page(first: $first, after: $after) {\n    nodes { id name @include(if: $more) }\n  }\n}\n';
    writeFileSync(join(dir, 'page.graphql'), text);
    const tool = fileURLToPath(new URL('../../tools/pql-prepare.mjs', import.meta.url));
    const run = (...args: string[]) =>
      execFileSync(process.execPath, [tool, fileURLToPath(repo(SCHEMA)), join(dir, 'page.graphql'), ...args], {
        encoding: 'utf8', timeout: 60_000, stdio: ['ignore', 'pipe', 'pipe'],
      });
    run('--bound', '{"more": true}', '-o', join(dir, 'page.json'), '--types', join(dir, 'page.d.ts'), '--name', 'Page');
    const artifact: PqlArtifact = JSON.parse(readFileSync(join(dir, 'page.json'), 'utf8'));
    const expected = prepareArtifact(schema, text, { bound: { more: true } });
    assert.deepEqual(artifact, expected);
    assert.equal(readFileSync(join(dir, 'page.d.ts'), 'utf8'), artifactTypes(expected, { name: 'Page' }));
    assert.match(readFileSync(join(dir, 'page.d.ts'), 'utf8'), /export interface PageVariables \{[^}]*first\?: number \| null;/);
    // Without -o the artifact is the output.
    assert.deepEqual(JSON.parse(run('--bound', '{"more": true}')), expected);
    const prepared = loadPrepared(artifact);
    assert.equal(toHex(prepared.request({ first: 1 })), toHex(preparedRequest(schema, prepareQuery(schema, text, { bound: '{"more":true}' }), { first: 1 })));
    // A text that cannot be prepared: the reason and where, and a failing exit.
    assert.throws(
      () => run(),
      (e: unknown) => {
        const failed = e as { status: number; stderr: string };
        return failed.status === 1 && /Variable "\$more" decides what is selected.*\(line 3, column \d+\)/.test(failed.stderr);
      },
    );
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
});

// ── Hardening: what a client refuses, and the text it writes back ───────────

test('pql: a member an input object\'s type does not have is refused, not dropped', () => {
  const says = (message: string, kind: typeof PqlCompileError | typeof PqlRequestError) => (e: unknown) =>
    e instanceof kind && e.message === message;
  const argument = (name: string) => `Argument "filter" of field "items" has a member "${name}" that its type does not have.`;
  // Written in the query, as a default, and in a variable whose value is compiled in.
  assert.throws(() => compileQuery(schema, '{ items(filter: {min: 1, tags: [], limit: 5}) { id } }'), says(argument('limit'), PqlCompileError));
  assert.throws(() => prepareQuery(schema, '{ items(filter: {min: 1, tags: [], limit: 5}) { id } }'), says(argument('limit'), PqlCompileError));
  assert.throws(
    () => prepareQuery(schema, 'query($f: Filter = {min: 1, tags: [], extra: 5}) { items(filter: $f) { id } }'),
    says(argument('extra'), PqlCompileError),
  );
  const whole = 'query($f: Filter!) { items(filter: $f) { id } }';
  for (const variables of ['{"f": {"min": 1, "tags": [], "limit": 5}}', { f: { min: 1, tags: [], limit: 5 } }])
    assert.throws(() => compileQuery(schema, whole, { variables }), says(argument('limit'), PqlCompileError));
  // A variable inside the value, given a value when the query is compiled.
  assert.throws(
    () => compileQuery(schema, 'query($m: Int!) { items(filter: {min: $m, tags: [], Min: 2}) { id } }', { variables: { m: 1 } }),
    says(argument('Min'), PqlCompileError),
  );
  // In the values of a request: through the compiler and through an artifact.
  const query = prepareQuery(schema, whole);
  const prepared = loadPrepared(shipped(queryArtifact(schema, query)));
  const variable = 'Variable "$f" has a member "limit" that its type does not have.';
  for (const values of ['{"f": {"min": 1, "tags": [], "limit": 5}}', { f: { min: 1, tags: [], limit: 5 } }]) {
    assert.throws(() => preparedRequest(schema, query, values), says(variable, PqlRequestError));
    assert.throws(() => prepared.request(values as string), says(variable, PqlRequestError));
  }
  // The members the type has are still a request.
  const good = { f: { min: 1, tags: [], color: 'RED' } };
  assert.equal(toHex(prepared.request(good)), toHex(preparedRequest(schema, query, good)));
  // A heap value with a field past the type's is not written as text with it dropped.
  const later = corpus.requests.find((r) => r.name === 'an input object with a member its type does not have')!;
  const plain = compileQuery(schema, '{ items(filter: {min: 1, tags: [], color: RED}) { id } }');
  // (The value the corpus request carries, put in the heap of the same query without parameters.)
  const body = fromHex(later.request);
  const from = corpus.queries.find((q) => q.name === later.query)!;
  const whole2 = byteQuery(body, prepareQuery(schema, from.text, { bound: from.bound }));
  assert.ok(whole2, 'the corpus request gives the first parameter a value');
  if (whole2) {
    const pql = plain.pql.slice();
    const heapAt = 8 + 2 * (pql[4] | (pql[5] << 8));
    const out = new Uint8Array(heapAt + whole2.length);
    out.set(pql.subarray(0, heapAt));
    out.set(whole2, heapAt);
    out[6] = whole2.length & 0xff;
    out[7] = whole2.length >> 8;
    assert.throws(
      () => toGraphql(schema, { ...plain, pql: out }),
      (e: unknown) => e instanceof PqlTextError && e.message === 'an argument value with fields its type does not have',
    );
  }
});

/** The heap form of the first parameter's value in the request `body` of `query`. */
function byteQuery(body: Uint8Array, query: PqlQuery): Uint8Array | null {
  const values = body.subarray(8 + query.pql.length);
  const at = values[2] | (values[3] << 8);
  if (at < 2) return null;
  const size = values[at] | (values[at + 1] << 8);
  return values.slice(at, at + 2 + size);
}

test('pql: an enum value is written back as an enum literal, a wide integer as an integer', () => {
  const text = [
    '{',
    '  color(c: GREEN)',
    '  opt(s: "RED", c: RED)',
    '  join(words: ["GREEN", "true"])',
    '  items(filter: {min: 1, tags: ["RED"], color: GREEN}) {',
    '    id',
    '  }',
    '  ints(a: 1, b: 2, c: 3, d: 4, e: 5, f: 6, g: 18446744073709551615, h: -9223372036854775808)',
    '}',
  ].join('\n');
  // A string literal for an enum compiles to the same bytes, and is written as the enum literal.
  const query = compileQuery(schema, text.replaceAll('c: GREEN', 'c: "GREEN"').replaceAll('color: GREEN', 'color: "GREEN"'));
  assert.equal(toHex(query.pql), toHex(compileQuery(schema, text).pql));
  assert.equal(toGraphql(schema, query), text);
  assert.equal(toHex(compileQuery(schema, toGraphql(schema, query)).pql), toHex(query.pql));
  // Defaults of a prepared query too.
  const prepared = prepareQuery(schema, 'query($c: Color = GREEN, $g: UInt64 = 18446744073709551615, $s: String = "GREEN") { color(c: $c) ints(a: 1, b: 2, c: 3, d: 4, e: 5, f: 6, g: $g, h: 8) text(s: $s) }');
  const back = toGraphql(schema, prepared);
  assert.ok(back.startsWith('query($c: Color = GREEN, $g: UInt64 = 18446744073709551615, $s: String = "GREEN") {'), back);
  assert.equal(toHex(prepareQuery(schema, back).pql), toHex(prepared.pql));
  // Every text of the corpus round-trips: text -> pql -> text -> pql.
  for (const q of corpus.queries) {
    if (q.prepares === false) continue;
    const again = prepareQuery(schema, q.graphql!);
    assert.equal(toHex(again.pql), q.query, q.name);
    assert.equal(toGraphql(schema, again), q.graphql, q.name);
  }
});

test('pql: a variable\'s declared type is checked whichever way the text is compiled', () => {
  const cases: [string, string, string][] = [
    ['query($id: String!) { item(id: $id) { id } }', '{"id": 3}', 'Variable "$id" is declared "String" and argument "id" of field "item" takes "Int".'],
    ['query($id: [Int!]!) { item(id: $id) { id } }', '{"id": 3}', 'Variable "$id" is declared "[Int!]" and argument "id" of field "item" takes "Int".'],
    ['query($id: Int) { item(id: $id) { id } }', '{"id": 3}',
      'Variable "$id" may be null and argument "id" of field "item" is required: declare it "Int!" or give it a default.'],
  ];
  for (const [text, variables, message] of cases) {
    const says = (e: unknown) => e instanceof PqlCompileError && e.message === message;
    assert.throws(() => prepareQuery(schema, text), says, text);
    assert.throws(() => compileQuery(schema, text, { variables }), says, text);
    // ... and when the variable is given its value as the query is prepared.
    assert.throws(() => prepareQuery(schema, text, { bound: variables }), says, text);
  }
  // What was always right still compiles, to one signature.
  const right = 'query($id: Int!, $n: Int = 2, $s: String) { item(id: $id) { id } page(first: $n, after: $s) { nodes { id } } }';
  assert.equal(compileQuery(schema, right, { variables: { id: 1 } }).signature, prepareQuery(schema, right).signature);
  // A variable inside a value is not a whole argument: its declaration is not asked.
  compileQuery(schema, 'query($t: Int!) { join(words: [$t]) }', { variables: { t: 'a' } });
});

test('pql: only the one byte 2 is "other definitions", and a response type needs a pql header', () => {
  const query = compileQuery(schema, '{ count }');
  const prepared = loadPrepared(queryArtifact(schema, query));
  const other = '{"errors":[{"message":"the query was compiled for other definitions of the fields it uses"}]}';
  assert.equal(readAnswer(schema, query, Uint8Array.of(2)), other);
  assert.equal(prepared.readAnswer(Uint8Array.of(2)), other);
  assert.equal(PqlPrepared.otherDefinitions(Uint8Array.of(2)), true);
  assert.equal(PqlPrepared.otherDefinitions(Uint8Array.of(2, 0)), false);
  for (const answer of [Uint8Array.of(2, 0), Uint8Array.of(2, 2), Uint8Array.of(2, 0, 0, 0, 0, 0)]) {
    assert.throws(() => readAnswer(schema, query, answer), PqlAnswerError);
    assert.throws(() => prepared.readAnswer(answer), PqlAnswerError);
    assert.throws(() => prepared.read(answer), PqlAnswerError);
  }
  // deriveResponseType: the header is checked before anything is walked.
  assert.deepEqual(deriveResponseType(schema, query.pql, query.keys), query.responseType);
  const damaged = (change: (pql: Uint8Array) => Uint8Array) => () => deriveResponseType(schema, change(query.pql.slice()), query.keys);
  const malformed = (e: unknown) => e instanceof PqlError && e.message === 'malformed pql';
  assert.throws(damaged((pql) => (pql[0] = 0x71, pql)), malformed);
  assert.throws(damaged((pql) => (pql[1] = 2, pql)), malformed);
  assert.throws(damaged((pql) => (pql[2] = 2, pql)), malformed);
  assert.throws(damaged((pql) => (pql[3] = 1, pql)), malformed);       // a parameter table that is not there
  assert.throws(damaged((pql) => (pql[6] = 9, pql)), malformed);       // a heap that is not there
  assert.throws(damaged((pql) => pql.subarray(0, pql.length - 1)), malformed);
  assert.throws(damaged((pql) => pql.subarray(0, 7)), malformed);
});

test('pql: a query with parameters has no request without their values', () => {
  const needs = (e: unknown) => e instanceof PqlRequestError && e.message === 'the query has parameters: a request needs their values';
  const query = prepareQuery(schema, 'query($id: Int = 1) { item(id: $id) { id } }');
  assert.throws(() => query.request, needs);
  // A copy of the query (which does not ask for the request) is still one.
  const copy = { ...query };
  assert.equal(toHex(preparedRequest(schema, copy, {})), toHex(preparedRequest(schema, query, {})));
  // The bytes alone, their parameters not known: no request either.
  assert.throws(() => preparedRequest(schema, { pql: query.pql, signature: query.signature, parameters: [] }), needs);
  // With values (even none: the default is used) there is one, by both paths.
  const prepared = loadPrepared(queryArtifact(schema, query));
  assert.equal(toHex(prepared.request()), toHex(preparedRequest(schema, query)));
  assert.equal(prepared.request().length, 8 + query.pql.length + 4);
  // A query without parameters: as ever.
  const plain = compileQuery(schema, '{ count }');
  assert.equal(toHex(plain.request), toHex(preparedRequest(schema, plain)));
  assert.ok(Object.keys(plain).includes('request'));
});

test('pql: the compiler and introspection do not import each other', () => {
  const imports = (module: string) =>
    [...readFileSync(new URL(`../${module}`, import.meta.url), 'utf8').matchAll(/from '\.\/([^']+)'/g)].map((m) => m[1]);
  assert.ok(!imports('pql.js').includes('pql-introspection.js'));
  assert.ok(!imports('pql.js').includes('pql-client.js'));
  assert.ok(imports('pql-introspection.js').includes('pql.js'));
  assert.ok(imports('pql-client.js').includes('pql-introspection.js'));
});
