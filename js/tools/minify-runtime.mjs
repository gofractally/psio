// The last step of `npm run build`: dist/pql-runtime.min.js, the run-time
// entry (dist/pql-runtime.js and the error classes it imports) as one
// minified module. It is what a page's bundler makes of the entry, give or
// take its own minifier: the size docs/pql.md states, and
// src/test/pql-runtime-size.test.ts holds, is this file's.

import { fileURLToPath } from 'node:url';
import { buildSync } from 'esbuild';

const dist = new URL('../dist/', import.meta.url);
buildSync({
  entryPoints: [fileURLToPath(new URL('pql-runtime.js', dist))],
  outfile: fileURLToPath(new URL('pql-runtime.min.js', dist)),
  bundle: true, minify: true, format: 'esm', target: 'es2022', legalComments: 'none', logLevel: 'warning',
});
