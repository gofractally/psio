// Descriptions and typed cursors (psio issue 31), against the corpora the
// Rust service records:
//
//   conformance/pql/described-schema.{bin,bare.graphql,graphql}
//   conformance/pql/described-introspection.json
//       rust/psio/tests/graphql_descriptions.rs: a schema whose bytes say
//       nothing, the SDL written from them alone, the service's own SDL
//       with its descriptions, and introspection answered after the schema
//       was given that text.
//   conformance/pql/{cursor-schema.bin,cursor-schema.graphql,cursors.json}
//       rust/psio/tests/graphql_typed_cursors.rs: connections whose cursor
//       is an integer or a scalar of the service, rows as in prepared.json.
//
// The rule every test here leans on: what is said about a schema is in its
// SDL and in introspection, and in nothing a query is compiled from or
// checked with.

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import {
  GraphqlParseError, PqlRequestError, artifactTypes, describeSchema, fromHex, introspect, loadPrepared, loadSchema,
  parseGraphqlSchema, prepareArtifact, prepareQuery, preparedRequest, readAnswer, toGraphql, toHex, toSdl, undescribeSchema,
  type PqlArtifact,
} from '../index.js';

const repo = (path: string) => new URL(`../../../${path}`, import.meta.url);
const bytesOf = (path: string) => new Uint8Array(readFileSync(repo(path)));
const textOf = (path: string) => readFileSync(repo(path), 'utf8');
const shipped = <T>(value: T): T => JSON.parse(JSON.stringify(value));

const DESCRIBED = 'conformance/pql/described-schema.bin';
const described = () => {
  const schema = loadSchema(bytesOf(DESCRIBED));
  describeSchema(schema, textOf('conformance/pql/described-schema.graphql'));
  return schema;
};

const QUERIES = [
  '{ account(id: 3) { id name balance legacyName old flag } }',
  'query($prefix: String!, $n: Int = 3) { accounts(prefix: $prefix, firstFew: $n) { id name } plain(a: 300) }',
  '{ search(text: "a", limit: 2) { __typename ... on Account { id balance } ... on Token { id } } notes(n: 1, firstName: "x") block attribute }',
];

// The faults this catches: a description that reaches the schema's bytes, a
// query's bytes or its signature (the hard rule); SDL written differently
// from the Rust writer (a client and a service would disagree on the text
// of one schema); a description matched to the wrong field or argument.
test('pql descriptions: the SDL gives a loaded schema its descriptions, and nothing else changes', () => {
  const bytes = bytesOf(DESCRIBED);
  const bare = loadSchema(bytes);
  assert.equal(toSdl(bare), textOf('conformance/pql/described-schema.bare.graphql'));
  assert.ok(!toSdl(bare).includes('"'));
  const sdl = textOf('conformance/pql/described-schema.graphql');
  const schema = loadSchema(bytes);
  describeSchema(schema, sdl);
  assert.equal(toSdl(schema), sdl);
  // The published bytes and their hash: the same.
  assert.equal(toHex(schema.encode()), toHex(bytes));
  assert.equal(schema.hash, bare.hash);
  // A query prepared against either: the same bytes, signature, keys and artifact but for the descriptions.
  for (const text of QUERIES) {
    const [with_, without] = [prepareQuery(schema, text), prepareQuery(bare, text)];
    assert.equal(toHex(with_.pql), toHex(without.pql), text);
    assert.equal(with_.signature, without.signature, text);
    assert.deepEqual(with_.keys, without.keys);
    assert.equal(toGraphql(schema, with_), toGraphql(bare, without));
    const { descriptions, ...rest } = prepareArtifact(schema, text);
    const plain = prepareArtifact(bare, text);
    assert.ok(!('descriptions' in plain), 'an artifact of a schema that says nothing has no descriptions');
    assert.deepEqual({ ...rest, parameters: rest.parameters.map(({ description: _, ...parameter }) => parameter) }, plain, text);
    assert.equal(typeof descriptions, 'object', text);
    if (with_.parameters.length > 0)
      assert.equal(toHex(preparedRequest(schema, with_, { prefix: 'a' })), toHex(preparedRequest(bare, without, { prefix: 'a' })));
  }
  // Described again, or with a text that says nothing: what was said is replaced.
  describeSchema(schema, sdl);
  assert.equal(toSdl(schema), sdl);
  describeSchema(schema, textOf('conformance/pql/described-schema.bare.graphql'));
  assert.equal(toSdl(schema), toSdl(bare));
  describeSchema(schema, sdl);
  undescribeSchema(schema);
  assert.equal(toSdl(schema), toSdl(bare));
  assert.deepEqual(schema.scalars, []);
  // What is not SDL is an error, and nothing new is said.
  describeSchema(schema, sdl);
  for (const not of ['{ account }', 'type Query { account(: Int): Account }', 'extend type Query { more: Int }'])
    assert.throws(() => describeSchema(schema, not), GraphqlParseError, not);
  assert.equal(toSdl(schema), sdl);
});

// The fault: introspection answering null (or another field's text) for
// what the schema says; a deprecated field listed without being asked for.
test('pql descriptions: conformance/pql/described-introspection.json', () => {
  const rows: { name: string; text: string; variables: string; response: string }[] =
    JSON.parse(textOf('conformance/pql/described-introspection.json'));
  const schema = described();
  for (const row of rows) assert.equal(introspect(schema, row.text, { variables: row.variables }), row.response, row.name);
  assert.equal(rows.length, 7);
  // Loaded and not described, the same schema says nothing, and lists its deprecated fields.
  const bare = loadSchema(bytesOf(DESCRIBED));
  const answer = JSON.parse(introspect(bare, '{ __type(name: "Account") { description fields { name description isDeprecated } } }'));
  assert.equal(answer.data.__type.description, null);
  assert.equal(answer.data.__type.fields.length, 6);
  for (const field of answer.data.__type.fields) assert.deepEqual([field.description, field.isDeprecated], [null, false]);
});

// The faults: a `"""` or a backslash written unescaped; a text that a block
// string would change written as one anyway.
test('pql descriptions: a description survives the text whatever it holds', () => {
  const texts: [string, 'string' | 'block'][] = [
    ['one plain line', 'string'],
    ['', 'string'],
    ['with "quotes"', 'block'],
    ['with a \\ backslash', 'block'],
    ['two\nlines', 'block'],
    ['a blank line\n\nand **Markdown** with `code`, a [link](https://example.org) and\n\n    an indented block', 'block'],
    ['three """ quotes', 'block'],
    ['an escaped \\""" block quote', 'block'],
    ['four """" and six """""" quotes', 'block'],
    ['ends with a quote"', 'block'],
    ['"starts with a quote', 'block'],
    ['ends with a backslash\\', 'block'],
    ['\\u0041 is not an escape, nor is \\n', 'block'],
    ['  starts with spaces', 'string'],
    ['  every line\n  is indented "alike"', 'string'],
    ['\nstarts with a blank line \\', 'string'],
    ['ends with a blank line \\\n', 'string'],
    ['a line of spaces\n   \nbetween "two"', 'string'],
    ['a carriage\r\nreturn', 'string'],
    ['a tab\tinside "a" line\n\tand at the start of one', 'block'],
    ['a control \u0001 character and a delete \u007f', 'string'],
    ['Unicode: é, 日本語, 🙂, and a line separator   "kept"', 'block'],
  ];
  for (const [text, form] of texts) {
    const schema = loadSchema(bytesOf(DESCRIBED));
    schema.objects[0].description = text;
    const field = schema.objects[0].slots[1]!;
    field.description = text;
    field.deprecation = text;
    field.args[1].description = text;
    schema.unions[0].description = text;
    schema.scalars.push({ name: 'Amount', description: text, specifiedBy: text });
    const sdl = toSdl(schema);
    const first = sdl.split('\n')[0];
    assert.equal(first === '"""', form === 'block', `${JSON.stringify(text)} is written ${first}`);
    const read = loadSchema(bytesOf(DESCRIBED));
    describeSchema(read, sdl);
    assert.equal(read.objects[0].description, text, sdl);
    assert.equal(read.objects[0].slots[1]!.description, text);
    assert.equal(read.objects[0].slots[1]!.deprecation, text);
    assert.equal(read.objects[0].slots[1]!.args[1].description, text);
    assert.equal(read.objects[0].slots[1]!.args[0].description, undefined);
    assert.equal(read.unions[0].description, text);
    assert.deepEqual(read.scalars, [{ name: 'Amount', description: text, specifiedBy: text }]);
    assert.equal(toSdl(read), sdl);
  }
});

test('pql descriptions: the SDL parser', () => {
  const document = parseGraphqlSchema(textOf('conformance/pql/described-schema.graphql'));
  assert.deepEqual(document.definitions.map((d) => [d.kind, d.name]), [
    ['scalar', 'Amount'], ['type', 'Query'], ['type', 'Account'], ['type', 'Token'], ['union', 'Found'],
  ]);
  assert.equal(document.definitions[1].description, 'The queries of the service.\n\nRead-only.');
  assert.deepEqual(document.definitions[4].members, ['Account', 'Token']);
  // The rest of the grammar: read, though the model has none of it.
  const other = parseGraphqlSchema(
    '"s" schema @a { query: Q mutation: M }\n' +
      'interface Node implements & A & B @x(y: 1) { "the id" id: ID! }\n' +
      'type T implements Node { f("an arg" a: [Int!]! = [1] @d, b: String): [T] @deprecated }\n' +
      'enum Color @e { "red" RED GREEN @deprecated(reason: "no") }\n' +
      'input In { "x" x: Int = 1 @d y: [In!] }\nunion U @u = | A | B\nunion Empty\ntype Bare\nscalar S',
  );
  assert.deepEqual(other.definitions.map((d) => d.kind), ['schema', 'interface', 'type', 'enum', 'input', 'union', 'union', 'type', 'scalar']);
  assert.deepEqual(other.definitions[1].interfaces, ['A', 'B']);
  assert.equal(other.definitions[2].fields[0].arguments[0].description, 'an arg');
  assert.deepEqual(other.definitions[3].fields.map((f) => [f.name, f.description, f.type]), [['RED', 'red', null], ['GREEN', null, null]]);
  for (const not of ['type', 'type T {', 'type T { }', 'type T { f }', 'scalar', 'union U = ', 'directive @d on FIELD', 'query { a }', '"only a description"'])
    assert.throws(() => parseGraphqlSchema(not), GraphqlParseError, not);
});

// The fault: generated types that drop what the schema says, put it on the
// wrong member, or change for a schema that says nothing.
test('pql descriptions: the generated types carry them as JSDoc', () => {
  const text =
    'query($id: Int!, $prefix: String!, $n: Int = 2) {\n  account(id: $id) { id name legacyName balance }\n' +
    '  accounts(prefix: $prefix, firstFew: $n) { id old }\n' +
    '  search(text: "a") { __typename ... on Account { name } ... on Token { id } }\n  plain(a: 1)\n}';
  const artifact = prepareArtifact(described(), text);
  assert.equal(artifactTypes(shipped(artifact), { name: 'Demo' }), [
    '// Generated from a prepared pql query (pql-prepare). Do not edit.',
    '',
    '/** The variables of the query: what `request` takes. */',
    'export interface DemoVariables {',
    '  /**',
    "   * the account's number.",
    '   *',
    '   * `$id: Int!`',
    '   */',
    '  id: number;',
    '  /**',
    '   * what the name starts with;',
    '   * matched as written, `"case"` and all.',
    '   *',
    '   * `$prefix: String!`',
    '   */',
    '  prefix: string;',
    '  /**',
    '   * how many, 10 at most.',
    '   *',
    '   * `$n: Int` (has a default)',
    '   */',
    '  n?: number | null;',
    '}',
    '',
    '/** The data of the answer: what `read` gives as `data`. */',
    'export interface DemoData {',
    '  /** The account with the number `id`, if there is one. */',
    '  account: {',
    "    /** The account's number. */",
    '    id: number;',
    '    /**',
    '     * What it is called.',
    '     *',
    '     * Shown as written: **not** unique, may hold "quotes" and a \\ backslash.',
    '     */',
    '    name: string;',
    '    /**',
    '     * The name before it was a handle.',
    '     *',
    '     * @deprecated use `name`',
    '     */',
    '    legacyName: string;',
    '    balance: number | string;',
    '  } | null;',
    '  /**',
    '   * Accounts by name.',
    '   *',
    '   * Sorted by name.',
    '   */',
    '  accounts: {',
    "    /** The account's number. */",
    '    id: number;',
    '    /** @deprecated No longer supported */',
    '    old: boolean;',
    '  }[];',
    '  search: ({',
    '    __typename: string;',
    '    /**',
    '     * What it is called.',
    '     *',
    '     * Shown as written: **not** unique, may hold "quotes" and a \\ backslash.',
    '     */',
    '    name: string;',
    '  } | {',
    '    __typename: string;',
    '    id: number;',
    '  })[];',
    '  plain: number;',
    '}',
    '',
  ].join('\n'));
  // A comment end in a description does not end the comment.
  const schema = described();
  schema.objects[0].slots[6]!.description = 'ends */ early';
  assert.match(artifactTypes(prepareArtifact(schema, '{ plain(a: 1) }')), /\/\*\* ends \* \/ early \*\/\n  plain: number;/);
  // The artifact with descriptions is loaded and used like any other.
  const prepared = loadPrepared(shipped(artifact));
  const bare = loadSchema(bytesOf(DESCRIBED));
  const values = { id: 1, prefix: 'a' };
  assert.equal(toHex(prepared.request(values)), toHex(preparedRequest(bare, prepareQuery(bare, text), values)));
  // Descriptions that are not what they should be (an artifact is JSON from anywhere) are passed over.
  for (const garbage of [null, 7, 'text', [], { account: 7 }, { account: { description: 7, fields: 'x' } }, { account: { fields: { id: null } } }]) {
    const written = artifactTypes({ ...shipped(artifact), descriptions: garbage } as unknown as PqlArtifact, { name: 'Demo' });
    assert.match(written, /export interface DemoData \{/);
  }
});

test('pql descriptions: tools/pql-prepare.mjs --sdl', () => {
  const dir = mkdtempSync(join(tmpdir(), 'pql-prepare-sdl-'));
  try {
    const text = 'query($id: Int!) { account(id: $id) { id name } }\n';
    writeFileSync(join(dir, 'account.graphql'), text);
    const tool = fileURLToPath(new URL('../../tools/pql-prepare.mjs', import.meta.url));
    const run = (...args: string[]) =>
      execFileSync(process.execPath, [tool, fileURLToPath(repo(DESCRIBED)), join(dir, 'account.graphql'), ...args], {
        encoding: 'utf8', timeout: 60_000, stdio: ['ignore', 'pipe', 'pipe'],
      });
    const sdl = fileURLToPath(repo('conformance/pql/described-schema.graphql'));
    run('--sdl', sdl, '-o', join(dir, 'account.json'), '--types', join(dir, 'account.d.ts'), '--name', 'Account');
    const expected = prepareArtifact(described(), text);
    assert.deepEqual(JSON.parse(readFileSync(join(dir, 'account.json'), 'utf8')), expected);
    const types = readFileSync(join(dir, 'account.d.ts'), 'utf8');
    assert.equal(types, artifactTypes(expected, { name: 'Account' }));
    assert.match(types, /\/\*\* The account's number\. \*\/\n    id: number;/);
    // Without --sdl: the same query, no descriptions.
    const plain: PqlArtifact = JSON.parse(run());
    assert.equal(plain.query, expected.query);
    assert.equal(plain.signature, expected.signature);
    assert.ok(!('descriptions' in plain));
    // An SDL file that is not SDL: the reason, and a failing exit.
    writeFileSync(join(dir, 'not.graphql'), '{ account }');
    assert.throws(() => run('--sdl', join(dir, 'not.graphql')), (e: unknown) => (e as { status: number }).status === 1);
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
});

// ── Typed cursors ───────────────────────────────────────────────────────────

interface Call {
  variables: string;
  request: string;
  answer: string;
  response: string;
}
interface Row {
  name: string;
  text: string;
  query: string;
  signature: string;
  graphql: string;
  parameters: { name: string; type: string; required: boolean; nullable: boolean; default: boolean }[];
  calls: Call[];
}

// The faults this catches: a client that takes a cursor for text (packs
// `after` as a string, reads `cursor` as one, types it `string`), or that
// writes the connection types' names otherwise than the service does.
test('pql cursors: conformance/pql/cursors.json through the compiler and through an artifact', () => {
  const schema = loadSchema(bytesOf('conformance/pql/cursor-schema.bin'));
  assert.equal(toSdl(schema), textOf('conformance/pql/cursor-schema.graphql'));
  const corpus: { queries: Row[] } = JSON.parse(textOf('conformance/pql/cursors.json'));
  let calls = 0;
  for (const q of corpus.queries) {
    const query = prepareQuery(schema, q.text);
    assert.equal(toHex(query.pql), q.query, `${q.name}: query`);
    assert.equal(new DataView(fromHex(q.signature).buffer).getBigUint64(0, true), query.signature, `${q.name}: signature`);
    assert.deepEqual(
      query.parameters.map(({ name, type, required, nullable, hasDefault }) => ({ name, type, required, nullable, default: hasDefault })),
      q.parameters, `${q.name}: parameters`,
    );
    assert.equal(toGraphql(schema, query), q.graphql, `${q.name}: graphql`);
    const prepared = loadPrepared(shipped(prepareArtifact(schema, q.text)));
    for (const c of q.calls) {
      assert.equal(toHex(preparedRequest(schema, query, c.variables)), c.request, `${q.name}: request ${c.variables}`);
      assert.equal(toHex(prepared.request(JSON.parse(c.variables))), c.request, `${q.name}: request ${c.variables} (artifact)`);
      assert.equal(readAnswer(schema, query, fromHex(c.answer)), c.response, `${q.name}: response ${c.variables}`);
      assert.equal(prepared.readAnswer(fromHex(c.answer)), c.response, `${q.name}: response ${c.variables} (artifact)`);
      ++calls;
    }
  }
  assert.equal(corpus.queries.length, 4);
  assert.equal(calls, 13);

  // A cursor that is not of the cursor's type is not sent.
  const page = prepareQuery(schema, corpus.queries[0].text);
  for (const refused of ['{"after":"c1"}', '{"after":-1}', '{"after":1.5}'])
    assert.throws(() => preparedRequest(schema, page, refused), PqlRequestError, refused);

  // The generated types have the cursor's own type: an integer of 64 bits
  // where the cursor is one, text only where the service's cursor is text.
  const integer = artifactTypes(prepareArtifact(schema, corpus.queries[0].text), { name: 'Page' });
  assert.match(integer, /\/\*\* `\$after: UInt64` \*\/\n  after\?: number \| string \| bigint \| null;/);
  assert.match(integer, /      cursor: number \| string;\n/);
  assert.match(integer, /      startCursor: \(number \| string\) \| null;\n      endCursor: \(number \| string\) \| null;\n/);
  assert.ok(!/[cC]ursor\??: string[;| ]/.test(integer), integer);
  const keyed = artifactTypes(prepareArtifact(schema, corpus.queries[1].text), { name: 'Keyed' });
  assert.match(keyed, /  before\?: string \| null;/);
  const text = artifactTypes(prepareArtifact(schema, corpus.queries[2].text), { name: 'Named' });
  assert.match(text, /      cursor: string;\n/);
  assert.match(text, /      endCursor: string \| null;\n/);
});
