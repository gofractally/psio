// A small benchmark, not part of `npm test`: making the request for one call
// of a query whose values change from call to call.
//
//   compile     `compileQuery(schema, text, { variables })`: the text is parsed
//               and compiled for every call, its values in the query
//   prepared    `preparedRequest(schema, query, values)` on a query prepared once
//   artifact    `loadPrepared(artifact).request(values)`: the same, with no compiler linked
//
//   npm run build && node tools/bench-pql-prepared.mjs
//
// Per query: ns per request by each path, requests per second, and the ratio.

import { readFileSync } from 'node:fs';
import { compileQuery, loadPrepared, loadSchema, prepareQuery, preparedRequest, queryArtifact, toHex } from '../dist/index.js';

const repo = (path) => new URL(`../../${path}`, import.meta.url);
const schema = loadSchema(new Uint8Array(readFileSync(repo('conformance/pql/prepared-schema.bin'))));
const corpus = JSON.parse(readFileSync(repo('conformance/pql/prepared.json'), 'utf8'));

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

const NAMES = [
  'a page by parameters', 'every integer width', 'floats, a boolean, strings and an enum', 'lists as whole arguments',
  'input objects as whole arguments', 'a mutation',
];
const rows = [];
for (const name of NAMES) {
  const q = corpus.queries.find((query) => query.name === name);
  if (!q) throw new Error(`no query "${name}" in the corpus`);
  const bound = JSON.parse(q.bound);
  // The values of each call that is sent, as objects: a call takes the next.
  const calls = q.calls.filter((c) => c.sent !== false).map((c) => ({ values: JSON.parse(c.variables), request: c.request }));
  const query = prepareQuery(schema, q.text, { bound });
  const prepared = loadPrepared(JSON.parse(JSON.stringify(queryArtifact(schema, query))));
  for (const c of calls) {
    if (toHex(preparedRequest(schema, query, c.values)) !== c.request) throw new Error(`${name}: the prepared request differs`);
    if (toHex(prepared.request(c.values)) !== c.request) throw new Error(`${name}: the artifact's request differs`);
    compileQuery(schema, q.text, { variables: { ...c.values, ...bound } });
  }
  let sink = 0;
  let n = 0;
  const next = () => calls[n++ % calls.length].values;
  const compile = measure(() => { sink += compileQuery(schema, q.text, { variables: { ...next(), ...bound } }).request.length; });
  const viaQuery = measure(() => { sink += preparedRequest(schema, query, next()).length; });
  const viaArtifact = measure(() => { sink += prepared.request(next()).length; });
  if (sink === 0) throw new Error('nothing was made');
  rows.push({
    query: name,
    parameters: query.parameters.length,
    'compile ns': Math.round(compile),
    'prepared ns': Math.round(viaQuery),
    'artifact ns': Math.round(viaArtifact),
    'compile ops/s': Math.round(1e9 / compile),
    'prepared ops/s': Math.round(1e9 / viaQuery),
    'artifact ops/s': Math.round(1e9 / viaArtifact),
    'compile/prepared': (compile / viaQuery).toFixed(1),
  });
}
console.table(rows);
