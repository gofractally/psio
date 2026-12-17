#!/usr/bin/env node
// Prepares a GraphQL query ahead of time (docs/pql.md, section 6): a published
// schema and a query text to the JSON artifact `loadPrepared` (pql-prepared.ts)
// makes requests from and reads answers with, and TypeScript types for the
// query's variables and its answer.
//
//   npm run build
//   node tools/pql-prepare.mjs <schema.bin> <query.graphql> [options]
//
//     -o, --out <file>        write the artifact there (default: standard output)
//     --types <file>          write the TypeScript declarations there
//     --name <Name>           the types are <Name>Variables and <Name>Data (default: Query)
//     --bound <json>          the variables given their value now (those @skip / @include
//                             test, those inside a list or an input object)
//     --operation <name>      the operation, when the text has several
//     --scalar <Id>=<type>    the TypeScript type of a custom scalar read with a handler
//                             (repeatable), e.g. --scalar AccountNumber=string
//     --sdl <schema.graphql>  the service's SDL: its descriptions become the comments of
//                             the generated types (the schema's bytes carry none). The
//                             query's bytes and signature are the same with and without.
//
// The client that ships the artifact needs neither this tool nor the compiler:
// it is answered `2` when the service's fields change, and must be built again.

import { readFileSync, writeFileSync } from 'node:fs';
import { artifactTypes, describeSchema, loadSchema, prepareArtifact } from '../dist/index.js';

const USAGE =
  "usage: pql-prepare.mjs <schema.bin> <query.graphql> [--bound '{\"x\":1}'] [-o out.json] [--types out.d.ts]\n" +
  '                      [--name Name] [--operation name] [--scalar Id=type]... [--sdl schema.graphql]';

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
if (positional.length !== 2) fail(USAGE);

let artifact;
let types;
try {
  const schema = loadSchema(new Uint8Array(readFileSync(positional[0])));
  if (options.sdl !== undefined) {
    try {
      describeSchema(schema, readFileSync(options.sdl, 'utf8'));
    } catch (e) {
      fail(`${options.sdl}: ${String(e?.toString?.() ?? e)}`);
    }
  }
  const text = readFileSync(positional[1], 'utf8');
  artifact = prepareArtifact(schema, text, { bound: options.bound, operationName: options.operation });
  if (options.types !== undefined) types = artifactTypes(artifact, { name: options.name, scalars: options.scalars });
} catch (e) {
  // (A compile error says where in the text.)
  fail(`${positional[1]}: ${String(e?.toString?.() ?? e)}`);
}
const json = `${JSON.stringify(artifact, null, 2)}\n`;
if (options.out === undefined) process.stdout.write(json);
else writeFileSync(options.out, json);
if (options.types !== undefined) writeFileSync(options.types, types);
