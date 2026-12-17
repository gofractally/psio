#!/usr/bin/env node
// Prepares GraphQL queries ahead of time (docs/pql.md, sections 6 and 12): a
// published schema and a query text to what a client ships in place of a
// parser and a compiler.
//
//   npm run build
//   node tools/pql-prepare.mjs <schema.bin> <query.graphql>... [options]
//
// For the typed run time (`psio/pql-runtime`: bigint, Uint8Array, null, read
// straight from the packed answer):
//
//     --module <file.ts>      a module with the query's types (<Name>Variables, <Name>Data)
//                             and the query itself (<name>Query), its bytes held as
//                             base64 and turned into bytes once, when it is loaded
//     --binary <file.pql>     the same query as a binary file, for a bundler that
//                             imports one: `pqlQuery(bytes)`
//     --typed-types <file>    the types alone (to go with --binary)
//     --out-dir <dir>         for each query file <base>.graphql: <dir>/<base>.pql.ts
//                             (--module) and <dir>/<base>.pql (--binary), named after
//                             the file (`holdings.graphql`: Holdings, holdingsQuery)
//     --runtime <specifier>   what the module imports the run time from
//                             (default: psio/pql-runtime)
//
// For the JSON run time (`psio/pql-prepared`):
//
//     -o, --out <file>        write the JSON artifact there (default: standard output,
//                             when nothing above is asked for)
//     --types <file>          write the types of the JSON reader there
//
// Both:
//
//     --name <Name>           the types are <Name>Variables and <Name>Data (default: Query;
//                             with --out-dir, from each file's name)
//     --bound <json>          the variables given their value now (those @skip / @include
//                             test, those inside a list or an input object)
//     --operation <name>      the operation, when the text has several
//     --scalar <Id>=<type>    the TypeScript type of a custom scalar read with a handler
//                             (repeatable), e.g. --scalar AccountNumber=string
//     --sdl <schema.graphql>  the service's SDL: its descriptions become the comments of
//                             the generated types (the schema's bytes carry none). The
//                             query's bytes and signature are the same with and without.
//
// The client that ships what this writes needs neither this tool nor the
// compiler: it is answered `2` when the service's fields change, and must be
// built again.

import { mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { basename, join } from 'node:path';
import { artifactTypes, describeSchema, loadSchema, prepareArtifact, typedArtifact, typedModule, typedTypes } from '../dist/pql-prepare.js';

const USAGE =
  "usage: pql-prepare.mjs <schema.bin> <query.graphql>... [--module out.ts] [--binary out.pql] [--typed-types out.d.ts]\n" +
  "                      [--out-dir dir] [--runtime specifier] [-o out.json] [--types out.d.ts] [--name Name]\n" +
  "                      [--bound '{\"x\":1}'] [--operation name] [--scalar Id=type]... [--sdl schema.graphql]";

function fail(message) {
  process.stderr.write(`pql-prepare: ${message}\n`);
  process.exit(1);
}

const positional = [];
const options = { scalars: {} };
const argv = process.argv.slice(2);
for (let i = 0; i < argv.length; ++i) {
  const arg = argv[i];
  const value = () => {
    if (i + 1 >= argv.length) fail(`${arg} needs a value\n${USAGE}`);
    return argv[++i];
  };
  if (arg === '-o' || arg === '--out') options.out = value();
  else if (arg === '--types') options.types = value();
  else if (arg === '--module') options.module = value();
  else if (arg === '--binary') options.binary = value();
  else if (arg === '--typed-types') options.typedTypes = value();
  else if (arg === '--out-dir') options.outDir = value();
  else if (arg === '--runtime') options.runtime = value();
  else if (arg === '--name') options.name = value();
  else if (arg === '--bound') options.bound = value();
  else if (arg === '--operation') options.operation = value();
  else if (arg === '--sdl') options.sdl = value();
  else if (arg === '--scalar') {
    const pair = value();
    const at = pair.indexOf('=');
    if (at <= 0) fail(`--scalar takes Id=type, not "${pair}"`);
    options.scalars[pair.slice(0, at)] = pair.slice(at + 1);
  } else if (arg === '-h' || arg === '--help') {
    process.stdout.write(`${USAGE}\n`);
    process.exit(0);
  } else if (arg.startsWith('-') && arg !== '-') fail(`unknown option ${arg}\n${USAGE}`);
  else positional.push(arg);
}
if (positional.length < 2) fail(USAGE);
const [schemaFile, ...queryFiles] = positional;
const single = ['out', 'types', 'module', 'binary', 'typedTypes'].filter((name) => options[name] !== undefined);
if (queryFiles.length > 1 && (single.length > 0 || options.outDir === undefined))
  fail(`several queries are written with --out-dir (and --name comes from each file's name)\n${USAGE}`);
if (queryFiles.length > 1 && options.name !== undefined) fail('--name is for one query');

/** `my-holdings.graphql`: MyHoldings. */
function nameOf(file) {
  const words = basename(file).replace(/\.[^.]*$/, '').split(/[^A-Za-z0-9]+/).filter((word) => word !== '');
  const name = words.map((word) => word[0].toUpperCase() + word.slice(1)).join('');
  if (!/^[A-Za-z_$]/.test(name)) fail(`${file}: its name gives no name for a type: use --name`);
  return name;
}

let schema;
try {
  schema = loadSchema(new Uint8Array(readFileSync(schemaFile)));
} catch (e) {
  fail(`${schemaFile}: ${String(e?.toString?.() ?? e)}`);
}
if (options.sdl !== undefined) {
  try {
    describeSchema(schema, readFileSync(options.sdl, 'utf8'));
  } catch (e) {
    fail(`${options.sdl}: ${String(e?.toString?.() ?? e)}`);
  }
}

for (const queryFile of queryFiles) {
  const written = [];
  try {
    const text = readFileSync(queryFile, 'utf8');
    const artifact = prepareArtifact(schema, text, { bound: options.bound, operationName: options.operation });
    const name = options.name ?? (options.outDir === undefined ? undefined : nameOf(queryFile));
    const typed = { name, scalars: options.scalars, runtime: options.runtime, text };
    if (options.types !== undefined) written.push([options.types, artifactTypes(artifact, { name, scalars: options.scalars })]);
    if (options.module !== undefined) written.push([options.module, typedModule(artifact, typed)]);
    if (options.binary !== undefined) written.push([options.binary, typedArtifact(artifact)]);
    if (options.typedTypes !== undefined) written.push([options.typedTypes, typedTypes(artifact, typed)]);
    if (options.outDir !== undefined) {
      const base = join(options.outDir, basename(queryFile).replace(/\.[^.]*$/, ''));
      written.push([`${base}.pql.ts`, typedModule(artifact, typed)], [`${base}.pql`, typedArtifact(artifact)]);
    }
    const json = `${JSON.stringify(artifact, null, 2)}\n`;
    if (options.out !== undefined) written.push([options.out, json]);
    else if (written.length === 0) process.stdout.write(json);
  } catch (e) {
    // (A compile error says where in the text.)
    fail(`${queryFile}: ${String(e?.toString?.() ?? e)}`);
  }
  if (options.outDir !== undefined) mkdirSync(options.outDir, { recursive: true });
  for (const [file, content] of written) writeFileSync(file, content);
}
