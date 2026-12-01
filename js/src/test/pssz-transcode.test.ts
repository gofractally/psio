// `PsszJsonTranscoder` writes the text `PsszType.psszToJson` writes, and
// refuses the bytes it refuses: for every automatic-profile vector of
// conformance/pssz-vectors.json, for mutations of them, and for shapes built
// here. (A port of rust/psio/tests/pssz_transcode.rs.)

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import {
  PqlAnswerError, PsszError, PsszJsonTranscoder, PsszSchema, compileQuery, loadSchema, nameToNumber, numberToName,
  readAnswer,
  type PqlQuery, type PqlSchema,
  type JsonFormat, type PsszCustomHandlers, type PsszSchemaInput, type PsszToJsonOptions, type PsszType,
  type PsszTypeInput,
} from '../index.js';
import { fixtureHandlers } from './support/custom-handlers.js';

const fixture = (name: string) =>
  JSON.parse(readFileSync(new URL(`../../../conformance/${name}`, import.meta.url), 'utf8'));
const fromHex = (hex: string) => Uint8Array.from(Buffer.from(hex, 'hex'));

interface Row {
  name: string;
  type: string;
  format: string;
  hex: string;
}
interface Corpus {
  schema_ir: string;
  types: { id: string; ir: boolean }[];
  vectors: Row[];
}

const FORMATS: JsonFormat[] = ['ijson', 'json'];
const OPTIONS: (PsszToJsonOptions | undefined)[] = [
  undefined, { rejectUnknown: true }, { ambiguousUntagged: true }, { rejectUnknown: true, ambiguousUntagged: true },
];

class Tally {
  values = 0;
  sameText = 0;
  bothReject = 0;
  allDirect = 0;
  someDirect = 0;
  whole = 0;
}

// One value through both paths. They must agree: the same text, or both an error.
function agree(
  name: string, type: PsszType, transcoder: PsszJsonTranscoder, format: JsonFormat,
  options: PsszToJsonOptions | undefined, bytes: Uint8Array, tally: Tally,
): void {
  let slow: string | undefined;
  try {
    slow = type.psszToJson(bytes, format, options);
  } catch (e) {
    assert.ok(e instanceof PsszError, `${name}: ${String(e)}`);
  }
  let fast: string | undefined;
  let error: unknown;
  try {
    fast = transcoder.toJson(bytes);
  } catch (e) {
    assert.ok(e instanceof PsszError, `${name}: the transcoder threw ${String(e)}`);
    error = e;
  }
  const what = `${name} (${format}, ${JSON.stringify(options ?? {})}, ${Buffer.from(bytes).toString('hex')})`;
  ++tally.values;
  const { direct, deferred } = transcoder.nodes;
  if (deferred === 0) ++tally.allDirect;
  else if (direct > 0) ++tally.someDirect;
  else ++tally.whole;
  if (slow === undefined) {
    assert.equal(fast, undefined, `${what}: accepted where psszToJson does not`);
    ++tally.bothReject;
  } else {
    assert.equal(fast, slow, `${what}: ${error === undefined ? 'text differs' : `refused (${String(error)})`}`);
    ++tally.sameText;
  }
}

// Transcoders are built once per type, format and options, as a client does.
class Prepared {
  private readonly types = new Map<string, PsszType | null>();
  private readonly transcoders = new Map<string, PsszJsonTranscoder>();
  constructor(private readonly schema: PsszSchema) {}

  type(id: string): PsszType | null {
    let type = this.types.get(id);
    if (type === undefined) {
      try {
        type = this.schema.type(id);
      } catch (e) {
        assert.ok(e instanceof PsszError);
        type = null;
      }
      this.types.set(id, type);
    }
    return type;
  }

  check(row: Row, bytes: Uint8Array, formats: JsonFormat[], options: (PsszToJsonOptions | undefined)[], tally: Tally): void {
    const type = this.type(row.type);
    if (!type) return;
    for (const format of formats)
      options.forEach((option, o) => {
        const key = `${row.type}/${format}/${o}`;
        let transcoder = this.transcoders.get(key);
        if (!transcoder) this.transcoders.set(key, (transcoder = new PsszJsonTranscoder(type, format, option)));
        agree(row.name, type, transcoder, format, option, bytes, tally);
      });
  }
}

function corpus(): { fx: Corpus; registries: [string, Prepared][]; rows: Row[] } {
  const fx: Corpus = fixture('pssz-vectors.json');
  const schema = PsszSchema.decode(fromHex(fx.schema_ir));
  // Three registries (conformance/custom-types.md): none, the handlers of
  // the fixture's custom types, and a strict one that lacks them.
  const registries: [string, Prepared][] = [
    ['plain', new Prepared(schema)],
    ['handlers', new Prepared(schema.withHandlers(fixtureHandlers))],
    ['strict', new Prepared(PsszSchema.decode(fromHex(fx.schema_ir), { requireHandlers: true }))],
  ];
  const known = new Set(fx.types.filter((t) => t.ir).map((t) => t.id));
  const rows = fx.vectors.filter((v) => v.format === 'auto' && known.has(v.type));
  return { fx, registries, rows };
}

test('pssz transcode: the corpus transcodes to the text of psszToJson', () => {
  const { registries, rows } = corpus();
  assert.equal(rows.length, 1812);
  for (const [label, prepared] of registries) {
    const tally = new Tally();
    for (const row of rows) prepared.check(row, fromHex(row.hex), FORMATS, OPTIONS, tally);
    console.log(`pssz transcode corpus (${label}):`, JSON.stringify(tally));
    assert.equal(tally.sameText + tally.bothReject, tally.values);
    if (label !== 'strict') {
      assert.ok(tally.sameText > 4000 && tally.bothReject > 400, JSON.stringify(tally));
      assert.ok(tally.allDirect > 2000 && tally.someDirect > 500, JSON.stringify(tally));
    }
  }
});

test('pssz transcode: mutated bytes never disagree', () => {
  const { registries, rows } = corpus();
  let seed = 0x9e3779b9;
  const next = (n: number) => {
    seed ^= seed << 13;
    seed >>>= 0;
    seed ^= seed >>> 17;
    seed ^= seed << 5;
    seed >>>= 0;
    return seed % n;
  };
  const options = [undefined, { rejectUnknown: true, ambiguousUntagged: true }];
  for (const [label, prepared] of registries.slice(0, 2)) {
    const tally = new Tally();
    for (const row of rows) {
      const good = fromHex(row.hex);
      for (let cut = 0; cut < Math.min(good.length, 24); ++cut)
        prepared.check(row, good.subarray(0, cut), FORMATS, options, tally);
      for (let k = 0; k < 24 && good.length > 0; ++k) {
        const bad = good.slice();
        bad[next(bad.length)] ^= 1 << next(8);
        prepared.check(row, bad, FORMATS, options, tally);
      }
      // A byte set to a boundary value, and a byte appended.
      for (let k = 0; k < 4 && good.length > 0; ++k) {
        const bad = good.slice();
        bad[next(bad.length)] = [0, 1, 0x80, 0xff][k];
        prepared.check(row, bad, FORMATS, options, tally);
      }
      prepared.check(row, Uint8Array.of(...good, next(256)), FORMATS, options, tally);
    }
    console.log(`pssz transcode mutations (${label}):`, JSON.stringify(tally));
    assert.ok(tally.bothReject > 20000 && tally.sameText > 20000, JSON.stringify(tally));
  }
});

// ── Shapes the corpus does not single out ───────────────────────────────────

const U8: PsszTypeInput = { Int: { bits: 8, isSigned: false } };
const I8: PsszTypeInput = { Int: { bits: 8, isSigned: true } };
const U16: PsszTypeInput = { Int: { bits: 16, isSigned: false } };
const I32: PsszTypeInput = { Int: { bits: 32, isSigned: true } };
const U32: PsszTypeInput = { Int: { bits: 32, isSigned: false } };
const U64: PsszTypeInput = { Int: { bits: 64, isSigned: false } };
const I64: PsszTypeInput = { Int: { bits: 64, isSigned: true } };
const U128: PsszTypeInput = { Int: { bits: 128, isSigned: false } };
const I128: PsszTypeInput = { Int: { bits: 128, isSigned: true } };
const F32: PsszTypeInput = { Float: { exp: 8, mantissa: 23 } };
const F64: PsszTypeInput = { Float: { exp: 11, mantissa: 52 } };
const BOOL: PsszTypeInput = { Custom: { type: { Int: { bits: 1, isSigned: false } }, id: 'bool' } };
const UTF8: PsszTypeInput = { Custom: { type: { List: U8 }, id: 'utf8' } };
const RAW: PsszTypeInput = { Custom: { type: { List: U8 }, id: 'string' } };
const HEX: PsszTypeInput = { Custom: { type: { List: U8 }, id: 'hex' } };

const SHAPES: PsszSchemaInput = {
  Color: {
    Enum: {
      type: I8,
      members: [{ name: 'red', value: 0 }, { name: 'neg', value: 0xffff_ffff_ffff_ffffn }, { name: 'bad￿', value: 3 }, { name: 'again', value: 0 }],
    },
  },
  Big: { Enum: { type: U64, members: [{ name: 'max', value: 0xffff_ffff_ffff_ffffn }, { name: 'one', value: 1 }] } },
  Account: { Custom: { type: U64, id: 'Account' } },
  Flag: { Custom: { type: BOOL, id: 'Flag' } },
  Checked: { Custom: { type: U32, id: 'Checked' } },
  Plain: { Custom: { type: UTF8, id: 'NoHandler' } },
  Pair: { Custom: { type: { Struct: { a: U16, b: U16 } }, id: 'Pair' } },
  Loose: { Custom: { type: { Object: { a: U16 } }, id: 'Loose' } },
  Even: { Custom: { type: U32, id: 'Even' } },
  // A text form over a type that is itself checked, and over an array of records.
  Wrapped: { Custom: { type: 'Even', id: 'Wrapped' } },
  Grid: { Custom: { type: { Array: { type: { Struct: { on: BOOL, n: I8, big: I64 } }, len: 2 } }, id: 'Grid' } },
  Row: {
    Object: {
      id: U64, signed: I64, color: 'Color', big: 'Big', owner: 'Account', flag: 'Flag', checked: 'Checked',
      name: UTF8, raw: RAW, bytes: HEX, plain: 'Plain', pair: 'Pair', wide: U128, wideSigned: I128,
      single: F32, double: F64, small: I32,
      point: { Struct: { x: I32, y: I32 } },
      tuple: { Tuple: [U8, UTF8, { Option: U32 }] },
      fixed: { Array: { type: U16, len: 3 } },
      bounded: { BoundedList: { type: UTF8, maxCount: 2 } },
      either: { Variant: { number: U32, text: UTF8, both: { Tuple: [U8, U8] } } },
      bare: { Variant: { members: [{ name: 'n', type: U32 }, { name: 's', type: UTF8 }], attributes: [{ name: 'untagged' }] } },
      same: { Variant: { members: [{ name: 'a', type: U32 }, { name: 'b', type: U16 }], attributes: [{ name: 'untagged' }] } },
      maybe: { Option: UTF8 },
      deep: { Option: { Option: { Option: U8 } } },
      tags: { Option: { List: { Option: UTF8 } } },
      loose: 'Loose', even: 'Even', wrapped: 'Wrapped', grid: 'Grid',
      at: { Custom: { type: U32, id: 'time-point-seconds' } },
      precise: { Custom: { type: I64, id: 'time-point-micros' } },
      took: { Custom: { type: I64, id: 'duration-millis' } },
      counts: { Custom: { type: { List: { Tuple: [UTF8, U32] } }, id: 'map' } },
    },
  },
  Rows: { List: 'Row' },
  Tree: { Object: { value: U32, children: { List: 'Tree' } } },
};

const shapeHandlers: PsszCustomHandlers = {
  Account: {
    toText: (value) => {
      if (value === 13n) throw new Error('unlucky');
      return value === 14n ? (14 as unknown as string) : `acct\u0001"${value as bigint}`;
    },
  },
  Flag: { toText: (value) => (value ? 'yes' : 'no') },
  Checked: { toText: (value) => `#${value as number}`, check: (value) => ((value as number) % 2 === 0 ? undefined : 'odd') },
  Pair: { toText: (value) => `${(value as { a: number }).a}/${(value as { b: number }).b}` },
  Loose: { toText: (value) => `~${(value as { a: number }).a}` },
  Even: { check: (value) => ((value as number) % 2 === 0 ? undefined : 'odd') },
  Wrapped: { toText: (value) => `w${value as number}` },
  Grid: { toText: (value) => JSON.stringify(value, (_, v) => (typeof v === 'bigint' ? `${v}n` : v)) },
};

interface RowValue { [name: string]: unknown }

const row = (i: number): RowValue => ({
  id: [0n, 1n, (1n << 53n) - 1n, 1n << 53n, (1n << 64n) - 1n, 0xffff_ffffn, 0x1_0000_0000n][i % 7],
  signed: [0n, -1n, -(1n << 53n), -(1n << 53n) + 1n, (1n << 53n) - 1n, 1n << 53n, -(1n << 63n), (1n << 63n) - 1n, -0x1_0000_0000n][i % 9],
  color: [0, -1, 3, 7, -128][i % 5],
  big: [(1n << 64n) - 1n, 1n, 2n, 1n << 60n][i % 4],
  owner: [1n, 13n, 14n, 1n << 63n][i % 4],
  flag: i % 2 === 0,
  checked: i % 6 === 5 ? 3 : 2 * i,
  name: ['', 'plain', 'q"uote', 'back\\slash', 'line\nbreak', 'café \u{1f600}', 'x'.repeat(40), '￾', 'tab\t\u0001'][i % 9],
  raw: i % 4 === 3 ? Uint8Array.of(0xff, 0x41) : `raw${i}`,
  bytes: Uint8Array.from({ length: i % 5 }, (_, k) => (k * 67 + i) & 0xff),
  plain: `p${i}`,
  pair: { a: i, b: i + 1 },
  wide: [(1n << 128n) - 1n, 0n, 5n][i % 3],
  wideSigned: [-(1n << 127n), -1n, 7n][i % 3],
  single: [0, -0, 1.5, 3.4028234663852886e38, 1e-45, 0.1][i % 6],
  double: [0, -0, 1 / 3, 1e300, 5e-324, 123456789012345680000][i % 6],
  small: [0, -1, 2147483647, -2147483648][i % 4],
  point: { x: -i, y: i },
  tuple: [i & 0xff, `t${i}`, i % 2 ? i : null],
  fixed: [i & 0xffff, 1, 65535],
  bounded: ['a', 'b'].slice(0, i % 3),
  either: [{ type: 'number', value: i }, { type: 'text', value: `v${i}` }, { type: 'both', value: [1, 2] }][i % 3],
  bare: i % 2 ? { type: 'n', value: i } : { type: 's', value: 's' },
  same: i % 2 ? { type: 'a', value: i } : { type: 'b', value: 9 },
  maybe: [null, '', 'some'][i % 3],
  deep: [null, { some: null }, { some: { some: null } }, { some: { some: 7 } }][i % 4],
  loose: { a: i },
  even: i % 7 === 6 ? 1 : 4,
  wrapped: i % 11 === 10 ? 3 : 8,
  grid: [{ on: i % 2 === 0, n: -i, big: BigInt(i) << 40n }, { on: true, n: 127, big: -1n }],
  at: BigInt(i * 86400 + 59),
  precise: [0n, -1n, 1_700_000_000_123_456n, 1n << 62n, -(1n << 62n)][i % 5],
  took: [0n, -5n, (1n << 63n) - 1n][i % 3],
  counts: new Map([['b', i], ['a', 1]]),
  tags: i % 4 === 0 ? null : Array.from({ length: i % 4 - 1 }, (_, k) => (k % 2 ? null : `tag${k}`)),
});

test('pssz transcode: shapes, handlers and mutations of them', () => {
  const plain = new PsszSchema(SHAPES);
  const handled = plain.withHandlers(shapeHandlers);
  const tally = new Tally();
  let seed = 12345;
  const next = (n: number) => (seed = (seed * 1103515245 + 12345) >>> 0) % n;
  for (const [label, schema] of [['plain', plain], ['handlers', handled]] as const) {
    const Row = schema.type<RowValue>('Row');
    const Rows = schema.type<RowValue[]>('Rows');
    for (const format of FORMATS)
      for (const options of OPTIONS) {
        const one = new PsszJsonTranscoder(Row, format, options);
        const many = new PsszJsonTranscoder(Rows, format, options);
        assert.ok(one.nodes.direct > 30, JSON.stringify(one.nodes));
        // Deferred: the map; with handlers, the custom type that is only
        // checked and the extensible record behind a text form; and the
        // untagged variant no reader could tell apart (unless it is
        // written anyway).
        const expected = 1 + (label === 'handlers' ? 2 : 0) + (options?.ambiguousUntagged ? 0 : 1);
        assert.equal(one.nodes.deferred, expected, `${label} ${JSON.stringify(options ?? {})}`);
        for (let i = 0; i < 40; ++i) {
          // The corner values: some have no text (a noncharacter, a
          // handler that throws, a check that fails); both paths say so.
          const bytes = Row.encode(row(i));
          agree(`row ${i} (${label})`, Row, one, format, options, bytes, tally);
          // The same row with every such member made harmless.
          const clean = Row.encode({ ...row(i), color: 0, owner: 1n, checked: 2, even: 2, wrapped: 2, precise: 5n, name: 'n', raw: 'r', same: { type: 'a', value: 1 } });
          agree(`clean row ${i} (${label})`, Row, one, format, options, clean, tally);
          agree(`clean row ${i} as a Buffer`, Row, one, format, options, Buffer.from(clean), tally);
          for (let cut = 0; cut < clean.length; cut += 1 + next(3))
            agree(`cut row ${i}`, Row, one, format, options, clean.subarray(0, cut), tally);
          for (let k = 0; k < 60; ++k) {
            const bad = clean.slice();
            bad[next(bad.length)] ^= 1 << next(8);
            agree(`flipped row ${i}`, Row, one, format, options, bad, tally);
          }
        }
        const list = Rows.encode(Array.from({ length: 5 }, (_, i) => ({ ...row(i), color: 0, owner: 1n, checked: 2, even: 2, wrapped: 2, precise: 5n, name: 'n', same: { type: 'a', value: 1 } })));
        agree('rows', Rows, many, format, options, list, tally);
        for (let k = 0; k < 400; ++k) {
          const bad = list.slice();
          bad[next(bad.length)] ^= 1 << next(8);
          agree('flipped rows', Rows, many, format, options, bad, tally);
        }
      }
  }
  console.log('pssz transcode shapes:', JSON.stringify(tally));
  assert.ok(tally.sameText > 5000 && tally.bothReject > 5000, JSON.stringify(tally));
});

test('pssz transcode: what is deferred whole', () => {
  const schema = new PsszSchema(SHAPES);
  const tally = new Tally();
  // A recursive type: the depth limit is psszToJson's.
  const Tree = schema.type('Tree');
  const tree = new PsszJsonTranscoder(Tree);
  assert.deepEqual(tree.nodes, { direct: 0, deferred: 1 });
  let value: unknown = { value: 0, children: [] };
  for (let depth = 1; depth <= 40; ++depth) {
    let bytes: Uint8Array | undefined;
    try {
      bytes = Tree.encode(value);
    } catch (e) {
      assert.ok(e instanceof PsszError);
    }
    if (bytes) agree(`tree of depth ${depth}`, Tree, tree, 'ijson', undefined, bytes, tally);
    value = { value: depth, children: [value, { value: 0, children: [] }] };
  }
  // An explicit width profile.
  const narrow = schema.type('Rows', { width: 2 });
  const rows = new PsszJsonTranscoder(narrow, 'json');
  assert.deepEqual(rows.nodes, { direct: 0, deferred: 1 });
  agree('rows at width 2', narrow, rows, 'json', undefined, narrow.encode([]), tally);
  // A type nested deeper than half the limit.
  let nest: PsszTypeInput = U8;
  for (let i = 0; i < 40; ++i) nest = { Option: nest };
  const deep = schema.type(nest);
  const deepTranscoder = new PsszJsonTranscoder(deep);
  assert.deepEqual(deepTranscoder.nodes, { direct: 0, deferred: 1 });
  agree('nested options', deep, deepTranscoder, 'ijson', undefined, Uint8Array.of(7), tally);
  agree('nested options', deep, deepTranscoder, 'ijson', undefined, new Uint8Array(0), tally);
  assert.ok(tally.sameText >= 10, JSON.stringify(tally));
  // Not bytes; not a format.
  assert.throws(() => new PsszJsonTranscoder(schema.type('Row')).toJson('00' as unknown as Uint8Array), PsszError);
  assert.throws(() => new PsszJsonTranscoder(Tree).toJson('00' as unknown as Uint8Array), PsszError);
  assert.throws(() => new PsszJsonTranscoder(Tree, 'xml' as JsonFormat), PsszError);
});

// ── pql answers ─────────────────────────────────────────────────────────────
//
// `readAnswer` reads the data of an answer with a transcoder. Here the same
// data goes through `psszToJson`, for every recorded answer of the pql
// corpora and for mutations of them.

const repo = (path: string) => new URL(`../../../${path}`, import.meta.url);
const FieldErrors = new PsszSchema({ FieldError: { Object: { message: UTF8, path: { List: U32 } } } })
  .type({ List: 'FieldError' });

interface Answered {
  label: string;
  schema: PqlSchema;
  handlers: PsszCustomHandlers | undefined;
  /** Query text, variables, answer. */
  cases: [string, string | undefined, Uint8Array][];
}

function answered(): Answered[] {
  const out: Answered[] = [];
  const json = (label: string, schemaPath: string, casesPath: string, handlers: PsszCustomHandlers | undefined) => {
    const list: { text: string; variables?: string; compiles?: boolean; answer?: string }[] =
      JSON.parse(readFileSync(repo(casesPath), 'utf8'));
    out.push({
      label, handlers, schema: loadSchema(new Uint8Array(readFileSync(repo(schemaPath)))),
      cases: list.filter((c) => c.compiles !== false).map((c) => [c.text, c.variables, fromHex(c.answer!)]),
    });
  };
  json('cases', 'conformance/pql/schema.bin', 'conformance/pql/cases.json', undefined);
  json('rtokens', 'rust/psio/tests/fixtures/gql_schema_rtokens.bin', 'rust/psio/tests/fixtures/pql_rust_rtokens.json', {
    AccountNumber: { toText: (value) => numberToName(value as bigint), fromText: (text) => nameToNumber(text) },
  });
  const cppHandlers: PsszCustomHandlers = {
    AccountName: {
      toText: (value) => `acct-${(value as { value: bigint }).value}`, fromText: (text) => ({ value: BigInt(text.slice(5)) }),
    },
    AccountNumber: {
      toText: (value) => `a${(value as { value: bigint }).value}`, fromText: (text) => ({ value: BigInt(text.slice(1)) }),
    },
  };
  for (const model of ['gqlt', 'gqls']) {
    const lines = (name: string) =>
      readFileSync(repo(`rust/psio/tests/fixtures/pql_cpp_${model}_${name}`), 'utf8').split('\n')
        .filter((line) => line.length > 0).map((line) => line.split('\t'));
    const results = lines('results.tsv');
    out.push({
      label: model, handlers: cppHandlers,
      schema: loadSchema(new Uint8Array(readFileSync(repo(`rust/psio/tests/fixtures/pql_cpp_${model}_schema.bin`)))),
      cases: lines('cases.tsv').map(([text], i) => [text, undefined, fromHex(results[i][0])]),
    });
  }
  return out;
}

test('pql answers: readAnswer writes the data psszToJson writes', () => {
  const options = { rejectUnknown: true, ambiguousUntagged: true };
  let seed = 0x2545f491;
  const next = (n: number) => (seed = (seed * 1664525 + 1013904223) >>> 0) % n;
  for (const { label, schema, handlers, cases } of answered()) {
    const count = { queries: 0, allDirect: 0, read: 0, refused: 0, direct: 0, deferred: 0 };
    const check = (query: PqlQuery, type: PsszType, answer: Uint8Array, plain: boolean, what: string) => {
      let fast: string | undefined;
      try {
        fast = readAnswer(schema, query, answer, { handlers, plain });
      } catch (e) {
        assert.ok(e instanceof PqlAnswerError, `${what}: ${String(e)}`);
      }
      // The frame, as readAnswer takes it apart.
      if (answer.length < 5 || answer[0] !== 0) return;
      const length = new DataView(answer.buffer, answer.byteOffset, answer.length).getUint32(1, true);
      if (length > answer.length - 5) return assert.equal(fast, undefined, what);
      const data = answer.slice(5, 5 + length);
      let slow: string | undefined;
      if (!FieldErrors.validate(answer.slice(5 + length)).ok) slow = undefined;
      else if (data.length === 0) slow = 'null';
      else
        try {
          slow = type.psszToJson(data, plain ? 'json' : 'ijson', options);
        } catch (e) {
          assert.ok(e instanceof PsszError);
        }
      if (slow === undefined) {
        assert.equal(fast, undefined, `${what}: read where psszToJson refuses`);
        ++count.refused;
        return;
      }
      assert.ok(fast !== undefined, `${what}: refused where psszToJson reads`);
      const head = `{"data":${slow}`;
      assert.equal(fast.slice(0, head.length), head, what);
      assert.ok(fast.length === head.length + 1 || fast.startsWith(',"errors":[', head.length), what);
      ++count.read;
    };
    cases.forEach(([text, variables, answer], i) => {
      const query = compileQuery(schema, text, { variables, handlers });
      const type = schema.pssz.withHandlers(handlers ?? {}).type(query.responseType);
      const nodes = new PsszJsonTranscoder(type, 'ijson', options).nodes;
      ++count.queries;
      count.direct += nodes.direct;
      count.deferred += nodes.deferred;
      if (nodes.deferred === 0) ++count.allDirect;
      for (const plain of [false, true]) {
        const what = `${label} #${i} (${plain ? 'json' : 'ijson'}): ${text}`;
        check(query, type, answer, plain, what);
        for (let cut = 0; cut < answer.length; cut += 1 + next(4)) check(query, type, answer.subarray(0, cut), plain, what);
        for (let k = 0; k < 64; ++k) {
          const bad = answer.slice();
          const at = next(bad.length);
          bad[at] = k % 4 === 0 ? next(256) : bad[at] ^ (1 << next(8));
          check(query, type, bad, plain, `${what} [${Buffer.from(bad).toString('hex')}]`);
        }
      }
    });
    console.log(`pql answers (${label}):`, JSON.stringify(count));
    assert.ok(count.read > 100 && count.refused > 100, JSON.stringify(count));
  }
});
