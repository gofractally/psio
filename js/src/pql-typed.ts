// pql-typed.ts — the build-time half of the typed run time (pql-runtime.ts):
// from a prepared query's artifact,
//
//   typedPlan       the plan pql-runtime.ts reads and writes by: every type the
//                   query selects and takes, its widths and sizes decided here
//   typedArtifact   the query's bytes, its signature and that plan as ONE
//                   binary value (a `.pql` file)
//   typedTypes      the TypeScript types of the variables and of the data, as
//                   `PqlTypedQuery.request` takes and `read` gives them
//   typedModule     a module with those types and the query, ready to import
//
// (docs/pql.md, section 12.) This module has the PSSZ codec and is for a build
// script or tools/pql-prepare.mjs; what it writes needs pql-runtime.ts only.
//
// The types are written from the plan the reader follows, node for node: what
// the generator says a position is and what the reader builds there come from
// one description (src/test/pql-typed.test.ts and pql-typed-types.test.ts hold
// the two to each other).

import { PsszSchema, type IrAnyType } from './pssz.js';
import { boundCount, type Codec, type LengthBound, type Node } from './pssz-core.js';
import { describeError } from './pql-wire.js';
import { PqlArtifactError } from './pql-errors.js';
import { PQL_TYPED_MAGIC, PqlTypedQuery, type PqlPlan, type PqlPlanNode } from './pql-runtime.js';
import { PQL_ARTIFACT_FORMAT, type PqlArtifact, type PqlArtifactDescription } from './pql-prepared.js';
import { IDENTIFIER, isUnion, jsdoc, prepareArtifact, property, saidOf } from './pql-artifact.js';
import type { PqlPrepareOptions, PqlSchema } from './pql.js';

function unsupported(what: string): never {
  throw new PqlArtifactError(`pql artifact: the typed reader has no value for ${what}`);
}

// ── The plan ────────────────────────────────────────────────────────────────

/** Where a type is: what its widths and bounds depend on beside the type itself. */
interface Position {
  /** The position cap (docs/pssz-spec.md 3.6). */
  cap: bigint | null;
  /** The count the member that holds it gives a list (its offset width). */
  count: bigint | null;
  /** The length bound of the member that holds it. */
  bound: LengthBound | null;
}

const ROOT: Position = { cap: null, count: null, bound: null };

class Planner {
  readonly nodes: PqlPlanNode[] = [];
  private readonly made = new Map<Node, Map<string, number>>();
  private readonly leaves = new Map<string, number>();

  private leaf(node: PqlPlanNode): number {
    const key = JSON.stringify(node);
    let at = this.leaves.get(key);
    if (at === undefined) {
      at = this.nodes.push(node) - 1;
      this.leaves.set(key, at);
    }
    return at;
  }

  // The bounds of a string, of bytes or of a list: its container's, and the member's.
  private lengths(container: Node | null, bound: LengthBound | null): { lo?: number; hi?: number } {
    let lo = 0n;
    let hi: bigint | null = null;
    const most = (n: bigint) => {
      if (hi === null || n < hi) hi = n;
    };
    if (container?.kind === 'array') {
      lo = container.count;
      most(container.count);
    } else if (container?.bounded) most(container.count);
    if (bound) {
      if (bound.exact !== null) {
        if (bound.exact > lo) lo = bound.exact;
        most(bound.exact);
      }
      if (bound.min !== null && bound.min > lo) lo = bound.min;
      if (bound.max !== null) most(bound.max);
    }
    const out: { lo?: number; hi?: number } = {};
    const limit = BigInt(Number.MAX_SAFE_INTEGER);
    if (lo > 0n) out.lo = Number(lo > limit ? limit : lo);
    if (hi !== null && (hi as bigint) <= limit) out.hi = Number(hi);
    return out;
  }

  /** The plan node of `ref` (a type as written) at `at`. */
  of(codec: Codec, ref: Node, at: Position, depth = 0): number {
    if (depth > 256) unsupported('a type nested this deeply');
    if (ref.kind === 'custom') {
      const inner = this.of(codec, ref.inner!, at, depth + 1);
      // A box adds nothing; a scalar of the service's own can be given a reader.
      return ref.boxed || ref.id === '' ? inner : this.leaf({ k: 'c', i: ref.id, t: inner });
    }
    const node = ref;
    const key = `${at.cap}|${at.count}|${at.bound ? `${at.bound.exact},${at.bound.min},${at.bound.max}` : ''}|${codec === codec.auto ? '' : 'x'}`;
    let made = this.made.get(node);
    if (!made) this.made.set(node, (made = new Map()));
    const found = made.get(key);
    if (found !== undefined) return found;
    // (A composite has its place before its members are planned: a type may hold itself.)
    const reserve = (): number => {
      const index = this.nodes.push({ k: 'b' }) - 1;
      made!.set(key, index);
      return index;
    };
    const settle = (index: number, value: PqlPlanNode): number => {
      this.nodes[index] = value;
      return index;
    };
    const done = (index: number): number => {
      made!.set(key, index);
      return index;
    };
    switch (node.kind) {
      case 'int': {
        if (![1, 2, 4, 8, 16, 32].includes(node.size) || node.bits !== node.size * 8) unsupported(`an integer of ${node.bits} bits`);
        const out: Extract<PqlPlanNode, { k: 'i' }> = { k: 'i', s: node.size };
        if (node.signed) out.g = 1;
        if (node.enumerators) {
          out.e = node.enumerators.map(({ name, value }) => {
            // (The IR holds a value sign-extended to 64 bits.)
            const own = node.signed ? BigInt.asIntN(node.size * 8, value) : BigInt.asUintN(node.size * 8, value);
            return [node.size <= 4 ? Number(own) : String(own), name];
          });
        }
        return done(this.leaf(out));
      }
      case 'char':
        return done(this.leaf({ k: 'i', s: 1 }));
      case 'float':
        if (node.size !== 4 && node.size !== 8) unsupported(`a float of ${node.size} bytes`);
        return done(this.leaf({ k: 'f', s: node.size }));
      case 'bool':
        return done(this.leaf({ k: 'b' }));
      case 'string':
        // (A `json` value is the text of it.)
        return done(this.leaf({ k: node.raw ? 'y' : 's', ...this.lengths(node.child, at.bound) }));
      case 'hex':
        return done(this.leaf({ k: 'y', ...this.lengths(node.child, at.bound) }));
      case 'bitvector':
      case 'bitlist':
        return unsupported('a bit list');
      case 'option': {
        const index = reserve();
        const out: Extract<PqlPlanNode, { k: 'o' }> = { k: 'o', t: this.of(codec, node.textChild, at, depth + 1) };
        if (codec.canBeEmpty(node.child)) out.z = 1;
        return settle(index, out);
      }
      case 'list':
      case 'array': {
        // (Its entries would be a list; their order is the codec's to check, and this reader has none.)
        if (node.assoc) unsupported('a map or a set');
        const element = node.child;
        // Unsigned bytes: a Uint8Array, not a list of numbers.
        if (element.kind === 'int' && element.bits === 8 && !element.signed && !element.enumerators && !element.time)
          return done(this.leaf({ k: 'y', ...this.lengths(node, at.bound) }));
        const index = reserve();
        const info = codec.layout(element);
        if (info.fixed && info.size === 0) unsupported('a list of elements without bytes');
        const out: Extract<PqlPlanNode, { k: 'l' }> = {
          k: 'l', t: this.of(codec, node.textChild, { cap: at.cap, count: null, bound: null }, depth + 1),
          w: codec.widthOf(node, at.cap, at.count), f: info.fixed ? info.size : -1,
        };
        if (node.exact) {
          if (!Number.isSafeInteger(node.countNum)) unsupported('an array that long');
          out.x = node.countNum;
        } else Object.assign(out, this.lengths(node, at.bound));
        return settle(index, out);
      }
      case 'tuple':
      case 'record': {
        const index = reserve();
        const record = node.kind === 'record';
        const w = codec.widthOf(node, record ? null : at.cap);
        const layouts = codec.fieldLayouts(node, w);
        const beneath = codec.capBeneath(node, at.cap);
        const out: Extract<PqlPlanNode, { k: 'r' }> = { k: 'r', w, m: [] };
        if (!record || !node.stable) out.h = 1;
        if (record && node.cap !== null) {
          if (node.cap > BigInt(Number.MAX_SAFE_INTEGER)) unsupported('a record with that cap');
          out.c = Number(node.cap);
        }
        if (!record || node.tuple === 'positional') out.a = 1;
        node.members.forEach((member, i) => {
          const type = this.of(codec, member.text, { cap: beneath, count: boundCount(member.bound), bound: member.bound }, depth + 1);
          out.m.push([member.name, type, layouts[i].variable ? -1 : layouts[i].fixedSize, layouts[i].optional ? 1 : 0]);
        });
        return settle(index, out);
      }
      case 'variant': {
        const index = reserve();
        const out: Extract<PqlPlanNode, { k: 'v' }> = { k: 'v', m: [] };
        if (node.untagged) out.u = 1;
        for (const member of node.members) out.m.push([member.name, this.of(codec, member.text, { cap: at.cap, count: null, bound: null }, depth + 1)]);
        return settle(index, out);
      }
      case 'nested': {
        // (A bound on the member that holds it counts the bytes of the inner value.)
        if (codec.isOpaque(node)) return done(this.leaf({ k: 'y', ...this.lengths(null, at.bound) }));
        const index = reserve();
        // The inner value is a root of its own, always in the automatic profile.
        return settle(index, { k: 'n', t: this.of(codec.auto, node.textChild, ROOT, depth + 1), ...this.lengths(null, at.bound) });
      }
      default:
        return unsupported('this type');
    }
  }
}

function fromHex(hex: unknown, what: string): Uint8Array {
  if (typeof hex !== 'string' || hex.length % 2 !== 0 || !/^[0-9a-fA-F]*$/.test(hex)) throw new PqlArtifactError(`pql artifact: ${what} is not hex`);
  const out = new Uint8Array(hex.length / 2);
  for (let i = 0; i < out.length; ++i) out[i] = parseInt(hex.slice(2 * i, 2 * i + 2), 16);
  return out;
}

function guarded<T>(run: () => T): T {
  try {
    return run();
  } catch (e) {
    if (e instanceof PqlArtifactError) throw e;
    throw new PqlArtifactError(`pql artifact: ${describeError(e)}`, { cause: e });
  }
}

/**
 * The plan of a prepared query: what pql-runtime.ts needs beside the query's
 * bytes. Throws a `PqlArtifactError` for an artifact that is not one, or for
 * a type the typed reader has no value for (a bit list).
 */
export function typedPlan(artifact: PqlArtifact): PqlPlan {
  return guarded(() => {
    if (typeof artifact !== 'object' || artifact === null || artifact.format !== PQL_ARTIFACT_FORMAT || !Array.isArray(artifact.parameters))
      throw new PqlArtifactError('pql artifact: not a prepared pql query');
    const schemaText = JSON.stringify(artifact.schema);
    if (typeof schemaText !== 'string') throw new PqlArtifactError('pql artifact: no schema');
    const pssz = PsszSchema.fromJson(schemaText, 'ijson');
    const anyType = PsszSchema.meta().type<IrAnyType>('AnyType');
    const internals = (json: unknown) => {
      const text = JSON.stringify(json);
      if (typeof text !== 'string') throw new PqlArtifactError('pql artifact: a type is missing');
      return pssz.type(anyType.jsonToValue(text, 'ijson')).internals;
    };
    const planner = new Planner();
    const data = internals(artifact.responseType);
    const d = planner.of(data.codec, data.ref, ROOT);
    const v = artifact.parameters.map((parameter): [string, number, number, number] => {
      const { codec, ref } = internals(parameter.wire);
      const layout = codec.layout(codec.wireOf(ref).node);
      return [
        parameter.name, (parameter.required ? 1 : 0) | (parameter.nullable ? 2 : 0) | (parameter.hasDefault ? 4 : 0),
        planner.of(codec, ref, ROOT), layout.fixed ? layout.size : -1,
      ];
    });
    return {
      k: [...artifact.keys], u: [...artifact.units], p: artifact.positions.flatMap(({ line, column }) => [line, column]),
      v, n: planner.nodes, d, h: artifact.schemaHash,
    };
  });
}

/**
 * A prepared query as one binary value, which `pqlQuery` (pql-runtime.ts)
 * takes as it is: what a `.pql` file holds.
 *
 *   'p' 'q' 'l' 'a', 1                   what it is, and its version
 *   query length: u32, the query         the bytes a service executes (docs/pql.md 1)
 *   signature: u64
 *   plan length: u32, the plan           `PqlPlan`, as UTF-8 JSON
 *
 * (All integers little-endian.) The plan is the one part that is text: it is
 * read once, when the query is loaded, and holds no schema: only the widths,
 * sizes and names of what this query selects and takes.
 */
export function typedArtifact(artifact: PqlArtifact): Uint8Array {
  return guarded(() => {
    const plan = new TextEncoder().encode(JSON.stringify(typedPlan(artifact)));
    const pql = fromHex(artifact.query, 'the query');
    const signature = fromHex(artifact.signature, 'the signature');
    if (signature.length !== 8) throw new PqlArtifactError('pql artifact: the signature is not 8 bytes');
    const out = new Uint8Array(21 + pql.length + plan.length);
    const view = new DataView(out.buffer);
    out.set(PQL_TYPED_MAGIC);
    view.setUint32(5, pql.length, true);
    out.set(pql, 9);
    out.set(signature, 9 + pql.length);
    view.setUint32(17 + pql.length, plan.length, true);
    out.set(plan, 21 + pql.length);
    // (What was written is what the run time reads.)
    new PqlTypedQuery(out);
    return out;
  });
}

// ── TypeScript types ────────────────────────────────────────────────────────

export interface PqlTypedTypesOptions {
  /** What the types are named after: `<name>Variables` and `<name>Data`. Default `Query`. */
  name?: string;
  /**
   * The TypeScript type of a scalar of the service's own, by its Custom id,
   * for those the page reads with a `PqlScalar` (`{ AccountNumber: 'string' }`).
   * One that is not listed has the type of what it is on the wire.
   */
  scalars?: { readonly [id: string]: string };
}

export interface PqlTypedModuleOptions extends PqlTypedTypesOptions {
  /** What the module imports the run time from. Default `psio/pql-runtime`. */
  runtime?: string;
  /** The text the query was prepared from: written as a comment. */
  text?: string;
}

type Descriptions = { readonly [key: string]: PqlArtifactDescription } | undefined;

class TypedWriter {
  constructor(
    private readonly nodes: readonly PqlPlanNode[],
    private readonly scalars: { readonly [id: string]: string },
    /** The type of a value given (a variable), not of one read. */
    private readonly input: boolean,
  ) {}

  private term(text: string): string {
    return isUnion(text) ? `(${text})` : text;
  }

  /** The type of the value the reader gives for node `t` (or the writer takes). */
  type(t: number, indent: string, depth: number, said?: Descriptions, typename?: string): string {
    // (A type that holds itself has no finite text.)
    if (depth > 48) return 'unknown';
    const node = this.nodes[t];
    switch (node.k) {
      case 'i': {
        // What the reader builds: a number through 32 bits, a bigint above.
        // A variable may also be given as a number, which is then checked
        // to be an integer a number holds exactly.
        const plain = node.s <= 4 ? 'number' : this.input ? 'bigint | number' : 'bigint';
        // An enum is the name of its value; a value the schema does not name is the number.
        return node.e && node.e.length > 0 ? `${node.e.map(([, name]) => JSON.stringify(name)).join(' | ')} | ${plain}` : plain;
      }
      case 'f':
        return 'number';
      case 'b':
        return 'boolean';
      case 's':
        return 'string';
      case 'y':
        return 'Uint8Array';
      case 'o': {
        // (An optional of an optional is null when either is absent.)
        let inner = node.t;
        for (let next = this.nodes[inner]; next.k === 'o'; next = this.nodes[inner]) inner = next.t;
        return `${this.term(this.type(inner, indent, depth + 1, said))} | null`;
      }
      case 'l':
        return `${this.term(this.type(node.t, indent, depth + 1, said))}[]`;
      case 'r': {
        if (node.a) return `[${node.m.map(([, type]) => this.type(type, indent, depth + 1)).join(', ')}]`;
        if (node.m.length === 0) return '{}';
        const inner = `${indent}  `;
        const lines = node.m.map(([name, type, , optional]) => {
          const described = saidOf(said, name);
          const comment = jsdoc(inner, described?.description, described?.deprecated);
          // A member that may be null may be left out of a value given.
          // Under a union, `__typename` is the name of the member type this is: what tells the alternatives apart.
          const text = name === '__typename' && typename !== undefined && this.nodes[type].k === 's' ? JSON.stringify(typename) : this.type(type, inner, depth + 1, described?.fields);
          return `${comment}${inner}${property(name)}${this.input && optional ? '?' : ''}: ${text};\n`;
        });
        return `{\n${lines.join('')}${indent}}`;
      }
      case 'v': {
        if (node.m.length === 0) return 'never';
        const seen = new Set<string>();
        for (const [name, type] of node.m) {
          // (A union of the schema: each alternative is the selection on one member type.)
          const inner = this.type(type, indent, depth + 1, node.u ? said : undefined, node.u ? name : undefined);
          seen.add(node.u ? this.term(inner) : `{ type: ${JSON.stringify(name)}; value: ${inner} }`);
        }
        return [...seen].join(' | ');
      }
      case 'c':
        if (Object.prototype.hasOwnProperty.call(this.scalars, node.i)) return this.scalars[node.i];
        return this.type(node.t, indent, depth, said);
      case 'n':
        return this.type(node.t, indent, depth + 1, said);
    }
  }
}

function declarations(artifact: PqlArtifact, plan: PqlPlan, name: string, scalars: { readonly [id: string]: string }): string {
  const given = new TypedWriter(plan.n, scalars, true);
  const read = new TypedWriter(plan.n, scalars, false);
  const out: string[] = [`/** The variables of the query: what \`request\` takes. */\n`];
  if (plan.v.length === 0) out.push(`export type ${name}Variables = Record<string, never>;\n\n`);
  else {
    out.push(`export interface ${name}Variables {\n`);
    plan.v.forEach(([parameter, flags, type], index) => {
      const from = artifact.parameters[index];
      let text = given.type(type, '  ', 0);
      if (flags & 2) text += ' | null';
      const declared = `${String(from.type)}${flags & 1 ? '!' : ''}`.replace(/\*\//g, '* /');
      const signature = `\`$${parameter}: ${declared}\`${flags & 4 ? ' (has a default)' : ''}`;
      out.push(jsdoc('  ', typeof from.description === 'string' ? from.description : undefined, undefined, signature));
      out.push(`  ${property(parameter)}${(flags & 5) === 1 ? '' : '?'}: ${text};\n`);
    });
    out.push('}\n\n');
  }
  out.push(`/** The data of the answer: what \`read\` gives as \`data\`. */\n`);
  const data = read.type(plan.d, '', 0, artifact.descriptions);
  out.push(data.startsWith('{') && !isUnion(data) ? `export interface ${name}Data ${data}\n` : `export type ${name}Data = ${data};\n`);
  return out.join('');
}

function typeName(options: PqlTypedTypesOptions | undefined): string {
  const name = options?.name ?? 'Query';
  if (!IDENTIFIER.test(name)) throw new PqlArtifactError(`pql artifact: "${name}" is not a name for a type`);
  return name;
}

/**
 * TypeScript declarations for a prepared query read with pql-runtime.ts, as
 * the text of a `.d.ts` (or `.ts`) file: `<name>Variables`, what
 * `PqlTypedQuery.request` takes, and `<name>Data`, the `data`
 * `PqlTypedQuery.read` gives.
 *
 * The types are those of the values the reader builds: an integer of 32 bits
 * or fewer is `number`, one of 64 bits or more `bigint` (a cursor has the
 * type of its scalar), bytes `Uint8Array`, a nullable position `| null`, a
 * list an array, an enum the union of its names (`| number`: a value the
 * schema does not name is its number), a union the union of what is
 * selected on each member type (`__typename` there is that member's name). A variable that need not be given is
 * optional; a 64-bit variable may be given as a `number` too.
 *
 * Each member of `<name>Data` that is the answer of a described field has
 * that description as its JSDoc comment (`@deprecated` with its reason), and
 * each variable the description of the argument it is given to, when the
 * artifact was prepared against a schema with descriptions (`describeSchema`).
 * Throws a `PqlArtifactError`.
 */
export function typedTypes(artifact: PqlArtifact, options?: PqlTypedTypesOptions): string {
  return guarded(() => {
    const name = typeName(options);
    return `// Generated from a prepared pql query (pql-prepare). Do not edit.\n\n${declarations(artifact, typedPlan(artifact), name, options?.scalars ?? {})}`;
  });
}

function base64(bytes: Uint8Array): string {
  let raw = '';
  for (let i = 0; i < bytes.length; i += 0x2000) raw += String.fromCharCode(...bytes.subarray(i, i + 0x2000));
  return btoa(raw);
}

/**
 * A TypeScript module for a prepared query: its types (`typedTypes`), the
 * artifact as a constant (`<name>Artifact`: base64, turned into bytes once,
 * when the query is loaded) and the query itself (`<name>Query`, a
 * `PqlTypedQuery<<Name>Variables, <Name>Data>`), where `<name>` is `name`
 * with its first letter in lower case. The module imports `options.runtime`
 * (`psio/pql-runtime`) and nothing else. Throws a `PqlArtifactError`.
 */
export function typedModule(artifact: PqlArtifact, options?: PqlTypedModuleOptions): string {
  return guarded(() => {
    const name = typeName(options);
    const lower = `${name[0].toLowerCase()}${name.slice(1)}`;
    const runtime = options?.runtime ?? 'psio/pql-runtime';
    const plan = typedPlan(artifact);
    const said = typeof options?.text === 'string' ? ['The query, prepared:', '', ...options.text.trim().split(/\r\n|\r|\n/).map((line) => `    ${line}`)].join('\n') : 'The query, prepared.';
    return [
      '// Generated from a prepared pql query (pql-prepare). Do not edit.\n\n',
      `import { pqlQuery, type PqlTypedQuery } from ${JSON.stringify(runtime)};\n\n`,
      declarations(artifact, plan, name, options?.scalars ?? {}),
      '\n',
      `/** The prepared query as \`pqlQuery\` takes it (for a page that reads scalars of its own: \`pqlQuery(${lower}Artifact, { scalars })\`). */\n`,
      `export const ${lower}Artifact =\n  ${JSON.stringify(base64(typedArtifact(artifact)))};\n\n`,
      jsdoc('', said),
      `export const ${lower}Query: PqlTypedQuery<${name}Variables, ${name}Data> = /* @__PURE__ */ pqlQuery(${lower}Artifact);\n`,
    ].join('');
  });
}

/** What preparing a query for the typed run time makes. */
export interface PqlTypedPrepared {
  /** The JSON artifact (`loadPrepared`, and what the rest is made from). */
  artifact: PqlArtifact;
  /** `typedArtifact`: the bytes of a `.pql` file. */
  binary: Uint8Array;
  /** `typedModule`: the text of a `.ts` file. */
  module: string;
  /** `typedTypes`: the text of a `.d.ts` file. */
  types: string;
}

/**
 * Prepares `text` against `schema` for the typed run time: the function
 * behind `pql-prepare --module / --binary`. Throws a `PqlCompileError` for a
 * text that cannot be prepared, a `PqlArtifactError` for a type the typed
 * reader has no value for.
 */
export function prepareTyped(schema: PqlSchema, text: string, options?: PqlPrepareOptions & PqlTypedModuleOptions): PqlTypedPrepared {
  const artifact = prepareArtifact(schema, text, options);
  const typed = { text, ...options };
  return { artifact, binary: typedArtifact(artifact), module: typedModule(artifact, typed), types: typedTypes(artifact, typed) };
}
