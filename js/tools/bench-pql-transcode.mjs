// A small benchmark, not part of `npm test`: the data of a pql answer to JSON
// text, through `PsszType.psszToJson` (decode to values, then write: what
// `readAnswer` did) and through `PsszJsonTranscoder` (what it does now), on
// recorded answers of the pql fixtures.
//
//   npm run build && node tools/bench-pql-transcode.mjs
//
// Per answer: ns for the data alone by each path and their ratio, and ns for
// the whole `readAnswer` (frame, data, field errors) as it is now.

import { readFileSync } from 'node:fs';
import {
  PsszJsonTranscoder, compileQuery, fromHex, loadSchema, nameToNumber, numberToName, readAnswer,
} from '../dist/index.js';

const repo = (path) => new URL(`../../${path}`, import.meta.url);
const OPTIONS = { rejectUnknown: true, ambiguousUntagged: true };

const rtokensHandlers = {
  AccountNumber: { toText: (value) => numberToName(value), fromText: (text) => nameToNumber(text) },
};
const cppHandlers = {
  AccountName: { toText: (value) => `acct-${value.value}`, fromText: (text) => ({ value: BigInt(text.slice(5)) }) },
  AccountNumber: { toText: (value) => `a${value.value}`, fromText: (text) => ({ value: BigInt(text.slice(1)) }) },
};

function jsonCase(schemaPath, casesPath, name, handlers) {
  const schema = loadSchema(new Uint8Array(readFileSync(repo(schemaPath))));
  const found = JSON.parse(readFileSync(repo(casesPath), 'utf8')).find((c) => c.name === name);
  if (!found) throw new Error(`no case "${name}" in ${casesPath}`);
  return { label: name, schema, handlers, text: found.text, variables: found.variables, answer: fromHex(found.answer) };
}
function cppCase(model, index, what) {
  const lines = (name) =>
    readFileSync(repo(`rust/psio/tests/fixtures/pql_cpp_${model}_${name}`), 'utf8').split('\n').filter((l) => l.length > 0);
  const schema = loadSchema(new Uint8Array(readFileSync(repo(`rust/psio/tests/fixtures/pql_cpp_${model}_schema.bin`))));
  return {
    label: `${model} #${index} (${what})`, schema, handlers: cppHandlers,
    text: lines('cases.tsv')[index].split('\t')[0], answer: fromHex(lines('results.tsv')[index].split('\t')[0]),
  };
}

const RTOKENS = ['rust/psio/tests/fixtures/gql_schema_rtokens.bin', 'rust/psio/tests/fixtures/pql_rust_rtokens.json'];
const cases = [
  jsonCase(...RTOKENS, 'explorer balChanges', rtokensHandlers),
  jsonCase(...RTOKENS, 'balChanges', rtokensHandlers),
  jsonCase(...RTOKENS, 'userBalances', rtokensHandlers),
  jsonCase('conformance/pql/schema.bin', 'conformance/pql/cases.json', 'a connection', undefined),
  cppCase('gqls', 28, 'peers: pages of records'),
  cppCase('gqls', 17, 'accounts: pages of records'),
  cppCase('gqls', 66, 'blocks: pages, time points'),
  cppCase('gqlt', 2, 'itemPages, with field errors'),
  cppCase('gqlt', 133, 'wide records'),
];

// Median ns per call over several batches.
function measure(run, budgetMs = 250) {
  let iterations = 16;
  for (;;) {
    const t = performance.now();
    for (let i = 0; i < iterations; ++i) run();
    if (performance.now() - t > budgetMs / 10 || iterations > 1 << 22) break;
    iterations *= 2;
  }
  const samples = [];
  for (let batch = 0; batch < 9; ++batch) {
    const t = performance.now();
    for (let i = 0; i < iterations; ++i) run();
    samples.push(((performance.now() - t) * 1e6) / iterations);
  }
  return samples.sort((a, b) => a - b)[samples.length >> 1];
}

const rows = [];
for (const c of cases) {
  const query = compileQuery(c.schema, c.text, { variables: c.variables, handlers: c.handlers });
  const answer = c.answer;
  const length = new DataView(answer.buffer, answer.byteOffset).getUint32(1, true);
  const data = answer.slice(5, 5 + length);
  const row = { answer: c.label, 'data bytes': data.length };
  for (const format of ['ijson', 'json']) {
    const type = c.schema.pssz.withHandlers(c.handlers ?? {}).type(query.responseType);
    const transcoder = new PsszJsonTranscoder(type, format, OPTIONS);
    const before = type.psszToJson(data, format, OPTIONS);
    if (transcoder.toJson(data) !== before) throw new Error(`${c.label}: the two paths differ`);
    if (!readAnswer(c.schema, query, answer, { handlers: c.handlers, plain: format === 'json' }).startsWith(`{"data":${before}`))
      throw new Error(`${c.label}: readAnswer differs`);
    if (format === 'ijson') {
      const nodes = transcoder.nodes;
      row['json chars'] = before.length;
      row['direct/deferred'] = `${nodes.direct}/${nodes.deferred}`;
    }
    let sink = 0;
    const old = measure(() => { sink += type.psszToJson(data, format, OPTIONS).length; });
    const now = measure(() => { sink += transcoder.toJson(data).length; });
    row[`${format} old ns`] = Math.round(old);
    row[`${format} new ns`] = Math.round(now);
    row[`${format} old/new`] = (old / now).toFixed(2);
    if (format === 'ijson') {
      const whole = measure(() => { sink += readAnswer(c.schema, query, answer, { handlers: c.handlers }).length; });
      row['readAnswer ns'] = Math.round(whole);
    }
    if (sink === 0) throw new Error('nothing was written');
  }
  rows.push(row);
}
console.table(rows);
