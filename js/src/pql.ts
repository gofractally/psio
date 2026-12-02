// pql.ts — a pql client: GraphQL text to pql, and the PSSZ answer to the
// GraphQL JSON response.
//
//   const schema = loadSchema(schemaBytes);                // what the service publishes
//   const query = compileQuery(schema, '{ item(id: 3) { id name } }');
//   const answer = await send(query.request);              // signature + pql
//   const json = readAnswer(schema, query, answer);        // '{"data":{...}}'
//
// The port of the client side of Rust `psio::graphql` (compile.rs,
// service.rs; the wire format is documented at the top of exec.rs).
//
// Everything that needs names happens here, once per query: fields are
// resolved to slots, aliases become the response keys the client keeps,
// fragments are expanded, `@skip` / `@include` are decided, variables are
// substituted, and each argument value becomes the PSSZ of its type. What is
// sent is the selection as slots and the argument values.
//
// pql (little-endian 16-bit units):
//
//   header 8 bytes: 'p' 1 op P, unit count: u16, heap bytes: u16   (op 0: query, 1: mutation;
//                   P: the number of parameters, 0 unless the query was prepared)
//   field unit      slot: 12 bits | SET 0x1000 | ARGS 0x2000; slot 0xFFF: `__typename`
//     if SET        + 1 unit: the units of the selection set below
//     if ARGS       + 1 unit per argument: last:1 param:5 src:2 small:8
//                     src 0: the value is `small` (an integer 0..=255)
//                     src 1: + 1 unit, the heap offset of the value
//                     src 2: null
//                     src 3: the value of parameter `small` (a prepared query)
//   under a union   per member type selected: ON 0x4000 | member index, then
//                   1 unit (the units of that member's selection set), then
//                   the set; ascending member index
//   parameter table after the units, 2 units per parameter: flags (1 REQUIRED,
//                   2 DEFAULT), the heap offset of the default
//   heap            an argument value is the PSSZ of its type: as is when the
//                   type has a fixed size, else after a u16 byte count
//
//   request   signature: u64, then the pql query, then the values of its
//             parameters (`preparedRequest`; nothing when it has none)
//   answer    0, data length: u32, data (PSSZ), the PSSZ of the field errors
//             1, the reason the query was refused (UTF-8)
//             2  the query was compiled for other field definitions
//
// Not here: interfaces and subscriptions. Introspection (`__schema`,
// `__type`) is not compiled for a service ("... is answered from the schema,
// not by the service"): pql-introspection.ts answers it from the schema, and
// `PqlClient` does so itself.

import {
  PsszSchema, defaultReadLimits, type IrAnyType, type IrMember, type IrSchema, type PsszCustomHandlers, type PsszReadLimits, type PsszSchemaInput,
  type PsszType, type PsszTypeInput,
} from './pssz.js';
import { PsszJsonTranscoder } from './pssz-transcode.js';
import {
  GraphqlParseError, parseGraphql, type GraphqlArgument, type GraphqlDirective, type GraphqlDocument,
  type GraphqlField, type GraphqlOperation, type GraphqlPos, type GraphqlSelection, type GraphqlTypeExpr,
  type GraphqlValue,
} from './graphql-parser.js';
import {
  PQL_PARAM_DEFAULT, PQL_PARAM_REQUIRED, PqlAnswerError, PqlError, PqlRequestError, describeError, heapCodec, packValues,
  readAnswerFrame, readVariables, requestBytes, requestError, sameWire, writeValueJson, type PqlArgCodec, type PqlVariables,
} from './pql-wire.js';
// (A cycle: pql-introspection.ts compiles with this module. Neither uses the other while loading.)
import { introspect, isIntrospection } from './pql-introspection.js';

// ── Constants (exec.rs) ─────────────────────────────────────────────────────

const SET = 0x1000;
const ARGS = 0x2000;
/** A type condition under a union: `ON | member index`. */
const ON = 0x4000;
/** The slot of `__typename`. */
const TYPENAME = 0x0fff;
const MAX_DEPTH = 32;
/** The most selections one compilation visits while expanding fragments. */
const MAX_VISITS = 1_000_000;

const U64_MASK = (1n << 64n) - 1n;

/** Where a query's signature starts. */
export const PQL_SIGNATURE_START = 0xcbf2_9ce4_8422_2325n;
/** What `__typename` folds in. */
export const PQL_TYPENAME_SIGNATURE = 0x5f5f_7479_7065_6e61n;
/** What a type condition on member `index` of a union folds in. */
export function pqlMemberSignature(index: number): bigint {
  return 0x6f6e_0000_0000_0000n | BigInt(index);
}
/**
 * One step of a query's signature: a hash of the fields the query visits, as
 * the client's copy of the schema defines them. 64-bit: a wrapping multiply
 * and a rotate left by 23.
 */
export function pqlFold(state: bigint, signature: bigint): bigint {
  const x = (((state ^ signature) & U64_MASK) * 0x0000_0100_0000_01b3n) & U64_MASK;
  return ((x << 23n) | (x >> 41n)) & U64_MASK;
}

// What pql-wire.ts holds (it needs no parser: see pql-prepared.ts) is part of this module too.
export { PqlError, PqlAnswerError, PqlRequestError, requestError, type PqlArgCodec, type PqlVariables } from './pql-wire.js';

// ── Errors ──────────────────────────────────────────────────────────────────

/** Bytes that are not a published schema. */
export class PqlSchemaError extends PqlError {
  constructor(message: string, options?: { cause?: unknown }) {
    super(message, options);
    this.name = 'PqlSchemaError';
  }
}

/**
 * A query that does not compile against the schema. `message` is the reason
 * alone; `toString()` adds the position, as the Rust `CompileError` displays.
 */
export class PqlCompileError extends PqlError {
  readonly line: number;
  readonly column: number;
  constructor(message: string, pos: GraphqlPos, options?: { cause?: unknown }) {
    super(message, options);
    this.name = 'PqlCompileError';
    this.line = pos.line;
    this.column = pos.column;
  }
  override toString(): string {
    return `${this.message} (line ${this.line}, column ${this.column})`;
  }
}

// ── The published schema (schema.rs) ────────────────────────────────────────

/** What a field holds. */
export type PqlFieldType =
  /** A value with no selection set: its GraphQL scalar name and wire type. */
  | { type: 'Leaf'; value: { name: string; wire: IrAnyType } }
  /** An object: an index into `objects`. */
  | { type: 'Object'; value: number }
  /** One of several objects: an index into `unions`. */
  | { type: 'Union'; value: number }
  | { type: 'Option'; value: PqlFieldType }
  | { type: 'List'; value: PqlFieldType };

export interface PqlArg {
  name: string;
  /** The wire type of the value (of the inner value when `optional`). */
  ty: IrAnyType;
  /** The GraphQL type of the value, without the outer `!` (`Int`, `[String!]`). */
  type_name: string;
  /** May be left out or null. */
  optional: boolean;
}

export interface PqlField {
  name: string;
  ty: PqlFieldType;
  args: PqlArg[];
  /** What a query that uses the field folds into its signature. */
  signature: bigint;
}

export interface PqlObjectType {
  name: string;
  /** By slot; `null`: a hidden slot. */
  slots: (PqlField | null)[];
}

export interface PqlUnionType {
  name: string;
  /** The member object types, by the index a response carries. */
  members: number[];
}

/** The record a service publishes (Rust `GqlSchema`, C++ `published_schema`), as the PSSZ codec decodes it. */
export interface PqlSchemaValue {
  /** The named wire types the leaves and arguments refer to. */
  ir: IrSchema;
  objects: PqlObjectType[];
  unions: PqlUnionType[];
  /** The query root, an index into `objects`. */
  query: number;
  /** The mutation root, when the service has one. */
  mutation: number | null;
  /** The wire type of `String` (what `__typename` is). */
  string: IrAnyType;
}

type ArgCodec = PqlArgCodec;

interface HandlerState {
  pssz: PsszSchema;
  args: WeakMap<PqlArg, ArgCodec>;
  /** By parameter (of a prepared query). */
  parameters: WeakMap<object, ArgCodec>;
}

let gqlMeta: PsszType<PqlSchemaValue> | undefined;

const U8: PsszTypeInput = { Int: { bits: 8, isSigned: false } };
const U32: PsszTypeInput = { Int: { bits: 32, isSigned: false } };
const U64: PsszTypeInput = { Int: { bits: 64, isSigned: false } };
const BOOL: PsszTypeInput = { Custom: { type: { Int: { bits: 1, isSigned: false } }, id: 'bool' } };
const STRING: PsszTypeInput = { Custom: { type: { List: U8 }, id: 'utf8' } };

// `GqlSchema` over the schema of `psio::Schema` itself (its `ir` member is one).
function gqlSchemaType(): PsszType<PqlSchemaValue> {
  if (gqlMeta) return gqlMeta;
  const records: PsszSchemaInput = {
    FieldType: {
      Variant: {
        Leaf: { Object: { name: STRING, wire: 'AnyType' } },
        Object: U32,
        Union: U32,
        Option: 'FieldType',
        List: 'FieldType',
      },
    },
    Arg: { Object: { name: STRING, ty: 'AnyType', type_name: STRING, optional: BOOL } },
    Field: { Object: { name: STRING, ty: 'FieldType', args: { List: 'Arg' }, signature: U64 } },
    ObjectType: { Object: { name: STRING, slots: { List: { Option: 'Field' } } } },
    UnionType: { Object: { name: STRING, members: { List: U32 } } },
    GqlSchema: {
      Object: {
        ir: 'Schema',
        objects: { List: 'ObjectType' },
        unions: { List: 'UnionType' },
        query: U32,
        mutation: { Option: U32 },
        string: 'AnyType',
      },
    },
  };
  const meta = PsszSchema.meta().ir;
  const mine = new PsszSchema(records).ir;
  return (gqlMeta = new PsszSchema({ ...meta, types: [...meta.types, ...mine.types] }).type<PqlSchemaValue>('GqlSchema'));
}

/** The hash of a schema's bytes: how a client tells whether the schema a service publishes is the one it has. */
export function pqlSchemaHash(bytes: Uint8Array): number {
  // FNV-1a, 64 bits, folded: an identity check, not a digest.
  let hash = 0xcbf2_9ce4_8422_2325n;
  for (let i = 0; i < bytes.length; ++i) hash = ((hash ^ BigInt(bytes[i])) * 0x0000_0100_0000_01b3n) & U64_MASK;
  return Number((hash ^ (hash >> 32n)) & 0xffff_ffffn);
}

/** A service's published schema: what `compileQuery` and `readAnswer` work from. */
export class PqlSchema implements PqlSchemaValue {
  readonly ir: IrSchema;
  readonly objects: PqlObjectType[];
  readonly unions: PqlUnionType[];
  readonly query: number;
  readonly mutation: number | null;
  readonly string: IrAnyType;
  /** `pqlSchemaHash` of the bytes the schema was read from. */
  readonly hash: number;
  /** The wire types as a `PsszSchema` (no custom handlers). */
  readonly pssz: PsszSchema;

  /** @internal Use `loadSchema`. */
  constructor(value: PqlSchemaValue, hash: number) {
    this.ir = value.ir;
    this.objects = value.objects;
    this.unions = value.unions;
    this.query = value.query;
    this.mutation = value.mutation;
    this.string = value.string;
    this.hash = hash;
    this.pssz = new PsszSchema(value.ir);
    // A query names its roots, objects and members by index: every index
    // the schema holds is checked once, here.
    const object = (index: number) => {
      if (!(index >= 0 && index < this.objects.length)) throw new PqlSchemaError('pql schema: an object index is out of range');
    };
    // (The counts are the ones a query can address, as the Rust and C++
    // clients check them: 12 bits of slot, 5 of argument index, 8 of union
    // member, 64 levels of option and list.)
    const count = () => new PqlSchemaError('pql schema: a count is more than a query can address');
    const fieldType = (ty: PqlFieldType): void => {
      for (let depth = 0; ; ++depth) {
        if (ty.type === 'Option' || ty.type === 'List') {
          if (depth >= 64) throw count();
          ty = ty.value;
        } else break;
      }
      if (ty.type === 'Object') object(ty.value);
      else if (ty.type === 'Union' && !(ty.value < this.unions.length))
        throw new PqlSchemaError('pql schema: a union index is out of range');
    };
    object(this.query);
    if (this.mutation !== null) object(this.mutation);
    for (const union of this.unions) {
      if (union.members.length > 255) throw count();
      union.members.forEach(object);
    }
    for (const type of this.objects) {
      if (type.slots.length > 0x0fff) throw count();
      for (const slot of type.slots) {
        if (!slot) continue;
        if (slot.args.length > 32) throw count();
        fieldType(slot.ty);
      }
    }
  }

  /** The schema as the bytes a service publishes. */
  encode(): Uint8Array {
    return gqlSchemaType().encode({
      ir: this.ir, objects: this.objects, unions: this.unions, query: this.query, mutation: this.mutation,
      string: this.string,
    });
  }
}

// The wire types of a schema under `handlers`, and the argument codecs built
// from them: once per schema and handlers.
const states = new WeakMap<PqlSchema, WeakMap<object, HandlerState>>();
const NO_HANDLERS = {};

function stateOf(schema: PqlSchema, handlers: PsszCustomHandlers | undefined): HandlerState {
  let byHandlers = states.get(schema);
  if (!byHandlers) states.set(schema, (byHandlers = new WeakMap()));
  const key = handlers ?? NO_HANDLERS;
  let state = byHandlers.get(key);
  if (!state)
    byHandlers.set(key, (state = { pssz: handlers ? schema.pssz.withHandlers(handlers) : schema.pssz, args: new WeakMap(), parameters: new WeakMap() }));
  return state;
}

function argCodecIn(state: HandlerState, arg: PqlArg): ArgCodec {
  let found = state.args.get(arg);
  if (!found) state.args.set(arg, (found = heapCodec(state.pssz.type(arg.ty))));
  return found;
}

/** @internal The codec of `arg` of `schema` under `handlers`. Throws a `PsszError` for a type that is not PSSZ. */
export function pqlArgCodec(schema: PqlSchema, arg: PqlArg, handlers?: PsszCustomHandlers): PqlArgCodec {
  return argCodecIn(stateOf(schema, handlers), arg);
}

/** Reads a published schema from its bytes. Throws a `PqlSchemaError`. */
export function loadSchema(bytes: Uint8Array): PqlSchema {
  try {
    return new PqlSchema(gqlSchemaType().decode(bytes), pqlSchemaHash(bytes));
  } catch (e) {
    if (e instanceof PqlSchemaError) throw e;
    throw new PqlSchemaError(`pql schema: ${describeError(e)}`, { cause: e });
  }
}

// ── Variables ───────────────────────────────────────────────────────────────

function variablesOf(input: PqlVariables): Map<string, GraphqlValue> {
  try {
    return readVariables(input);
  } catch (e) {
    throw new PqlCompileError(describeError(e), { line: 1, column: 1 });
  }
}

// ── Compile (compile.rs) ────────────────────────────────────────────────────

export interface PqlCompileOptions {
  /** Names the operation when the document has several. */
  operationName?: string | null;
  variables?: PqlVariables;
  /** Handlers of the custom scalars: their text form (`PsszCustomHandler`). */
  handlers?: PsszCustomHandlers;
}

export interface PqlPrepareOptions {
  /** Names the operation when the document has several. */
  operationName?: string | null;
  /**
   * The variables given their value now, which are compiled into the query
   * (those `@skip` / `@include` test, those inside a list or an input
   * object). Every other variable an argument uses is a parameter.
   */
  bound?: PqlVariables;
  /** Handlers of the custom scalars: their text form (`PsszCustomHandler`). */
  handlers?: PsszCustomHandlers;
}

/** One parameter of a prepared query: a variable of its text whose value each request gives. */
export interface PqlParameter {
  /** The variable's name, without the `$`. */
  name: string;
  /** The GraphQL type of the arguments it is given to, without the outer `!` (`Int`, `[String!]`). */
  type: string;
  /** The wire type of its value, over the schema's `ir`. */
  wire: IrAnyType;
  /**
   * Declared non-null (`$id: Int!`): null is not a value of it, and a
   * request must give it one unless it has a default.
   */
  required: boolean;
  /** Null is a value a request may give it: it was not declared non-null, and no argument it is given to is required. */
  nullable: boolean;
  /** A request that gives no value uses `default`, which is in the query. */
  hasDefault: boolean;
  /** The default as the text has it; `null` without one (`= null` is none). */
  default: GraphqlValue | null;
}

/** A query ready to send, and what is needed to read its answer. */
export interface PqlQuery {
  /** The bytes a service executes. */
  pql: Uint8Array;
  /**
   * The request body: the signature (u64, little-endian), then `pql`. For a
   * query with `parameters` this is not a whole request: `preparedRequest`
   * adds the values.
   */
  request: Uint8Array;
  /** The response key of each field unit, in order. */
  keys: string[];
  /** The unit index of each field, in the same order. */
  units: number[];
  /** Where each field is in the query text. */
  positions: GraphqlPos[];
  /** What the query expects of the fields it uses (`pqlFold`): a service whose fields differ does not run it. */
  signature: bigint;
  /** The type of the response data, as a Schema IR type over the schema's `ir`. */
  responseType: IrAnyType;
  /**
   * The parameters of a prepared query (`prepareQuery`), in the order a
   * request gives their values. Empty for a query whose arguments are all
   * in it.
   */
  parameters: PqlParameter[];
}

function fail(pos: GraphqlPos, message: string): never {
  throw new PqlCompileError(message, pos);
}

/** A variable's declared type as text: `[String!]!`. */
function typeText(type: GraphqlTypeExpr): string {
  switch (type.kind) {
    case 'Named':
      return type.name;
    case 'List':
      return `[${typeText(type.type)}]`;
    case 'NonNull':
      return `${typeText(type.type)}!`;
  }
}

/** A parameter, from its first use. */
interface ParameterUse {
  arg: PqlArg;
  /** The heap offset of its default. */
  default: number | null;
  /** Every argument it is given to may be null. */
  optional: boolean;
}

/** What an argument is given: null, a value, or (a number) the variable definition whose value each request gives. */
type Given = { index: number; value: GraphqlValue | null | number };

function valueEquals(a: GraphqlValue, b: GraphqlValue): boolean {
  if (a.kind !== b.kind) return false;
  switch (a.kind) {
    case 'Variable':
    case 'Enum':
      return a.name === (b as typeof a).name;
    case 'Int':
    case 'Float':
      return a.text === (b as typeof a).text;
    case 'String':
    case 'Boolean':
      return a.value === (b as typeof a).value;
    case 'Null':
      return true;
    case 'List': {
      const other = (b as typeof a).items;
      return a.items.length === other.length && a.items.every((item, i) => valueEquals(item, other[i]));
    }
    case 'Object':
      return argumentsEqual(a.fields, (b as typeof a).fields);
  }
}

function argumentsEqual(a: GraphqlArgument[], b: GraphqlArgument[]): boolean {
  return a.length === b.length && a.every((arg, i) => arg.name === b[i].name && valueEquals(arg.value, b[i].value));
}

function compositeOf(ty: PqlFieldType): { type: 'Object' | 'Union'; value: number } | null {
  for (;;) {
    switch (ty.type) {
      case 'Leaf':
        return null;
      case 'Object':
      case 'Union':
        return ty;
      default:
        ty = ty.value;
    }
  }
}

/** One field of a selection set after fragments are expanded and fields with one response key are merged. */
interface Collected {
  key: string;
  field: GraphqlField;
  sets: GraphqlSelection[][];
}

class Compiler {
  readonly units: number[] = [];
  readonly heap: number[] = [];
  readonly keys: string[] = [];
  readonly fieldUnits: number[] = [];
  readonly positions: GraphqlPos[] = [];
  signature = PQL_SIGNATURE_START;
  private visits = 0;
  /** Preparing: per variable definition, what its uses as a parameter have said of it so far. */
  readonly uses: (ParameterUse | null)[];
  /** Preparing: the argument units that name a parameter, and the definition each names (numbered once it is known which are used). */
  readonly parameterUnits: { unit: number; definition: number }[] = [];

  constructor(
    private readonly schema: PqlSchema,
    private readonly doc: GraphqlDocument,
    private readonly operation: GraphqlOperation,
    private readonly variables: Map<string, GraphqlValue>,
    private readonly state: HandlerState,
    /** Preparing: a variable `variables` has no value for is a parameter, and its value is each request's. */
    private readonly prepare: boolean,
  ) {
    this.uses = operation.variables.map(() => null);
  }

  // Fragments that spread one another twice at every level expand without
  // bound: such a query is refused instead of being expanded.
  private visit(pos: GraphqlPos): void {
    if (++this.visits > MAX_VISITS) fail(pos, 'The query is too large.');
  }

  /** A variable's value: what the request gives, else the definition's default. `null`: defined, with neither. */
  private variable(name: string, pos: GraphqlPos): GraphqlValue | null {
    const definition = this.operation.variables.find((v) => v.name === name);
    if (!definition) fail(pos, `Variable "$${name}" is not defined.`);
    return this.variables.get(name) ?? definition.default;
  }

  /**
   * Preparing: the definition of the variable `name` when it is a parameter
   * (it is defined, and was given no value to compile in); else -1.
   */
  private parameter(name: string): number {
    if (!this.prepare || this.variables.has(name)) return -1;
    return this.operation.variables.findIndex((v) => v.name === name);
  }

  /**
   * The use of parameter `definition` as the argument `arg`: its unit is
   * about to be written (the parameter is numbered when the query is
   * whole). Its first use says what type it has and puts its default in the
   * heap; every other use must be at that type.
   */
  private parameterUnit(definition: number, arg: PqlArg, field: GraphqlField): void {
    const variable = this.operation.variables[definition];
    const required = variable.type.kind === 'NonNull';
    const text = typeText(variable.type.kind === 'NonNull' ? variable.type.type : variable.type);
    if (text !== arg.type_name.replaceAll(' ', ''))
      fail(
        field.pos,
        `Variable "$${variable.name}" is declared "${text}" and argument "${arg.name}" of field "${field.name}" takes "${arg.type_name}".`,
      );
    const fallback = variable.default !== null && variable.default.kind !== 'Null' ? variable.default : null;
    if (!arg.optional && !required && fallback === null)
      fail(
        field.pos,
        `Variable "$${variable.name}" may be null and argument "${arg.name}" of field "${field.name}" is required: declare it "${text}!" or give it a default.`,
      );
    const first = this.uses[definition];
    if (first) {
      if (!sameWire(first.arg.ty, arg.ty))
        fail(
          field.pos,
          `Variable "$${variable.name}" is given to arguments of different types ("${first.arg.name}" and "${arg.name}"): a parameter has one.`,
        );
      first.optional &&= arg.optional;
    } else
      this.uses[definition] = {
        arg,
        default: fallback === null ? null : this.heapValue(arg, fallback, field),
        optional: arg.optional,
      };
    this.parameterUnits.push({ unit: this.units.length, definition });
  }

  /**
   * Puts `value`, the PSSZ of the type of `arg`, in the heap: as it is when
   * the type has a fixed size, else after its byte count. Returns its offset.
   */
  private heapValue(arg: PqlArg, value: GraphqlValue, field: GraphqlField): number {
    const codec = this.argCodec(arg, field.pos);
    const parts: string[] = [];
    this.json(value, field.pos, 0, parts);
    const text = parts.join('');
    let encoded: Uint8Array;
    try {
      encoded = codec.type.jsonToPssz(text, 'ijson');
    } catch {
      fail(field.pos, `Argument "${arg.name}" of field "${field.name}" has an invalid value: ${text}`);
    }
    const at = this.heap.length;
    if (!codec.fixed) {
      if (encoded.length > 0xffff) fail(field.pos, `Argument "${arg.name}" is too large.`);
      this.heap.push(encoded.length & 0xff, encoded.length >> 8);
    }
    if (at > 0xffff || this.heap.length + encoded.length > 0xffff) fail(field.pos, "The query's arguments are too large.");
    for (let i = 0; i < encoded.length; ++i) this.heap.push(encoded[i]);
    return at;
  }

  /** `value` as JSON text, variables substituted. */
  private json(value: GraphqlValue, pos: GraphqlPos, depth: number, out: string[]): void {
    writeValueJson(value, depth, out, (message) => fail(pos, message), (name, at, to) => {
      if (this.parameter(name) >= 0)
        fail(
          pos,
          `Variable "$${name}" is inside a list or an input object: a parameter is a whole argument value. Give it a value when the query is prepared, or pass the whole argument as one variable.`,
        );
      const inner = this.variable(name, pos);
      if (inner) this.json(inner, pos, at + 1, to);
      else to.push('null');
    });
  }

  /** Whether `@skip` / `@include` keep a selection. */
  private included(directives: GraphqlDirective[]): boolean {
    for (const directive of directives) {
      let skip: boolean;
      if (directive.name === 'skip') skip = true;
      else if (directive.name === 'include') skip = false;
      else fail(directive.pos, `Unknown directive "@${directive.name}".`);
      const given = directive.arguments.find((a) => a.name === 'if');
      if (!given) fail(directive.pos, `Directive "@${directive.name}" needs the argument "if".`);
      if (given.value.kind === 'Variable' && this.parameter(given.value.name) >= 0)
        fail(
          directive.pos,
          `Variable "$${given.value.name}" decides what is selected, and so the type of the answer: it cannot be a parameter. Give it a value when the query is prepared.`,
        );
      const condition = given.value.kind === 'Variable' ? this.variable(given.value.name, directive.pos) : given.value;
      if (!condition || condition.kind !== 'Boolean')
        fail(directive.pos, `Directive "@${directive.name}" needs a Boolean "if".`);
      if (condition.value === skip) return false;
    }
    return true;
  }

  private collect(object: PqlObjectType, selections: GraphqlSelection[], spreading: string[], out: Collected[]): void {
    for (const selection of selections) {
      this.visit(selection.pos);
      switch (selection.kind) {
        case 'Field': {
          const field = selection;
          if (!this.included(field.directives)) continue;
          const key = field.alias ?? field.name;
          const existing = out.find((c) => c.key === key);
          if (existing) {
            if (existing.field.name !== field.name || !argumentsEqual(existing.field.arguments, field.arguments))
              fail(field.pos, `Fields "${key}" conflict: they select different fields or arguments.`);
            existing.sets.push(field.selection);
          } else out.push({ key, field, sets: [field.selection] });
          break;
        }
        case 'FragmentSpread': {
          const { name, pos } = selection;
          if (!this.included(selection.directives)) continue;
          const fragment = this.doc.fragments.find((f) => f.name === name);
          if (!fragment) fail(pos, `Unknown fragment "${name}".`);
          if (spreading.includes(name) || spreading.length > MAX_DEPTH) fail(pos, `Fragment "${name}" spreads itself.`);
          if (fragment.typeCondition !== object.name)
            fail(pos, `Fragment "${name}" is on "${fragment.typeCondition}" and cannot be spread on "${object.name}".`);
          if (!this.included(fragment.directives)) continue;
          spreading.push(name);
          this.collect(object, fragment.selection, spreading, out);
          spreading.pop();
          break;
        }
        case 'InlineFragment': {
          if (!this.included(selection.directives)) continue;
          const on = selection.typeCondition;
          if (on !== null && on !== object.name)
            fail(selection.pos, `A fragment on "${on}" cannot be spread on "${object.name}".`);
          this.collect(object, selection.selection, spreading, out);
          break;
        }
      }
    }
  }

  /**
   * The selections on a union, sorted by the member they apply to: fragments
   * on a member type, fragments on the union itself, and `__typename`, which
   * applies to every member.
   */
  private unionMembers(
    unionIndex: number, selections: GraphqlSelection[], spreading: string[], out: GraphqlSelection[][][],
  ): void {
    const schema = this.schema;
    const union = schema.unions[unionIndex];
    for (const selection of selections) {
      this.visit(selection.pos);
      let condition: string | null;
      let directives: GraphqlDirective[];
      let inner: GraphqlSelection[];
      const pos = selection.pos;
      if (selection.kind === 'Field') {
        if (selection.name !== '__typename')
          fail(
            selection.pos,
            `Field "${selection.name}" cannot be selected on the union "${union.name}": select it in a fragment on a member type.`,
          );
        if (this.included(selection.directives)) for (const list of out) list.push([selection]);
        continue;
      } else if (selection.kind === 'FragmentSpread') {
        const name = selection.name;
        const fragment = this.doc.fragments.find((f) => f.name === name);
        if (!fragment) fail(pos, `Unknown fragment "${name}".`);
        if (spreading.includes(name) || spreading.length > MAX_DEPTH) fail(pos, `Fragment "${name}" spreads itself.`);
        if (!this.included(selection.directives) || !this.included(fragment.directives)) continue;
        if (fragment.typeCondition === union.name) {
          spreading.push(name);
          this.unionMembers(unionIndex, fragment.selection, spreading, out);
          spreading.pop();
          continue;
        }
        condition = fragment.typeCondition;
        directives = [];
        inner = fragment.selection;
      } else {
        condition = selection.typeCondition;
        directives = selection.directives;
        inner = selection.selection;
      }
      if (!this.included(directives)) continue;
      if (condition === null || condition === union.name) this.unionMembers(unionIndex, inner, spreading, out);
      else {
        const index = union.members.findIndex((m) => schema.objects[m].name === condition);
        if (index < 0) fail(pos, `"${condition}" is not a member of the union "${union.name}".`);
        out[index].push(inner);
      }
    }
  }

  private union(unionIndex: number, sets: GraphqlSelection[][], pos: GraphqlPos, depth: number): void {
    if (depth > MAX_DEPTH) fail(pos, 'Selection sets are nested too deeply.');
    const union = this.schema.unions[unionIndex];
    const members: GraphqlSelection[][][] = union.members.map(() => []);
    for (const selections of sets) this.unionMembers(unionIndex, selections, [], members);
    if (members.every((lists) => lists.length === 0)) fail(pos, `Nothing is selected on "${union.name}".`);
    members.forEach((lists, index) => {
      if (lists.length === 0) return;
      this.signature = pqlFold(this.signature, pqlMemberSignature(index));
      this.units.push((ON | index) & 0xffff);
      const lengthAt = this.units.length;
      this.units.push(0);
      this.set(union.members[index], lists, pos, depth);
      const length = this.units.length - lengthAt - 1;
      if (length > 0xffff) fail(pos, 'The query is too large.');
      this.units[lengthAt] = length;
    });
  }

  private argCodec(arg: PqlArg, pos: GraphqlPos): ArgCodec {
    try {
      return argCodecIn(this.state, arg);
    } catch (e) {
      fail(pos, describeError(e));
    }
  }

  set(objectIndex: number, sets: GraphqlSelection[][], pos: GraphqlPos, depth: number): void {
    if (depth > MAX_DEPTH) fail(pos, 'Selection sets are nested too deeply.');
    const object = this.schema.objects[objectIndex];
    const collected: Collected[] = [];
    for (const selections of sets) this.collect(object, selections, [], collected);
    if (collected.length === 0) fail(pos, `Nothing is selected on "${object.name}".`);
    for (const item of collected) {
      const field = item.field;
      if (this.units.length > 0xffff) fail(field.pos, 'The query is too large.');
      if (field.name === '__typename') {
        if (field.arguments.length > 0 || item.sets.some((s) => s.length > 0))
          fail(field.pos, '"__typename" takes no arguments and has no subfields.');
        this.signature = pqlFold(this.signature, PQL_TYPENAME_SIGNATURE);
        this.fieldUnits.push(this.units.length);
        this.positions.push(field.pos);
        this.units.push(TYPENAME);
        this.keys.push(item.key);
        continue;
      }
      if (field.name.startsWith('__'))
        fail(field.pos, `"${field.name}" is answered from the schema, not by the service (see introspection).`);
      const slot = object.slots.findIndex((f) => f !== null && f.name === field.name);
      if (slot < 0) fail(field.pos, `Cannot query field "${field.name}" on type "${object.name}".`);
      const described = object.slots[slot]!;
      const child = compositeOf(described.ty);
      const selects = item.sets.some((s) => s.length > 0);
      if (child && !selects) fail(field.pos, `Field "${field.name}" needs a selection of subfields.`);
      if (!child && selects) fail(field.pos, `Field "${field.name}" has no subfields to select.`);

      // The arguments that are given, by parameter index.
      const given: Given[] = [];
      for (const { name, value: written } of field.arguments) {
        const index = described.args.findIndex((a) => a.name === name);
        if (index < 0) fail(field.pos, `Unknown argument "${name}" on field "${field.name}".`);
        if (given.some((g) => g.index === index)) fail(field.pos, `Argument "${name}" is given twice.`);
        const definition = written.kind === 'Variable' ? this.parameter(written.name) : -1;
        if (definition >= 0) {
          given.push({ index, value: definition });
          continue;
        }
        const value = written.kind === 'Variable' ? this.variable(written.name, field.pos) : written;
        // A variable with no value: the argument is not given.
        if (value === null) continue;
        given.push({ index, value: value.kind === 'Null' ? null : value });
      }
      described.args.forEach((arg, index) => {
        // (Whether a parameter may feed a required argument is asked where its unit is written.)
        const value = given.find((g) => g.index === index);
        if (!arg.optional && !(value && value.value !== null))
          fail(field.pos, `Argument "${arg.name}" of field "${field.name}" is required.`);
      });
      given.sort((a, b) => a.index - b.index);

      this.signature = pqlFold(this.signature, described.signature);
      this.fieldUnits.push(this.units.length);
      this.positions.push(field.pos);
      this.units.push((slot | (child ? SET : 0) | (given.length === 0 ? 0 : ARGS)) & 0xffff);
      this.keys.push(item.key);
      const lengthAt = this.units.length;
      if (child) this.units.push(0);
      given.forEach(({ index, value }, n) => {
        const head = ((n + 1 === given.length ? 0x8000 : 0) | (index << 10)) & 0xffff;
        const arg = described.args[index];
        if (value === null) {
          this.units.push(head | (2 << 8));
          return;
        }
        if (typeof value === 'number') {
          this.parameterUnit(value, arg, field);
          this.units.push(head | (3 << 8));
          return;
        }
        // A small non-negative integer for an integer type: in the unit.
        const codec = this.argCodec(arg, field.pos);
        if (codec.smallInt && value.kind === 'Int' && /^[0-9]{1,3}$/.test(value.text) && Number(value.text) <= codec.smallMax) {
          this.units.push(head | Number(value.text));
          return;
        }
        const at = this.heapValue(arg, value, field);
        this.units.push(head | (1 << 8));
        this.units.push(at);
      });
      if (child) {
        const start = this.units.length;
        if (child.type === 'Object') this.set(child.value, item.sets, field.pos, depth + 1);
        else this.union(child.value, item.sets, field.pos, depth + 1);
        const length = this.units.length - start;
        if (length > 0xffff) fail(field.pos, 'The query is too large.');
        this.units[lengthAt] = length;
      }
    }
  }
}

function parse(text: string): GraphqlDocument {
  try {
    return parseGraphql(text);
  } catch (e) {
    if (e instanceof GraphqlParseError) throw new PqlCompileError(e.message, e.pos, { cause: e });
    throw e;
  }
}

function compileChecked(
  schema: PqlSchema, doc: GraphqlDocument, operationName: string | null | undefined, variables: PqlVariables,
  handlers: PsszCustomHandlers | undefined, prepare: boolean,
): PqlQuery {
  try {
    return compile(schema, doc, operationName, variables, handlers, prepare);
  } catch (e) {
    if (e instanceof PqlCompileError) throw e;
    // Nothing else is expected; whatever it is, it is this query's failure.
    throw new PqlCompileError(`The query cannot be compiled: ${describeError(e)}`, { line: 1, column: 1 }, { cause: e });
  }
}

/**
 * Compiles `text` against `schema`. Throws a `PqlCompileError` when the query
 * does not compile; text that does not parse is one too, with the
 * `GraphqlParseError` as its `cause`.
 */
export function compileQuery(schema: PqlSchema, text: string, options?: PqlCompileOptions): PqlQuery {
  return compileDocument(schema, parse(text), options);
}

/** `compileQuery` for a document that is already parsed. */
export function compileDocument(schema: PqlSchema, doc: GraphqlDocument, options?: PqlCompileOptions): PqlQuery {
  return compileChecked(schema, doc, options?.operationName, options?.variables, options?.handlers, false);
}

/**
 * Compiles `text` once, for many requests: a variable that `options.bound`
 * has no value for becomes a *parameter* (`PqlQuery.parameters`), and each
 * request gives its value (`preparedRequest`) without compiling anything.
 *
 * A parameter is a whole argument value. Its type is that of the argument it
 * is given to, which its declaration must name; given to several, they must
 * have one wire type. A default is compiled into the query. A variable no
 * argument uses is not a parameter. A variable inside a list or an input
 * object, or one `@skip` / `@include` test, cannot be one: bind it.
 * (docs/pql.md, section 4.) A text without variables prepares to the bytes
 * it compiles to. Throws a `PqlCompileError`.
 */
export function prepareQuery(schema: PqlSchema, text: string, options?: PqlPrepareOptions): PqlQuery {
  return prepareDocument(schema, parse(text), options);
}

/** `prepareQuery` for a document that is already parsed. */
export function prepareDocument(schema: PqlSchema, doc: GraphqlDocument, options?: PqlPrepareOptions): PqlQuery {
  return compileChecked(schema, doc, options?.operationName, options?.bound, options?.handlers, true);
}

function compile(
  schema: PqlSchema, doc: GraphqlDocument, operationName: string | null | undefined, given: PqlVariables,
  handlers: PsszCustomHandlers | undefined, prepare: boolean,
): PqlQuery {
  if (!(schema instanceof PqlSchema)) fail({ line: 1, column: 1 }, 'The schema is not a PqlSchema (see loadSchema).');
  const name = operationName ?? null;
  const selected =
    name !== null ? doc.operations.find((o) => o.name === name) : doc.operations.length === 1 ? doc.operations[0] : undefined;
  if (!selected) fail({ line: 1, column: 1 }, 'The document has no operation to run, or several and no name.');
  let root: number;
  let op: number;
  if (selected.kind === 'query') [root, op] = [schema.query, 0];
  else if (selected.kind === 'mutation') {
    if (schema.mutation === null) fail(selected.pos, 'This service has no mutations.');
    [root, op] = [schema.mutation, 1];
  } else fail(selected.pos, 'Subscriptions are not supported.');
  const variables = variablesOf(given);
  if (!prepare)
    for (const variable of selected.variables)
      if (!variables.has(variable.name) && variable.default === null && variable.type.kind === 'NonNull')
        fail(variable.pos, `Variable "$${variable.name}" is required.`);

  const compiler = new Compiler(schema, doc, selected, variables, stateOf(schema, handlers), prepare);
  compiler.set(root, [selected.selection], selected.pos, 0);
  const { units, heap } = compiler;
  if (units.length > 0xffff) fail(selected.pos, 'The query is too large.');
  // The parameters: the variables an argument uses, in the order they are
  // defined. Each use is numbered now that this is known.
  const parameters: PqlParameter[] = [];
  const table: number[] = [];
  const numbers: number[] = [];
  selected.variables.forEach((variable, definition) => {
    const used = compiler.uses[definition];
    if (!used) return;
    numbers[definition] = parameters.length;
    const required = variable.type.kind === 'NonNull';
    table.push((required ? PQL_PARAM_REQUIRED : 0) | (used.default !== null ? PQL_PARAM_DEFAULT : 0), used.default ?? 0);
    const fallback = variable.default !== null && variable.default.kind !== 'Null' ? variable.default : null;
    parameters.push({
      name: variable.name,
      type: used.arg.type_name,
      wire: used.arg.ty,
      required,
      nullable: !required && used.optional,
      hasDefault: fallback !== null,
      default: fallback,
    });
  });
  if (parameters.length > 255) fail(selected.pos, 'The query has more parameters than a query can have (255).');
  for (const { unit, definition } of compiler.parameterUnits) units[unit] |= numbers[definition];
  const all = units.concat(table);
  const heapAt = 8 + 2 * all.length;
  const pql = new Uint8Array(heapAt + heap.length);
  pql.set([0x70, 1, op, parameters.length, units.length & 0xff, units.length >> 8, heap.length & 0xff, (heap.length >> 8) & 0xff]);
  all.forEach((unit, i) => {
    pql[8 + 2 * i] = unit & 0xff;
    pql[9 + 2 * i] = unit >> 8;
  });
  pql.set(heap, heapAt);
  let responseType: IrAnyType;
  try {
    responseType = deriveResponseType(schema, pql, compiler.keys);
  } catch (e) {
    fail(selected.pos, describeError(e));
  }
  return {
    pql,
    request: requestBytes(compiler.signature, pql),
    keys: compiler.keys,
    units: compiler.fieldUnits,
    positions: compiler.positions,
    signature: compiler.signature,
    responseType,
    parameters,
  };
}

/**
 * The parameter values of one request of a prepared query, as the bytes that
 * follow the query in it (docs/pql.md 3.2): for each of `query.parameters`
 * the value `values` has for its name, encoded as the PSSZ of its wire type.
 * A name that is not there is a parameter not given (its default is used,
 * or the argument is left out); `null` is null. `values` may hold other
 * names: they are not sent. Throws a `PqlRequestError` for a required
 * parameter with no value, null for one that is not nullable, a value that
 * is not of the parameter's type, or values past 65535 bytes.
 */
export function preparedValues(
  schema: PqlSchema, query: Pick<PqlQuery, 'parameters'>, values?: PqlVariables, options?: { handlers?: PsszCustomHandlers },
): Uint8Array {
  if (!(schema instanceof PqlSchema)) throw new PqlRequestError('The schema is not a PqlSchema (see loadSchema).');
  const state = stateOf(schema, options?.handlers);
  const parameters = query?.parameters;
  if (!Array.isArray(parameters)) throw new PqlRequestError('not a prepared query');
  return packValues(parameters, (index) => {
    const parameter = parameters[index];
    let found = state.parameters.get(parameter);
    if (!found) state.parameters.set(parameter, (found = heapCodec(state.pssz.type(parameter.wire))));
    return found;
  }, values);
}

/**
 * The request body for one call of a prepared query: its signature, the
 * query, and the parameter values (`preparedValues`). Nothing is parsed or
 * compiled. For a query without parameters it is `query.request`.
 */
export function preparedRequest(
  schema: PqlSchema, query: Pick<PqlQuery, 'pql' | 'signature' | 'parameters'>, values?: PqlVariables,
  options?: { handlers?: PsszCustomHandlers },
): Uint8Array {
  return requestBytes(
    query.signature, query.pql, query.parameters.length === 0 ? undefined : preparedValues(schema, query, values, options),
  );
}

// ── The response type ───────────────────────────────────────────────────────

const MALFORMED = 'malformed pql';

const irRecord = (members: IrMember[]): IrAnyType => ({ value: { type: 'Object', value: { members, attributes: [] } } });

/**
 * The type of the response to `pql`: each selection set a record whose
 * members are `keys`, in order. Throws a `PqlError` for pql that does not
 * fit the schema.
 */
export function deriveResponseType(schema: PqlSchema, pql: Uint8Array, keys: readonly string[]): IrAnyType {
  if (pql.length < 8) throw new PqlError(MALFORMED);
  const count = pql[4] | (pql[5] << 8);
  if (pql.length < 8 + 2 * count) throw new PqlError(MALFORMED);
  let key = 0;
  const unit = (at: number): number => {
    if (at < 0 || at >= count) throw new PqlError(MALFORMED);
    return pql[8 + 2 * at] | (pql[9 + 2 * at] << 8);
  };
  const nextKey = (): string => {
    if (key >= keys.length) throw new PqlError('fewer keys than fields');
    return keys[key++];
  };
  const typeOf = (ty: PqlFieldType, begin: number, end: number, depth: number): IrAnyType => {
    switch (ty.type) {
      case 'Leaf':
        return ty.value.wire;
      case 'Object':
        return set(ty.value, begin, end, depth + 1);
      case 'Union': {
        // One alternative per member type, written bare: the member under
        // its own selection, or an empty record.
        const union = schema.unions[ty.value];
        if (!union) throw new PqlError(MALFORMED);
        const members: IrMember[] = [];
        let at = begin;
        union.members.forEach((object, member) => {
          const selected = at < end && (unit(at) & 0x0fff) === member;
          let type: IrAnyType;
          if (selected) {
            if ((unit(at) & 0xf000) !== ON) throw new PqlError(MALFORMED);
            const length = unit(at + 1);
            at += 2 + length;
            if (at > end) throw new PqlError(MALFORMED);
            type = set(object, at - length, at, depth + 1);
          } else type = irRecord([]);
          const described = schema.objects[object];
          if (!described) throw new PqlError(MALFORMED);
          members.push({ name: described.name, type, attributes: [] });
        });
        if (at !== end) throw new PqlError(MALFORMED);
        return { value: { type: 'Variant', value: { members, attributes: [{ name: 'untagged', value: null }] } } };
      }
      case 'Option':
        return { value: { type: 'Option', value: { type: typeOf(ty.value, begin, end, depth) } } };
      case 'List':
        return { value: { type: 'List', value: { type: typeOf(ty.value, begin, end, depth) } } };
    }
  };
  const set = (objectIndex: number, begin: number, end: number, depth: number): IrAnyType => {
    if (depth > MAX_DEPTH + 1) throw new PqlError(MALFORMED);
    const object = schema.objects[objectIndex];
    if (!object) throw new PqlError(MALFORMED);
    const members: IrMember[] = [];
    let at = begin;
    while (at < end) {
      const u = unit(at);
      at += 1;
      if ((u & 0x0fff) === TYPENAME) {
        members.push({ name: nextKey(), type: schema.string, attributes: [] });
        continue;
      }
      const field = object.slots[u & 0x0fff];
      if (!field) throw new PqlError(MALFORMED);
      let length = 0;
      if (u & SET) {
        length = unit(at);
        at += 1;
      }
      if (u & ARGS) {
        for (;;) {
          const arg = unit(at);
          at += ((arg >> 8) & 3) === 1 ? 2 : 1;
          if (arg & 0x8000) break;
        }
      }
      if (at + length > end) throw new PqlError(MALFORMED);
      const name = nextKey();
      const type = typeOf(field.ty, at, at + length, depth);
      at += length;
      members.push({ name, type, attributes: [] });
    }
    return irRecord(members);
  };
  let root: number;
  if (pql[2] === 0) root = schema.query;
  else if (pql[2] === 1 && schema.mutation !== null) root = schema.mutation;
  else throw new PqlError(MALFORMED);
  try {
    return set(root, 0, count, 0);
  } catch (e) {
    if (e instanceof PqlError) throw e;
    throw new PqlError(MALFORMED, { cause: e });
  }
}

// ── The answer ──────────────────────────────────────────────────────────────

export interface PqlReadOptions {
  /** Handlers of the custom scalars: their text form. */
  handlers?: PsszCustomHandlers;
  /**
   * Plain JSON: every 64-bit integer a number (as async-graphql writes
   * them). Default: I-JSON, an integer beyond 2^53 - 1 a string.
   */
  plain?: boolean;
  /**
   * What reading the answer may do (`PsszReadLimits`, counted down in the
   * object given). An answer and the schema it is read with come from a
   * service the caller does not control, so the default limits are on;
   * `{ zeroSizeElements: Infinity }` for a service that is the caller's
   * own. An answer refused under them is a `PqlAnswerError` whose message
   * is `READ_LIMIT_MESSAGE`.
   */
  limits?: PsszReadLimits;
}

// The reader of a query's response data, per query, handlers and text
// format: a transcoder prepared once (the codec it builds lives as long as
// the query does), so that repeated answers to one query only walk bytes.
interface AnswerReaders {
  ijson?: PsszJsonTranscoder;
  json?: PsszJsonTranscoder;
}
const readers = new WeakMap<PqlQuery, WeakMap<object, AnswerReaders>>();

function readerOf(
  schema: PqlSchema, query: PqlQuery, handlers: PsszCustomHandlers | undefined, format: 'json' | 'ijson',
): PsszJsonTranscoder {
  let byHandlers = readers.get(query);
  if (!byHandlers) readers.set(query, (byHandlers = new WeakMap()));
  const key = handlers ?? NO_HANDLERS;
  let cached = byHandlers.get(key);
  if (!cached) byHandlers.set(key, (cached = {}));
  // (the same type compiles to the same codec under one schema and handlers)
  return (cached[format] ??= new PsszJsonTranscoder(
    schema.pssz.withHandlers(handlers ?? {}).type(query.responseType), format,
    { rejectUnknown: true, ambiguousUntagged: true },
  ));
}

/**
 * The GraphQL response for what a service answered, as JSON text:
 * `{"data":...}`, with `"errors":[{"message","locations","path"}]` when
 * fields failed, or `{"errors":[{"message"}]}` when the query was refused.
 * Members are in query order. Throws a `PqlAnswerError` for an answer that
 * cannot be read.
 */
export function readAnswer(schema: PqlSchema, query: PqlQuery, answer: Uint8Array, options?: PqlReadOptions): string {
  return readAnswerFrame(query, answer, (data) =>
    readerOf(schema, query, options?.handlers, options?.plain ? 'json' : 'ijson').toJson(data, options?.limits ?? defaultReadLimits()));
}

// ── The client (service.rs) ─────────────────────────────────────────────────

/** What a `PqlClient` asks its transport to send. */
export type PqlPost =
  /** Fetch the service's published schema bytes. */
  | { kind: 'schema' }
  /** Send this request body and return the answer bytes. */
  | { kind: 'query'; body: Uint8Array };

export type PqlTransport = (what: PqlPost) => Promise<Uint8Array>;

export interface PqlClientOptions {
  /** Write every 64-bit integer as a JSON number (`PqlReadOptions.plain`). */
  plain?: boolean;
  /** Handlers of the custom scalars, for every query. */
  handlers?: PsszCustomHandlers;
}

export interface PqlRunOptions {
  operationName?: string | null;
  variables?: PqlVariables;
}

/** What `PqlClient.tryGraphql` has for a query. */
export type PqlOutcome =
  /** The GraphQL response. */
  | { kind: 'answer'; json: string }
  /** The query does not compile against the service's schema: the reason. Nothing was sent. */
  | { kind: 'notCompiled'; message: string; error: PqlCompileError };

/**
 * GraphQL text in, GraphQL JSON out, over a transport that carries bytes.
 *
 * It keeps the service's schema once it has it, compiles each query against
 * it, and reads the answer. When the service says the query was compiled for
 * other field definitions (it was upgraded), the schema is fetched again and
 * the query compiled again, once.
 *
 * An introspection query (`isIntrospection`) is answered here, from the
 * schema held (`introspect`): nothing but the schema is fetched for it.
 */
export class PqlClient {
  private published: PqlSchema | null = null;

  constructor(private readonly transport: PqlTransport, private readonly options: PqlClientOptions = {}) {}

  /** The schema in use, if one was fetched. */
  get schema(): PqlSchema | null {
    return this.published;
  }

  /**
   * Runs `text`. The result is always a GraphQL response: `{"data":...}`,
   * with `"errors"` when fields failed, or `{"errors":[...]}` when the query
   * does not compile or the service refused it. It rejects for a failure of
   * the transport (whatever the transport threw), a schema that cannot be
   * read (`PqlSchemaError`) or an answer that cannot be read
   * (`PqlAnswerError`).
   */
  async graphql(text: string, options?: PqlRunOptions): Promise<string> {
    const outcome = await this.tryGraphql(text, options);
    return outcome.kind === 'answer' ? outcome.json : requestError(outcome.message);
  }

  /**
   * `graphql`, telling a query that does not compile apart from one that was
   * answered: a caller with another way to send the text can then use it.
   */
  async tryGraphql(text: string, options?: PqlRunOptions): Promise<PqlOutcome> {
    const handlers = this.options.handlers;
    for (let attempt = 0; attempt < 2; ++attempt) {
      if (!this.published) this.published = await this.fetchSchema();
      const schema = this.published;
      // A question about the schema is answered from the schema: the
      // service has nothing that could.
      if (isIntrospection(text)) return { kind: 'answer', json: introspect(schema, text, { variables: options?.variables }) };
      let query: PqlQuery;
      try {
        query = compileQuery(schema, text, { ...options, handlers });
      } catch (e) {
        if (!(e instanceof PqlCompileError)) throw e;
        // A query that does not compile against a stale schema may compile
        // against the current one: ask before refusing it.
        if (attempt === 0 && !(await this.isCurrent())) continue;
        return { kind: 'notCompiled', message: e.toString(), error: e };
      }
      const answer = await this.transport({ kind: 'query', body: query.request });
      if (answer instanceof Uint8Array && answer.length === 1 && answer[0] === 2) {
        // The service was upgraded since the schema was fetched: get the
        // new one and compile again. If it publishes the schema already
        // held, compiling again would change nothing.
        if (attempt === 0 && !(await this.isCurrent())) continue;
        return {
          kind: 'answer',
          json: requestError(
            'the service refused the query as compiled for other field definitions than the ones it publishes',
          ),
        };
      }
      return { kind: 'answer', json: readAnswer(schema, query, answer, { handlers, plain: this.options.plain }) };
    }
    throw new PqlAnswerError("the service's schema changed while the query was being sent");
  }

  private async fetchSchema(): Promise<PqlSchema> {
    const bytes = await this.transport({ kind: 'schema' });
    try {
      return loadSchema(bytes);
    } catch (e) {
      throw new PqlSchemaError(`the service's schema cannot be read: ${describeError(e)}`, { cause: e });
    }
  }

  /** Whether the schema held is the one the service publishes now. When it is not, the new one replaces it. */
  private async isCurrent(): Promise<boolean> {
    const fresh = await this.fetchSchema();
    const current = this.published !== null && this.published.hash === fresh.hash;
    this.published = fresh;
    return current;
  }
}
