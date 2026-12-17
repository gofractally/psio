// pql-introspection.ts — introspection (`__schema`, `__type`), answered by
// the client from the schema it holds.
//
// A service executes pql and knows no names, so it cannot say what its types
// are called. The client can: it holds the service's published schema.
// `isIntrospection` tells a tool's introspection query (GraphiQL, a code
// generator) from one for the service, and `introspect` answers it.
//
// The port of rust/psio/src/graphql/introspection.rs. There, the
// introspection types are Rust objects and the query is compiled against
// *their* schema and executed by the service executor. Here the same schema
// of the introspection types is written down as data (`meta`), the query is
// compiled against it by the same compiler (so what is refused, and how, is
// the same), and the compiled units are walked over values that read the
// service's schema as the query selects them: a `__Type` is only a reference
// (the named type and the `NON_NULL` / `LIST` wrappers around it), so
// `fields { type { fields ... } }` goes as deep as the query does, which the
// compiler bounds (32 selection sets).
//
// The schema model has objects, unions and scalars, so those are the kinds
// reported; `enumValues`, `inputFields`, `interfaces` and the other fields of
// kinds that do not exist answer what the specification says they do for a
// type that is not of that kind. The introspection types themselves are not
// listed in `types`.

import {
  GraphqlParseError, parseGraphql, type GraphqlDocument, type GraphqlSelection,
} from './graphql-parser.js';
import {
  PqlCompileError, PqlSchema, compileDocument, requestError, type PqlArg, type PqlField, type PqlFieldType,
  type PqlQuery, type PqlVariables,
} from './pql.js';
import { PsszSchema, type IrAnyType, type PsszType } from './pssz.js';

const SET = 0x1000;
const ARGS = 0x2000;
const TYPENAME = 0x0fff;
/** What the Rust executor allows one query and one response (`Limits::default`). */
const MAX_UNITS = 8192;
const MAX_RESPONSE = 8 << 20;

const BUILT_IN_SCALARS = ['Int', 'Float', 'String', 'Boolean', 'ID'];
/** What stands for a type index that is not in the schema. */
const INVALID_TYPE = '__Invalid';
/** The name of the stand-in root type. */
const ROOT_TYPE = 'Query';
/** The stand-in root field a root introspection field is compiled as. */
const ROOT_FIELDS = new Map([['__schema', 'schema_'], ['__type', 'type_'], ['__typename', 'typename_']]);

// ── The schema of the introspection types ───────────────────────────────────

const ROOT = 0, SCHEMA = 1, TYPE = 2, FIELD = 3, INPUT_VALUE = 4, ENUM_VALUE = 5, DIRECTIVE = 6;

interface Meta {
  schema: PqlSchema;
  string: PsszType<string>;
}
let metaMemo: Meta | undefined;

function meta(): Meta {
  if (metaMemo) return metaMemo;
  const wire = new PsszSchema({
    String: { Custom: { type: { List: { Int: { bits: 8, isSigned: false } } }, id: 'utf8' } },
    Boolean: { Custom: { type: { Int: { bits: 1, isSigned: false } }, id: 'bool' } },
  });
  const ir = wire.ir;
  const stringIr: IrAnyType = ir.types[0].type;
  const booleanIr: IrAnyType = ir.types[1].type;
  const string: PqlFieldType = { type: 'Leaf', value: { name: 'String', wire: stringIr } };
  const boolean: PqlFieldType = { type: 'Leaf', value: { name: 'Boolean', wire: booleanIr } };
  const object = (value: number): PqlFieldType => ({ type: 'Object', value });
  const option = (value: PqlFieldType): PqlFieldType => ({ type: 'Option', value });
  const list = (value: PqlFieldType): PqlFieldType => ({ type: 'List', value });
  const field = (name: string, ty: PqlFieldType, args: PqlArg[] = []): PqlField => ({ name, ty, args, signature: 0n });
  const includeDeprecated: PqlArg[] = [{ name: 'includeDeprecated', ty: booleanIr, type_name: 'Boolean', optional: true }];
  const schema = new PqlSchema({
    ir,
    objects: [
      {
        name: ROOT_TYPE,
        slots: [
          field('schema_', object(SCHEMA)),
          field('type_', option(object(TYPE)), [{ name: 'name', ty: stringIr, type_name: 'String', optional: false }]),
          field('typename_', string),
        ],
      },
      {
        name: '__Schema',
        slots: [
          field('description', option(string)),
          field('types', list(object(TYPE))),
          field('queryType', object(TYPE)),
          field('mutationType', option(object(TYPE))),
          field('subscriptionType', option(object(TYPE))),
          field('directives', list(object(DIRECTIVE))),
        ],
      },
      {
        name: '__Type',
        slots: [
          field('kind', string),
          field('name', option(string)),
          field('description', option(string)),
          field('specifiedByURL', option(string)),
          field('fields', option(list(object(FIELD))), includeDeprecated),
          field('interfaces', option(list(object(TYPE)))),
          field('possibleTypes', option(list(object(TYPE)))),
          field('enumValues', option(list(object(ENUM_VALUE))), includeDeprecated),
          field('inputFields', option(list(object(INPUT_VALUE))), includeDeprecated),
          field('ofType', option(object(TYPE))),
        ],
      },
      {
        name: '__Field',
        slots: [
          field('name', string),
          field('description', option(string)),
          field('args', list(object(INPUT_VALUE)), includeDeprecated),
          field('type', object(TYPE)),
          field('isDeprecated', boolean),
          field('deprecationReason', option(string)),
        ],
      },
      {
        name: '__InputValue',
        slots: [
          field('name', string),
          field('description', option(string)),
          field('type', object(TYPE)),
          field('defaultValue', option(string)),
          field('isDeprecated', boolean),
          field('deprecationReason', option(string)),
        ],
      },
      {
        name: '__EnumValue',
        slots: [
          field('name', string),
          field('description', option(string)),
          field('isDeprecated', boolean),
          field('deprecationReason', option(string)),
        ],
      },
      {
        name: '__Directive',
        slots: [
          field('name', string),
          field('description', option(string)),
          field('locations', list(string)),
          field('isRepeatable', boolean),
          field('args', list(object(INPUT_VALUE)), includeDeprecated),
        ],
      },
    ],
    unions: [],
    query: ROOT,
    mutation: null,
    string: stringIr,
  }, 0);
  return (metaMemo = { schema, string: wire.type<string>('String') });
}

// ── The values ──────────────────────────────────────────────────────────────

type Named = { kind: 'SCALAR'; name: string } | { kind: 'OBJECT'; index: number } | { kind: 'UNION'; index: number };

/** `__Type`: a reference to a type of the service's schema. */
interface TypeNode {
  /** The wrappers around the named type, outermost first. */
  wrappers: ('NON_NULL' | 'LIST')[];
  named: Named;
}
interface InputValueNode {
  name: string;
  description: string | null;
  type: TypeNode;
}
interface DirectiveNode {
  name: string;
  description: string;
}

/** A value of an introspection object type: what the selection set under it is run against. */
interface Composite {
  node: unknown;
}
type Value = string | boolean | null | Composite | Value[];

const composite = (node: unknown): Composite => ({ node });
const named = (n: Named): TypeNode => ({ wrappers: [], named: n });

const objectName = (schema: PqlSchema, index: number): string => schema.objects[index]?.name ?? INVALID_TYPE;
const unionName = (schema: PqlSchema, index: number): string => schema.unions[index]?.name ?? INVALID_TYPE;

/** The type of a field: non-null unless it is an `Option`, and the same for the elements of a list. */
function typeOfField(ty: PqlFieldType): TypeNode {
  const wrappers: TypeNode['wrappers'] = [];
  let nullable = false;
  let found: Named;
  for (;;) {
    if (ty.type === 'Option') {
      nullable = true;
      ty = ty.value;
    } else if (ty.type === 'List') {
      if (!nullable) wrappers.push('NON_NULL');
      wrappers.push('LIST');
      nullable = false;
      ty = ty.value;
    } else {
      found =
        ty.type === 'Leaf' ? { kind: 'SCALAR', name: ty.value.name }
        : ty.type === 'Object' ? { kind: 'OBJECT', index: ty.value }
        : { kind: 'UNION', index: ty.value };
      break;
    }
  }
  if (!nullable) wrappers.push('NON_NULL');
  return { wrappers, named: found };
}

// White space as Rust's `char::is_whitespace` has it.
const WHITE = '\\t\\n\\v\\f\\r \\u0085\\u00a0\\u1680\\u2000-\\u200a\\u2028\\u2029\\u202f\\u205f\\u3000';
const TRIM = new RegExp(`^[${WHITE}]+|[${WHITE}]+$`, 'g');
const TRIM_TYPE = new RegExp(`^[${WHITE}\\[\\]!]+|[${WHITE}\\[\\]!]+$`, 'g');

/**
 * The type of an argument: its GraphQL type text (`Int`, `[String!]`) read
 * back, non-null on the outside unless the argument is optional. An
 * argument's named type is always a scalar: the model has no input objects.
 * Text that is not a type is reported as a scalar of that name.
 */
function typeOfArg(arg: PqlArg): TypeNode {
  const text = arg.type_name.replace(TRIM, '');
  const required = !arg.optional;
  const m = /^(\[*)([_0-9A-Za-z]+)(!?)((?:\]!?)*)$/.exec(text);
  if (!m || m[1].length > 16 || m[4].replace(/!/g, '').length !== m[1].length)
    return { wrappers: required ? ['NON_NULL'] : [], named: { kind: 'SCALAR', name: text } };
  const lists = m[1].length;
  // Whether each list is non-null, innermost first, as the text closes them.
  const listsNonNull = (m[4].match(/\]!?/g) ?? []).map((close) => close.length === 2);
  const wrappers: TypeNode['wrappers'] = [];
  listsNonNull.reverse().forEach((nonNull, depth) => {
    if (nonNull || (depth === 0 && required)) wrappers.push('NON_NULL');
    wrappers.push('LIST');
  });
  if (m[3] === '!' || (lists === 0 && required)) wrappers.push('NON_NULL');
  return { wrappers, named: { kind: 'SCALAR', name: m[2] } };
}

/** The scalars of a schema that GraphQL does not define: the distinct leaf names of its fields and arguments, in the order they first appear. */
export function customScalars(schema: PqlSchema): string[] {
  const names: string[] = [];
  const add = (name: string) => {
    if (
      name !== '' && !BUILT_IN_SCALARS.includes(name) && !names.includes(name) &&
      !schema.objects.some((object) => object.name === name) && !schema.unions.some((union) => union.name === name)
    )
      names.push(name);
  };
  for (const object of schema.objects)
    for (const field of object.slots) {
      if (!field) continue;
      let ty = field.ty;
      while (ty.type === 'Option' || ty.type === 'List') ty = ty.value;
      if (ty.type === 'Leaf') add(ty.value.name);
      for (const arg of field.args) add(arg.type_name.replace(TRIM_TYPE, ''));
    }
  return names;
}

/** Every scalar of the schema: GraphQL's own, then the service's. */
const scalars = (schema: PqlSchema): string[] => [...BUILT_IN_SCALARS, ...customScalars(schema)];

/** One field of one introspection object, read from the service's schema. */
function resolve(schema: PqlSchema, object: number, name: string, node: unknown, args: Map<string, unknown>): Value {
  switch (object) {
    case ROOT:
      switch (name) {
        case 'schema_':
          return composite(null);
        case 'type_': {
          const wanted = args.get('name');
          let index = schema.objects.findIndex((o) => o.name === wanted);
          if (index >= 0) return composite(named({ kind: 'OBJECT', index }));
          index = schema.unions.findIndex((u) => u.name === wanted);
          if (index >= 0) return composite(named({ kind: 'UNION', index }));
          const scalar = scalars(schema).find((s) => s === wanted);
          return scalar === undefined ? null : composite(named({ kind: 'SCALAR', name: scalar }));
        }
        case 'typename_':
          return objectName(schema, schema.query);
      }
      break;
    case SCHEMA:
      switch (name) {
        case 'description':
        case 'subscriptionType':
          return null;
        case 'types':
          // The object types and the unions in schema order, then the scalars.
          return [
            ...schema.objects.map((_, index): Named => ({ kind: 'OBJECT', index })),
            ...schema.unions.map((_, index): Named => ({ kind: 'UNION', index })),
            ...scalars(schema).map((scalar): Named => ({ kind: 'SCALAR', name: scalar })),
          ].map((n) => composite(named(n)));
        case 'queryType':
          return composite(named({ kind: 'OBJECT', index: schema.query }));
        case 'mutationType':
          return schema.mutation === null ? null : composite(named({ kind: 'OBJECT', index: schema.mutation }));
        case 'directives': {
          // The directives the compiler knows.
          const directives: DirectiveNode[] = [
            { name: 'skip', description: 'Leaves out the field or fragment when `if` is true.' },
            { name: 'include', description: 'Keeps the field or fragment only when `if` is true.' },
          ];
          return directives.map(composite);
        }
      }
      break;
    case TYPE: {
      const type = node as TypeNode;
      const bare = type.wrappers.length === 0;
      const n = type.named;
      switch (name) {
        case 'kind':
          return bare ? n.kind : type.wrappers[0];
        case 'name':
          if (!bare) return null;
          return n.kind === 'SCALAR' ? n.name : n.kind === 'OBJECT' ? objectName(schema, n.index) : unionName(schema, n.index);
        case 'description':
          // What `describeSchema` gave the schema; a schema just loaded says nothing.
          if (!bare) return null;
          if (n.kind === 'SCALAR') return schema.scalars.find((said) => said.name === n.name)?.description ?? null;
          return (n.kind === 'OBJECT' ? schema.objects[n.index] : schema.unions[n.index])?.description ?? null;
        case 'specifiedByURL':
          return bare && n.kind === 'SCALAR' ? (schema.scalars.find((said) => said.name === n.name)?.specifiedBy ?? null) : null;
        case 'enumValues':
        case 'inputFields':
          return null;
        case 'fields': {
          // The fields of an object, in slot order; hidden slots are not
          // fields. A deprecated one is among them only when
          // `includeDeprecated` is true.
          const described = bare && n.kind === 'OBJECT' ? schema.objects[n.index] : undefined;
          const all = args.get('includeDeprecated') === true;
          return described
            ? described.slots.filter((f): f is PqlField => f !== null && (all || typeof f.deprecation !== 'string')).map(composite)
            : null;
        }
        case 'interfaces':
          // An object implements no interfaces (the model has none): an empty list.
          return bare && n.kind === 'OBJECT' ? [] : null;
        case 'possibleTypes': {
          const union = bare && n.kind === 'UNION' ? schema.unions[n.index] : undefined;
          return union ? union.members.map((index) => composite(named({ kind: 'OBJECT', index }))) : null;
        }
        case 'ofType':
          // What a NON_NULL or a LIST wraps: this reference without its outermost wrapper.
          return bare ? null : composite({ wrappers: type.wrappers.slice(1), named: n } satisfies TypeNode);
      }
      break;
    }
    case FIELD: {
      const field = node as PqlField;
      switch (name) {
        case 'name':
          return field.name;
        case 'description':
          return field.description ?? null;
        case 'deprecationReason':
          return field.deprecation ?? null;
        case 'args':
          return field.args.map((arg) =>
            composite({ name: arg.name, description: arg.description ?? null, type: typeOfArg(arg) } satisfies InputValueNode));
        case 'type':
          return composite(typeOfField(field.ty));
        case 'isDeprecated':
          return typeof field.deprecation === 'string';
      }
      break;
    }
    case INPUT_VALUE: {
      const input = node as InputValueNode;
      switch (name) {
        case 'name':
          return input.name;
        case 'type':
          return composite(input.type);
        case 'isDeprecated':
          return false;
        case 'description':
          return input.description;
        case 'defaultValue':
        case 'deprecationReason':
          return null;
      }
      break;
    }
    case DIRECTIVE: {
      const directive = node as DirectiveNode;
      switch (name) {
        case 'name':
          return directive.name;
        case 'description':
          return directive.description;
        case 'locations':
          return ['FIELD', 'FRAGMENT_SPREAD', 'INLINE_FRAGMENT'];
        case 'isRepeatable':
          return false;
        case 'args':
          // `@skip` and `@include` each take `if: Boolean!`.
          return [composite({
            name: 'if', description: null, type: { wrappers: ['NON_NULL'], named: { kind: 'SCALAR', name: 'Boolean' } },
          } satisfies InputValueNode)];
      }
      break;
    }
    // `__EnumValue`: the model has no enums, so there is never a value of this type.
  }
  throw new Error(`introspection: no field "${name}"`);
}

// ── The walk ────────────────────────────────────────────────────────────────

class TooLarge extends Error {}

/** Runs a query compiled against the introspection schema: its units, over values read from `schema`. */
function run(schema: PqlSchema, query: PqlQuery): string {
  const { schema: types, string } = meta();
  const pql = query.pql;
  const count = pql[4] | (pql[5] << 8);
  const heapAt = 8 + 2 * count;
  const unit = (at: number): number => pql[8 + 2 * at] | (pql[9 + 2 * at] << 8);
  const keyOf = new Map<number, string>();
  query.units.forEach((at, i) => keyOf.set(at, string.valueToJson(query.keys[i])));
  const out: string[] = [];
  let size = 0;
  const push = (text: string) => {
    size += text.length;
    if (size > MAX_RESPONSE) throw new TooLarge();
    out.push(text);
  };
  // ignoreBOM: U+FEFF at the start of a name is a character of it.
  const decoder = new TextDecoder('utf-8', { ignoreBOM: true });

  const write = (value: Value, ty: PqlFieldType, begin: number, end: number): void => {
    if (value === null) push('null');
    else if (typeof value === 'string') push(string.valueToJson(value));
    else if (typeof value === 'boolean') push(value ? 'true' : 'false');
    else if (Array.isArray(value)) {
      push('[');
      value.forEach((item, i) => {
        if (i > 0) push(',');
        write(item, ty, begin, end);
      });
      push(']');
    } else {
      while (ty.type === 'Option' || ty.type === 'List') ty = ty.value;
      set(ty.value as number, value.node, begin, end);
    }
  };
  const set = (object: number, node: unknown, begin: number, end: number): void => {
    const described = types.objects[object];
    push('{');
    let at = begin;
    while (at < end) {
      const start = at;
      const u = unit(at++);
      if (start > begin) push(',');
      push(keyOf.get(start) ?? '"?"');
      push(':');
      if ((u & 0x0fff) === TYPENAME) {
        push(string.valueToJson(described.name));
        continue;
      }
      const field = described.slots[u & 0x0fff]!;
      let length = 0;
      if (u & SET) length = unit(at++);
      const args = new Map<string, unknown>();
      if (u & ARGS)
        for (;;) {
          const arg = unit(at++);
          const name = field.args[(arg >> 10) & 31].name;
          const src = (arg >> 8) & 3;
          if (src === 0) args.set(name, arg & 0xff);
          else if (src === 2) args.set(name, null);
          else {
            const offset = heapAt + unit(at++);
            // `name: String` is read: a byte count, then the text. And
            // `includeDeprecated: Boolean`: one byte.
            if (name === 'name') {
              const n = pql[offset] | (pql[offset + 1] << 8);
              args.set(name, decoder.decode(pql.subarray(offset + 2, offset + 2 + n)));
            } else if (name === 'includeDeprecated') args.set(name, pql[offset] === 1);
          }
          if (arg & 0x8000) break;
        }
      write(resolve(schema, object, field.name, node, args), field.ty, at, at + length);
      at += length;
    }
    push('}');
  };
  push('{"data":');
  set(ROOT, null, 0, count);
  push('}');
  return out.join('');
}

// ── The document ────────────────────────────────────────────────────────────

/** How many fragments may spread one another at the root before the document is not taken for an introspection query. */
const MAX_SPREADS = 32;

function documentIsIntrospection(doc: GraphqlDocument): boolean {
  if (doc.operations.length !== 1 || doc.operations[0].kind !== 'query') return false;
  let found = false;
  const spreading: string[] = [];
  // Whether every root field under `selections` is an introspection field.
  const only = (selections: GraphqlSelection[]): boolean =>
    selections.every((selection) => {
      switch (selection.kind) {
        case 'Field':
          found = true;
          return ROOT_FIELDS.has(selection.name);
        case 'InlineFragment':
          return only(selection.selection);
        case 'FragmentSpread': {
          const fragment = doc.fragments.find((f) => f.name === selection.name);
          if (!fragment || spreading.length >= MAX_SPREADS || spreading.includes(selection.name)) return false;
          spreading.push(selection.name);
          const all = only(fragment.selection);
          spreading.pop();
          return all;
        }
      }
    });
  return only(doc.operations[0].selection) && found;
}

// Renames the root introspection fields under `selections` to the fields of
// the stand-in root, keeping each response key: a field with no alias gets
// its own name as one. A type condition naming the service's query type
// becomes the stand-in root's name.
function rewriteRoot(selections: GraphqlSelection[], queryType: string): void {
  for (const selection of selections) {
    if (selection.kind === 'Field') {
      const standIn = ROOT_FIELDS.get(selection.name);
      if (standIn !== undefined) {
        selection.alias ??= selection.name;
        selection.name = standIn;
      }
    } else if (selection.kind === 'InlineFragment') {
      if (selection.typeCondition === queryType) selection.typeCondition = ROOT_TYPE;
      rewriteRoot(selection.selection, queryType);
    }
    // A fragment spread: the fragment it names is rewritten where it is defined.
  }
}

function parsed(text: string): GraphqlDocument | GraphqlParseError {
  try {
    return parseGraphql(text);
  } catch (e) {
    if (e instanceof GraphqlParseError) return e;
    throw e;
  }
}

/**
 * Whether `text` is an introspection query: a document with one operation,
 * a query, whose root fields (through fragments) are all `__schema`,
 * `__type` or `__typename`. Such a query is answered by `introspect`, not
 * sent to the service.
 *
 * `false` for text that does not parse, for a document with several
 * operations, and for a query that mixes introspection with the service's
 * own fields (the compiler refuses that one, saying why).
 */
export function isIntrospection(text: string): boolean {
  const doc = parsed(text);
  return !(doc instanceof GraphqlParseError) && documentIsIntrospection(doc);
}

/**
 * The GraphQL response to the introspection query `text`, answered from
 * `schema`: `{"data":{...}}`, or `{"errors":[...]}` when the text is not a
 * valid introspection query. It does not throw.
 */
export function introspect(schema: PqlSchema, text: string, options?: { variables?: PqlVariables }): string {
  try {
    const doc = parsed(text);
    if (doc instanceof GraphqlParseError) return requestError(doc.toString());
    if (!documentIsIntrospection(doc))
      return requestError(
        'Not an introspection query: one query that selects only "__schema", "__type" or "__typename".',
      );
    const queryType = objectName(schema, schema.query);
    for (const operation of doc.operations) rewriteRoot(operation.selection, queryType);
    // A fragment on the service's query type can only be spread at the root.
    for (const fragment of doc.fragments)
      if (fragment.typeCondition === queryType) {
        fragment.typeCondition = ROOT_TYPE;
        rewriteRoot(fragment.selection, queryType);
      }
    let query: PqlQuery;
    try {
      query = compileDocument(meta().schema, doc, { variables: options?.variables });
    } catch (e) {
      if (!(e instanceof PqlCompileError)) throw e;
      // The stand-in root's field names are an implementation detail: an
      // error names the fields as the query wrote them.
      return requestError(
        e.toString().replaceAll('"schema_"', '"__schema"').replaceAll('"type_"', '"__type"')
          .replaceAll('"typename_"', '"__typename"'),
      );
    }
    if ((query.pql[4] | (query.pql[5] << 8)) > MAX_UNITS)
      return requestError('the query is larger than this service allows');
    try {
      return run(schema, query);
    } catch (e) {
      if (e instanceof TooLarge) return requestError('the response is larger than this service allows');
      throw e;
    }
  } catch (e) {
    return requestError(`The introspection query cannot be answered: ${e instanceof Error ? e.message : String(e)}`);
  }
}
