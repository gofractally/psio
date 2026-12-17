// graphql-parser.ts — a parser for GraphQL *executable documents* (operations
// and fragments), following the GraphQL October 2021 specification.
//
// The port of rust/psio/src/graphql/parser.rs: one pass over the text, lexing
// on demand with a single token of lookahead. Its recursion is bounded:
// selection sets, list / object values and list types nest at most
// `MAX_DEPTH` (64) deep, and anything deeper is a `GraphqlParseError`.
// Type-system definitions (`type`, `schema`, `extend`, ...) are not part of an
// executable document and are reported as an error. `parseGraphql` throws a
// `GraphqlParseError` and nothing else.
//
// Only the grammar is checked here. Rules that need the whole document or a
// schema (unique names, defined fragments, argument types, ...) belong to the
// compiler (pql.ts).

/** The deepest nesting accepted for selection sets, list / object values and list types. */
const MAX_DEPTH = 64;

/** A position in the source text. Both numbers are 1-based; `column` counts Unicode code points. */
export interface GraphqlPos {
  line: number;
  column: number;
}

/** Text that is not a GraphQL executable document. `message` is the reason alone; `toString()` adds the position. */
export class GraphqlParseError extends Error {
  readonly line: number;
  readonly column: number;
  constructor(message: string, pos: GraphqlPos) {
    super(message);
    this.name = 'GraphqlParseError';
    this.line = pos.line;
    this.column = pos.column;
  }
  get pos(): GraphqlPos {
    return { line: this.line, column: this.column };
  }
  override toString(): string {
    return `${this.message} (line ${this.line}, column ${this.column})`;
  }
}

export interface GraphqlDocument {
  operations: GraphqlOperation[];
  fragments: GraphqlFragment[];
}

export type GraphqlOperationKind = 'query' | 'mutation' | 'subscription';

export interface GraphqlOperation {
  kind: GraphqlOperationKind;
  name: string | null;
  variables: GraphqlVariableDef[];
  directives: GraphqlDirective[];
  selection: GraphqlSelection[];
  pos: GraphqlPos;
}

export interface GraphqlVariableDef {
  name: string;
  type: GraphqlTypeExpr;
  default: GraphqlValue | null;
  pos: GraphqlPos;
}

export type GraphqlTypeExpr =
  | { kind: 'Named'; name: string }
  | { kind: 'List'; type: GraphqlTypeExpr }
  | { kind: 'NonNull'; type: GraphqlTypeExpr };

export interface GraphqlFragment {
  name: string;
  typeCondition: string;
  directives: GraphqlDirective[];
  selection: GraphqlSelection[];
  pos: GraphqlPos;
}

export interface GraphqlField {
  kind: 'Field';
  alias: string | null;
  name: string;
  arguments: GraphqlArgument[];
  directives: GraphqlDirective[];
  /** Empty for a leaf. */
  selection: GraphqlSelection[];
  /** The position of the field's first token (the alias if there is one). */
  pos: GraphqlPos;
}

export interface GraphqlFragmentSpread {
  kind: 'FragmentSpread';
  name: string;
  directives: GraphqlDirective[];
  pos: GraphqlPos;
}

export interface GraphqlInlineFragment {
  kind: 'InlineFragment';
  typeCondition: string | null;
  directives: GraphqlDirective[];
  selection: GraphqlSelection[];
  pos: GraphqlPos;
}

export type GraphqlSelection = GraphqlField | GraphqlFragmentSpread | GraphqlInlineFragment;

export interface GraphqlArgument {
  name: string;
  value: GraphqlValue;
}

export interface GraphqlDirective {
  name: string;
  arguments: GraphqlArgument[];
  pos: GraphqlPos;
}

export type GraphqlValue =
  /** The name without the `$`. */
  | { kind: 'Variable'; name: string }
  /** The token text, e.g. `-12`. */
  | { kind: 'Int'; text: string }
  /** The token text, e.g. `1.5e3`. */
  | { kind: 'Float'; text: string }
  /** The unescaped contents (for a block string: after the spec's BlockStringValue algorithm). */
  | { kind: 'String'; value: string }
  | { kind: 'Boolean'; value: boolean }
  | { kind: 'Null' }
  | { kind: 'Enum'; name: string }
  | { kind: 'List'; items: GraphqlValue[] }
  | { kind: 'Object'; fields: GraphqlArgument[] };

/** What a definition of a type-system document defines. */
export type GraphqlTypeKind = 'schema' | 'scalar' | 'type' | 'interface' | 'union' | 'enum' | 'input';

/** An argument of a field, or a field of an input object. */
export interface GraphqlInputValueDefinition {
  description: string | null;
  name: string;
  type: GraphqlTypeExpr;
  default: GraphqlValue | null;
  directives: GraphqlDirective[];
  pos: GraphqlPos;
}

/**
 * A field of an object or an interface, an operation of a `schema` block, a
 * field of an input object, or a value of an enum (`type` is `null` for that
 * one only).
 */
export interface GraphqlFieldDefinition {
  description: string | null;
  name: string;
  arguments: GraphqlInputValueDefinition[];
  type: GraphqlTypeExpr | null;
  default: GraphqlValue | null;
  directives: GraphqlDirective[];
  pos: GraphqlPos;
}

export interface GraphqlTypeDefinition {
  kind: GraphqlTypeKind;
  description: string | null;
  /** Empty for a `schema` block. */
  name: string;
  /** What an object or an interface `implements`. */
  interfaces: string[];
  directives: GraphqlDirective[];
  fields: GraphqlFieldDefinition[];
  /** The member types of a union. */
  members: string[];
  pos: GraphqlPos;
}

export interface GraphqlSchemaDocument {
  definitions: GraphqlTypeDefinition[];
}

/**
 * Parses a type-system document: the schema definition language, as `toSdl`
 * writes it and as the specification has it for `schema`, `scalar`, `type`,
 * `interface`, `union`, `enum` and `input` definitions, each with its
 * description and directives. `extend` and `directive` definitions are not
 * read and are an error, as is an operation or a fragment. (Rust
 * `parser::parse_schema`.)
 */
export function parseGraphqlSchema(text: string): GraphqlSchemaDocument {
  try {
    if (typeof text !== 'string') throw new GraphqlParseError('the document must be a string', { line: 1, column: 1 });
    const parser = new Parser(text);
    const definitions: GraphqlTypeDefinition[] = [];
    while (parser.tok.t !== 'eof') definitions.push(parser.typeDefinition());
    return { definitions };
  } catch (e) {
    if (e instanceof GraphqlParseError) throw e;
    // Unreachable by construction; kept so that nothing else ever escapes.
    throw new GraphqlParseError(e instanceof Error ? `internal: ${e.message}` : 'internal error', { line: 1, column: 1 });
  }
}

/** Parses an executable document: one or more operations and fragment definitions. */
export function parseGraphql(text: string): GraphqlDocument {
  try {
    if (typeof text !== 'string') throw new GraphqlParseError('the document must be a string', { line: 1, column: 1 });
    const parser = new Parser(text);
    const doc: GraphqlDocument = { operations: [], fragments: [] };
    for (;;) {
      parser.definition(doc);
      if (parser.tok.t === 'eof') return doc;
    }
  } catch (e) {
    if (e instanceof GraphqlParseError) throw e;
    // Unreachable by construction; kept so that nothing else ever escapes.
    throw new GraphqlParseError(e instanceof Error ? `internal: ${e.message}` : 'internal error', { line: 1, column: 1 });
  }
}

// ── Lexer ───────────────────────────────────────────────────────────────────

type Punct = '!' | '$' | '&' | '(' | ')' | '...' | ':' | '=' | '@' | '[' | ']' | '{' | '|' | '}';
type TokKind = 'eof' | Punct | 'name' | 'int' | 'float' | 'str';
interface Tok {
  t: TokKind;
  /** name / int / float: the token text. str: the string's value. */
  text: string;
}

const EOF_TOK: Tok = { t: 'eof', text: '' };

function describe(tok: Tok): string {
  switch (tok.t) {
    case 'eof':
      return 'end of document';
    case 'name':
      return `name "${tok.text}"`;
    case 'int':
    case 'float':
      return `number ${tok.text}`;
    case 'str':
      return 'a string';
    default:
      return `'${tok.t}'`;
  }
}

const isDigit = (c: number) => c >= 48 && c <= 57;
const isNameStart = (c: number) => c === 95 || (c >= 65 && c <= 90) || (c >= 97 && c <= 122);
const isNameContinue = (c: number) => isNameStart(c) || isDigit(c);

function hexValue(c: number): number {
  if (c >= 48 && c <= 57) return c - 48;
  if (c >= 97 && c <= 102) return c - 87;
  if (c >= 65 && c <= 70) return c - 55;
  return -1;
}

const UNPRINTABLE = /[\p{C}\p{Zl}\p{Zp}]/u;

// A character as Rust's `{:?}` writes it (an approximation of its notion of
// "printable" for the rare characters: a control or format character is
// written as `\u{..}`).
function debugChar(cp: number): string {
  switch (cp) {
    case 0:
      return "'\\0'";
    case 9:
      return "'\\t'";
    case 10:
      return "'\\n'";
    case 13:
      return "'\\r'";
    case 39:
      return "'\\''";
    case 92:
      return "'\\\\'";
  }
  const isSurrogate = cp >= 0xd800 && cp <= 0xdfff;
  const ch = isSurrogate ? '' : String.fromCodePoint(cp);
  if (isSurrogate || UNPRINTABLE.test(ch)) return `'\\u{${cp.toString(16)}}'`;
  return `'${ch}'`;
}

const upperHex4 = (v: number) => v.toString(16).toUpperCase().padStart(4, '0');

/** The spec's BlockStringValue, for raw text whose line terminators are already `\n`. */
function blockStringValue(raw: string): string {
  const indent = (line: string): number => {
    let n = 0;
    while (n < line.length && (line[n] === ' ' || line[n] === '\t')) ++n;
    return n;
  };
  const lines = raw.split('\n');
  // A blank line is one that is all indentation.
  let common = -1;
  let first = -1;
  let last = 0;
  for (let idx = 0; idx < lines.length; ++idx) {
    const n = indent(lines[idx]);
    if (n === lines[idx].length) continue;
    if (first < 0) first = idx;
    last = idx;
    if (idx > 0 && (common < 0 || n < common)) common = n;
  }
  if (first < 0) return '';
  if (common < 0) common = 0;
  const out: string[] = [];
  for (let idx = first; idx <= last; ++idx) {
    const line = lines[idx];
    const cut = idx === 0 ? 0 : Math.min(common, indent(line));
    out.push(line.slice(cut));
  }
  return out.join('\n');
}

class Lexer {
  /** Index of the next unread UTF-16 code unit. */
  private i = 0;
  private line = 1;
  private col = 1;

  constructor(private readonly src: string) {}

  pos(): GraphqlPos {
    return { line: this.line, column: this.col };
  }

  private peek(n = 0): number {
    const at = this.i + n;
    return at < this.src.length ? this.src.charCodeAt(at) : -1;
  }

  private startsWith(prefix: string): boolean {
    return this.src.startsWith(prefix, this.i);
  }

  /** Consumes `n` characters that are ASCII and not line terminators. */
  private step(n: number): void {
    this.i += n;
    this.col += n;
  }

  /** Advances the column over the characters of `src[start..i]`, which hold no line terminator. */
  private countRun(start: number): void {
    let chars = 0;
    for (let k = start; k < this.i; ++k) {
      const c = this.src.charCodeAt(k);
      // The second half of a surrogate pair is not a character of its own.
      if (c >= 0xdc00 && c <= 0xdfff && k > start) {
        const before = this.src.charCodeAt(k - 1);
        if (before >= 0xd800 && before <= 0xdbff) continue;
      }
      ++chars;
    }
    this.col += chars;
  }

  /** Consumes a line terminator (`\n`, `\r` or `\r\n`) at the cursor. */
  private lineTerminator(): void {
    this.i += this.peek() === 13 && this.peek(1) === 10 ? 2 : 1;
    this.line += 1;
    this.col = 1;
  }

  /** A description of the character at the cursor, for error messages. */
  private found(): string {
    const cp = this.src.codePointAt(this.i);
    return cp === undefined ? 'end of document' : debugChar(cp);
  }

  private skipIgnored(): void {
    for (;;) {
      const c = this.peek();
      if (c === 32 || c === 9 || c === 44) this.step(1);
      else if (c === 10 || c === 13) this.lineTerminator();
      else if (c === 35) {
        const start = this.i;
        for (let b = this.peek(); b !== -1 && b !== 10 && b !== 13; b = this.peek()) this.i += 1;
        this.countRun(start);
      } else if (c === 0xfeff) {
        // The byte order mark.
        this.i += 1;
        this.col += 1;
      } else return;
    }
  }

  next(): { tok: Tok; pos: GraphqlPos } {
    this.skipIgnored();
    const pos = this.pos();
    const c = this.peek();
    if (c === -1) return { tok: EOF_TOK, pos };
    switch (c) {
      case 33: case 36: case 38: case 40: case 41: case 58: case 61: case 64: case 91: case 93: case 123: case 124:
      case 125:
        this.step(1);
        return { tok: { t: String.fromCharCode(c) as Punct, text: '' }, pos };
    }
    if (c === 46) {
      if (!this.startsWith('...')) throw new GraphqlParseError("expected '...', found a lone '.'", pos);
      this.step(3);
      return { tok: { t: '...', text: '' }, pos };
    }
    if (c === 34) return { tok: this.string(pos), pos };
    if (c === 45 || isDigit(c)) return { tok: this.number(), pos };
    if (isNameStart(c)) {
      const start = this.i;
      while (isNameContinue(this.peek())) this.step(1);
      return { tok: { t: 'name', text: this.src.slice(start, this.i) }, pos };
    }
    throw new GraphqlParseError(`unexpected character ${this.found()}`, pos);
  }

  private digits(): void {
    if (!isDigit(this.peek()))
      throw new GraphqlParseError(`invalid number: expected a digit, found ${this.found()}`, this.pos());
    while (isDigit(this.peek())) this.step(1);
  }

  private number(): Tok {
    const start = this.i;
    let float = false;
    if (this.peek() === 45) this.step(1);
    if (this.peek() === 48) {
      this.step(1);
      if (isDigit(this.peek()))
        throw new GraphqlParseError(
          `invalid number: a leading zero is not allowed, found ${this.found()} after '0'`, this.pos(),
        );
    } else this.digits();
    if (this.peek() === 46) {
      float = true;
      this.step(1);
      this.digits();
    }
    if (this.peek() === 101 || this.peek() === 69) {
      float = true;
      this.step(1);
      if (this.peek() === 43 || this.peek() === 45) this.step(1);
      this.digits();
    }
    const after = this.peek();
    if (after === 46 || isNameStart(after))
      throw new GraphqlParseError(
        `invalid number: expected the end of the number, found ${this.found()}`, this.pos(),
      );
    return { t: float ? 'float' : 'int', text: this.src.slice(start, this.i) };
  }

  /** Consumes characters up to the next `"`, `\` or control character; returns them. */
  private stringRun(): string {
    const start = this.i;
    for (let c = this.peek(); c !== -1 && c !== 34 && c !== 92 && c >= 0x20; c = this.peek()) this.i += 1;
    this.countRun(start);
    return this.src.slice(start, this.i);
  }

  private controlCharacter(): GraphqlParseError {
    return new GraphqlParseError(`invalid control character ${this.found()} in a string`, this.pos());
  }

  /** Lexes a string or block string whose opening quote is at the cursor. */
  private string(start: GraphqlPos): Tok {
    if (this.startsWith('"""')) {
      this.step(3);
      return this.blockString(start);
    }
    this.step(1);
    const out: string[] = [];
    for (;;) {
      out.push(this.stringRun());
      const c = this.peek();
      if (c === -1 || c === 10 || c === 13)
        throw new GraphqlParseError(
          `unterminated string: expected '"', found ${c === -1 ? 'end of document' : 'end of line'}`, start,
        );
      if (c === 34) {
        this.step(1);
        return { t: 'str', text: out.join('') };
      }
      if (c === 92) out.push(this.escape());
      else if (c === 9) {
        out.push('\t');
        this.step(1);
      } else throw this.controlCharacter();
    }
  }

  /** Lexes the escape sequence whose backslash is at the cursor. */
  private escape(): string {
    const pos = this.pos();
    let out: string;
    switch (this.peek(1)) {
      case 34: out = '"'; break;
      case 92: out = '\\'; break;
      case 47: out = '/'; break;
      case 98: out = '\b'; break;
      case 102: out = '\f'; break;
      case 110: out = '\n'; break;
      case 114: out = '\r'; break;
      case 116: out = '\t'; break;
      case 117:
        this.step(2);
        return this.unicodeEscape(pos);
      default:
        this.step(1);
        throw new GraphqlParseError(
          `invalid escape sequence: expected one of " \\ / b f n r t u after '\\', found ${this.found()}`, pos,
        );
    }
    this.step(2);
    return out;
  }

  private hex4(pos: GraphqlPos): number {
    let v = 0;
    for (let k = 0; k < 4; ++k) {
      const d = hexValue(this.peek());
      if (d < 0)
        throw new GraphqlParseError(
          `invalid Unicode escape: expected four hex digits after '\\u', found ${this.found()}`, pos,
        );
      v = v * 16 + d;
      this.step(1);
    }
    return v;
  }

  /** Lexes the rest of a `\u` escape; `pos` is where its backslash was. */
  private unicodeEscape(pos: GraphqlPos): string {
    if (this.peek() === 123) {
      this.step(1);
      let v = 0;
      let digits = 0;
      for (;;) {
        const c = this.peek();
        if (c === 125 && digits > 0) {
          this.step(1);
          break;
        }
        const d = hexValue(c);
        if (d < 0)
          throw new GraphqlParseError(
            `invalid Unicode escape: expected a hex digit${digits > 0 ? " or '}'" : ''} in '\\u{...}', found ${this.found()}`,
            pos,
          );
        v = v * 16 + d;
        if (v > 0x10ffff)
          throw new GraphqlParseError('invalid Unicode escape: the code point is beyond U+10FFFF', pos);
        digits += 1;
        this.step(1);
      }
      if (v >= 0xd800 && v <= 0xdfff)
        throw new GraphqlParseError(
          `invalid Unicode escape: U+${upperHex4(v)} is a surrogate, not a Unicode scalar value`, pos,
        );
      return String.fromCodePoint(v);
    }
    const hi = this.hex4(pos);
    let scalar = -1;
    if (hi >= 0xd800 && hi < 0xdc00) {
      // A leading surrogate must be followed by a trailing one.
      if (this.peek() === 92 && this.peek(1) === 117 && hexValue(this.peek(2)) >= 0) {
        this.step(2);
        const lo = this.hex4(pos);
        if (lo >= 0xdc00 && lo < 0xe000) scalar = 0x10000 + ((hi - 0xd800) << 10) + (lo - 0xdc00);
      }
    } else if (!(hi >= 0xdc00 && hi < 0xe000)) scalar = hi;
    if (scalar < 0)
      throw new GraphqlParseError(
        `invalid Unicode escape: lone surrogate U+${upperHex4(hi)} (expected a surrogate pair)`, pos,
      );
    return String.fromCodePoint(scalar);
  }

  /** Lexes a block string whose opening `"""` has been consumed. */
  private blockString(start: GraphqlPos): Tok {
    // The raw text, with every line terminator as '\n'.
    const raw: string[] = [];
    for (;;) {
      raw.push(this.stringRun());
      const c = this.peek();
      if (c === -1)
        throw new GraphqlParseError('unterminated block string: expected \'"""\', found end of document', start);
      if (c === 34) {
        if (this.startsWith('"""')) {
          this.step(3);
          break;
        }
        raw.push('"');
        this.step(1);
      } else if (c === 92) {
        if (this.startsWith('\\"""')) {
          raw.push('"""');
          this.step(4);
        } else {
          raw.push('\\');
          this.step(1);
        }
      } else if (c === 10 || c === 13) {
        raw.push('\n');
        this.lineTerminator();
      } else if (c === 9) {
        raw.push('\t');
        this.step(1);
      } else throw this.controlCharacter();
    }
    return { t: 'str', text: blockStringValue(raw.join('')) };
  }
}

// ── Parser ──────────────────────────────────────────────────────────────────

const TYPE_KINDS = new Set(['schema', 'scalar', 'type', 'interface', 'union', 'enum', 'input']);
const TYPE_SYSTEM = new Set(['schema', 'scalar', 'type', 'interface', 'union', 'enum', 'input', 'directive', 'extend']);

class Parser {
  private readonly lex: Lexer;
  /** The current (not yet consumed) token and where it starts. */
  tok: Tok;
  private pos: GraphqlPos;

  constructor(text: string) {
    this.lex = new Lexer(text);
    const { tok, pos } = this.lex.next();
    this.tok = tok;
    this.pos = pos;
  }

  /** Consumes the current token and returns it. */
  private bump(): Tok {
    const old = this.tok;
    const { tok, pos } = this.lex.next();
    this.tok = tok;
    this.pos = pos;
    return old;
  }

  private unexpected(expected: string): never {
    throw new GraphqlParseError(`expected ${expected}, found ${describe(this.tok)}`, this.pos);
  }

  private eat(t: TokKind): boolean {
    if (this.tok.t !== t) return false;
    this.bump();
    return true;
  }

  // The current token's kind, re-read (it changes under `bump`).
  private kind(): TokKind {
    return this.tok.t;
  }

  private isName(text: string): boolean {
    return this.tok.t === 'name' && this.tok.text === text;
  }

  private expect(t: TokKind, expected: string): void {
    if (!this.eat(t)) this.unexpected(expected);
  }

  private name(expected: string): string {
    if (this.tok.t !== 'name') this.unexpected(expected);
    return this.bump().text;
  }

  private tooDeep(what: string): never {
    throw new GraphqlParseError(`${what} are nested more than ${MAX_DEPTH} deep`, this.pos);
  }

  /** A description, when the current token is a string. */
  private description(): string | null {
    return this.tok.t === 'str' ? this.bump().text : null;
  }

  typeDefinition(): GraphqlTypeDefinition {
    const description = this.description();
    const pos = this.pos;
    const tok = this.tok;
    if (tok.t === 'name' && (tok.text === 'extend' || tok.text === 'directive'))
      throw new GraphqlParseError(`${describe(tok)} definitions are not supported in a schema document`, pos);
    if (tok.t !== 'name' || !TYPE_KINDS.has(tok.text))
      this.unexpected('a type-system definition (schema, scalar, type, interface, union, enum or input)');
    const kind = tok.text as GraphqlTypeKind;
    this.bump();
    const name = kind === 'schema' ? '' : this.name('the name of the type');
    const interfaces: string[] = [];
    if ((kind === 'type' || kind === 'interface') && this.isName('implements')) {
      this.bump();
      this.eat('&');
      do interfaces.push(this.name('the name of an interface'));
      while (this.eat('&'));
    }
    const directives = this.directives(true);
    const fields: GraphqlFieldDefinition[] = [];
    const members: string[] = [];
    if (kind === 'union') {
      if (this.eat('=')) {
        this.eat('|');
        do members.push(this.name('the name of a member type'));
        while (this.eat('|'));
      }
    } else if (kind !== 'scalar' && (kind === 'schema' || this.kind() === '{')) {
      // A `schema` block must have its operations; the fields of any other
      // definition may be left out with their braces.
      this.expect('{', "'{'");
      do fields.push(this.fieldDefinition(kind));
      while (!this.eat('}'));
    }
    return { kind, description, name, interfaces, directives, fields, members, pos };
  }

  /** One entry between the braces of a definition of kind `kind`. */
  private fieldDefinition(kind: GraphqlTypeKind): GraphqlFieldDefinition {
    const description = this.description();
    const pos = this.pos;
    const name = this.name(
      kind === 'enum' ? 'the name of an enum value'
      : kind === 'schema' ? 'an operation (query, mutation or subscription)'
      : 'the name of a field',
    );
    const args: GraphqlInputValueDefinition[] = [];
    if ((kind === 'type' || kind === 'interface') && this.eat('(')) {
      do args.push(this.inputValueDefinition());
      while (!this.eat(')'));
    }
    let type: GraphqlTypeExpr | null = null;
    if (kind !== 'enum') {
      this.expect(':', "':' and a type");
      type = this.typeExpr();
    }
    const def = kind === 'input' && this.eat('=') ? this.value(true, 1) : null;
    const directives = this.directives(true);
    return { description, name, arguments: args, type, default: def, directives, pos };
  }

  private inputValueDefinition(): GraphqlInputValueDefinition {
    const description = this.description();
    const pos = this.pos;
    const name = this.name('the name of an argument');
    this.expect(':', "':' and the argument's type");
    const type = this.typeExpr();
    const def = this.eat('=') ? this.value(true, 1) : null;
    const directives = this.directives(true);
    return { description, name, type, default: def, directives, pos };
  }

  definition(doc: GraphqlDocument): void {
    const pos = this.pos;
    const tok = this.tok;
    if (tok.t === '{') {
      const selection = this.selectionSet(1);
      doc.operations.push({ kind: 'query', name: null, variables: [], directives: [], selection, pos });
      return;
    }
    let kind: GraphqlOperationKind;
    if (tok.t === 'name' && (tok.text === 'query' || tok.text === 'mutation' || tok.text === 'subscription'))
      kind = tok.text;
    else if (tok.t === 'name' && tok.text === 'fragment') {
      doc.fragments.push(this.fragment());
      return;
    } else if (tok.t === 'str' || (tok.t === 'name' && TYPE_SYSTEM.has(tok.text))) {
      throw new GraphqlParseError(
        'type-system definitions are not supported in an executable document: ' +
          `expected query, mutation, subscription, fragment or '{', found ${describe(tok)}`,
        pos,
      );
    } else {
      this.unexpected("an operation or fragment definition (query, mutation, subscription, fragment or '{')");
    }
    this.bump();
    const name = this.tok.t === 'name' ? this.bump().text : null;
    const variables = this.tok.t === '(' ? this.variableDefs() : [];
    const directives = this.directives(false);
    const selection = this.selectionSet(1);
    doc.operations.push({ kind, name, variables, directives, selection, pos });
  }

  /** Parses a fragment definition; the current token is `fragment`. */
  private fragment(): GraphqlFragment {
    const pos = this.pos;
    this.bump();
    if (this.isName('on')) this.unexpected("a fragment name ('on' is not a valid fragment name)");
    const name = this.name('a fragment name');
    if (!this.isName('on')) this.unexpected("'on' and a type condition");
    this.bump();
    const typeCondition = this.name("a type name after 'on'");
    const directives = this.directives(false);
    const selection = this.selectionSet(1);
    return { name, typeCondition, directives, selection, pos };
  }

  /** Parses `( $name: Type = default @directive ... )`; the current token is `(`. */
  private variableDefs(): GraphqlVariableDef[] {
    this.bump();
    const defs: GraphqlVariableDef[] = [];
    for (;;) {
      const pos = this.pos;
      this.expect('$', "a variable definition ('$name: Type')");
      const name = this.name("a variable name after '$'");
      this.expect(':', "':' and the variable's type");
      const type = this.typeExpr();
      const def = this.eat('=') ? this.value(true, 1) : null;
      // Directives on a variable definition are parsed and dropped.
      this.directives(true);
      defs.push({ name, type, default: def, pos });
      if (this.eat(')')) return defs;
    }
  }

  private typeExpr(): GraphqlTypeExpr {
    // A type is some '[', a name, and as many ']', each of the name and the
    // ']' optionally followed by '!': no recursion is needed.
    let lists = 0;
    while (this.tok.t === '[') {
      if (lists === MAX_DEPTH) this.tooDeep('list types');
      lists += 1;
      this.bump();
    }
    let type: GraphqlTypeExpr = { kind: 'Named', name: this.name('a type name') };
    if (this.eat('!')) type = { kind: 'NonNull', type };
    for (let k = 0; k < lists; ++k) {
      this.expect(']', "']'");
      type = { kind: 'List', type };
      if (this.eat('!')) type = { kind: 'NonNull', type };
    }
    return type;
  }

  private directives(isConst: boolean): GraphqlDirective[] {
    const directives: GraphqlDirective[] = [];
    while (this.tok.t === '@') {
      const pos = this.pos;
      this.bump();
      const name = this.name("a directive name after '@'");
      const args = this.optionalArguments(isConst);
      directives.push({ name, arguments: args, pos });
    }
    return directives;
  }

  private optionalArguments(isConst: boolean): GraphqlArgument[] {
    const args: GraphqlArgument[] = [];
    if (!this.eat('(')) return args;
    for (;;) {
      const name = this.name('an argument name');
      this.expect(':', "':' and the argument's value");
      const value = this.value(isConst, 1);
      args.push({ name, value });
      if (this.eat(')')) return args;
    }
  }

  /** Parses `{ selection ... }`. `depth` is the nesting of this set, 1 for the set of a definition. */
  private selectionSet(depth: number): GraphqlSelection[] {
    if (this.tok.t !== '{') this.unexpected("'{' and a selection set");
    if (depth > MAX_DEPTH) this.tooDeep('selection sets');
    this.bump();
    const selection: GraphqlSelection[] = [];
    for (;;) {
      selection.push(this.selection(depth));
      if (this.eat('}')) return selection;
    }
  }

  /** Parses one selection of a set nested `depth` deep. */
  private selection(depth: number): GraphqlSelection {
    const pos = this.pos;
    if (this.kind() === 'name') {
      const first = this.bump().text;
      let alias: string | null = null;
      let name = first;
      if (this.eat(':')) {
        alias = first;
        name = this.name("a field name after the alias and ':'");
      }
      const args = this.optionalArguments(false);
      const directives = this.directives(false);
      const selection = this.kind() === '{' ? this.selectionSet(depth + 1) : [];
      return { kind: 'Field', alias, name, arguments: args, directives, selection, pos };
    }
    if (this.kind() === '...') {
      this.bump();
      let typeCondition: string | null = null;
      if (this.isName('on')) {
        this.bump();
        typeCondition = this.name("a type name after 'on'");
      } else if (this.kind() === 'name') {
        const name = this.bump().text;
        const directives = this.directives(false);
        return { kind: 'FragmentSpread', name, directives, pos };
      } else if (this.kind() !== '@' && this.kind() !== '{') {
        this.unexpected("a fragment name, 'on', a directive or '{' after '...'");
      }
      const directives = this.directives(false);
      const selection = this.selectionSet(depth + 1);
      return { kind: 'InlineFragment', typeCondition, directives, selection, pos };
    }
    return this.unexpected("a selection (a field name or '...')");
  }

  /** Parses a value. `depth` is its nesting, 1 for an argument or a default. Variables are refused when `isConst`. */
  private value(isConst: boolean, depth: number): GraphqlValue {
    switch (this.tok.t) {
      case '$':
        if (isConst)
          throw new GraphqlParseError(
            "expected a constant value, found '$': variables are not allowed in a variable's default value or directives",
            this.pos,
          );
        this.bump();
        return { kind: 'Variable', name: this.name("a variable name after '$'") };
      case 'int':
        return { kind: 'Int', text: this.bump().text };
      case 'float':
        return { kind: 'Float', text: this.bump().text };
      case 'str':
        return { kind: 'String', value: this.bump().text };
      case 'name': {
        const name = this.bump().text;
        if (name === 'true') return { kind: 'Boolean', value: true };
        if (name === 'false') return { kind: 'Boolean', value: false };
        if (name === 'null') return { kind: 'Null' };
        return { kind: 'Enum', name };
      }
      case '[': {
        if (depth > MAX_DEPTH) this.tooDeep('list and object values');
        this.bump();
        const items: GraphqlValue[] = [];
        while (!this.eat(']')) items.push(this.value(isConst, depth + 1));
        return { kind: 'List', items };
      }
      case '{': {
        if (depth > MAX_DEPTH) this.tooDeep('list and object values');
        this.bump();
        const fields: GraphqlArgument[] = [];
        while (!this.eat('}')) {
          const name = this.name("an object field name or '}'");
          this.expect(':', "':' and the object field's value");
          fields.push({ name, value: this.value(isConst, depth + 1) });
        }
        return { kind: 'Object', fields };
      }
      default:
        return this.unexpected('a value');
    }
  }
}
