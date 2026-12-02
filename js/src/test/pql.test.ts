// The pql client (pql.ts, graphql-parser.ts) against the recorded corpora:
//
//   conformance/pql/{schema.bin,cases.json}                 the shared corpus
//   rust/psio/tests/fixtures/{gql_schema_rtokens.bin,
//                             pql_rust_rtokens.json}        a service with a custom scalar
//
// For every case the request bytes (signature + pql) and the response JSON
// text are compared exactly with what the Rust reference recorded. The
// totals are asserted, so no case is skipped silently.

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import {
  GraphqlParseError, PqlAnswerError, PqlClient, PqlCompileError, PqlError, PqlSchemaError, compileQuery,
  deriveResponseType, fromHex, loadSchema, nameToNumber, numberToName, parseGraphql, pqlFold, pqlSchemaHash,
  introspect, isIntrospection, readAnswer, toGraphql, toSdl, PqlTextError, requestError, toHex, PQL_SIGNATURE_START,
  DEFAULT_ZERO_SIZE_ELEMENTS, PsszError, PsszJsonTranscoder, PsszSchema, READ_LIMIT_MESSAGE, defaultReadLimits,
  type GraphqlField, type GraphqlValue, type PqlPost, type PsszCustomHandlers,
} from '../index.js';

const repo = (path: string) => new URL(`../../../${path}`, import.meta.url);
const bytesOf = (path: string) => new Uint8Array(readFileSync(repo(path)));
const jsonOf = (path: string) => JSON.parse(readFileSync(repo(path), 'utf8'));

interface Case {
  name: string;
  text: string;
  variables?: string;
  compiles?: boolean;
  request?: string;
  answer?: string;
  response?: string;
}

const SCHEMA = 'conformance/pql/schema.bin';
const RTOKENS_SCHEMA = 'rust/psio/tests/fixtures/gql_schema_rtokens.bin';
const cases: Case[] = jsonOf('conformance/pql/cases.json');
const rtokens: Case[] = jsonOf('rust/psio/tests/fixtures/pql_rust_rtokens.json');

/** `AccountNumber`: a u64 on the wire, a name in text (rust/psio/tests/graphql_rtokens.rs). */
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

// ── The corpora ─────────────────────────────────────────────────────────────

test('pql: published schemas decode and re-encode to the same bytes', () => {
  for (const path of [SCHEMA, RTOKENS_SCHEMA, 'rust/psio/tests/fixtures/pql_cpp_schema.bin']) {
    const bytes = bytesOf(path);
    const schema = loadSchema(bytes);
    assert.equal(toHex(schema.encode()), toHex(bytes), path);
    assert.equal(schema.hash, pqlSchemaHash(bytes));
    assert.ok(schema.objects.length > 0);
    assert.equal(schema.objects[schema.query].name.length > 0, true);
  }
});

// Queries with parameters (conformance/pql/parameters.json): every kind of
// argument, written in the query and given through a variable, and the
// values a client refuses.
test('pql conformance: conformance/pql/parameters.json', () => {
  const schema = loadSchema(bytesOf(SCHEMA));
  const rows: Case[] = jsonOf('conformance/pql/parameters.json');
  let compiled = 0;
  let refused = 0;
  for (const c of rows) {
    if (c.compiles === false) {
      assert.throws(
        () => compileQuery(schema, c.text, { variables: c.variables }),
        (e: unknown) => e instanceof PqlCompileError || e instanceof GraphqlParseError,
        c.name,
      );
      ++refused;
      continue;
    }
    const query = compileQuery(schema, c.text, { variables: c.variables });
    assert.equal(toHex(query.request), c.request, `${c.name}: request`);
    assert.equal(readAnswer(schema, query, fromHex(c.answer!)), c.response, `${c.name}: response`);
    // The same variables as a parsed object: JSON.parse cannot hold an
    // integer past 2^53, so that row is given as bigints below.
    if (!c.name.includes('past 2^53')) {
      const parsed = compileQuery(schema, c.text, { variables: JSON.parse(c.variables ?? '{}') });
      assert.equal(toHex(parsed.request), c.request, `${c.name}: request (variables as an object)`);
    }
    ++compiled;
  }
  assert.ok(compiled > 40 && refused > 15, `${compiled} compiled, ${refused} refused`);

  // A 64-bit variable as a JS value: a bigint or a string is the integer; a
  // number past 2^53 is not the integer its caller wrote, and is refused
  // instead of being sent rounded.
  const wide = 'query($n: UInt64!, $m: Int64!) { big(n: $n, m: $m) }';
  const past = rows.find((r) => r.name === '64-bit variables past 2^53 as numbers')!;
  assert.equal(
    toHex(compileQuery(schema, wide, { variables: { n: 18446744073709551615n, m: -9007199254740993n } }).request),
    past.request,
  );
  assert.equal(
    toHex(compileQuery(schema, wide, { variables: { n: '18446744073709551615', m: '-9007199254740993' } }).request),
    past.request,
  );
  for (const variables of [{ n: 7, m: -9007199254740993 }, { n: 9007199254740993, m: -1 }, { n: 2 ** 64, m: 0 }])
    assert.throws(() => compileQuery(schema, wide, { variables }), PqlCompileError, JSON.stringify(variables));
  // The largest integers a number holds exactly are integers.
  compileQuery(schema, wide, { variables: { n: Number.MAX_SAFE_INTEGER, m: Number.MIN_SAFE_INTEGER } });
  // A float argument takes any finite number.
  compileQuery(schema, 'query($by: Float!) { scale(by: $by) }', { variables: { by: 1e300 } });
  compileQuery(schema, 'query($by: Float!) { scale(by: $by) }', { variables: { by: 2 ** 60 } });
});

test('pql conformance: conformance/pql/cases.json', () => {
  const schema = loadSchema(bytesOf(SCHEMA));
  let compiled = 0;
  let refused = 0;
  for (const c of cases) {
    if (c.compiles === false) {
      assert.throws(
        () => compileQuery(schema, c.text, { variables: c.variables }),
        (e: unknown) => e instanceof PqlCompileError || e instanceof GraphqlParseError,
        c.name,
      );
      ++refused;
      continue;
    }
    const query = compileQuery(schema, c.text, { variables: c.variables });
    assert.equal(toHex(query.request), c.request, `${c.name}: request`);
    assert.equal(readAnswer(schema, query, fromHex(c.answer!)), c.response, `${c.name}: response`);
    // The same variables as a parsed object.
    const parsed = compileQuery(schema, c.text, { variables: JSON.parse(c.variables ?? '{}') });
    assert.equal(toHex(parsed.request), c.request, `${c.name}: request (variables as an object)`);
    // What a query carries.
    assert.equal(toHex(query.request.subarray(8)), toHex(query.pql));
    assert.equal(new DataView(query.request.buffer).getBigUint64(0, true), query.signature);
    assert.equal(query.keys.length, query.units.length);
    assert.equal(query.keys.length, query.positions.length);
    assert.deepEqual(deriveResponseType(schema, query.pql, query.keys), query.responseType);
    ++compiled;
  }
  assert.equal(compiled + refused, cases.length);
  assert.equal(compiled, 21);
  assert.equal(refused, 12);
});

test('pql conformance: the rtokens corpus (a custom scalar)', () => {
  const schema = loadSchema(bytesOf(RTOKENS_SCHEMA));
  let passed = 0;
  for (const c of rtokens) {
    const query = compileQuery(schema, c.text, { variables: c.variables, handlers: rtokensHandlers });
    assert.equal(toHex(query.request), c.request, `${c.name}: request`);
    assert.equal(
      readAnswer(schema, query, fromHex(c.answer!), { handlers: rtokensHandlers }), c.response, `${c.name}: response`,
    );
    ++passed;
  }
  assert.equal(passed, rtokens.length);
  assert.equal(passed, 10);
});

// The C++ service's fixtures (rust/psio/tests/graphql_cpp_interop.rs,
// `the_cpp_fixtures_answer_as_their_text_engine_does`): queries generated
// from each schema, the request for each, and the answer and response the
// C++ test recorded.
const cppHandlers: PsszCustomHandlers = {
  // gqlt::AccountName: an extensible record of one u64, written as `acct-<n>`.
  AccountName: {
    toText: (value) => `acct-${(value as { value: bigint }).value}`,
    fromText: (text) => {
      if (!/^acct-(0|[1-9][0-9]*)$/.test(text)) throw new Error('AccountName');
      return { value: BigInt(text.slice(5)) };
    },
  },
  // gqls::AccountNumber: a fixed record of one u64 (its 8 bytes), written as `a<n>`.
  AccountNumber: {
    toText: (value) => `a${(value as { value: bigint }).value}`,
    fromText: (text) => {
      if (!/^a(0|[1-9][0-9]*)$/.test(text)) throw new Error('AccountNumber');
      return { value: BigInt(text.slice(1)) };
    },
  },
};

for (const model of ['gqlt', 'gqls']) {
  test(`pql conformance: the C++ service's corpus (${model})`, () => {
    const fixture = (name: string) => `rust/psio/tests/fixtures/pql_cpp_${model}_${name}`;
    const lines = (name: string) =>
      readFileSync(repo(fixture(name)), 'utf8').split('\n').filter((line) => line.length > 0).map((line) => {
        const tab = line.indexOf('\t');
        return [line.slice(0, tab), line.slice(tab + 1)];
      });
    const schemaBytes = bytesOf(fixture('schema.bin'));
    const schema = loadSchema(schemaBytes);
    assert.equal(toHex(schema.encode()), toHex(schemaBytes));
    const queries = lines('cases.tsv');
    const results = lines('results.tsv');
    assert.equal(results.length, queries.length);
    let passed = 0;
    let withErrors = 0;
    let dataNull = 0;
    queries.forEach(([text, request], i) => {
      const [answer, response] = results[i];
      const query = compileQuery(schema, text, { handlers: cppHandlers });
      assert.equal(toHex(query.request), request, `${model} #${i}: request for ${text}`);
      const json = readAnswer(schema, query, fromHex(answer), { handlers: cppHandlers });
      assert.equal(json, response, `${model} #${i}: response for ${text}`);
      if (json.includes('"errors"')) ++withErrors;
      if (json.startsWith('{"data":null')) ++dataNull;
      ++passed;
    });
    // 150 generated queries, then those with arguments (`with_arguments` in the Rust test).
    assert.equal(passed, model === 'gqlt' ? 193 : 164);
    if (model === 'gqlt') {
      assert.equal(withErrors, 88);
      assert.ok(dataNull > 0);
    }
  });
}

// ── Text ────────────────────────────────────────────────────────────────────

test('pql conformance: conformance/pql/schema.graphql is the SDL of the schema', () => {
  assert.equal(toSdl(loadSchema(bytesOf(SCHEMA))), readFileSync(repo('conformance/pql/schema.graphql'), 'utf8'));
  // The roots are named in a `schema` block when they are not found by name.
  const bytes = bytesOf(SCHEMA);
  bytes.set(Buffer.from('Quiry'), Buffer.from(bytes).indexOf('Query'));
  assert.ok(toSdl(loadSchema(bytes)).startsWith('schema {\n  query: Quiry\n  mutation: Mutation\n}\n\nscalar Filter\n\n'));
  for (const path of [RTOKENS_SCHEMA, 'rust/psio/tests/fixtures/pql_cpp_gqlt_schema.bin']) {
    const sdl = toSdl(loadSchema(bytesOf(path)));
    assert.ok(sdl.endsWith('\n') && !sdl.endsWith('\n\n') && sdl.includes('type Query {\n'));
  }
});

test('pql conformance: conformance/pql/text.json (a compiled query back as text)', () => {
  const schema = loadSchema(bytesOf(SCHEMA));
  const texts: { name: string; request: string; graphql: string }[] = jsonOf('conformance/pql/text.json');
  let passed = 0;
  for (const t of texts) {
    const c = cases.find((x) => x.name === t.name);
    assert.ok(c, t.name);
    const query = compileQuery(schema, c.text, { variables: c.variables });
    assert.equal(toHex(query.request), t.request, `${t.name}: request`);
    const text = toGraphql(schema, query);
    assert.equal(text, t.graphql, `${t.name}: graphql`);
    const again = compileQuery(schema, text);
    assert.equal(toHex(again.request), t.request, `${t.name}: the text compiles to the request`);
    assert.deepEqual(again.keys, query.keys, t.name);
    ++passed;
  }
  assert.equal(passed, texts.length);
  assert.equal(passed, 21);
});

test('pql text: every corpus query round-trips through its text', () => {
  let count = 0;
  const roundTrip = (schema: ReturnType<typeof loadSchema>, text: string, handlers: PsszCustomHandlers, variables?: string) => {
    const query = compileQuery(schema, text, { variables, handlers });
    const again = compileQuery(schema, toGraphql(schema, query, { handlers }), { handlers });
    assert.equal(toHex(again.request), toHex(query.request), text);
    assert.deepEqual(again.keys, query.keys);
    ++count;
  };
  const rt = loadSchema(bytesOf(RTOKENS_SCHEMA));
  for (const c of rtokens) roundTrip(rt, c.text, rtokensHandlers, c.variables);
  for (const model of ['gqlt', 'gqls']) {
    const schema = loadSchema(bytesOf(`rust/psio/tests/fixtures/pql_cpp_${model}_schema.bin`));
    const lines = readFileSync(repo(`rust/psio/tests/fixtures/pql_cpp_${model}_cases.tsv`), 'utf8').split('\n');
    for (const line of lines) if (line.length > 0) roundTrip(schema, line.slice(0, line.indexOf('\t')), cppHandlers);
  }
  assert.equal(count, 10 + 193 + 164);
});

test('pql text robustness: truncated and mutated pql', () => {
  const schema = loadSchema(bytesOf(SCHEMA));
  const next = rng(0x51ed270b);
  let written = 0;
  let refused = 0;
  const attempt = (pql: Uint8Array, keys: string[]) => {
    try {
      const text = toGraphql(schema, { pql, keys });
      parseGraphql(text);
      ++written;
    } catch (e) {
      assert.ok(e instanceof PqlTextError, String(e));
      assert.ok(e instanceof PqlError);
      ++refused;
    }
  };
  for (const c of cases) {
    if (c.compiles === false) continue;
    const { pql, keys } = compileQuery(schema, c.text, { variables: c.variables });
    for (let n = 0; n < pql.length; ++n) attempt(pql.subarray(0, n), keys);
    for (let i = 0; i < pql.length; ++i)
      for (const value of [0, 0xff, pql[i] ^ (1 << next(8)), next(256)]) {
        const mutated = pql.slice();
        mutated[i] = value;
        attempt(mutated, keys);
      }
    for (let k = 0; k < 100; ++k) {
      const mutated = pql.slice();
      for (let m = next(4) + 1; m > 0; --m) mutated[next(mutated.length)] = next(256);
      attempt(mutated, keys);
    }
    attempt(pql, keys.slice(1));
    attempt(pql, [...keys, 'extra']);
    attempt(pql, keys.map(() => 'not a name'));
  }
  assert.ok(written > 0 && refused > 0);
  const count = compileQuery(schema, '{ count }');
  assert.throws(() => toGraphql(schema, { pql: new Uint8Array(0), keys: [] }), /not a pql query/);
  assert.throws(() => toGraphql(schema, { pql: count.pql, keys: [] }), /fewer keys than fields/);
  assert.throws(() => toGraphql(schema, { pql: count.pql, keys: ['count', 'x'] }), /more keys than fields/);
  assert.throws(() => toGraphql(schema, { pql: count.pql, keys: ['a b'] }), /is not a GraphQL name/);
  assert.throws(() => toGraphql(schema, null as unknown as { pql: Uint8Array; keys: string[] }), PqlTextError);
  assert.throws(() => toGraphql(schema, { pql: fromHex('7001000000000000'), keys: [] }), /an empty selection set/);
});

// ── Introspection ───────────────────────────────────────────────────────────

const introspection: { name: string; text: string; variables: string; response: string }[] =
  jsonOf('conformance/pql/introspection.json');

test('pql conformance: conformance/pql/introspection.json', () => {
  const schema = loadSchema(bytesOf(SCHEMA));
  let passed = 0;
  for (const c of introspection) {
    assert.equal(introspect(schema, c.text, { variables: c.variables }), c.response, c.name);
    if (!c.response.startsWith('{"errors"')) assert.equal(isIntrospection(c.text), true, c.name);
    ++passed;
  }
  assert.equal(passed, introspection.length);
  assert.equal(passed, 14);
});

test('pql introspection: what is one, and what is not answered', () => {
  const schema = loadSchema(bytesOf(SCHEMA));
  assert.equal(isIntrospection('{ count }'), false);
  assert.equal(isIntrospection('{ __schema { types { name } } count }'), false);
  assert.equal(isIntrospection('{ __typename }'), true);
  assert.equal(isIntrospection('{ ...F } fragment F on Query { ... { __type(name: "Item") { name } } }'), true);
  assert.equal(isIntrospection('{ ...F } fragment F on Query { ...F }'), false);
  assert.equal(isIntrospection('{ ...Missing }'), false);
  assert.equal(isIntrospection('{ __typename'), false);
  assert.equal(isIntrospection('mutation { __typename }'), false);
  assert.equal(isIntrospection('query A { __typename } query B { __typename }'), false);
  assert.equal(isIntrospection('{ constructor }'), false);

  const notOne = '{"errors":[{"message":"Not an introspection query: one query that selects only \\"__schema\\", \\"__type\\" or \\"__typename\\"."}]}';
  assert.equal(introspect(schema, '{ count }'), notOne);
  assert.equal(introspect(schema, '{ __schema { types { name } } count }'), notOne);
  assert.equal(
    introspect(schema, '{ __typename'),
    '{"errors":[{"message":"expected a selection (a field name or \'...\'), found end of document (line 1, column 13)"}]}',
  );
  // Fragments on the service's query type, directives, includeDeprecated, a merged field.
  assert.equal(
    introspect(schema, 'query($t: Boolean = true) { ...R __type(name: "Shop") { name } }\n' +
      'fragment R on Query { __typename @skip(if: $t) __type(name: "Shop") { kind fields(includeDeprecated: false) { name } } }'),
    '{"data":{"__type":{"kind":"OBJECT","fields":[{"name":"title"},{"name":"items"}],"name":"Shop"}}}',
  );
  // A hidden slot is not a field; a type reference expands as deep as the query goes.
  const item = JSON.parse(introspect(schema, '{ __type(name: "Item") { fields { name } } }'));
  assert.equal(item.data.__type.fields.some((f: { name: string }) => f.name === 'secret'), false);
  const deep = '{ __type(name: "Shop") { fields { name type { ofType { ofType { ofType ' +
    '{ name kind fields { name type { ofType { name fields { name } } } } } } } } } } }';
  const shop = JSON.parse(introspect(schema, deep)).data.__type;
  const element = shop.fields.find((f: { name: string }) => f.name === 'items').type.ofType.ofType.ofType;
  assert.deepEqual([element.name, element.kind], ['Item', 'OBJECT']);
  assert.deepEqual(
    element.fields.find((f: { name: string }) => f.name === 'id').type.ofType, { name: 'Int', fields: null },
  );
  // Too deep, and garbage: a response either way, never a throw.
  let tooDeep = '{ __schema { queryType ';
  for (let i = 0; i < 40; ++i) tooDeep += '{ ofType ';
  tooDeep += '{ name }' + ' }'.repeat(41) + ' }';
  assert.match(introspect(schema, tooDeep), /^\{"errors":\[\{"message":"Selection sets are nested too deeply\./);
  for (const text of ['', '{', '{ __type(name: 5) { name } }', '{ __type(name: $x) { name } }', '{ __schema }',
    '{ __schema { types } }', '{ __typename { x } }', '{ __schema { types { name { x } } } }'])
    assert.match(introspect(schema, text), /^\{"errors":\[\{"message":"/, text);
  assert.match(introspect(schema, '{ __typename }', { variables: '[' }), /^\{"errors"/);
});

// ── The compiler ────────────────────────────────────────────────────────────

test('pql: the signature fold is 64-bit exact', () => {
  assert.equal(pqlFold(0n, 0n), 0n);
  // (1 * 0x100000001b3) rotated left by 23.
  assert.equal(pqlFold(0n, 1n), (0x100000001b3n << 23n) & 0xffff_ffff_ffff_ffffn);
  // A wrapping multiply and a rotate that carries the top bits round.
  const x = ((PQL_SIGNATURE_START ^ 0xffff_ffff_ffff_ffffn) * 0x100000001b3n) & 0xffff_ffff_ffff_ffffn;
  assert.equal(pqlFold(PQL_SIGNATURE_START, 0xffff_ffff_ffff_ffffn), ((x << 23n) | (x >> 41n)) & 0xffff_ffff_ffff_ffffn);
  const schema = loadSchema(bytesOf(SCHEMA));
  const count = schema.objects[schema.query].slots.find((f) => f?.name === 'count')!;
  assert.equal(compileQuery(schema, '{ count }').signature, pqlFold(PQL_SIGNATURE_START, count.signature));
});

test('pql: compile errors carry a message and a position', () => {
  const schema = loadSchema(bytesOf(SCHEMA));
  const refuse = (text: string, message: string, line: number, column: number, variables?: string) => {
    try {
      compileQuery(schema, text, { variables });
    } catch (e) {
      assert.ok(e instanceof PqlCompileError, text);
      assert.equal(e.message, message, text);
      assert.deepEqual([e.line, e.column], [line, column], text);
      assert.equal(String(e), `${message} (line ${line}, column ${column})`);
      return;
    }
    assert.fail(`${text} compiled`);
  };
  refuse('{ nope }', 'Cannot query field "nope" on type "Query".', 1, 3);
  refuse('{ item { id } }', 'Argument "id" of field "item" is required.', 1, 3);
  refuse('{ item(id: 1) { id { x } } }', 'Field "id" has no subfields to select.', 1, 17);
  refuse('{ item(id: 1) }', 'Field "item" needs a selection of subfields.', 1, 3);
  refuse('{ item(id: 1, id: 2) { id } }', 'Argument "id" is given twice.', 1, 3);
  refuse('{ item(id: 1, x: 2) { id } }', 'Unknown argument "x" on field "item".', 1, 3);
  refuse('{ item(id: 4294967296) { id } }', 'Argument "id" of field "item" has an invalid value: 4294967296', 1, 3);
  refuse('{ item(id: $x) { id } }', 'Variable "$x" is not defined.', 1, 3);
  refuse('query($id: Int!) { item(id: $id) { id } }', 'Variable "$id" is required.', 1, 7);
  refuse('subscription { count }', 'Subscriptions are not supported.', 1, 1);
  refuse('{ count @x }', 'Unknown directive "@x".', 1, 9);
  refuse('{ count @skip }', 'Directive "@skip" needs the argument "if".', 1, 9);
  refuse('{ count @skip(if: 1) }', 'Directive "@skip" needs a Boolean "if".', 1, 9);
  refuse('{ count @skip(if: true) }', 'Nothing is selected on "Query".', 1, 1);
  refuse('{ ...F }', 'Unknown fragment "F".', 1, 3);
  refuse('{ ...F } fragment F on Query { ...F }', 'Fragment "F" spreads itself.', 1, 32);
  refuse('{ ...F } fragment F on Item { id }', 'Fragment "F" is on "Item" and cannot be spread on "Query".', 1, 3);
  refuse('{ ... on Item { id } }', 'A fragment on "Item" cannot be spread on "Query".', 1, 3);
  refuse('{ search(text: "x") { ... on Query { count } } }', '"Query" is not a member of the union "SearchResult".', 1, 23);
  refuse('{ __schema { types { name } } }', '"__schema" is answered from the schema, not by the service (see introspection).', 1, 3);
  refuse('{ __typename(a: 1) }', '"__typename" takes no arguments and has no subfields.', 1, 3);
  refuse('{ a } { b }', 'The document has no operation to run, or several and no name.', 1, 1);
  refuse('{ item(id: 1) { id }', "expected a selection (a field name or '...'), found end of document", 1, 21);
  refuse('{ count }', 'variables must be a JSON object', 1, 1, '[1]');
  // A parse error is the cause of the compile error.
  try {
    compileQuery(schema, '{');
    assert.fail();
  } catch (e) {
    assert.ok(e instanceof PqlCompileError && e.cause instanceof GraphqlParseError);
  }
  // The operation is chosen by name.
  const two = 'query A { count } mutation B { bump(by: 1) }';
  assert.equal(compileQuery(schema, two, { operationName: 'B' }).pql[2], 1);
  assert.equal(compileQuery(schema, two, { operationName: 'A' }).pql[2], 0);
  assert.throws(() => compileQuery(schema, two, { operationName: 'C' }), PqlCompileError);
  assert.throws(() => compileQuery(schema, two), PqlCompileError);
});

test('pql: variables are exact, whatever their spelling', () => {
  const schema = loadSchema(bytesOf(SCHEMA));
  const wide = cases.find((c) => c.name === 'wide integers')!;
  const text = 'query($n: UInt64!, $m: Int64!) { big(n: $n, m: $m) }';
  // A 64-bit integer in the JSON text of the variables, as a number and as an I-JSON string ...
  for (const variables of [
    '{"n": 18446744073709551615, "m": -9007199254740993}',
    '{"n": "18446744073709551615", "m": "-9007199254740993"}',
  ])
    assert.equal(toHex(compileQuery(schema, text, { variables }).pql), wide.request!.slice(16), variables);
  // ... and as a bigint in a parsed object.
  const query = compileQuery(schema, text, { variables: { n: 18446744073709551615n, m: -9007199254740993n } });
  assert.equal(toHex(query.pql), wide.request!.slice(16));
  // A default is used when the request gives nothing; null is a value.
  const withDefault = 'query($by: Float = 2.5) { scale(by: $by) }';
  assert.equal(toHex(compileQuery(schema, withDefault).pql), toHex(compileQuery(schema, '{ scale(by: 2.5) }').pql));
  assert.throws(() => compileQuery(schema, withDefault, { variables: '{"by": null}' }), /is required/);
  for (const bad of ['{', '{"a":}', '[', '{"a":1,}', '{"a":01}', 'nul', '{"a":"\\x"}', '{"a":1e999}', '1 2'])
    assert.throws(() => compileQuery(schema, '{ count }', { variables: bad }), PqlCompileError, bad);
  assert.throws(() => compileQuery(schema, '{ count }', { variables: { f: () => 1 } }), PqlCompileError);
  assert.throws(() => compileQuery(schema, '{ count }', { variables: { x: NaN } }), PqlCompileError);
});

test('pql: fragments that multiply are refused, not expanded', () => {
  const schema = loadSchema(bytesOf(SCHEMA));
  let text = '{ ...F0 }';
  for (let i = 0; i < 30; ++i) text += ` fragment F${i} on Query { ...F${i + 1} ...F${i + 1} }`;
  text += ' fragment F30 on Query { count }';
  assert.throws(() => compileQuery(schema, text), PqlCompileError);
});

// ── The answer ──────────────────────────────────────────────────────────────

test('pql: answers that are not a response', () => {
  const schema = loadSchema(bytesOf(SCHEMA));
  const query = compileQuery(schema, '{ count }');
  assert.equal(readAnswer(schema, query, fromHex('00050000000405000000')), '{"data":{"count":5}}');
  assert.equal(readAnswer(schema, query, Uint8Array.of(1, 0x6e, 0x6f, 0x22)), '{"errors":[{"message":"no\\""}]}');
  assert.equal(
    readAnswer(schema, query, Uint8Array.of(2)),
    '{"errors":[{"message":"the query was compiled for other definitions of the fields it uses"}]}',
  );
  // No data bytes: `data` is null (a field that cannot be null failed).
  assert.equal(readAnswer(schema, query, fromHex('0000000000')), '{"data":null}');
  assert.equal(requestError('a\n\u0001b'), '{"errors":[{"message":"a\\n\\u0001b"}]}');
  for (const bad of ['', '03', '00', '0001000000', '00ff000000', '000500000004050000', '01ff', '0005000000040500000001'])
    assert.throws(() => readAnswer(schema, query, fromHex(bad)), PqlAnswerError, bad);
  assert.throws(() => readAnswer(schema, query, 'x' as unknown as Uint8Array), PqlAnswerError);
});

test('pql: plain JSON writes every integer as a number', () => {
  const schema = loadSchema(bytesOf(SCHEMA));
  const c = cases.find((x) => x.name === 'scalars and flatten')!;
  const query = compileQuery(schema, c.text);
  const plain = readAnswer(schema, query, fromHex(c.answer!), { plain: true });
  assert.equal(plain, c.response!.replace('"18446744073709551612"', '18446744073709551612'));
});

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

test('pql robustness: truncated and mutated answers', () => {
  const corpora: [string, Case[], PsszCustomHandlers | undefined][] = [
    [SCHEMA, cases, undefined], [RTOKENS_SCHEMA, rtokens, rtokensHandlers],
  ];
  const next = rng(0x9e3779b9);
  let read = 0;
  let refused = 0;
  for (const [path, list, handlers] of corpora) {
    const schema = loadSchema(bytesOf(path));
    for (const c of list) {
      if (c.compiles === false) continue;
      const query = compileQuery(schema, c.text, { variables: c.variables, handlers });
      const answer = fromHex(c.answer!);
      const attempt = (bytes: Uint8Array) => {
        try {
          const json = readAnswer(schema, query, bytes, { handlers });
          JSON.parse(json);
          ++read;
        } catch (e) {
          assert.ok(e instanceof PqlAnswerError, `${c.name}: ${String(e)}`);
          assert.equal(typeof e.message, 'string');
          ++refused;
        }
      };
      for (let n = 0; n < answer.length; ++n) attempt(answer.subarray(0, n));
      for (let i = 0; i < answer.length; ++i) {
        for (const value of [0, 0xff, answer[i] ^ (1 << next(8)), next(256)]) {
          const mutated = answer.slice();
          mutated[i] = value;
          attempt(mutated);
        }
      }
      for (let k = 0; k < 50; ++k) {
        const mutated = new Uint8Array(answer.length + next(5));
        mutated.set(answer);
        for (let m = next(4) + 1; m > 0; --m) mutated[next(mutated.length)] = next(256);
        attempt(mutated);
      }
    }
  }
  assert.ok(read > 0 && refused > 0);
});

test('pql robustness: garbage query text', () => {
  const schema = loadSchema(bytesOf(SCHEMA));
  const next = rng(0x2545f491);
  const alphabet = ['{', '}', '(', ')', ':', '$', '@', '...', '"', '"""', '\\', '\n', ' ', 'on', 'query', 'fragment',
    'item', 'id', 'search', '__typename', 'skip', 'if', 'true', '1', '-', '.', 'e', '[', ']', '!', '=', 'é',
    '😀', '\ud800', '\u0000', '#', ',', 'F', 'Item', 'Query'];
  const texts: string[] = ['', ' ', '﻿', '{'.repeat(100_000), '{a'.repeat(50_000), '{f(a:' + '['.repeat(100_000)];
  for (const c of cases) {
    for (let n = 0; n <= c.text.length; ++n) texts.push(c.text.slice(0, n));
    for (let k = 0; k < 200; ++k) {
      const at = next(c.text.length + 1);
      texts.push(c.text.slice(0, at) + alphabet[next(alphabet.length)] + c.text.slice(at + next(3)));
    }
  }
  for (let k = 0; k < 3000; ++k) {
    let text = '';
    for (let n = next(40); n > 0; --n) text += alphabet[next(alphabet.length)];
    texts.push(text);
  }
  let parsed = 0;
  let compiled = 0;
  for (const text of texts) {
    try {
      parseGraphql(text);
      ++parsed;
    } catch (e) {
      assert.ok(e instanceof GraphqlParseError, JSON.stringify(text));
      assert.ok(e.line >= 1 && e.column >= 1);
    }
    try {
      const query = compileQuery(schema, text);
      assert.ok(query.pql.length >= 8);
      ++compiled;
    } catch (e) {
      assert.ok(e instanceof PqlCompileError, `${JSON.stringify(text)}: ${String(e)}`);
    }
  }
  assert.ok(parsed > 0 && compiled > 0);
  for (const bad of [undefined, null, 1, {}]) {
    assert.throws(() => parseGraphql(bad as unknown as string), GraphqlParseError);
    assert.throws(() => compileQuery(schema, bad as unknown as string), PqlCompileError);
  }
});

test('pql robustness: bytes that are not a schema', () => {
  const bytes = bytesOf(SCHEMA);
  const next = rng(0x1234567);
  assert.throws(() => loadSchema(new Uint8Array(0)), PqlSchemaError);
  assert.throws(() => loadSchema('x' as unknown as Uint8Array), PqlSchemaError);
  let loaded = 0;
  for (let k = 0; k < 400; ++k) {
    const mutated = k < 100 ? bytes.slice(0, next(bytes.length)) : bytes.slice();
    if (k >= 100) for (let m = next(3) + 1; m > 0; --m) mutated[next(mutated.length)] = next(256);
    try {
      const schema = loadSchema(mutated);
      ++loaded;
      // Whatever loads is safe to compile against.
      for (const c of cases.slice(0, 12)) {
        try {
          compileQuery(schema, c.text, { variables: c.variables });
        } catch (e) {
          assert.ok(e instanceof PqlCompileError, String(e));
        }
      }
    } catch (e) {
      assert.ok(e instanceof PqlSchemaError, String(e));
    }
  }
  assert.ok(loaded >= 0);
});

// ── The client ──────────────────────────────────────────────────────────────

test('pql client: schema fetch, answers, and the retry after an upgrade', async () => {
  const schemaBytes = bytesOf(SCHEMA);
  const answers = new Map(cases.filter((c) => c.compiles !== false).map((c) => [c.request!, c.answer!]));
  const log: string[] = [];
  const transport = async (what: PqlPost): Promise<Uint8Array> => {
    log.push(what.kind);
    if (what.kind === 'schema') return schemaBytes;
    const answer = answers.get(toHex(what.body));
    if (answer === undefined) throw new Error('unknown request');
    return fromHex(answer);
  };
  const client = new PqlClient(transport);
  assert.equal(client.schema, null);
  for (const c of cases) {
    if (c.compiles === false) continue;
    assert.equal(await client.graphql(c.text, { variables: c.variables }), c.response, c.name);
  }
  assert.equal(log.filter((kind) => kind === 'schema').length, 1);
  assert.ok(client.schema);

  // A query that does not compile: the schema is checked once, nothing is sent.
  log.length = 0;
  const outcome = await client.tryGraphql('{ nope }');
  assert.equal(outcome.kind, 'notCompiled');
  assert.deepEqual(log, ['schema']);
  assert.equal(
    await client.graphql('{ nope }'),
    '{"errors":[{"message":"Cannot query field \\"nope\\" on type \\"Query\\". (line 1, column 3)"}]}',
  );
  // Introspection is answered from the schema held: nothing is sent.
  log.length = 0;
  assert.deepEqual(await client.tryGraphql('{ __schema { queryType { name } } __typename }'), {
    kind: 'answer', json: '{"data":{"__schema":{"queryType":{"name":"Query"}},"__typename":"Query"}}',
  });
  assert.equal(await client.graphql(introspection[7].text, { variables: introspection[7].variables }), introspection[7].response);
  assert.deepEqual(log, []);
  // A query that mixes it with the service's fields is the compiler's to refuse.
  assert.equal((await client.tryGraphql('{ __schema { types { name } } count }')).kind, 'notCompiled');

  // The service says "other definitions" and publishes the schema already held: no second attempt.
  const stale: string[] = [];
  const refusing = new PqlClient(async (what) => {
    stale.push(what.kind);
    return what.kind === 'schema' ? schemaBytes : Uint8Array.of(2);
  });
  assert.equal(
    await refusing.graphql('{ count }'),
    requestError('the service refused the query as compiled for other field definitions than the ones it publishes'),
  );
  assert.deepEqual(stale, ['schema', 'query', 'schema']);

  // The service was upgraded: the schema is fetched again and the query compiled again, once.
  const other = loadSchema(schemaBytes);
  const renamed = bytesOf(SCHEMA);
  const at = Buffer.from(renamed).indexOf('count');
  renamed.set(Buffer.from('total'), at);
  assert.equal(loadSchema(renamed).objects[other.query].slots.some((f) => f?.name === 'total'), true);
  let upgraded = false;
  const calls: string[] = [];
  const upgrading = new PqlClient(async (what) => {
    calls.push(what.kind);
    if (what.kind === 'schema') return upgraded ? renamed : schemaBytes;
    if (!upgraded) {
      upgraded = true;
      return Uint8Array.of(2);
    }
    return fromHex('00050000000405000000');
  });
  assert.equal(await upgrading.graphql('{ n: count }'), '{"errors":[{"message":"Cannot query field \\"count\\" on type \\"Query\\". (line 1, column 3)"}]}');
  assert.deepEqual(calls, ['schema', 'query', 'schema']);
  assert.equal(await upgrading.graphql('{ n: total }'), '{"data":{"n":5}}');

  // A transport failure and an unreadable schema or answer reject with an Error.
  await assert.rejects(new PqlClient(async () => { throw new Error('offline'); }).graphql('{ count }'), /offline/);
  await assert.rejects(new PqlClient(async () => Uint8Array.of(1, 2, 3)).graphql('{ count }'), PqlSchemaError);
  await assert.rejects(
    new PqlClient(async (what) => (what.kind === 'schema' ? schemaBytes : Uint8Array.of(9))).graphql('{ count }'),
    PqlAnswerError,
  );
  assert.ok(new PqlAnswerError('x') instanceof PqlError);

  // Plain JSON for the whole client.
  const big = cases.find((c) => c.name === 'scalars and flatten')!;
  const plain = new PqlClient(transport, { plain: true });
  assert.equal(await plain.graphql(big.text), big.response!.replace('"18446744073709551612"', '18446744073709551612'));
});

// ── The parser (the tests of rust/psio/src/graphql/parser.rs that matter most) ──

const field = (text: string): GraphqlField => {
  const first = parseGraphql(text).operations[0].selection[0];
  assert.equal(first.kind, 'Field');
  return first as GraphqlField;
};
const val = (text: string): GraphqlValue => field(`{f(a: ${text})}`).arguments[0].value;
const str = (value: string): GraphqlValue => ({ kind: 'String', value });

function errAt(text: string, line: number, column: number, parts: string[]): void {
  try {
    parseGraphql(text);
  } catch (e) {
    assert.ok(e instanceof GraphqlParseError, text);
    assert.deepEqual([e.line, e.column], [line, column], `${JSON.stringify(text)}: ${e.message}`);
    for (const part of parts) assert.ok(e.message.includes(part), `${JSON.stringify(text)}: ${e.message} lacks ${part}`);
    return;
  }
  assert.fail(`${JSON.stringify(text)} parsed`);
}

test('graphql parser: operations, variables and fragments', () => {
  assert.deepEqual(parseGraphql('{ a }'), {
    operations: [{
      kind: 'query', name: null, variables: [], directives: [],
      selection: [{ kind: 'Field', alias: null, name: 'a', arguments: [], directives: [], selection: [], pos: { line: 1, column: 3 } }],
      pos: { line: 1, column: 1 },
    }],
    fragments: [],
  });
  const doc = parseGraphql('query A { a }\nmutation B { b }\nsubscription C { c }\nquery { d }\nmutation { e }');
  assert.deepEqual(
    doc.operations.map((o) => [o.kind, o.name, o.pos.line, o.pos.column]),
    [['query', 'A', 1, 1], ['mutation', 'B', 2, 1], ['subscription', 'C', 3, 1], ['query', null, 4, 1], ['mutation', null, 5, 1]],
  );
  // Keywords are ordinary names elsewhere.
  const keywords = parseGraphql('query query { query mutation fragment on true null type }');
  assert.equal(keywords.operations[0].name, 'query');
  assert.deepEqual(
    keywords.operations[0].selection.map((s) => (s as GraphqlField).name),
    ['query', 'mutation', 'fragment', 'on', 'true', 'null', 'type'],
  );
  const fragment = parseGraphql('fragment query on on { a }').fragments[0];
  assert.deepEqual([fragment.name, fragment.typeCondition], ['query', 'on']);
  assert.deepEqual(parseGraphql('query Q @a @b(x: 1) { f }').operations[0].directives, [
    { name: 'a', arguments: [], pos: { line: 1, column: 9 } },
    { name: 'b', arguments: [{ name: 'x', value: { kind: 'Int', text: '1' } }], pos: { line: 1, column: 12 } },
  ]);

  const vars = parseGraphql(
    'query Q($a: Int, $b: [String!]! = ["x"] $c: Pos = {x: 1, y: 2.5} @deprecated(reason: "no") @x, $d: [[Int]!]) { f }',
  ).operations[0].variables;
  assert.equal(vars.length, 4);
  assert.deepEqual(vars[0], { name: 'a', type: { kind: 'Named', name: 'Int' }, default: null, pos: { line: 1, column: 9 } });
  assert.deepEqual(vars[1].type, {
    kind: 'NonNull', type: { kind: 'List', type: { kind: 'NonNull', type: { kind: 'Named', name: 'String' } } },
  });
  assert.deepEqual(vars[1].default, { kind: 'List', items: [str('x')] });
  assert.deepEqual(vars[1].pos, { line: 1, column: 18 });
  assert.deepEqual(vars[2].default, {
    kind: 'Object',
    fields: [{ name: 'x', value: { kind: 'Int', text: '1' } }, { name: 'y', value: { kind: 'Float', text: '2.5' } }],
  });
  assert.deepEqual(vars[3].type, {
    kind: 'List', type: { kind: 'NonNull', type: { kind: 'List', type: { kind: 'Named', name: 'Int' } } },
  });

  const f = field('{\n  x: y(a: 1, b: $v) @skip(if: true) @z {\n    leaf\n  }\n  other\n}');
  assert.deepEqual([f.alias, f.name, f.pos], ['x', 'y', { line: 2, column: 3 }]);
  assert.deepEqual(f.arguments, [
    { name: 'a', value: { kind: 'Int', text: '1' } }, { name: 'b', value: { kind: 'Variable', name: 'v' } },
  ]);
  assert.deepEqual(f.directives.map((d) => d.name), ['skip', 'z']);

  const spreads = parseGraphql('{ ...F @a ... on T @b { x } ... @c { y } ... { z } }').operations[0].selection;
  assert.deepEqual(spreads.map((s) => s.kind), ['FragmentSpread', 'InlineFragment', 'InlineFragment', 'InlineFragment']);
  assert.deepEqual(spreads.map((s) => (s.kind === 'InlineFragment' ? s.typeCondition : null)), [null, 'T', null, null]);
});

test('graphql parser: errors and their positions', () => {
  errAt('query () { a }', 1, 8, ['variable definition', "found ')'"]);
  errAt('query Q($a) { a }', 1, 11, ["expected ':'", "found ')'"]);
  errAt('query Q(a: Int) { a }', 1, 9, ['found name "a"']);
  errAt('query Q($a: [Int) { a }', 1, 17, ["expected ']'", "found ')'"]);
  errAt('query Q($a: Int!!) { a }', 1, 17, ["found '!'"]);
  errAt('query Q($a: Int = $b) { a }', 1, 19, ['constant', "'$'"]);
  errAt('query Q($a: [Int] = [1, $b]) { a }', 1, 25, ['constant']);
  errAt('query Q($a: Int @d(x: $b)) { a }', 1, 23, ['constant']);
  errAt('{}', 1, 2, ['expected a selection', "found '}'"]);
  errAt('{ a {} }', 1, 6, ['expected a selection', "found '}'"]);
  errAt('{ a() }', 1, 5, ['expected an argument name', "found ')'"]);
  errAt('{ a: }', 1, 6, ['field name', "found '}'"]);
  errAt('{ a(1: 2) }', 1, 5, ['argument name', 'found number 1']);
  errAt('{ a', 1, 4, ['found end of document']);
  errAt('{ a } }', 1, 7, ['operation or fragment definition', "found '}'"]);
  errAt('{ "a" }', 1, 3, ['found a string']);
  errAt('query Q a', 1, 9, ["expected '{'", 'found name "a"']);
  errAt('{\n  a: b\n  ?\n}', 3, 3, ["unexpected character '?'"]);
  errAt('{ a | b }', 1, 5, ["found '|'"]);
  errAt('{ ...on }', 1, 9, ["type name after 'on'", "found '}'"]);
  errAt('{ ... on T }', 1, 12, ["expected '{'", "found '}'"]);
  errAt('{ a ... }', 1, 9, ["after '...'", "found '}'"]);
  errAt('{ a .. }', 1, 5, ["expected '...'"]);
  errAt('fragment on on T { a }', 1, 10, ['fragment name', 'found name "on"']);
  errAt('fragment on T { a }', 1, 10, ['not a valid fragment name']);
  errAt('fragment F { a }', 1, 12, ["expected 'on'", "found '{'"]);
  errAt('fragment F on T {}', 1, 18, ['expected a selection']);
  errAt('', 1, 1, ['operation or fragment definition', 'found end of document']);
  errAt('  \n ', 2, 2, ['found end of document']);
  errAt('# only a comment\n,,,', 2, 4, ['found end of document']);
  errAt('﻿', 1, 2, ['found end of document']);
  for (const text of ['type Foo { a: Int }', 'schema { query: Q }', 'extend type Foo { a: Int }', '"doc" type Foo { a: Int }'])
    errAt(text, 1, 1, ['type-system definitions are not supported']);
  errAt('{ a }\ntype Foo { a: Int }', 2, 1, ['not supported', 'found name "type"']);
  errAt('foo { a }', 1, 1, ['operation or fragment definition', 'found name "foo"']);
  // Columns count characters, not UTF-16 units or bytes.
  errAt('{ a(s: "héé") ? }', 1, 15, ["'?'"]);
  errAt('{ a(s: "\u{1F600}") ? }', 1, 13, ["'?'"]);
  errAt('{ a # \u{1F600}é\n ? }', 2, 2, ["'?'"]);
  errAt('# \u{1F600}é', 1, 5, ['end of document']);
  errAt('{ a(s: """\n\r\n\r""") ? }', 4, 6, ["'?'"]);
  errAt('{ a(s: "\\u0041\\n") ? }', 1, 20, ["'?'"]);
  errAt('{ é }', 1, 3, ["unexpected character 'é'"]);
  errAt('{ a b }', 1, 4, ['unexpected character']);
  errAt('{ a \u0000 }', 1, 5, ['unexpected character']);
  errAt('{ a-b }', 1, 5, ['expected a digit', "'b'"]);
});

test('graphql parser: numbers, strings and block strings', () => {
  assert.deepEqual(val('0'), { kind: 'Int', text: '0' });
  assert.deepEqual(val('-12'), { kind: 'Int', text: '-12' });
  assert.deepEqual(val('-0'), { kind: 'Int', text: '-0' });
  assert.deepEqual(val('1.5e3'), { kind: 'Float', text: '1.5e3' });
  assert.deepEqual(val('1E-2'), { kind: 'Float', text: '1E-2' });
  const numberError = (text: string, column: number, part: string) => errAt(`{f(a: ${text})}`, 1, column, [part]);
  numberError('01', 8, 'leading zero');
  numberError('-01', 9, 'leading zero');
  numberError('1.', 9, 'expected a digit');
  numberError('.5', 7, "expected '...'");
  numberError('1e+', 10, 'expected a digit');
  numberError('-', 8, 'expected a digit');
  numberError('+1', 7, "unexpected character '+'");
  numberError('0x1F', 8, 'end of the number');
  numberError('1.2.3', 10, 'end of the number');
  numberError('123abc', 10, "found 'a'");

  assert.deepEqual(val('""'), str(''));
  assert.deepEqual(val('"a\\"b\\\\c\\/d\\b\\f\\n\\r\\te"'), str('a"b\\c/d\b\f\n\r\te'));
  assert.deepEqual(val('"\\u0041\\u00e9\\u00E9\\uFFFF\\u0000"'), str('Aéé￿\u0000'));
  assert.deepEqual(val('"unescaped é \u{1F600} # , { }"'), str('unescaped é \u{1F600} # , { }'));
  assert.deepEqual(val('"a\tb\u007f"'), str('a\tb\u007f'));
  assert.deepEqual(val('"\\uD83D\\uDE00"'), str('\u{1F600}'));
  assert.deepEqual(val('"\\uD800\\uDC00\\uDBFF\\uDFFF"'), str('\u{10000}\u{10FFFF}'));
  assert.deepEqual(val('"\\u{41}\\u{1F600}\\u{0}\\u{10FFFF}\\u{00000041}\\u{e9}"'), str('A\u{1F600}\u0000\u{10FFFF}Aé'));
  assert.deepEqual(val('["" "a"]'), { kind: 'List', items: [str(''), str('a')] });
  const stringError = (text: string, column: number, part: string) => errAt(`{f(a: ${text})}`, 1, column, [part]);
  stringError('"abc', 7, 'unterminated string');
  stringError('"a\\qb"', 9, 'invalid escape sequence');
  stringError('"\\uD800"', 8, 'lone surrogate U+D800');
  stringError('"\\uDC00"', 8, 'lone surrogate U+DC00');
  stringError('"\\u{D800}"', 8, 'U+D800 is a surrogate');
  stringError('"\\u{110000}"', 8, 'beyond U+10FFFF');
  stringError('"\\u{}"', 8, 'expected a hex digit');
  stringError('"\\u12"', 8, 'four hex digits');
  stringError('"a\u0001"', 9, 'control character');
  errAt('{f(a: "abc\n")}', 1, 7, ['unterminated string', 'end of line']);

  const block = (body: string) => val(`"""${body}"""`);
  assert.deepEqual(block(''), str(''));
  assert.deepEqual(block('contains " quote'), str('contains " quote'));
  assert.deepEqual(block('contains \\""" triple quote'), str('contains """ triple quote'));
  assert.deepEqual(block('unescaped \\n\\r\\b\\t\\f\\u1234 \\\\ \\" x'), str('unescaped \\n\\r\\b\\t\\f\\u1234 \\\\ \\" x'));
  assert.deepEqual(block('multi\rline\r\nnormalized'), str('multi\nline\nnormalized'));
  assert.deepEqual(
    block('\n    Hello,\n      World!\n\n    Yours,\n      GraphQL.\n  '), str('Hello,\n  World!\n\nYours,\n  GraphQL.'),
  );
  assert.deepEqual(block('  first\n    second\n   third'), str('  first\n second\nthird'));
  assert.deepEqual(block('\n\t\ta\n\t\t\tb\n'), str('a\n\tb'));
  assert.deepEqual(block('\n  a\n \n      \n  b\n'), str('a\n\n    \nb'));
  assert.deepEqual(block('\n   \n\t\n'), str(''));
  assert.deepEqual(block('\n  a  \n  b\t\n'), str('a  \nb\t'));
  assert.deepEqual(block('\n    a\nb\n'), str('    a\nb'));
  assert.deepEqual(val('["""""" 1]'), { kind: 'List', items: [str(''), { kind: 'Int', text: '1' }] });
  errAt('{f(a: """abc)}', 1, 7, ['unterminated block string']);
  errAt('{f(a: """abc\\""")}', 1, 7, ['unterminated block string']);
  errAt('{f(a: """a\u0001""")}', 1, 11, ['control character']);
  errAt('{f(a: """a"""")}', 1, 14, ['unterminated string']);

  assert.deepEqual(val('$ v'), { kind: 'Variable', name: 'v' });
  assert.deepEqual(val('true'), { kind: 'Boolean', value: true });
  assert.deepEqual(val('null'), { kind: 'Null' });
  assert.deepEqual(val('nulls'), { kind: 'Enum', name: 'nulls' });
  assert.deepEqual(val('{a: [1, {b: RED}]}'), {
    kind: 'Object',
    fields: [{
      name: 'a',
      value: { kind: 'List', items: [{ kind: 'Int', text: '1' }, { kind: 'Object', fields: [{ name: 'b', value: { kind: 'Enum', name: 'RED' } }] }] },
    }],
  });
});

test('graphql parser: nesting limits', () => {
  const MAX = 64;
  const selection = (depth: number) => '{a'.repeat(depth) + '}'.repeat(depth);
  const inline = (depth: number) => `{a${'...{a'.repeat(depth - 1)}${'}'.repeat(depth - 1)}}`;
  const list = (depth: number) => `{f(a: ${'['.repeat(depth)}${']'.repeat(depth)})}`;
  const object = (depth: number) => `{f(a: ${'{k:'.repeat(depth)}1${'}'.repeat(depth)})}`;
  const type = (depth: number) => `query($v: ${'['.repeat(depth)}T${']!'.repeat(depth)}){a}`;
  for (const make of [selection, inline, list, object, type]) parseGraphql(make(MAX));
  parseGraphql(`fragment F on T ${selection(MAX)}`);
  errAt(selection(MAX + 1), 1, 2 * MAX + 1, ['selection sets are nested more than 64 deep']);
  errAt(list(MAX + 1), 1, 7 + MAX, ['list and object values are nested more than 64 deep']);
  assert.throws(() => parseGraphql(inline(MAX + 1)), /selection sets/);
  assert.throws(() => parseGraphql(object(MAX + 1)), /list and object values/);
  assert.throws(() => parseGraphql(type(MAX + 1)), /list types/);
  assert.throws(() => parseGraphql(`{f(a: ${'[{k:'.repeat(33)}${'}]'.repeat(33)})}`), /list and object values/);
  parseGraphql(`{f(a: ${'[{k:'.repeat(32)}1${'}]'.repeat(32)})}`);
  // The limit is on depth, not on size.
  parseGraphql(`{${'a{b{c}} '.repeat(5000)}}`);
  parseGraphql(`{f(a: [${'[[1]] '.repeat(5000)}])}`);
  // Deep input is refused, not recursed into.
  for (const text of ['{'.repeat(200_000), '{a'.repeat(200_000), `{f(a: ${'['.repeat(200_000)}`, `{f(a: ${'{k:'.repeat(200_000)}`])
    assert.throws(() => parseGraphql(text), GraphqlParseError);
});

// The client does not write what the service refuses: an integer that is no
// value of the argument's type is an error where the query is compiled
// (rust/psio/tests/graphql_hardening.rs writes the schema).
test("pql: an integer that is no value of the argument's type does not compile", () => {
  const schema = loadSchema(bytesOf('rust/psio/tests/fixtures/pql_hardening_schema.bin'));
  for (const text of ['{ tiny(v: 128) }', '{ tiny(v: 200) }', '{ tiny(v: 255) }', '{ tiny(v: -129) }',
    '{ maybe(v: 200) }', '{ byte(v: 256) }', '{ byte(v: -1) }', 'mutation { step(by: 200) }']) {
    assert.throws(() => compileQuery(schema, text), PqlCompileError, text);
  }
  for (const text of ['{ tiny(v: 127) }', '{ tiny(v: -128) }', '{ byte(v: 255) }', '{ small(v: 200) }']) {
    assert.ok(compileQuery(schema, text).pql.length > 8, text);
  }
});

// U+FEFF at the start of a name is a character of it: no type has that name.
test('pql introspection: a leading U+FEFF in a type name is not dropped', () => {
  const schema = loadSchema(bytesOf(SCHEMA));
  const name = schema.objects[schema.query].name;
  assert.equal(introspect(schema, `{ __type(name: "${name}") { name } }`), `{"data":{"__type":{"name":"${name}"}}}`);
  for (const text of [
    `{ __type(name: "\\uFEFF${name}") { name } }`,
    `{ __type(name: "﻿${name}") { name } }`,
  ]) assert.equal(introspect(schema, text), '{"data":{"__type":null}}', text);
  assert.equal(
    introspect(schema, 'query($n: String!) { __type(name: $n) { name } }', { variables: { n: `﻿${name}` } }),
    '{"data":{"__type":null}}',
  );
});

test('pssz read limits: the zero-size element limit is the reader\'s to set', () => {
  // 3,000 arrays of 1,000 empty records: 3,003,000 elements with no bytes behind them.
  const schema = new PsszSchema({
    Empty: { Struct: {} },
    Inner: { Array: { type: 'Empty', len: 1000 } },
    Outer: { Array: { type: 'Inner', len: 3000 } },
    // Each array within 2^20; the product is not.
    Deep: { Array: { type: { Array: { type: 'Empty', len: 1 << 20 } }, len: 1 << 20 } },
  });
  const outer = schema.type('Outer');
  const nothing = new Uint8Array(0);

  // The defaults refuse it, as a refusal and not as malformed bytes.
  assert.throws(() => outer.decode(nothing), (e: unknown) => e instanceof PsszError && e.kind === 'limit' && e.message === READ_LIMIT_MESSAGE);
  assert.throws(() => schema.type('Deep').decode(nothing), (e: unknown) => e instanceof PsszError && e.kind === 'limit');
  assert.throws(() => new PsszJsonTranscoder(schema.type('Deep')).toJson(nothing), (e: unknown) => e instanceof PsszError && e.kind === 'limit');

  // A reader that says so reads it.
  const read = outer.decode(nothing, { limits: { zeroSizeElements: Infinity } }) as unknown[][];
  assert.equal(read.length, 3000);
  assert.equal(read[2999].length, 1000);

  // One budget across calls.
  const budget = { zeroSizeElements: 5_000_000 };
  outer.psszToJson(nothing, 'json', { limits: budget });
  assert.equal(budget.zeroSizeElements, 5_000_000 - 3_003_000);
  assert.throws(() => outer.psszToJson(nothing, 'json', { limits: budget }), (e: unknown) => e instanceof PsszError && e.kind === 'limit');

  // Bytes that are wrong are not a refusal under the limits.
  assert.throws(() => outer.decode(new Uint8Array(1)), (e: unknown) => e instanceof PsszError && e.kind === 'bytes');
  assert.equal(defaultReadLimits().zeroSizeElements, DEFAULT_ZERO_SIZE_ELEMENTS);
});
