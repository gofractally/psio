// The generated types and the typed reader agree (docs/pql.md, section 12).
//
// This file is two tests in one:
//
//   WHEN IT IS COMPILED (`npm test` begins with `tsc`): every use below of a
//   value the reader gives is typed by the modules pql-prepare generated
//   (src/test/generated/*.pql.ts, kept current by pql-typed.test.ts). A member
//   the generator types as something else than is asked here, or a line marked
//   `@ts-expect-error` that compiles after all, stops the build.
//
//   WHEN IT RUNS: the same expressions are checked to BE what their type
//   says, on the answers of conformance/pql/typed.json.
//
// Each `is*` function below does both with one argument: its parameter type
// is what the generated type must be assignable to, and its body is what the
// value must be.
//
// FAULT: the generator and the reader drifting apart: a 64-bit integer typed
// `number` (or read as one), bytes typed `number[]`, a nullable position
// without `| null`, a member the query did not select usable in a page.

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { fromHex, type PqlAnswer, type PqlTypedQuery } from '../index.js';
import { scalarsQuery, type ScalarsData, type ScalarsVariables } from './generated/scalars.pql.js';
import { echoQuery, type EchoVariables } from './generated/echo.pql.js';
import { rowsQuery, type RowsData, type RowsVariables } from './generated/rows.pql.js';
import { rowQuery } from './generated/row.pql.js';
import { shapesQuery, type ShapesVariables } from './generated/shapes.pql.js';
import { fragileQuery, type FragileData } from './generated/fragile.pql.js';
import { strictQuery } from './generated/strict.pql.js';
import { pageQuery, type PageData } from './generated/page.pql.js';

interface Corpus {
  queries: { name: string; calls: { request: string; answer: string }[] }[];
}
const corpus: Corpus = JSON.parse(readFileSync(new URL('../../../conformance/pql/typed.json', import.meta.url), 'utf8'));
const calls = (name: string) => corpus.queries.find((query) => query.name === name)!.calls;

/** The data of an answer that has some. */
function data<Data>(read: PqlAnswer<Data>): Data {
  assert.ok(read.kind === 'data' && read.data !== null);
  return read.data;
}

// What a value must be typed as, and be.
const isNumber = (value: number) => assert.equal(typeof value, 'number');
const isBigint = (value: bigint) => assert.equal(typeof value, 'bigint');
const isString = (value: string) => assert.equal(typeof value, 'string');
const isBoolean = (value: boolean) => assert.equal(typeof value, 'boolean');
const isBytes = (value: Uint8Array) => assert.ok(value instanceof Uint8Array);
const isNull = (value: null) => assert.equal(value, null);
const isList = (value: readonly unknown[]) => assert.ok(Array.isArray(value));

/** `A` and `B` are one type. */
type Same<A, B> = (<T>() => T extends A ? 1 : 2) extends <T>() => T extends B ? 1 : 2 ? true : false;
function same<A, B>(_same: Same<A, B>): void {}

test('pql typed types: every scalar is typed as the reader gives it', () => {
  const { scalars } = data(scalarsQuery.read(fromHex(calls('Scalars')[0].answer)));
  isNumber(scalars.u8Value);
  isNumber(scalars.u16Value);
  isNumber(scalars.u32Value);
  isBigint(scalars.u64Value);
  isNumber(scalars.i8Value);
  isNumber(scalars.i16Value);
  isNumber(scalars.i32Value);
  isBigint(scalars.i64Value);
  isNumber(scalars.f32Value);
  isNumber(scalars.f64Value);
  isBoolean(scalars.flag);
  isString(scalars.text);
  isBytes(scalars.raw);
  isBigint(scalars.wide);
  isBytes(scalars.bytes);
  isBigint(scalars.account);
  // An enum: the name of its value (a number only for a value the schema does not name).
  const color: 'RED' | 'GREEN' | 'BLUE' | number = scalars.color;
  assert.equal(color, 'BLUE');
  // Exactly these types, not ones they are assignable to.
  same<ScalarsData['scalars']['u64Value'], bigint>(true);
  same<ScalarsData['scalars']['u32Value'], number>(true);
  same<ScalarsData['scalars']['bytes'], Uint8Array>(true);
  same<ScalarsData['scalars']['color'], 'RED' | 'GREEN' | 'BLUE' | number>(true);
  same<ScalarsVariables, { which: number }>(true);

  // @ts-expect-error a 64-bit integer is a bigint: it is not a number
  const lossy: number = scalars.u64Value;
  // @ts-expect-error bytes are a Uint8Array: not a list of numbers
  const list: number[] = scalars.bytes;
  // @ts-expect-error a 32-bit integer is a number: not a bigint
  const wide: bigint = scalars.u32Value;
  // @ts-expect-error a field the service has and the query did not select
  const unselected = scalars.title;
  // @ts-expect-error a field no type has
  const misspelt = scalars.u64value;
  void [lossy, list, wide, unselected, misspelt];
});

test('pql typed types: a list, an optional, a nested record and a typed cursor', () => {
  const { rows } = data(rowsQuery.read(fromHex(calls('Rows')[1].answer)));
  isList(rows.edges);
  const [even, odd] = [rows.edges[0], rows.edges[1]];
  // A cursor has the type of its scalar: 64 bits, a bigint.
  isBigint(even.cursor);
  isBigint(even.node.id);
  isString(even.node.name);
  isList(even.node.tags);
  isString(even.node.tags[0]);
  isBytes(even.node.payload);
  // A nullable position: the value, or null.
  const note: string | null = odd.node.note;
  isString(note!);
  isNull(even.node.note as null);
  same<RowsData['rows']['edges'][number]['node']['note'], string | null>(true);
  // A record, and an optional one.
  isNumber(even.node.inner.depth);
  isNumber(even.node.inner.weights[0]);
  const inner: { label: string | null; depth: number } | null = even.node.maybeInner;
  isNumber(inner!.depth);
  isNull(odd.node.maybeInner as null);
  // Lists of 64-bit integers, an optional list, a list of optionals.
  isBigint(even.node.amounts[0]);
  same<RowsData['rows']['edges'][number]['node']['amounts'], bigint[]>(true);
  same<RowsData['rows']['edges'][number]['node']['maybeList'], number[] | null>(true);
  same<RowsData['rows']['edges'][number]['node']['listOfMaybe'], (number | null)[]>(true);
  isNumber(even.node.maybeList![0]);
  isNumber(even.node.listOfMaybe[0]!);
  isNull(even.node.listOfMaybe[1] as null);
  isBoolean(rows.pageInfo.hasNextPage);
  same<RowsData['rows']['pageInfo']['endCursor'], bigint | null>(true);
  isBigint(rows.pageInfo.endCursor!);
  isBigint(rows.nodes[0].id);

  // The cursor goes back as the variable it is: a bigint is what `after` takes.
  const next: RowsVariables = { first: 1, after: rows.pageInfo.endCursor };
  assert.ok(rowsQuery.request(next) instanceof Uint8Array);
  // Every variable of this query may be left out: so may the whole of them.
  assert.equal(rowsQuery.request().length, rowsQuery.request({}).length);

  // @ts-expect-error a cursor is not text
  const text: string = even.cursor;
  // @ts-expect-error a cursor is not a number
  const lossy: number = rows.pageInfo.endCursor!;
  // @ts-expect-error a position that may be null is not used as if it could not
  const length = (): number => even.node.note.length;
  // @ts-expect-error `weights` is selected on `inner`, not on `maybeInner`
  const weights = even.node.maybeInner?.weights;
  // @ts-expect-error `nodes` selects `id` alone
  const name = rows.nodes[0].name;
  // @ts-expect-error a variable the query does not have
  const unknown: RowsVariables = { first: 1, before: 2n };
  // @ts-expect-error a cursor is given as the number it is, not as text
  const asText: RowsVariables = { after: '1152921504606846977' };
  void [text, lossy, length, weights, name, unknown, asText];
});

test('pql typed types: variables are typed as the request writer takes them', () => {
  const given: EchoVariables = {
    id: 18446744073709551615n, signed: -1n, bytes: Uint8Array.of(1, 2), maybe: 1n << 60n, color: 'GREEN', words: ['a'], ids: [1n, 2],
    account: 7n, ratio: 0.5, small: -3, on: true,
  };
  const { echo } = data(echoQuery.read(fromHex(calls('Echo')[0].answer)));
  isBigint(echo.id);
  isBytes(echo.bytes);
  const maybe: bigint | null = echo.maybe;
  isBigint(maybe!);
  // What is read can be given back as it is.
  const again: EchoVariables = { ...given, id: echo.id, signed: echo.signed, bytes: echo.bytes, maybe: echo.maybe, ids: echo.ids, account: echo.account };
  assert.ok(echoQuery.request(again) instanceof Uint8Array);
  // A variable that need not be given may be left out or null; a required one may not.
  const { maybe: _maybe, color: _color, ...required } = given;
  assert.ok(echoQuery.request(required).length < echoQuery.request(given).length);
  assert.ok(echoQuery.request({ ...required, maybe: null, color: null }) instanceof Uint8Array);
  const one = data(rowQuery.read(fromHex(calls('Row')[0].answer)));
  isBigint(one.row!.id);
  isNull(one.missing as null);
  // A query without variables takes none.
  same<ShapesVariables, Record<string, never>>(true);
  assert.ok(shapesQuery.request() instanceof Uint8Array);

  const wrong = (make: () => unknown) => assert.throws(make);
  // @ts-expect-error a required variable is missing
  wrong(() => echoQuery.request(((): EchoVariables => ({ signed: 0n, bytes: new Uint8Array(0), words: [], ids: [], account: 0n, ratio: 0, small: 0, on: false }))()));
  // @ts-expect-error a query with required variables has no request without them
  wrong(() => echoQuery.request());
  // @ts-expect-error bytes are given as a Uint8Array
  wrong(() => echoQuery.request({ ...given, bytes: [1, 2] }));
  // @ts-expect-error a 64-bit integer is not given as text
  wrong(() => echoQuery.request({ ...given, id: '18446744073709551615' }));
  // @ts-expect-error a variable that cannot be null
  wrong(() => echoQuery.request({ ...given, id: null }));
  // @ts-expect-error text where a number is wanted
  wrong(() => echoQuery.request({ ...given, small: 'three' }));
  // @ts-expect-error a list of text is not a list of numbers
  wrong(() => echoQuery.request({ ...given, words: [1] }));
  // @ts-expect-error an enum is one of its names, or a number
  const colour: EchoVariables['color'] = true;
  void colour;
});

test('pql typed types: a union, a field that failed, and what an answer is', () => {
  const { shapes, circles } = data(shapesQuery.read(fromHex(calls('Shapes')[0].answer)));
  for (const shape of shapes) {
    // A union: what is selected on the member it is, told apart by `__typename`.
    isString(shape.__typename);
    if (shape.__typename === 'Circle') isNumber(shape.radius);
    else {
      assert.equal(shape.__typename, 'Square');
      isNumber(shape.side);
      isBigint(shape.area);
    }
    // @ts-expect-error `radius` is selected on a circle, and this may be a square
    void shape.radius;
  }
  same<(typeof shapes)[number]['__typename'], 'Circle' | 'Square'>(true);
  // Nothing is selected on a square: an empty record.
  assert.deepStrictEqual(circles[1], {});

  const read = fragileQuery.read(fromHex(calls('Fragile')[1].answer));
  // The three cases a page handles.
  switch (read.kind) {
    case 'data': {
      // `data` is null when a field that cannot be null failed.
      const all: FragileData | null = read.data;
      isNumber(all!.before!);
      isNull(all!.fragile as null);
      same<FragileData['fragile'], number | null>(true);
      same<FragileData['someFail'], ({ depth: number; label: string | null } | null)[]>(true);
      isString(read.errors[0].message);
      const path: (string | number)[] = read.errors[1].path;
      assert.deepEqual(path, ['someFail', 1]);
      // @ts-expect-error `data` may be null: a page must look
      const unchecked: number | null = read.data.fragile;
      void unchecked;
      break;
    }
    case 'refused':
      isString(read.reason);
      // @ts-expect-error a refusal has no data
      void read.data;
      break;
    case 'otherDefinitions':
      // @ts-expect-error nothing but that the page must be built again
      void read.reason;
      break;
  }
  assert.equal(read.kind, 'data');
  const none = strictQuery.read(fromHex(calls('Strict')[1].answer));
  assert.ok(none.kind === 'data' && none.data === null && none.errors.length === 1);

  // A query is typed by what was generated for it, and by nothing else.
  same<typeof rowsQuery, PqlTypedQuery<RowsVariables, RowsData>>(true);
  // @ts-expect-error one query's data is not another's
  const mixed: PqlTypedQuery<RowsVariables, ScalarsData> = rowsQuery;
  void mixed;
});

// ── The page of docs/pql.md, section 12 ─────────────────────────────────────

// [doc:page]
/** Sends a request body to the service, and gives its answer's bytes. */
type Post = (body: Uint8Array) => Promise<Uint8Array>;

/** Every row of the table, a page at a time. */
async function allRows(post: Post): Promise<PageData['rows']['edges']> {
  const rows: PageData['rows']['edges'] = [];
  // A cursor is the number the service gave: a bigint, sent back as it came.
  let after: bigint | undefined;
  for (;;) {
    const answer = pageQuery.read(await post(pageQuery.request({ after })));
    if (answer.kind === 'refused') throw new Error(answer.reason);
    if (answer.kind === 'otherDefinitions') throw new Error('the service changed: build the page again');
    // A field that failed is null in the data; why is beside it.
    for (const { message, path } of answer.errors) console.warn(`${path.join('.')}: ${message}`);
    if (answer.data === null) throw new Error('a field that cannot be null failed');
    const { edges, pageInfo } = answer.data.rows;
    rows.push(...edges);
    if (!pageInfo.hasNextPage || pageInfo.endCursor === null) return rows;
    after = pageInfo.endCursor;
  }
}
// [/doc:page]

// FAULT: the page the document shows does not compile against the types the
// generator writes, or does not work against a service's bytes; or the
// document shows other code, or other types, than the ones tested here.
test('pql typed types: the page of the document, against the recorded service', async () => {
  const recorded = new Map(calls('Page').map((call) => [call.request, call.answer]));
  let sent = 0;
  const rows = await allRows(async (body) => {
    ++sent;
    const answer = recorded.get(Buffer.from(body).toString('hex'));
    assert.ok(answer !== undefined, 'a request the corpus does not have');
    return fromHex(answer);
  });
  assert.equal(sent, 3);
  assert.deepEqual(rows.map((edge) => edge.node.id - (1n << 60n)), [0n, 1n, 2n, 3n, 4n]);
  assert.equal(rows[4].cursor, 1152921504606846980n);
  isBytes(rows[1].node.payload);
  assert.deepStrictEqual(rows[1].node.payload, Uint8Array.of(200, 237, 18));
  assert.deepEqual(rows.map((edge) => edge.node.note), [null, 'note 1', null, 'note 3', null]);

  // The document has this code and these types, to the letter.
  const document = readFileSync(new URL('../../../docs/pql.md', import.meta.url), 'utf8');
  const source = readFileSync(new URL('../../src/test/pql-typed-types.test.ts', import.meta.url), 'utf8');
  const snippet = source.slice(source.indexOf('// [doc:page]\n') + 14, source.indexOf('// [/doc:page]'));
  assert.ok(snippet.length > 500 && document.includes(snippet), 'docs/pql.md, section 12: the page');
  const generated = readFileSync(new URL('../../src/test/generated/page.pql.ts', import.meta.url), 'utf8');
  const types = generated.slice(generated.indexOf('/** The variables of the query'), generated.indexOf('/** The prepared query as'));
  assert.ok(types.length > 500 && document.includes(types), 'docs/pql.md, section 12: the generated types');
});
