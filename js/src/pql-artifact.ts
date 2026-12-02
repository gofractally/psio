// pql-artifact.ts — preparing a query ahead of time: a schema and a text to a
// JSON artifact (`prepareArtifact`), and TypeScript types for its variables
// and its answer (`artifactTypes`).
//
// This is the build-time half: it compiles (pql.ts), so it is for a build
// script or tools/pql-prepare.mjs. The run-time half, pql-prepared.ts, makes
// requests from and reads answers with the artifact and imports no compiler.
// (docs/pql.md, section 6.)

import { PsszSchema, type IrAnyType, type IrMember, type IrSchema } from './pssz.js';
import type { MemberInfo, Node } from './pssz-core.js';
import { toHex } from './hex.js';
import { prepareQuery, type PqlPrepareOptions, type PqlQuery, type PqlSchema } from './pql.js';
import { PqlError, describeError } from './pql-wire.js';
import {
  PQL_ARTIFACT_FORMAT, PQL_ARTIFACT_VERSION, PqlArtifactError, type PqlArtifact,
} from './pql-prepared.js';

// The names of the named types `type` refers to, added to `names`.
function references(type: unknown, names: Set<string>, depth = 0): void {
  if (typeof type !== 'object' || type === null || depth > 512) return;
  if (Array.isArray(type)) {
    for (const item of type) references(item, names, depth + 1);
    return;
  }
  const node = type as { type?: unknown; value?: { type?: unknown } };
  if (node.type === 'Type' && typeof node.value?.type === 'string') {
    names.add(node.value.type);
    return;
  }
  for (const value of Object.values(type)) references(value, names, depth + 1);
}

/** The part of `ir` the types `roots` refer to, directly or through one another: its envelope is left out. */
function prune(ir: IrSchema, roots: IrAnyType[]): IrSchema {
  const byName = new Map<string, IrMember>();
  // (The first of a name is the one a reference resolves to.)
  for (const member of ir.types) if (!byName.has(member.name)) byName.set(member.name, member);
  const names = new Set<string>();
  for (const root of roots) references(root, names);
  // (A set is walked in insertion order, additions included.)
  for (const name of names) {
    const member = byName.get(name);
    if (member) references(member.type, names);
  }
  return {
    package: { name: '', version: '', attributes: [] },
    interfaces: [],
    worlds: [],
    uses: [],
    types: ir.types.filter((member) => names.has(member.name) && byName.get(member.name) === member),
    ir_version: ir.ir_version,
  };
}

function signatureBytes(signature: bigint): Uint8Array {
  const out = new Uint8Array(8);
  new DataView(out.buffer).setBigUint64(0, BigInt.asUintN(64, signature), true);
  return out;
}

/**
 * The artifact of a query `prepareQuery` made against `schema`: plain JSON
 * that `loadPrepared` (pql-prepared.ts) makes requests from and reads
 * answers with. It holds its own copy of the types it needs, and nothing of
 * the rest of the schema. Throws a `PqlError` for a query that is not one of
 * `schema`.
 */
export function queryArtifact(schema: PqlSchema, query: PqlQuery): PqlArtifact {
  try {
    const anyType = PsszSchema.meta().type<IrAnyType>('AnyType');
    const json = (type: IrAnyType): unknown => JSON.parse(anyType.valueToJson(type, 'ijson'));
    const pruned = prune(schema.ir, [query.responseType, ...query.parameters.map((parameter) => parameter.wire)]);
    return {
      format: PQL_ARTIFACT_FORMAT,
      version: PQL_ARTIFACT_VERSION,
      query: toHex(query.pql),
      signature: toHex(signatureBytes(query.signature)),
      keys: [...query.keys],
      units: [...query.units],
      positions: query.positions.map(({ line, column }) => ({ line, column })),
      parameters: query.parameters.map(({ name, type, wire, required, nullable, hasDefault }) => ({
        name, type, required, nullable, hasDefault, wire: json(wire),
      })),
      responseType: json(query.responseType),
      schema: JSON.parse(new PsszSchema(pruned).toJson('ijson')),
      schemaHash: schema.hash,
    };
  } catch (e) {
    if (e instanceof PqlError) throw e;
    throw new PqlError(`the query cannot be made an artifact: ${describeError(e)}`, { cause: e });
  }
}

/**
 * Prepares `text` against `schema` (`prepareQuery`: a variable `options.bound`
 * has no value for is a parameter) and returns its artifact. Throws a
 * `PqlCompileError` for a text that cannot be prepared.
 */
export function prepareArtifact(schema: PqlSchema, text: string, options?: PqlPrepareOptions): PqlArtifact {
  return queryArtifact(schema, prepareQuery(schema, text, options));
}

// ── TypeScript types ────────────────────────────────────────────────────────

export interface PqlArtifactTypesOptions {
  /** What the types are named after: `<name>Variables` and `<name>Data`. Default `Query`. */
  name?: string;
  /**
   * The TypeScript type of a custom scalar by its Custom id, for those the
   * client reads with a handler (`{ AccountNumber: 'string' }`). A custom
   * type that is not listed has the type of what it wraps, which is what it
   * is without a handler.
   */
  scalars?: { readonly [id: string]: string };
}

const IDENTIFIER = /^[A-Za-z_$][A-Za-z0-9_$]*$/;
const property = (name: string): string => (IDENTIFIER.test(name) ? name : JSON.stringify(name));

/** Whether type text is a union at its top level (`a | b`, not `{ x: a | b }`). */
function isUnion(text: string): boolean {
  let depth = 0;
  for (let i = 0; i < text.length; ++i) {
    const c = text[i];
    if (c === '"') {
      // (An enum name, as a JSON string.)
      for (++i; i < text.length && text[i] !== '"'; ++i) if (text[i] === '\\') ++i;
    } else if (c === '{' || c === '[' || c === '(') ++depth;
    else if (c === '}' || c === ']' || c === ')') --depth;
    else if (c === '|' && depth === 0) return true;
  }
  return false;
}

class TypeWriter {
  constructor(private readonly scalars: { readonly [id: string]: string }, private readonly input: boolean) {}

  /** `text` where an array element or a union member must be one term. */
  private term(text: string): string {
    return isUnion(text) ? `(${text})` : text;
  }

  private integer(bits: number, form: MemberInfo['ijsonInt']): string {
    // As the I-JSON writer has it: 64 bits a string beyond 2^53 - 1, wider
    // always a string. A value given may also be a bigint.
    if (form === 'string') return this.input ? 'string | bigint' : 'string';
    if (form === 'natural' && bits > 64) return this.input ? 'string | bigint' : 'string';
    if (form === 'natural' && bits === 64) return this.input ? 'number | string | bigint' : 'number | string';
    return this.input && bits >= 64 ? 'number | bigint' : 'number';
  }

  private members(members: MemberInfo[], indent: string, depth: number): string {
    if (members.length === 0) return '{}';
    const inner = `${indent}  `;
    const lines = members.map((member) => {
      const type = this.type(member.text, inner, depth + 1, member.ijsonInt);
      // A member that may be null may be left out of a value given.
      const optional = this.input && member.node.kind === 'option';
      return `${inner}${property(member.name)}${optional ? '?' : ''}: ${type};\n`;
    });
    return `{\n${lines.join('')}${indent}}`;
  }

  /** The type of the JSON value of `node` (what `read` gives, or what `request` takes). */
  type(node: Node, indent: string, depth: number, form: MemberInfo['ijsonInt'] = 'natural'): string {
    // (A wire type that refers to itself has no finite type text.)
    if (depth > 48) return 'unknown';
    switch (node.kind) {
      case 'int':
        if (node.time?.point) return 'string';
        if (node.enumerators)
          return node.enumerators.length === 0 ? 'number' : node.enumerators.map((member) => JSON.stringify(member.name)).join(' | ');
        return this.integer(node.bits, form);
      case 'char':
        return 'number';
      case 'float':
        return 'number';
      case 'bool':
        return 'boolean';
      case 'string':
        return node.json ? 'unknown' : 'string';
      case 'hex':
        return 'string';
      case 'bitvector':
      case 'bitlist':
        // (Bit types have no JSON form.)
        return 'never';
      case 'option':
        return `${this.term(this.type(node.textChild, indent, depth + 1, form))} | null`;
      case 'list':
      case 'array': {
        if (node.assoc === 'map') {
          const key = this.type(node.keyRef, indent, depth + 1);
          const value = this.type(node.valueRef, indent, depth + 1);
          // An object when the key is text, else the entries.
          return `{ [key: string]: ${value} } | [${key}, ${value}][]`;
        }
        return `${this.term(this.type(node.textChild, indent, depth + 1, form))}[]`;
      }
      case 'nested':
        return this.type(node.textChild, indent, depth + 1);
      case 'tuple':
        return `[${node.members.map((member) => this.type(member.text, indent, depth + 1)).join(', ')}]`;
      case 'record':
        if (node.tuple === 'positional')
          return `[${node.members.map((member) => this.type(member.text, indent, depth + 1, member.ijsonInt)).join(', ')}]`;
        return this.members(node.members, indent, depth);
      case 'variant': {
        if (node.members.length === 0) return 'never';
        const seen = new Set<string>();
        const alternatives: string[] = [];
        for (const member of node.members) {
          const inner = this.type(member.text, indent, depth + 1);
          const text = node.untagged ? this.term(inner) : `{ ${property(member.name)}: ${inner} }`;
          if (!seen.has(text)) alternatives.push(text);
          seen.add(text);
        }
        return alternatives.join(' | ');
      }
      case 'custom': {
        if (!node.boxed && Object.prototype.hasOwnProperty.call(this.scalars, node.id)) return this.scalars[node.id];
        return this.type(node.inner!, indent, depth + 1, form);
      }
    }
  }
}

/**
 * TypeScript declarations for a prepared query, as the text of a `.d.ts`
 * (or `.ts`) file: `<name>Variables`, what `PqlPrepared.request` takes, and
 * `<name>Data`, the `data` `PqlPrepared.read` gives.
 *
 * The types are those of the JSON values: a nullable position is `| null`,
 * a list an array, an enum its names, an integer of 64 bits `number | string`
 * (I-JSON writes one beyond 2^53 - 1 as a string; a value given may also be
 * a `bigint`), a wider one `string`. A variable that need not be given (it
 * was not declared non-null, or has a default) is optional. A custom scalar
 * has the type of what it wraps unless `options.scalars` names another.
 * Throws a `PqlArtifactError` for an artifact that is not one.
 */
export function artifactTypes(artifact: PqlArtifact, options?: PqlArtifactTypesOptions): string {
  const name = options?.name ?? 'Query';
  if (!IDENTIFIER.test(name)) throw new PqlArtifactError(`pql artifact: "${name}" is not a name for a type`);
  try {
    if (typeof artifact !== 'object' || artifact === null || artifact.format !== PQL_ARTIFACT_FORMAT || !Array.isArray(artifact.parameters))
      throw new PqlArtifactError('pql artifact: not a prepared pql query');
    const schemaText = JSON.stringify(artifact.schema);
    if (typeof schemaText !== 'string') throw new PqlArtifactError('pql artifact: no schema');
    const pssz = PsszSchema.fromJson(schemaText, 'ijson');
    const anyType = PsszSchema.meta().type<IrAnyType>('AnyType');
    const node = (json: unknown): Node => {
      const text = JSON.stringify(json);
      if (typeof text !== 'string') throw new PqlArtifactError('pql artifact: a type is missing');
      return pssz.type(anyType.jsonToValue(text, 'ijson')).internals.ref;
    };
    const scalars = options?.scalars ?? {};
    const given = new TypeWriter(scalars, true);
    const read = new TypeWriter(scalars, false);
    const out: string[] = ['// Generated from a prepared pql query (pql-prepare). Do not edit.\n\n'];
    out.push(`/** The variables of the query: what \`request\` takes. */\n`);
    if (artifact.parameters.length === 0) out.push(`export type ${name}Variables = Record<string, never>;\n\n`);
    else {
      out.push(`export interface ${name}Variables {\n`);
      for (const parameter of artifact.parameters) {
        if (typeof parameter?.name !== 'string') throw new PqlArtifactError('pql artifact: a parameter has no name');
        const optional = !parameter.required || parameter.hasDefault;
        let type = given.type(node(parameter.wire), '  ', 0);
        if (parameter.nullable) type += ' | null';
        const declared = `${String(parameter.type)}${parameter.required ? '!' : ''}`.replace(/\*\//g, '* /');
        out.push(`  /** \`$${parameter.name}: ${declared}\`${parameter.hasDefault ? ' (has a default)' : ''} */\n`);
        out.push(`  ${property(parameter.name)}${optional ? '?' : ''}: ${type};\n`);
      }
      out.push('}\n\n');
    }
    out.push(`/** The data of the answer: what \`read\` gives as \`data\`. */\n`);
    const data = read.type(node(artifact.responseType), '', 0);
    out.push(data.startsWith('{') && !isUnion(data) ? `export interface ${name}Data ${data}\n` : `export type ${name}Data = ${data};\n`);
    return out.join('');
  } catch (e) {
    if (e instanceof PqlArtifactError) throw e;
    throw new PqlArtifactError(`pql artifact: ${describeError(e)}`, { cause: e });
  }
}
