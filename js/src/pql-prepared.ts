// pql-prepared.ts — a query prepared ahead of time: requests from values, and
// answers read, with no GraphQL parser and no compiler.
//
//   // when the client is built (tools/pql-prepare.mjs, or `prepareArtifact`):
//   //   holdings.json   the artifact
//   //   holdings.d.ts   HoldingsVariables, HoldingsData
//
//   import artifact from './holdings.json' with { type: 'json' };
//   const holdings = loadPrepared<HoldingsVariables, HoldingsData>(artifact);
//   const answer = await send(holdings.request({ user: 'alice', first: 10 }));
//   const { data, errors } = holdings.read(answer);
//
// An artifact (`PqlArtifact`) is plain JSON: the query bytes and signature, the
// response keys, the parameters with their wire types, the type of the answer,
// and the named types of the schema those refer to (docs/pql.md, section 6).
// It is made by `prepareArtifact` (pql-artifact.ts), which needs the compiler;
// this module does not. It imports the PSSZ codec and pql-wire.ts only, and
// must stay so: a bundler then leaves graphql-parser.ts and pql.ts out of a
// client that only ships prepared queries (src/test/pql-prepared.test.ts
// checks the import graph).
//
// An artifact may come from anywhere: `loadPrepared` checks every member and
// throws a `PqlArtifactError` and nothing else.

import { PsszSchema, type IrAnyType, type PsszCustomHandlers } from './pssz.js';
import { PsszJsonTranscoder } from './pssz-transcode.js';
import {
  PqlAnswerError, PqlError, describeError, heapCodec, packValues, readAnswerFrame, requestBytes,
  type PqlArgCodec, type PqlParameterInfo, type PqlVariables,
} from './pql-wire.js';

export { PqlError, PqlAnswerError, PqlRequestError, type PqlVariables } from './pql-wire.js';

/** What `PqlArtifact.format` is. */
export const PQL_ARTIFACT_FORMAT = 'pql-prepared';
/** The `PqlArtifact.version` this module reads and `prepareArtifact` writes. */
export const PQL_ARTIFACT_VERSION = 1;

/** One parameter of a prepared query, in an artifact. */
export interface PqlArtifactParameter extends PqlParameterInfo {
  /** The GraphQL type of the arguments it is given to, without the outer `!` (`Int`, `[String!]`). */
  type: string;
  /** The wire type of its value: a Schema IR `AnyType` as I-JSON, over `PqlArtifact.schema`. */
  wire: unknown;
  /**
   * What the schema says the argument it is given to is, when the schema
   * the query was prepared against had descriptions (`describeSchema`).
   * For the comments of the generated types; nothing reads it at run time.
   */
  description?: string;
}

/**
 * What the schema says about one field a query selects, and about the
 * fields selected under it by response key. For the comments of the
 * generated types (`artifactTypes`); nothing reads it at run time.
 */
export interface PqlArtifactDescription {
  description?: string;
  /** Why the field should no longer be used, when it is deprecated. */
  deprecated?: string;
  fields?: { [key: string]: PqlArtifactDescription };
}

/**
 * A prepared query as plain JSON (`JSON.stringify` / `JSON.parse` keep all of
 * it): what a client needs to make requests and read answers.
 */
export interface PqlArtifact {
  format: typeof PQL_ARTIFACT_FORMAT;
  version: number;
  /** The query bytes (header, units, parameter table, heap), in hex. */
  query: string;
  /** The query's signature as the 8 bytes a request starts with, in hex. */
  signature: string;
  /** The response key of each field unit, in order. */
  keys: string[];
  /** The unit index of each field, in the same order (a field error's path is in unit indices). */
  units: number[];
  /** Where each field is in the text it was prepared from (a field error's `locations`). */
  positions: { line: number; column: number }[];
  /** The parameters, in the order a request gives their values. */
  parameters: PqlArtifactParameter[];
  /** The type of the response data: a Schema IR `AnyType` as I-JSON, over `schema`. */
  responseType: unknown;
  /**
   * The named types `responseType` and the parameters' `wire` refer to, and
   * the ones those refer to: a Schema IR (`psio::Schema`) as I-JSON, holding
   * that part of the service's types and nothing else.
   */
  schema: unknown;
  /** `pqlSchemaHash` of the published schema the query was prepared against. */
  schemaHash: number;
  /**
   * What the schema says about the fields at the root of the query, by
   * response key. There only when the schema the query was prepared against
   * had descriptions and one of them is of a field the query selects: an
   * artifact prepared against a schema that says nothing is what it was.
   */
  descriptions?: { [key: string]: PqlArtifactDescription };
}

/** An artifact that is not one. */
export class PqlArtifactError extends PqlError {
  constructor(message: string, options?: { cause?: unknown }) {
    super(message, options);
    this.name = 'PqlArtifactError';
  }
}

/** A GraphQL response as an object. */
export interface PqlResponse<Data = unknown> {
  /**
   * The data the query selects; `null` when a field that cannot be null
   * failed with nothing nullable above it; absent when the request was not
   * run.
   */
  data?: Data | null;
  /** The fields that failed, or why the request was not run. */
  errors?: { message: string; locations?: { line: number; column: number }[]; path?: (string | number)[] }[];
}

export interface PqlPreparedOptions {
  /** Handlers of the custom scalars: their text form (`PsszCustomHandler`). */
  handlers?: PsszCustomHandlers;
}

function bad(what: string, cause?: unknown): never {
  throw new PqlArtifactError(`pql artifact: ${what}`, cause === undefined ? undefined : { cause });
}

function hexBytes(hex: unknown, what: string): Uint8Array {
  if (typeof hex !== 'string' || hex.length % 2 !== 0 || !/^[0-9a-fA-F]*$/.test(hex))
    bad(`${what} is not hex`);
  const out = new Uint8Array(hex.length / 2);
  for (let i = 0; i < out.length; ++i) out[i] = parseInt(hex.slice(2 * i, 2 * i + 2), 16);
  return out;
}

interface Parts {
  pql: Uint8Array;
  signature: bigint;
  keys: string[];
  units: number[];
  positions: { line: number; column: number }[];
  parameters: (PqlParameterInfo & { type: string; wire: IrAnyType })[];
  schemaHash: number;
  codecs: PqlArgCodec[];
  pssz: PsszSchema;
  responseType: IrAnyType;
}

// Every member of an artifact, checked.
function partsOf(artifact: PqlArtifact, options: PqlPreparedOptions | undefined): Parts {
  const a = artifact as unknown as Record<string, unknown>;
  if (typeof a !== 'object' || a === null || Array.isArray(a)) bad('not an object');
  if (a.format !== PQL_ARTIFACT_FORMAT) bad('not a prepared pql query');
  if (a.version !== PQL_ARTIFACT_VERSION) bad(`version ${String(a.version)} is not version ${PQL_ARTIFACT_VERSION}`);

  const pql = hexBytes(a.query, 'the query');
  const signature = hexBytes(a.signature, 'the signature');
  if (signature.length !== 8) bad('the signature is not 8 bytes');
  if (pql.length < 8 || pql[0] !== 0x70 || pql[1] !== 1 || pql[2] > 1) bad('the query is not a pql query');
  const unitCount = pql[4] | (pql[5] << 8);
  if (pql.length !== 8 + 2 * unitCount + 4 * pql[3] + (pql[6] | (pql[7] << 8))) bad("the query's size does not match its header");

  const count = (x: unknown): x is number => typeof x === 'number' && Number.isInteger(x) && x >= 0 && x <= 0xffff_ffff;
  const { keys, units, positions, parameters, schemaHash } = a;
  if (!Array.isArray(keys) || !keys.every((key) => typeof key === 'string')) bad('the keys are not strings');
  if (!Array.isArray(units) || units.length !== keys.length || !units.every((unit) => count(unit) && unit < unitCount))
    bad('the units are not one unit index per key');
  if (
    !Array.isArray(positions) || positions.length !== keys.length ||
    !positions.every((pos) => typeof pos === 'object' && pos !== null && count(pos.line) && count(pos.column))
  )
    bad('the positions are not one per key');
  if (!count(schemaHash)) bad('the schema hash is not a 32-bit number');

  let pssz: PsszSchema;
  try {
    const text = JSON.stringify(a.schema);
    if (typeof text !== 'string') throw new Error('not a schema');
    pssz = PsszSchema.fromJson(text, 'ijson', { handlers: options?.handlers });
  } catch (e) {
    bad(`the schema: ${describeError(e)}`, e);
  }
  const anyType = PsszSchema.meta().type<IrAnyType>('AnyType');
  const wireOf = (json: unknown, what: string): IrAnyType => {
    try {
      const text = JSON.stringify(json);
      if (typeof text !== 'string') throw new Error('not a type');
      return anyType.jsonToValue(text, 'ijson');
    } catch (e) {
      bad(`${what}: ${describeError(e)}`, e);
    }
  };

  if (!Array.isArray(parameters) || parameters.length !== pql[3]) bad('the parameters are not one per parameter of the query');
  const names = new Set<string>();
  const codecs: PqlArgCodec[] = [];
  const read = (parameters as unknown[]).map((given) => {
    if (typeof given !== 'object' || given === null) bad('a parameter is not an object');
    const { name, type, required, nullable, hasDefault, wire: wireJson } = given as Record<string, unknown>;
    if (typeof name !== 'string' || typeof type !== 'string') bad('a parameter has no name or no type');
    if (typeof required !== 'boolean' || typeof nullable !== 'boolean' || typeof hasDefault !== 'boolean')
      bad(`parameter "${name}": required, nullable and hasDefault are booleans`);
    if (names.has(name)) bad(`two parameters are named "${name}"`);
    names.add(name);
    const wire = wireOf(wireJson, `the type of parameter "${name}"`);
    try {
      codecs.push(heapCodec(pssz.type(wire)));
    } catch (e) {
      bad(`the type of parameter "${name}": ${describeError(e)}`, e);
    }
    return { name, type, wire, required, nullable, hasDefault };
  });
  return {
    pql,
    signature: new DataView(signature.buffer).getBigUint64(0, true),
    keys: keys as string[],
    units: units as number[],
    positions: (positions as { line: number; column: number }[]).map(({ line, column }) => ({ line, column })),
    parameters: read,
    schemaHash: schemaHash as number,
    codecs,
    pssz,
    responseType: wireOf(a.responseType, 'the response type'),
  };
}

/**
 * A prepared query, from its artifact. `Variables` and `Data` are the types
 * `prepareArtifact` / `pql-prepare.mjs` generated for it (they are not
 * checked against the artifact).
 */
export class PqlPrepared<Variables extends object = { readonly [name: string]: unknown }, Data = unknown> {
  /** The bytes a service executes. */
  readonly pql: Uint8Array;
  /** What the query expects of the fields it uses. */
  readonly signature: bigint;
  /** The response key of each field unit, in order. */
  readonly keys: readonly string[];
  /** The unit index of each field, in the same order. */
  readonly units: readonly number[];
  /** Where each field is in the text the query was prepared from. */
  readonly positions: readonly { line: number; column: number }[];
  /** The parameters, in the order a request gives their values. */
  readonly parameters: readonly (PqlParameterInfo & { type: string; wire: IrAnyType })[];
  /** `pqlSchemaHash` of the published schema the query was prepared against. */
  readonly schemaHash: number;

  private readonly codecs: PqlArgCodec[];
  private readonly pssz: PsszSchema;
  private readonly responseType: IrAnyType;
  private readonly readers: { ijson?: PsszJsonTranscoder; json?: PsszJsonTranscoder } = {};
  private readonly bare: Uint8Array;

  /** Throws a `PqlArtifactError` for anything that is not an artifact this version reads. */
  constructor(artifact: PqlArtifact, options?: PqlPreparedOptions) {
    let parts: Parts;
    try {
      parts = partsOf(artifact, options);
    } catch (e) {
      if (e instanceof PqlArtifactError) throw e;
      throw new PqlArtifactError(`pql artifact: ${describeError(e)}`, { cause: e });
    }
    ({
      pql: this.pql, signature: this.signature, keys: this.keys, units: this.units, positions: this.positions,
      parameters: this.parameters, schemaHash: this.schemaHash, codecs: this.codecs, pssz: this.pssz,
      responseType: this.responseType,
    } = parts);
    this.bare = this.parameters.length === 0 ? requestBytes(this.signature, this.pql) : new Uint8Array(0);
    try {
      // (A type that is not PSSZ, or names a type the schema lacks, is refused here.)
      this.reader('ijson');
    } catch (e) {
      bad(`the response type: ${describeError(e)}`, e);
    }
  }

  private reader(format: 'json' | 'ijson'): PsszJsonTranscoder {
    return (this.readers[format] ??= new PsszJsonTranscoder(
      this.pssz.type(this.responseType), format, { rejectUnknown: true, ambiguousUntagged: true },
    ));
  }

  /**
   * The request body for one call: the signature, the query, and the values
   * of its parameters (docs/pql.md 3.2). A name `values` does not have is a
   * parameter not given (its default is used, or the argument is left out);
   * `null` is null; names the query does not have are ignored. `values` may
   * be JSON text (every number exactly as written). Throws a
   * `PqlRequestError` for a required parameter with no value, null for one
   * that is not nullable, or a value that is not of the parameter's type.
   */
  request(values?: Variables | string | null): Uint8Array {
    if (this.parameters.length === 0) return this.bare.slice();
    return requestBytes(
      this.signature, this.pql,
      packValues(
        this.parameters, (index) => this.codecs[index], values as PqlVariables,
        this.pssz.ir.types, (index) => this.parameters[index].wire,
      ),
    );
  }

  /**
   * The GraphQL response for what a service answered, as JSON text:
   * `{"data":...}`, with `"errors":[{"message","locations","path"}]` when
   * fields failed, or `{"errors":[{"message"}]}` when the request was
   * refused (answer 1) or the query was prepared for other definitions of
   * the fields it uses (answer 2: prepare it again). `plain`: every 64-bit
   * integer a JSON number; default I-JSON, an integer beyond 2^53 - 1 a
   * string. Throws a `PqlAnswerError` for an answer that cannot be read.
   */
  readAnswer(answer: Uint8Array, options?: { plain?: boolean }): string {
    return readAnswerFrame(this, answer, (data) => this.reader(options?.plain ? 'json' : 'ijson').toJson(data));
  }

  /**
   * `readAnswer`, parsed: `{ data, errors }`. An integer beyond 2^53 - 1 is
   * a string. Throws a `PqlAnswerError`.
   */
  read(answer: Uint8Array): PqlResponse<Data> {
    const text = this.readAnswer(answer);
    try {
      return JSON.parse(text) as PqlResponse<Data>;
    } catch (e) {
      throw new PqlAnswerError(`the answer is not a pql response: ${describeError(e)}`, { cause: e });
    }
  }

  /**
   * Whether `answer` says the query was prepared for other definitions of
   * the fields it uses than the service has now (answer 2): the client must
   * be rebuilt, or prepare the query again from the service's schema.
   */
  static otherDefinitions(answer: Uint8Array): boolean {
    return answer instanceof Uint8Array && answer.length === 1 && answer[0] === 2;
  }
}

/** A prepared query, from its artifact (`new PqlPrepared`). Throws a `PqlArtifactError`. */
export function loadPrepared<Variables extends object = { readonly [name: string]: unknown }, Data = unknown>(
  artifact: PqlArtifact, options?: PqlPreparedOptions,
): PqlPrepared<Variables, Data> {
  return new PqlPrepared<Variables, Data>(artifact, options);
}
