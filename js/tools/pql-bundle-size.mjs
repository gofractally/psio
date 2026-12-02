// Not part of `npm test`: what a client links for one query, when it ships the
// query prepared (pql-prepared.js and an artifact) and when it compiles the
// text at run time (pql.js). No bundler is a dependency of this package, so
// this is the modules each entry reaches through its imports, and their bytes
// as built (not minified, not tree-shaken within a module: an upper bound for
// both, by the same measure).
//
//   npm run build && node tools/pql-bundle-size.mjs

import { readFileSync } from 'node:fs';
import { gzipSync } from 'node:zlib';
import { loadSchema, prepareArtifact } from '../dist/index.js';

const dist = new URL('../dist/', import.meta.url);

/** The files of dist/ `entry` reaches through static imports and re-exports. */
export function reachable(entry) {
  const seen = new Set();
  const visit = (file) => {
    if (seen.has(file)) return;
    seen.add(file);
    const text = readFileSync(new URL(file, dist), 'utf8');
    for (const m of text.matchAll(/(?:^|\n)\s*(?:import|export)\b[^;'"]*?from\s*['"]\.\/([^'"]+)['"]|(?:^|\n)\s*import\s*['"]\.\/([^'"]+)['"]|\bimport\(\s*['"]\.\/([^'"]+)['"]\s*\)/g))
      visit(m[1] ?? m[2] ?? m[3]);
  };
  visit(entry);
  return [...seen].sort();
}

function sizes(files) {
  const texts = files.map((file) => readFileSync(new URL(file, dist)));
  const all = Buffer.concat(texts);
  return { files: files.length, bytes: all.length, gzip: gzipSync(all, { level: 9 }).length };
}

const schema = loadSchema(new Uint8Array(readFileSync(new URL('../../conformance/pql/prepared-schema.bin', import.meta.url))));
const text =
  'query($first: Int = 2, $after: String) {\n  page(first: $first, after: $after) {\n    edges { cursor node { id name } }\n    pageInfo { hasNextPage endCursor }\n  }\n}';
const artifact = Buffer.from(JSON.stringify(prepareArtifact(schema, text)));

const prepared = reachable('pql-prepared.js');
const compiling = reachable('pql.js');
const rows = [
  { client: 'one prepared query (pql-prepared.js)', ...sizes(prepared) },
  { client: 'compiling at run time (pql.js)', ...sizes(compiling) },
];
rows[0]['+ artifact'] = artifact.length;
rows[1]['+ artifact'] = text.length;
console.table(rows);
const only = compiling.filter((file) => !prepared.includes(file));
console.log('modules only the compiling client links:');
for (const file of only) console.log(`  ${file}  ${readFileSync(new URL(file, dist)).length} bytes`);
const missing = prepared.filter((file) => !compiling.includes(file));
console.log(`modules only the prepared client links: ${missing.join(', ') || 'none'}`);
if (prepared.includes('graphql-parser.js') || prepared.includes('pql.js')) {
  console.error('pql-prepared.js reaches the parser or the compiler');
  process.exit(1);
}
