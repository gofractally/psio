// pql-text.ts — a schema and a compiled query, back as text.
//
// Both are client-side and need nothing but a `PqlSchema` (the port of
// rust/psio/src/graphql/text.rs):
//
// * `toGraphql` writes the GraphQL text of a compiled query: the slots of its
//   pql become field names again, its response keys become aliases, and its
//   argument values become literals. Compiling that text gives the same pql
//   and the same keys, so a query that was stored or sent as bytes can be
//   shown, logged or edited. The parameters of a prepared query are written
//   as its variables again.
// * `toSdl` writes the schema in GraphQL's schema definition language, with
//   what is said about it (descriptions, `@deprecated`, `@specifiedBy`);
//   `describeSchema` reads those back from the text into a schema that was
//   loaded from bytes, which carry none.
//
// pql and keys may come from anywhere, so every unit, heap offset and schema
// index is checked, and nesting is bounded: `toGraphql` throws a
// `PqlTextError` and nothing else.

import { PqlError, pqlArgCodec, type PqlArg, type PqlField, type PqlFieldType, type PqlQuery, type PqlSchema } from './pql.js';
import { PQL_PARAM_DEFAULT, PQL_PARAM_REQUIRED, resolveWire, sameWire } from './pql-wire.js';
import { customScalars } from './pql-introspection.js';
import { parseGraphqlSchema, type GraphqlDirective } from './graphql-parser.js';
import { defaultReadLimits, type IrAnyType, type IrMember, type PsszCustomHandlers, type PsszReadLimits } from './pssz.js';

const SET = 0x1000;
const ARGS = 0x2000;
const ON = 0x4000;
const TYPENAME = 0x0fff;

/** What stands for a type index that is not in the schema. */
const INVALID_TYPE = '__Invalid';
/**
 * The deepest nesting of selection sets and type conditions `toGraphql`
 * follows. The compiler nests selection sets 33 deep at most, each possibly
 * under a type condition; garbled pql can claim more.
 */
const MAX_NESTING = 72;
const MALFORMED = 'malformed pql';
const NAME = /^[_A-Za-z][_0-9A-Za-z]*$/;

/** pql (or its keys) that is not a well-formed query against the schema. */
export class PqlTextError extends PqlError {
  constructor(message: string, options?: { cause?: unknown }) {
    super(message, options);
    this.name = 'PqlTextError';
  }
}

function fail(message: string, cause?: unknown): never {
  throw new PqlTextError(message, cause === undefined ? undefined : { cause });
}

const objectName = (schema: PqlSchema, index: number): string => schema.objects[index]?.name ?? INVALID_TYPE;
const unionName = (schema: PqlSchema, index: number): string => schema.unions[index]?.name ?? INVALID_TYPE;

// ── SDL ─────────────────────────────────────────────────────────────────────

/** A field's type as GraphQL writes it: non-null unless it is an `Option`, and the same for the elements of a list. */
function sdlType(schema: PqlSchema, ty: PqlFieldType): string {
  let out = '';
  // The closers of the lists that are open, outermost first.
  const closers: string[] = [];
  let nullable = false;
  for (;;) {
    if (ty.type === 'Option') {
      nullable = true;
      ty = ty.value;
    } else if (ty.type === 'List') {
      out += '[';
      closers.push(nullable ? ']' : ']!');
      nullable = false;
      ty = ty.value;
    } else {
      out +=
        ty.type === 'Leaf' ? ty.value.name : ty.type === 'Object' ? objectName(schema, ty.value) : unionName(schema, ty.value);
      if (!nullable) out += '!';
      break;
    }
  }
  return out + closers.reverse().join('');
}

/** What a field is `@deprecated` with when the directive gives no reason. */
const NO_REASON = 'No longer supported';

const CONTROL = /[\u0000-\u001f\u007f]/;
const NOT_PLAIN = /["\\\u0000-\u001f\u007f]/;
const BLANK = /^[ \t]*$/;

/** `text` as a GraphQL string in quotes, everything that needs it escaped. */
function sdlString(text: string): string {
  let out = '"';
  for (const c of text) {
    const code = c.codePointAt(0)!;
    if (c === '"') out += '\\"';
    else if (c === '\\') out += '\\\\';
    else if (c === '\n') out += '\\n';
    else if (c === '\r') out += '\\r';
    else if (c === '\t') out += '\\t';
    else if (code < 0x20 || code === 0x7f) out += `\\u${code.toString(16).toUpperCase().padStart(4, '0')}`;
    else out += c;
  }
  return `${out}"`;
}

/**
 * Whether a block string can hold `text` exactly: reading one drops blank
 * lines at either end and the indentation its lines share, takes `\r` for a
 * line end, and has no escape for a control character. (A line of spaces
 * only is written empty, so a text with one does not fit either.)
 */
function fitsBlockString(text: string): boolean {
  const lines = text.split('\n');
  return (
    !BLANK.test(lines[0]) &&
    !BLANK.test(lines[lines.length - 1]) &&
    !lines.some((line) => line !== '' && BLANK.test(line)) &&
    !CONTROL.test(text.replace(/[\n\t]/g, '')) &&
    // Written, every line is indented alike; one that is not blank and has
    // no indentation of its own keeps the others' from being taken.
    lines.some((line) => !BLANK.test(line) && line[0] !== ' ' && line[0] !== '\t')
  );
}

/**
 * A description, as GraphQL has it before what it describes: on its own
 * line(s) at `indent`. One line with no quote or backslash in it is a
 * string; anything else a block string, with a `"""` inside written
 * `\"""`. A text a block string cannot hold exactly is a string with
 * escapes. (Rust `text::sdl_description`: the same text, byte for byte.)
 */
function sdlDescription(text: string, indent: string, out: string[]): void {
  if (!NOT_PLAIN.test(text) || !fitsBlockString(text)) {
    out.push(indent, sdlString(text), '\n');
    return;
  }
  out.push(indent, '"""\n');
  for (const line of text.replaceAll('"""', '\\"""').split('\n')) out.push(line === '' ? '' : indent + line, '\n');
  out.push(indent, '"""\n');
}

/**
 * The schema in GraphQL's schema definition language.
 *
 * In order: a `schema { .. }` block when the roots are not the types named
 * `Query` and `Mutation`; a `scalar` for each leaf name GraphQL does not
 * define, in order of first use; each object type in schema order with its
 * fields in slot order (hidden slots are left out); each union. The text
 * depends on the schema alone, so equal schemas give equal text.
 *
 * What is said about the schema (`describeSchema`) is written the way
 * GraphQL has it: a description before the type, field, argument or scalar
 * it describes, `@deprecated(reason: "..")` after a deprecated field,
 * `@specifiedBy(url: "..")` after a scalar that has a specification. The
 * arguments of a field are written one per line when one of them has a
 * description. A schema with nothing said about it (one just loaded) is
 * written exactly as it was before there were descriptions.
 */
export function toSdl(schema: PqlSchema): string {
  const out: string[] = [];
  const query = objectName(schema, schema.query);
  const mutation = schema.mutation === null ? null : objectName(schema, schema.mutation);
  // Without a `schema` block the roots are found by name, so one is needed
  // when a root has another name, and when a type that is not the mutation
  // root is named `Mutation`.
  const byName =
    query === 'Query' &&
    (mutation !== null ? mutation === 'Mutation' : !schema.objects.some((object) => object.name === 'Mutation'));
  if (!byName) {
    out.push('schema {\n  query: ', query);
    if (mutation !== null) out.push('\n  mutation: ', mutation);
    out.push('\n}\n\n');
  }
  for (const scalar of customScalars(schema)) {
    const doc = schema.scalars.find((said) => said.name === scalar);
    if (typeof doc?.description === 'string') sdlDescription(doc.description, '', out);
    out.push('scalar ', scalar);
    if (typeof doc?.specifiedBy === 'string') out.push(' @specifiedBy(url: ', sdlString(doc.specifiedBy), ')');
    out.push('\n\n');
  }
  for (const object of schema.objects) {
    if (typeof object.description === 'string') sdlDescription(object.description, '', out);
    out.push('type ', object.name);
    const fields = object.slots.filter((f): f is PqlField => f !== null);
    if (fields.length === 0) {
      // `type X {}` is not SDL; a type with no fields is written bare.
      out.push('\n\n');
      continue;
    }
    out.push(' {\n');
    for (const field of fields) {
      if (typeof field.description === 'string') sdlDescription(field.description, '  ', out);
      out.push('  ', field.name);
      const written = (arg: PqlArg) => `${arg.name}: ${arg.type_name}${arg.optional ? '' : '!'}`;
      if (field.args.some((arg) => typeof arg.description === 'string')) {
        // One per line when one is described, else on the field's line.
        out.push('(');
        for (const arg of field.args) {
          out.push('\n');
          if (typeof arg.description === 'string') sdlDescription(arg.description, '    ', out);
          out.push('    ', written(arg));
        }
        out.push('\n  )');
      } else if (field.args.length > 0) out.push('(', field.args.map(written).join(', '), ')');
      out.push(': ', sdlType(schema, field.ty));
      if (typeof field.deprecation === 'string') out.push(' @deprecated(reason: ', sdlString(field.deprecation), ')');
      out.push('\n');
    }
    out.push('}\n\n');
  }
  for (const union of schema.unions) {
    if (typeof union.description === 'string') sdlDescription(union.description, '', out);
    out.push('union ', union.name);
    union.members.forEach((member, i) => out.push(i === 0 ? ' = ' : ' | ', objectName(schema, member)));
    out.push('\n\n');
  }
  // One newline at the end, not two.
  let text = out.join('');
  while (text.endsWith('\n\n')) text = text.slice(0, -1);
  return text;
}

/** The string a directive gives its argument `name`: `undefined` without the directive, `null` without the argument. */
function directiveText(directives: GraphqlDirective[], directive: string, name: string): string | null | undefined {
  const found = directives.find((d) => d.name === directive);
  if (!found) return undefined;
  for (const argument of found.arguments)
    if (argument.name === name && argument.value.kind === 'String') return argument.value.value;
  return null;
}

/** Takes away everything said about `schema`: every description, deprecation and specification URL. */
export function undescribeSchema(schema: PqlSchema): void {
  for (const object of schema.objects) {
    delete object.description;
    for (const field of object.slots) {
      if (!field) continue;
      delete field.description;
      delete field.deprecation;
      for (const arg of field.args) delete arg.description;
    }
  }
  for (const union of schema.unions) delete union.description;
  schema.scalars = [];
}

/**
 * Gives `schema` what its SDL text says about it: the descriptions of its
 * types, fields, arguments and scalars, `@deprecated` on its fields and
 * `@specifiedBy` on its scalars. What was said before is replaced.
 *
 * This is how a schema loaded from its bytes (`loadSchema`), which carry no
 * descriptions, gets them: from the text the service's own `to_sdl` wrote.
 * For a schema and that text, `toSdl` of the result is the text again.
 * `toSdl`, introspection and the types `artifactTypes` writes then have
 * them; nothing a query is compiled from or checked with changes.
 *
 * Only what is said is taken: the text is matched by name, a definition
 * the schema does not have is passed over, and the types written in the
 * text are not compared with the schema's. Throws a `GraphqlParseError`
 * for text that is not SDL, and then says nothing new. (Rust
 * `GqlSchema::describe`.)
 */
export function describeSchema(schema: PqlSchema, sdl: string): void {
  const document = parseGraphqlSchema(sdl);
  undescribeSchema(schema);
  for (const definition of document.definitions) {
    if (definition.kind === 'type') {
      const object = schema.objects.find((o) => o.name === definition.name);
      if (!object) continue;
      if (definition.description !== null) object.description = definition.description;
      for (const described of definition.fields) {
        const field = object.slots.find((f) => f !== null && f.name === described.name);
        if (!field) continue;
        if (described.description !== null) field.description = described.description;
        const reason = directiveText(described.directives, 'deprecated', 'reason');
        if (reason !== undefined) field.deprecation = reason ?? NO_REASON;
        for (const argument of described.arguments) {
          const arg = field.args.find((a) => a.name === argument.name);
          if (arg && argument.description !== null) arg.description = argument.description;
        }
      }
    } else if (definition.kind === 'union') {
      const union = schema.unions.find((u) => u.name === definition.name);
      if (union && definition.description !== null) union.description = definition.description;
    } else if (definition.kind === 'scalar') {
      const specifiedBy = directiveText(definition.directives, 'specifiedBy', 'url') ?? null;
      if ((definition.description !== null || specifiedBy !== null) && !schema.scalars.some((s) => s.name === definition.name))
        schema.scalars.push({ name: definition.name, description: definition.description, specifiedBy });
    }
    // (The model has no interfaces, enums or input objects.)
  }
}

// ── pql to GraphQL ──────────────────────────────────────────────────────────

/** Where a JSON value being written as a GraphQL literal is, in its type. */
type Inside =
  /** An object: the members of its type, when it is a record. */
  | { kind: 'object'; members: readonly IrMember[] | null }
  /** A list whose elements have one type. */
  | { kind: 'list'; element: IrAnyType | null }
  /** A tuple: the types of its elements, and the next one's index. */
  | { kind: 'tuple'; members: readonly IrAnyType[]; next: number };

/** The type a value of `ty` is written as: through aliases, optionals and boxes, none of which the text shows. */
function writtenType(types: readonly IrMember[], ty: IrAnyType | null | undefined): IrAnyType | null {
  for (let i = 0; i < 64 && ty; ++i) {
    const resolved = resolveWire(types, ty);
    if (!resolved) return null;
    const node = resolved.value;
    if (node.type === 'Option') ty = node.value.type;
    else if (node.type === 'Custom' && node.value.id === 'box') ty = node.value.type;
    else return resolved;
  }
  return null;
}

/**
 * The JSON text `json`, a value of the type `ty`, as a GraphQL literal: an
 * object's member names are written bare, and so is the name of an enum's
 * value (`RED`, not `"RED"`: an enum literal is what GraphQL takes for an
 * enum), and an integer that I-JSON writes as a string (one past 2^53) is an
 * integer again. Everything else is as JSON has it. A scan with a stack,
 * not a recursive parser.
 */
function graphqlValue(types: readonly IrMember[], ty: IrAnyType, json: string, out: string[]): void {
  const inside: Inside[] = [];
  // The type of the value that comes next.
  let expect = writtenType(types, ty);
  let keyNext = false;
  let at = 0;
  // The type of the next element of the list or tuple a value is in (an
  // object's next value has the type its key says).
  const elementType = (): IrAnyType | null => {
    const top = inside[inside.length - 1];
    if (!top || top.kind === 'object') return null;
    if (top.kind === 'list') return writtenType(types, top.element);
    return writtenType(types, top.members[top.next++]);
  };
  while (at < json.length) {
    const c = json[at];
    if (c === '"') {
      const start = at++;
      for (;;) {
        if (at >= json.length) fail('an argument value that is not JSON');
        if (json[at] === '\\') at += 2;
        else if (json[at] === '"') break;
        else at += 1;
      }
      at += 1;
      const text = json.slice(start, at);
      const name = text.slice(1, -1);
      if (keyNext) {
        if (!NAME.test(name)) fail(`an argument has a member named ${text}, which GraphQL cannot write`);
        out.push(name);
        keyNext = false;
        const top = inside[inside.length - 1];
        expect =
          top?.kind === 'object' && top.members ? writtenType(types, top.members.find((m) => m.name === name)?.type) : null;
      } else if (
        expect?.value.type === 'Enum' && NAME.test(name) && name !== 'true' && name !== 'false' && name !== 'null' &&
        expect.value.value.members.some((member) => member.name === name)
      )
        out.push(name);
      // I-JSON has an integer past 2^53 as a string; GraphQL has it as the integer it is.
      else if (expect?.value.type === 'Int' && /^-?[0-9]+$/.test(name)) out.push(name);
      else out.push(text);
    } else if (c === '{' || c === '[') {
      const node = expect?.value;
      if (c === '{')
        inside.push({ kind: 'object', members: node && (node.type === 'Struct' || node.type === 'Object') ? node.value.members : null });
      else if (node && (node.type === 'List' || node.type === 'BoundedList' || node.type === 'Array'))
        inside.push({ kind: 'list', element: node.value.type });
      else if (node && node.type === 'Tuple') inside.push({ kind: 'tuple', members: node.value.members, next: 0 });
      else inside.push({ kind: 'list', element: null });
      keyNext = c === '{';
      expect = elementType();
      out.push(c);
      at += 1;
    } else if (c === '}' || c === ']') {
      inside.pop();
      keyNext = false;
      expect = null;
      out.push(c);
      at += 1;
    } else if (c === ',') {
      keyNext = inside[inside.length - 1]?.kind === 'object';
      expect = elementType();
      out.push(', ');
      at += 1;
    } else if (c === ':') {
      out.push(': ');
      at += 1;
    } else {
      // A number or a word: up to the next structural character.
      const start = at;
      while (at < json.length && !'"{}[],:'.includes(json[at])) at += 1;
      out.push(json.slice(start, at).trim());
    }
  }
}

function compositeOf(ty: PqlFieldType): { type: 'Object' | 'Union'; value: number } | null {
  for (;;) {
    if (ty.type === 'Leaf') return null;
    if (ty.type === 'Object' || ty.type === 'Union') return ty;
    ty = ty.value;
  }
}

class Writer {
  readonly out: string[] = [];
  key = 0;

  constructor(
    private readonly schema: PqlSchema,
    private readonly units: Uint8Array,
    private readonly heap: Uint8Array,
    private readonly keys: readonly string[],
    private readonly handlers: PsszCustomHandlers | undefined,
    /** The parameter table: 4 bytes per parameter. */
    private readonly parameters: Uint8Array,
    /** The parameters' names, when they are known. */
    private readonly names: readonly { name: string }[],
  ) {
    this.used = new Array<PqlArg | null>(parameters.length / 4).fill(null);
  }

  /** Per parameter, the argument that first uses it: its type is the parameter's. */
  private readonly used: (PqlArg | null)[];

  /** The unit at `at`, which must be inside the set that ends at `end`. */
  private unit(at: number, end: number): number {
    if (at >= end || 2 * at + 2 > this.units.length) fail(MALFORMED);
    return this.units[2 * at] | (this.units[2 * at + 1] << 8);
  }

  private indent(depth: number): void {
    this.out.push('  '.repeat(depth));
  }

  /** Writes the next response key as an alias, unless it is `name`. */
  private alias(name: string): void {
    if (this.key >= this.keys.length) fail('fewer keys than fields');
    const key = this.keys[this.key++];
    if (key !== name) {
      if (typeof key !== 'string' || !NAME.test(key)) fail(`the response key ${JSON.stringify(key)} is not a GraphQL name`);
      this.out.push(key, ': ');
    }
  }

  /** The selection set `[begin, end)` on an object type, as `{ ... }`. */
  set(objectIndex: number, begin: number, end: number, depth: number): void {
    if (depth > MAX_NESTING) fail('selection sets nested too deeply');
    if (begin >= end) fail('an empty selection set');
    const object = this.schema.objects[objectIndex];
    if (!object) fail(MALFORMED);
    this.out.push('{\n');
    let at = begin;
    while (at < end) {
      const unit = this.unit(at++, end);
      if (unit & 0xc000) fail(MALFORMED);
      this.indent(depth + 1);
      if ((unit & 0x0fff) === TYPENAME) {
        if (unit & (SET | ARGS)) fail(MALFORMED);
        this.alias('__typename');
        this.out.push('__typename\n');
        continue;
      }
      const field = object.slots[unit & 0x0fff];
      if (!field) fail('no such field');
      this.alias(field.name);
      this.out.push(field.name);
      const child = compositeOf(field.ty);
      if ((child !== null) !== ((unit & SET) !== 0)) fail('a selection set exactly where a field is an object');
      const length = unit & SET ? this.unit(at++, end) : 0;
      if (unit & ARGS) at = this.arguments(field, at, end);
      else if (field.args.some((arg) => !arg.optional)) fail('a required argument is missing');
      if (length > end - at) fail('a selection set longer than its parent');
      if (child) {
        this.out.push(' ');
        if (child.type === 'Object') this.set(child.value, at, at + length, depth + 1);
        else this.union(child.value, at, at + length, depth + 1);
      }
      at += length;
      this.out.push('\n');
    }
    this.indent(depth);
    this.out.push('}');
  }

  /**
   * The selection `[begin, end)` on a union: one `... on Member { ... }` per
   * block. The compiler copies what was selected on the union itself
   * (`__typename`) into every member, so writing each member's set in full
   * says the same thing.
   */
  private union(unionIndex: number, begin: number, end: number, depth: number): void {
    if (depth > MAX_NESTING) fail('selection sets nested too deeply');
    if (begin >= end) fail('an empty selection set');
    const union = this.schema.unions[unionIndex];
    if (!union) fail(MALFORMED);
    this.out.push('{\n');
    let last = -1;
    let at = begin;
    while (at < end) {
      const unit = this.unit(at++, end);
      const index = unit & 0x0fff;
      if ((unit & 0xf000) !== ON || index <= last) fail('a union needs one type condition per member, in order');
      last = index;
      if (index >= union.members.length) fail('no such member of the union');
      const member = union.members[index];
      const length = this.unit(at++, end);
      if (length > end - at) fail('a selection set longer than its parent');
      const described = this.schema.objects[member];
      if (!described) fail(MALFORMED);
      this.indent(depth + 1);
      this.out.push('... on ', described.name, ' ');
      this.set(member, at, at + length, depth + 1);
      this.out.push('\n');
      at += length;
    }
    this.indent(depth);
    this.out.push('}');
  }

  /** The argument units at `at`, as `(name: value, ...)`; returns the unit after them. */
  private arguments(field: PqlField, at: number, end: number): number {
    const given = new Set<number>();
    this.out.push('(');
    for (;;) {
      const unit = this.unit(at++, end);
      const index = (unit >> 10) & 31;
      const arg = field.args[index];
      if (!arg) fail('no such argument');
      if (given.has(index)) fail('an argument given twice');
      if (given.size > 0) this.out.push(', ');
      given.add(index);
      this.out.push(arg.name, ': ');
      switch ((unit >> 8) & 3) {
        case 0:
          // The compiler puts a value in the unit only for an integer
          // type; for any other the text would not compile.
          if (!this.codec(arg).smallInt) fail('an immediate for an argument that is not an integer');
          this.out.push(String(unit & 0xff));
          break;
        case 1:
          this.heapValue(arg, this.unit(at++, end));
          break;
        case 2:
          if (!arg.optional) fail('null for an argument that is not optional');
          this.out.push('null');
          break;
        default: {
          const number = unit & 0xff;
          if (number >= this.used.length) fail('no such parameter');
          const first = this.used[number];
          if (!first) this.used[number] = arg;
          else if (first.type_name !== arg.type_name || !sameWire(first.ty, arg.ty))
            fail('a parameter given to arguments of different types');
          this.out.push('$', this.parameterName(number));
        }
      }
      if (unit & 0x8000) break;
    }
    if (field.args.some((arg, index) => !arg.optional && !given.has(index))) fail('a required argument is missing');
    this.out.push(')');
    return at;
  }

  /** The name of parameter `number`: the one the query was prepared with, or `p<number>` when the names are not known. */
  private parameterName(number: number): string {
    if (this.names.length === 0) return `p${number}`;
    const name = this.names[number]?.name;
    if (typeof name !== 'string' || !NAME.test(name)) fail(`the parameter name ${JSON.stringify(name)} is not a GraphQL name`);
    return name;
  }

  /**
   * The definitions of the parameters, as `($a: Int!, $b: String = "x") `.
   * The body is written already: what uses a parameter says its type.
   */
  definitions(): string {
    const body = this.out.splice(0);
    this.out.push('(');
    this.used.forEach((arg, number) => {
      if (!arg) fail('a parameter that no argument uses');
      const entry = this.parameters.subarray(4 * number, 4 * number + 4);
      const flags = entry[0] | (entry[1] << 8);
      const offset = entry[2] | (entry[3] << 8);
      if (flags & ~(PQL_PARAM_REQUIRED | PQL_PARAM_DEFAULT)) fail(MALFORMED);
      if (number > 0) this.out.push(', ');
      this.out.push('$', this.parameterName(number), ': ', arg.type_name);
      if (flags & PQL_PARAM_REQUIRED) this.out.push('!');
      else if (!arg.optional && !(flags & PQL_PARAM_DEFAULT)) fail('a parameter that may be null for an argument that is required');
      if (flags & PQL_PARAM_DEFAULT) {
        this.out.push(' = ');
        this.heapValue(arg, offset);
      } else if (offset !== 0) fail(MALFORMED);
    });
    this.out.push(') ');
    const text = this.out.join('');
    this.out.splice(0, this.out.length, ...body);
    return text;
  }

  private codec(arg: PqlArg) {
    try {
      return pqlArgCodec(this.schema, arg, this.handlers);
    } catch (e) {
      fail(e instanceof Error ? e.message : String(e), e);
    }
  }

  /**
   * The value at `offset` in the heap — the PSSZ of the argument's type,
   * after a u16 byte count unless the type has a fixed size — as a GraphQL
   * literal.
   */
  private readonly limits: PsszReadLimits = defaultReadLimits();

  private heapValue(arg: PqlArg, offset: number): void {
    const outside = 'an argument value outside the heap';
    const codec = this.codec(arg);
    const heap = this.heap;
    let start = offset;
    let size = codec.size;
    if (!codec.fixed) {
      if (offset + 2 > heap.length) fail(outside);
      size = heap[offset] | (heap[offset + 1] << 8);
      start = offset + 2;
    }
    if (start + size > heap.length) fail(outside);
    let json: string;
    const bytes = heap.slice(start, start + size);
    try {
      // One budget for the argument values of the query.
      json = codec.type.psszToJson(bytes, 'ijson', { rejectUnknown: true, limits: this.limits });
    } catch (e) {
      // Fields the schema does not know cannot be written as text.
      let known = true;
      try {
        codec.type.psszToJson(bytes, 'ijson', { limits: this.limits });
        known = false;
      } catch {
        // not a value of the type at all
      }
      if (!known) fail('an argument value with fields its type does not have', e);
      fail(`an argument value that is not valid: ${e instanceof Error ? e.message : String(e)}`, e);
    }
    graphqlValue(this.schema.ir.types, arg.ty, json, this.out);
  }
}

/**
 * The GraphQL text of a compiled query.
 *
 * Compiling the result with `compileQuery` against the same `schema` (and
 * `handlers`, and no variables) gives the same `pql`, byte for byte, and the
 * same `keys`, for any `query` the compiler produced. A response key is
 * written as an alias only where it differs from the field's name; a
 * mutation starts with `mutation`; what is selected on a union is written as
 * `... on Member { ... }` for each member; an argument value in the heap is
 * decoded with the schema and written as a literal.
 *
 * Fragments, directives and the variables that were given a value when the
 * query was compiled are not recovered: the compiler resolved them, and pql
 * does not hold them. The parameters of a prepared query are written as its
 * variables again — `query($id: Int!, $first: Int = 25) {` — each with the
 * type of the argument it is given to and its default, and preparing that
 * text (`prepareQuery`) gives the same pql. Their names are those of
 * `query.parameters`; `$p0`, `$p1`, … when that is absent or empty.
 *
 * `query.pql` and `query.keys` need not come from the compiler: anything
 * that is not a well-formed query against `schema` throws a `PqlTextError`.
 */
export function toGraphql(
  schema: PqlSchema, query: Pick<PqlQuery, 'pql' | 'keys'> & { parameters?: readonly { name: string }[] },
  options?: { handlers?: PsszCustomHandlers },
): string {
  try {
    const pql = query?.pql;
    const keys = query?.keys;
    if (!(pql instanceof Uint8Array) || !Array.isArray(keys)) fail('not a pql query');
    if (pql.length < 8 || pql[0] !== 0x70 || pql[1] !== 1) fail('not a pql query');
    const parameterCount = pql[3];
    const unitCount = pql[4] | (pql[5] << 8);
    const heapBytes = pql[6] | (pql[7] << 8);
    const unitsEnd = 8 + 2 * unitCount;
    const heapAt = unitsEnd + 4 * parameterCount;
    if (pql.length !== heapAt + heapBytes) fail('the size does not match the header');
    let root: number;
    let prefix = '';
    if (pql[2] === 0) {
      root = schema.query;
      if (parameterCount > 0) prefix = 'query';
    } else if (pql[2] === 1) {
      if (schema.mutation === null) fail('a mutation for a schema that has none');
      root = schema.mutation;
      prefix = parameterCount > 0 ? 'mutation' : 'mutation ';
    } else fail('not a pql query');
    const names = query.parameters ?? [];
    if (!Array.isArray(names)) fail('the parameter names are not a list');
    if (names.length !== 0 && names.length !== parameterCount) fail('the parameter names are not one per parameter');
    const writer = new Writer(
      schema, pql.subarray(8, unitsEnd), pql.subarray(heapAt), keys, options?.handlers, pql.subarray(unitsEnd, heapAt), names,
    );
    writer.set(root, 0, unitCount, 0);
    if (writer.key !== keys.length) fail('more keys than fields');
    const definitions = parameterCount === 0 ? '' : writer.definitions();
    return prefix + definitions + writer.out.join('');
  } catch (e) {
    if (e instanceof PqlTextError) throw e;
    throw new PqlTextError(`${MALFORMED}: ${e instanceof Error ? e.message : String(e)}`, { cause: e });
  }
}
