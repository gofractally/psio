// The size of the typed run time (`psio/pql-runtime`: what a page ships to
// send prepared queries and read their answers), and that it stands alone.
//
// FAULT: the run-time entry grows unnoticed — a helper that pulls in the PSSZ
// codec (hundreds of kilobytes), the parser or the compiler, or simply code
// that accumulates — while docs/pql.md goes on stating the old size.
//
// The number is checked in (tools/pql-runtime-size.json) and stated in
// docs/pql.md, section 12. When the entry changes size on purpose:
//
//   npm run build && node tools/pql-bundle-size.mjs --record
//
// and change the sentence in docs/pql.md, which this test reads.

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { gzipSync } from 'node:zlib';

const dist = (file: string) => new URL(`../${file}`, import.meta.url);
const recorded: { minified: number; gzip: number } = JSON.parse(readFileSync(new URL('../../tools/pql-runtime-size.json', import.meta.url), 'utf8'));

test('pql runtime: the minified run-time entry is the size that is recorded, within a tenth', () => {
  const minified = readFileSync(dist('pql-runtime.min.js'));
  const gzip = gzipSync(minified, { level: 9 }).length;
  const within = (measured: number, of: number, what: string) =>
    assert.ok(
      measured <= of * 1.1 && measured >= of * 0.9,
      `the run-time entry is ${measured} bytes ${what} and ${of} is recorded: if that is meant, node tools/pql-bundle-size.mjs --record, and docs/pql.md`,
    );
  within(minified.length, recorded.minified, 'minified');
  within(gzip, recorded.gzip, 'minified and gzipped');
  // The document states the number that is recorded.
  const said = `${recorded.minified.toLocaleString('en-US')} bytes minified (${recorded.gzip.toLocaleString('en-US')} gzipped)`;
  assert.ok(readFileSync(new URL('../../../docs/pql.md', import.meta.url), 'utf8').includes(said), `docs/pql.md does not say "${said}"`);
});

/** The files of dist/ that `entry` reaches through its imports and re-exports. */
function reachable(entry: string, seen = new Set<string>()): Set<string> {
  if (seen.has(entry)) return seen;
  seen.add(entry);
  const text = readFileSync(dist(entry), 'utf8').replace(/^\s*(?:\/\/|\/?\*).*$/gm, '');
  assert.equal(/\b(?:import|require)\s*\(/.test(text), false, `${entry}: an import() or a require()`);
  for (const [, specifier] of [...text.matchAll(/\bfrom\s*['"]([^'"]+)['"]/g), ...text.matchAll(/\bimport\s*['"]([^'"]+)['"]/g)]) {
    // (A specifier that is not a file of dist/ would be a dependency: the package has none.)
    assert.ok(specifier.startsWith('.'), `${entry} imports ${specifier}`);
    reachable(new URL(specifier, dist(entry)).href.slice(dist('').href.length), seen);
  }
  return seen;
}

test('pql runtime: the run-time entry reaches its error classes and nothing else', () => {
  assert.deepEqual([...reachable('pql-runtime.js')].sort(), ['pql-errors.js', 'pql-runtime.js']);
  // The minified entry is one module, whole.
  const minified = readFileSync(dist('pql-runtime.min.js'), 'utf8');
  assert.equal(/\bfrom\s*['"]|\bimport\s*['"(]/.test(minified), false);
  // Neither a parser nor a compiler nor a schema: none of their words.
  for (const file of ['pql-runtime.js', 'pql-errors.js', 'pql-runtime.min.js']) {
    // (Without its comments: one names what the errors are not.)
    const code = readFileSync(dist(file), 'utf8').replace(/^\s*(?:\/\/|\/?\*).*$/gm, '');
    for (const word of ['parseGraphql', 'PsszSchema', 'loadSchema', 'prepareQuery']) assert.equal(code.includes(word), false, `${file}: ${word}`);
  }
  // (The walk does find them where they are: the build-time entry has all three.)
  const prepare = reachable('pql-prepare.js');
  for (const file of ['pql.js', 'graphql-parser.js', 'pssz.js', 'pql-typed.js', 'pql-runtime.js']) assert.ok(prepare.has(file), file);
  // A generated module imports the run time alone.
  assert.deepEqual([...reachable('test/generated/rows.pql.js')].sort(), ['pql-errors.js', 'pql-runtime.js', 'test/generated/rows.pql.js']);
});
