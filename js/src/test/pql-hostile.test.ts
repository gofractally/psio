// The pql client given hostile schemas together with hostile answers
// (gofractally/psio#24): the shared fixtures of conformance/pql/hostile,
// written by cpp/tests/graphql_pql_hostile_schema_tests.cpp and read by the
// tests of all four clients.
//
// Each schema is read or refused as the manifest says. On those that are
// read every entry point runs, with the recorded answers whole, cut short
// and changed: an answer or one of the typed errors, in bounded time. Two
// answers read under one PsszReadLimits share its budget.

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import {
  PqlAnswerError, PqlError, PsszError, READ_LIMIT_MESSAGE, compileQuery, introspect, loadSchema, readAnswer,
  toGraphql, toSdl, fromHex, type PsszReadLimits,
} from '../index.js';

const repo = (path: string) => new URL(`../../../${path}`, import.meta.url);
const bytesOf = (path: string) => new Uint8Array(readFileSync(repo(path)));
const jsonOf = (path: string) => JSON.parse(readFileSync(repo(path), 'utf8'));

interface Manifest {
  schemas: { file: string; reads: boolean; about: string }[];
  budget: { schema: string; query: string; answer: string; elements: number };
}
const manifest: Manifest = jsonOf('conformance/pql/hostile/manifest.json');
const cases: { name: string; text: string; variables: string; answer: string }[] = jsonOf('conformance/pql/cases.json');

const INTROSPECTION =
  '{ __schema { queryType { name } types { kind name fields { name args { name type { kind name ofType { kind name } } } ' +
  'type { kind name ofType { kind name ofType { kind name } } } } possibleTypes { name } } } }';

/** Runs `f`: its value, or undefined for a typed error. Anything else, or a slow call, fails the test. */
function call<T>(what: string, file: string, f: () => T): T | undefined {
  const start = performance.now();
  let out: T | undefined;
  try {
    out = f();
  } catch (e) {
    assert.ok(e instanceof PqlError || e instanceof PsszError, `${file}: ${what} threw ${(e as Error)?.name}: ${(e as Error)?.message}`);
  }
  const took = performance.now() - start;
  assert.ok(took < 5000, `${file}: ${what} took ${(took / 1000).toFixed(1)} s`);
  return out;
}

test('pql hostile fixtures: each schema is read or refused as recorded, and what is read holds', () => {
  let read = 0;
  let refused = 0;
  for (const { file, reads, about } of manifest.schemas) {
    const bytes = bytesOf(`conformance/pql/hostile/${file}`);
    const schema = call('loadSchema', file, () => loadSchema(bytes));
    assert.equal(schema !== undefined, reads, `${file}: ${about}`);
    if (!schema) {
      ++refused;
      continue;
    }
    ++read;
    call('toSdl', file, () => toSdl(schema));
    call('introspect', file, () => introspect(schema, INTROSPECTION));
    for (const c of cases) {
      const query = call('compileQuery', file, () => compileQuery(schema, c.text, { variables: c.variables || undefined }));
      if (!query) continue;
      call('toGraphql', file, () => toGraphql(schema, query));
      const answer = fromHex(c.answer || '');
      const offer = (b: Uint8Array) => call('readAnswer', file, () => readAnswer(schema, query, b, { plain: b.length % 2 === 0 }));
      offer(answer);
      for (const cut of [0, 1, 5, answer.length >> 1, Math.max(0, answer.length - 1)]) offer(answer.slice(0, Math.min(cut, answer.length)));
      for (let at = 0; at < Math.min(answer.length, 40); ++at) {
        const damaged = answer.slice();
        damaged[at] ^= 0xff;
        offer(damaged);
      }
    }
  }
  assert.ok(read > 0 && refused > 0);
});

test('pql hostile fixtures: two answers read under one PsszReadLimits share its budget', () => {
  const { schema: file, query: text, answer: hex, elements } = manifest.budget;
  const schema = loadSchema(bytesOf(`conformance/pql/hostile/${file}`));
  const query = compileQuery(schema, text);
  const answer = fromHex(hex);
  const shared: PsszReadLimits = { zeroSizeElements: 1000 };
  readAnswer(schema, query, answer, { limits: shared });
  assert.equal(shared.zeroSizeElements, 1000 - elements);
  // The second is refused, as a refusal: its cause is a PsszError of kind
  // `limit`, raised with the message the constant names.
  assert.throws(
    () => readAnswer(schema, query, answer, { limits: shared }),
    (e: unknown) =>
      e instanceof PqlAnswerError && e.cause instanceof PsszError && e.cause.kind === 'limit' &&
      e.cause.message === READ_LIMIT_MESSAGE,
  );
  assert.equal(shared.zeroSizeElements, 1000 - elements);   // a refused read uses nothing
  // Given no limits, each answer has the defaults to itself.
  readAnswer(schema, query, answer);
  readAnswer(schema, query, answer);
});
