"""A parser for GraphQL *executable documents* (operations and fragments), October 2021 specification.

A port of ``rust/psio/src/graphql/parser.rs``: the same grammar, the same
positions, the same messages.  One pass over the text with a single token of
lookahead.  Recursion is bounded: selection sets, list / object values and
list types nest at most :data:`MAX_DEPTH` deep, and anything deeper is a
:class:`GraphqlParseError` — the only exception :func:`parse_graphql` raises.
Type-system definitions (``type``, ``schema``, ``extend``, ...) are not part
of an executable document and are reported as an error.

Only the grammar is checked here.  Rules that need the whole document or a
schema belong to the compiler (``psio.pql``).
"""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Any, List, NamedTuple, NoReturn, Optional, Tuple, Union

from .errors import PsioError

__all__ = [
    "MAX_DEPTH", "GraphqlParseError", "Pos", "Document", "Operation", "VariableDef", "TypeExpr", "Fragment",
    "Field", "FragmentSpread", "InlineFragment", "Directive", "Value", "Selection", "parse_graphql",
]

#: The deepest nesting accepted for selection sets, for list / object values, and for list types.
MAX_DEPTH = 64


class Pos(NamedTuple):
    """A position in the source text.  Both numbers are 1-based; ``column`` counts Unicode scalar values."""

    line: int
    column: int


class GraphqlParseError(PsioError, ValueError):
    """The text is not a GraphQL executable document: ``message`` and where (``line``, ``column``)."""

    kind = "graphql"

    def __init__(self, message: str, pos: Pos) -> None:
        super().__init__(f"{message} (line {pos.line}, column {pos.column})")
        self.message = message
        self.pos = pos
        self.line = pos.line
        self.column = pos.column


@dataclass(frozen=True)
class Value:
    """A value literal.

    ``kind`` is one of ``variable`` (``value``: the name without the ``$``),
    ``int`` / ``float`` (the token text), ``string`` (the unescaped contents),
    ``boolean`` (a ``bool``), ``null`` (``None``), ``enum`` (the name),
    ``list`` (a tuple of values) and ``object`` (a tuple of ``(name, value)``).
    """

    kind: str
    value: Any = None


@dataclass(frozen=True)
class TypeExpr:
    """``kind`` is ``named`` (``of``: the name), ``list`` or ``non_null`` (``of``: a :class:`TypeExpr`)."""

    kind: str
    of: Any


@dataclass
class Directive:
    name: str
    arguments: List[Tuple[str, Value]]
    pos: Pos


@dataclass
class Field:
    alias: Optional[str]
    name: str
    arguments: List[Tuple[str, Value]]
    directives: List[Directive]
    #: Empty for a leaf.
    selection: List["Selection"]
    #: The position of the field's first token (the alias if there is one).
    pos: Pos


@dataclass
class FragmentSpread:
    name: str
    directives: List[Directive]
    pos: Pos


@dataclass
class InlineFragment:
    type_condition: Optional[str]
    directives: List[Directive]
    selection: List["Selection"]
    pos: Pos


Selection = Union[Field, FragmentSpread, InlineFragment]


@dataclass
class VariableDef:
    name: str
    ty: TypeExpr
    default: Optional[Value]
    pos: Pos


@dataclass
class Operation:
    #: ``query``, ``mutation`` or ``subscription``.
    kind: str
    name: Optional[str]
    variables: List[VariableDef]
    directives: List[Directive]
    selection: List[Selection]
    pos: Pos


@dataclass
class Fragment:
    name: str
    type_condition: str
    directives: List[Directive]
    selection: List[Selection]
    pos: Pos


@dataclass
class Document:
    operations: List[Operation] = field(default_factory=list)
    fragments: List[Fragment] = field(default_factory=list)


# ── Lexer ────────────────────────────────────────────────────────────────────

# A token is (kind, text): kind is "eof", "punct", "name", "int", "float" or "str".
Tok = Tuple[str, Optional[str]]

EOF: Tok = ("eof", None)
_PUNCT = frozenset("!$&():=@[]{|}")
_NAME_START = frozenset("_abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ")
_DIGITS = frozenset("0123456789")
_NAME_CONTINUE = _NAME_START | _DIGITS
_HEX = {c: int(c, 16) for c in "0123456789abcdefABCDEF"}
_SIMPLE_ESCAPES = {'"': '"', "\\": "\\", "/": "/", "b": "\b", "f": "\f", "n": "\n", "r": "\r", "t": "\t"}
_TYPE_SYSTEM = frozenset(("schema", "scalar", "type", "interface", "union", "enum", "input", "directive", "extend"))


def _punct(text: str) -> Tok:
    return ("punct", text)


def _describe(tok: Tok) -> str:
    kind, text = tok
    if kind == "eof":
        return "end of document"
    if kind == "punct":
        return f"'{text}'"
    if kind == "name":
        return f'name "{text}"'
    if kind in ("int", "float"):
        return f"number {text}"
    return "a string"


def _char_debug(c: str) -> str:
    """A character as Rust's ``{:?}`` writes it (the reference's error messages)."""
    simple = {"\t": "\\t", "\r": "\\r", "\n": "\\n", "'": "\\'", "\\": "\\\\", "\0": "\\0"}
    if c in simple:
        return f"'{simple[c]}'"
    if c.isprintable():
        return f"'{c}'"
    return "'\\u{%x}'" % ord(c)


def _block_string_value(raw: str) -> str:
    """The spec's BlockStringValue, for raw text whose line terminators are already ``\\n``."""

    def indent(line: str) -> int:
        n = 0
        while n < len(line) and line[n] in " \t":
            n += 1
        return n

    lines = raw.split("\n")
    common: Optional[int] = None
    first: Optional[int] = None
    last = 0
    for idx, line in enumerate(lines):
        n = indent(line)
        if n == len(line):      # a blank line: all indentation
            continue
        if first is None:
            first = idx
        last = idx
        if idx > 0 and (common is None or n < common):
            common = n
    if first is None:
        return ""
    cut_all = common or 0
    out = []
    for idx in range(first, last + 1):
        line = lines[idx]
        out.append(line if idx == 0 else line[min(cut_all, indent(line)):])
    return "\n".join(out)


class _Lexer:
    __slots__ = ("s", "n", "i", "line", "col")

    def __init__(self, src: str) -> None:
        self.s = src
        self.n = len(src)
        self.i = 0
        self.line = 1
        self.col = 1

    def pos(self) -> Pos:
        return Pos(self.line, self.col)

    def peek(self, ahead: int = 0) -> Optional[str]:
        at = self.i + ahead
        return self.s[at] if at < self.n else None

    def step(self, n: int) -> None:
        self.i += n
        self.col += n

    def line_terminator(self) -> None:
        if self.s.startswith("\r\n", self.i):
            self.i += 2
        else:
            self.i += 1
        self.line += 1
        self.col = 1

    def found(self) -> str:
        c = self.peek()
        return "end of document" if c is None else _char_debug(c)

    def fail(self, message: str, pos: Pos) -> NoReturn:
        raise GraphqlParseError(message, pos)

    def skip_ignored(self) -> None:
        s, n = self.s, self.n
        while self.i < n:
            c = s[self.i]
            if c in " \t,﻿":       # U+FEFF: the byte order mark
                self.step(1)
            elif c in "\n\r":
                self.line_terminator()
            elif c == "#":
                start = self.i
                i = start
                while i < n and s[i] not in "\n\r":
                    i += 1
                self.i = i
                self.col += i - start
            else:
                return

    def next(self) -> Tuple[Tok, Pos]:
        self.skip_ignored()
        pos = self.pos()
        c = self.peek()
        if c is None:
            return EOF, pos
        if c in _PUNCT:
            self.step(1)
            return ("punct", c), pos
        if c == ".":
            if not self.s.startswith("...", self.i):
                self.fail("expected '...', found a lone '.'", pos)
            self.step(3)
            return ("punct", "..."), pos
        if c == '"':
            return self.string(pos), pos
        if c == "-" or c in _DIGITS:
            return self.number(), pos
        if c in _NAME_START:
            start = self.i
            i = start + 1
            s, n = self.s, self.n
            while i < n and s[i] in _NAME_CONTINUE:
                i += 1
            self.step(i - start)
            return ("name", s[start:i]), pos
        self.fail(f"unexpected character {self.found()}", pos)

    def digits(self) -> None:
        c = self.peek()
        if c is None or c not in _DIGITS:
            self.fail(f"invalid number: expected a digit, found {self.found()}", self.pos())
        while True:
            c = self.peek()
            if c is None or c not in _DIGITS:
                return
            self.step(1)

    def number(self) -> Tok:
        start = self.i
        is_float = False
        if self.peek() == "-":
            self.step(1)
        if self.peek() == "0":
            self.step(1)
            c = self.peek()
            if c is not None and c in _DIGITS:
                self.fail(f"invalid number: a leading zero is not allowed, found {self.found()} after '0'", self.pos())
        else:
            self.digits()
        if self.peek() == ".":
            is_float = True
            self.step(1)
            self.digits()
        if self.peek() in ("e", "E"):
            is_float = True
            self.step(1)
            if self.peek() in ("+", "-"):
                self.step(1)
            self.digits()
        c = self.peek()
        if c is not None and (c == "." or c in _NAME_START):
            self.fail(f"invalid number: expected the end of the number, found {self.found()}", self.pos())
        return ("float" if is_float else "int", self.s[start:self.i])

    def string_run(self, out: List[str]) -> None:
        """Consumes up to the next ``"``, ``\\`` or control character (tab and the line terminators included)."""
        s, n = self.s, self.n
        start = self.i
        i = start
        while i < n:
            c = s[i]
            if c == '"' or c == "\\" or c < " ":
                break
            i += 1
        if i > start:
            out.append(s[start:i])
            self.i = i
            self.col += i - start

    def control_character(self) -> NoReturn:
        self.fail(f"invalid control character {self.found()} in a string", self.pos())

    def string(self, start: Pos) -> Tok:
        """A string or block string whose opening quote is at the cursor."""
        if self.s.startswith('"""', self.i):
            self.step(3)
            return self.block_string(start)
        self.step(1)
        out: List[str] = []
        while True:
            self.string_run(out)
            c = self.peek()
            if c is None or c in "\n\r":
                self.fail("unterminated string: expected '\"', found "
                          + ("end of document" if c is None else "end of line"), start)
            if c == '"':
                self.step(1)
                return ("str", "".join(out))
            if c == "\\":
                self.escape(out)
            elif c == "\t":
                out.append("\t")
                self.step(1)
            else:
                self.control_character()

    def escape(self, out: List[str]) -> None:
        """The escape sequence whose backslash is at the cursor."""
        pos = self.pos()
        c = self.peek(1)
        if c == "u":
            self.step(2)
            self.unicode_escape(out, pos)
            return
        simple = _SIMPLE_ESCAPES.get(c) if c is not None else None
        if simple is None:
            self.step(1)
            self.fail("invalid escape sequence: expected one of \" \\ / b f n r t u after '\\', found "
                      + self.found(), pos)
        self.step(2)
        out.append(simple)

    def hex4(self, pos: Pos) -> int:
        v = 0
        for _ in range(4):
            c = self.peek()
            d = _HEX.get(c) if c is not None else None
            if d is None:
                self.fail("invalid Unicode escape: expected four hex digits after '\\u', found " + self.found(), pos)
            v = v * 16 + d
            self.step(1)
        return v

    def unicode_escape(self, out: List[str], pos: Pos) -> None:
        """The rest of a ``\\u`` escape; ``pos`` is where its backslash was."""
        if self.peek() == "{":
            self.step(1)
            v = 0
            digits = 0
            while True:
                c = self.peek()
                if c == "}" and digits > 0:
                    self.step(1)
                    break
                d = _HEX.get(c) if c is not None else None
                if d is None:
                    self.fail("invalid Unicode escape: expected a hex digit" + (" or '}'" if digits > 0 else "")
                              + " in '\\u{...}', found " + self.found(), pos)
                v = v * 16 + d
                if v > 0x10FFFF:
                    self.fail("invalid Unicode escape: the code point is beyond U+10FFFF", pos)
                digits += 1
                self.step(1)
            if 0xD800 <= v < 0xE000:
                self.fail(f"invalid Unicode escape: U+{v:04X} is a surrogate, not a Unicode scalar value", pos)
            out.append(chr(v))
            return
        hi = self.hex4(pos)
        scalar: Optional[int]
        if 0xD800 <= hi < 0xDC00:
            # A leading surrogate must be followed by a trailing one.
            scalar = None
            if self.peek() == "\\" and self.peek(1) == "u" and self.peek(2) in _HEX:
                self.step(2)
                lo = self.hex4(pos)
                if 0xDC00 <= lo < 0xE000:
                    scalar = 0x10000 + ((hi - 0xD800) << 10) + (lo - 0xDC00)
        elif 0xDC00 <= hi < 0xE000:
            scalar = None
        else:
            scalar = hi
        if scalar is None:
            self.fail(f"invalid Unicode escape: lone surrogate U+{hi:04X} (expected a surrogate pair)", pos)
        out.append(chr(scalar))

    def block_string(self, start: Pos) -> Tok:
        """A block string whose opening ``\"\"\"`` has been consumed."""
        raw: List[str] = []     # the raw text, with every line terminator as "\n"
        s = self.s
        while True:
            self.string_run(raw)
            c = self.peek()
            if c is None:
                self.fail("unterminated block string: expected '\"\"\"', found end of document", start)
            if c == '"':
                if s.startswith('"""', self.i):
                    self.step(3)
                    break
                raw.append('"')
                self.step(1)
            elif c == "\\":
                if s.startswith('\\"""', self.i):
                    raw.append('"""')
                    self.step(4)
                else:
                    raw.append("\\")
                    self.step(1)
            elif c in "\n\r":
                raw.append("\n")
                self.line_terminator()
            elif c == "\t":
                raw.append("\t")
                self.step(1)
            else:
                self.control_character()
        return ("str", _block_string_value("".join(raw)))


# ── Parser ───────────────────────────────────────────────────────────────────

_LBRACE, _RBRACE = _punct("{"), _punct("}")
_LPAREN, _RPAREN = _punct("("), _punct(")")
_LBRACKET, _RBRACKET = _punct("["), _punct("]")
_COLON, _BANG, _DOLLAR, _EQ, _AT, _SPREAD = _punct(":"), _punct("!"), _punct("$"), _punct("="), _punct("@"), _punct("...")
_ON: Tok = ("name", "on")

_TRUE, _FALSE, _NULL = Value("boolean", True), Value("boolean", False), Value("null")


class _Parser:
    __slots__ = ("lex", "tok", "pos")

    def __init__(self, text: str) -> None:
        self.lex = _Lexer(text)
        self.tok, self.pos = self.lex.next()

    def bump(self) -> Tok:
        """Consumes the current token and returns it."""
        tok = self.tok
        self.tok, self.pos = self.lex.next()
        return tok

    def unexpected(self, expected: str) -> NoReturn:
        raise GraphqlParseError(f"expected {expected}, found {_describe(self.tok)}", self.pos)

    def eat(self, tok: Tok) -> bool:
        if self.tok == tok:
            self.bump()
            return True
        return False

    def expect(self, tok: Tok, expected: str) -> None:
        if not self.eat(tok):
            self.unexpected(expected)

    def name(self, expected: str) -> str:
        if self.tok[0] != "name":
            self.unexpected(expected)
        return str(self.bump()[1])

    def too_deep(self, what: str) -> NoReturn:
        raise GraphqlParseError(f"{what} are nested more than {MAX_DEPTH} deep", self.pos)

    def definition(self, doc: Document) -> None:
        pos = self.pos
        kind, text = self.tok
        if self.tok == _LBRACE:
            doc.operations.append(Operation("query", None, [], [], self.selection_set(1), pos))
            return
        if kind == "name" and text in ("query", "mutation", "subscription"):
            operation = str(text)
        elif kind == "name" and text == "fragment":
            doc.fragments.append(self.fragment())
            return
        elif kind == "str" or (kind == "name" and text in _TYPE_SYSTEM):
            raise GraphqlParseError(
                "type-system definitions are not supported in an executable document: expected query, mutation, "
                f"subscription, fragment or '{{', found {_describe(self.tok)}", pos)
        else:
            self.unexpected("an operation or fragment definition (query, mutation, subscription, fragment or '{')")
        self.bump()
        name = str(self.bump()[1]) if self.tok[0] == "name" else None
        variables = self.variable_defs() if self.tok == _LPAREN else []
        directives = self.directives(False)
        selection = self.selection_set(1)
        doc.operations.append(Operation(operation, name, variables, directives, selection, pos))

    def fragment(self) -> Fragment:
        """A fragment definition; the current token is ``fragment``."""
        pos = self.pos
        self.bump()
        if self.tok == _ON:
            self.unexpected("a fragment name ('on' is not a valid fragment name)")
        name = self.name("a fragment name")
        self.expect(_ON, "'on' and a type condition")
        type_condition = self.name("a type name after 'on'")
        directives = self.directives(False)
        selection = self.selection_set(1)
        return Fragment(name, type_condition, directives, selection, pos)

    def variable_defs(self) -> List[VariableDef]:
        """``( $name: Type = default @directive ... )``; the current token is ``(``."""
        self.bump()
        defs = []
        while True:
            pos = self.pos
            self.expect(_DOLLAR, "a variable definition ('$name: Type')")
            name = self.name("a variable name after '$'")
            self.expect(_COLON, "':' and the variable's type")
            ty = self.type_expr()
            default = self.value(True, 1) if self.eat(_EQ) else None
            self.directives(True)       # directives on a variable definition are parsed and dropped
            defs.append(VariableDef(name, ty, default, pos))
            if self.eat(_RPAREN):
                return defs

    def type_expr(self) -> TypeExpr:
        # Some '[', a name, and as many ']', the name and each ']' optionally followed by '!': no recursion.
        lists = 0
        while self.tok == _LBRACKET:
            if lists == MAX_DEPTH:
                self.too_deep("list types")
            lists += 1
            self.bump()
        ty = TypeExpr("named", self.name("a type name"))
        if self.eat(_BANG):
            ty = TypeExpr("non_null", ty)
        for _ in range(lists):
            self.expect(_RBRACKET, "']'")
            ty = TypeExpr("list", ty)
            if self.eat(_BANG):
                ty = TypeExpr("non_null", ty)
        return ty

    def directives(self, is_const: bool) -> List[Directive]:
        directives = []
        while self.tok == _AT:
            pos = self.pos
            self.bump()
            name = self.name("a directive name after '@'")
            directives.append(Directive(name, self.optional_arguments(is_const), pos))
        return directives

    def optional_arguments(self, is_const: bool) -> List[Tuple[str, Value]]:
        arguments: List[Tuple[str, Value]] = []
        if not self.eat(_LPAREN):
            return arguments
        while True:
            name = self.name("an argument name")
            self.expect(_COLON, "':' and the argument's value")
            arguments.append((name, self.value(is_const, 1)))
            if self.eat(_RPAREN):
                return arguments

    def selection_set(self, depth: int) -> List[Selection]:
        """``{ selection ... }``.  ``depth`` is the nesting of this set, 1 for an operation's or a fragment's."""
        if self.tok != _LBRACE:
            self.unexpected("'{' and a selection set")
        if depth > MAX_DEPTH:
            self.too_deep("selection sets")
        self.bump()
        selection = []
        while True:
            selection.append(self.selection(depth))
            if self.eat(_RBRACE):
                return selection

    def selection(self, depth: int) -> Selection:
        pos = self.pos
        kind, text = self.tok
        if kind == "name":
            self.bump()
            first = str(text)
            alias: Optional[str] = None
            name = first
            if self.eat(_COLON):
                alias, name = first, self.name("a field name after the alias and ':'")
            arguments = self.optional_arguments(False)
            directives = self.directives(False)
            selection = self.selection_set(depth + 1) if self.tok == _LBRACE else []
            return Field(alias, name, arguments, directives, selection, pos)
        if self.tok == _SPREAD:
            self.bump()
            type_condition: Optional[str] = None
            if self.tok == _ON:
                self.bump()
                type_condition = self.name("a type name after 'on'")
            elif self.tok[0] == "name":
                name = str(self.bump()[1])
                return FragmentSpread(name, self.directives(False), pos)
            elif self.tok != _AT and self.tok != _LBRACE:
                self.unexpected("a fragment name, 'on', a directive or '{' after '...'")
            directives = self.directives(False)
            selection = self.selection_set(depth + 1)
            return InlineFragment(type_condition, directives, selection, pos)
        self.unexpected("a selection (a field name or '...')")

    def value(self, is_const: bool, depth: int) -> Value:
        """A value.  ``depth`` is its nesting, 1 for an argument's or a default.  Variables are refused when ``is_const``."""
        kind, text = self.tok
        if self.tok == _DOLLAR:
            if is_const:
                raise GraphqlParseError(
                    "expected a constant value, found '$': variables are not allowed in a variable's default "
                    "value or directives", self.pos)
            self.bump()
            return Value("variable", self.name("a variable name after '$'"))
        if kind in ("int", "float"):
            self.bump()
            return Value(kind, text)
        if kind == "str":
            self.bump()
            return Value("string", text)
        if kind == "name":
            self.bump()
            if text == "true":
                return _TRUE
            if text == "false":
                return _FALSE
            if text == "null":
                return _NULL
            return Value("enum", text)
        if self.tok == _LBRACKET:
            if depth > MAX_DEPTH:
                self.too_deep("list and object values")
            self.bump()
            items = []
            while not self.eat(_RBRACKET):
                items.append(self.value(is_const, depth + 1))
            return Value("list", tuple(items))
        if self.tok == _LBRACE:
            if depth > MAX_DEPTH:
                self.too_deep("list and object values")
            self.bump()
            fields = []
            while not self.eat(_RBRACE):
                name = self.name("an object field name or '}'")
                self.expect(_COLON, "':' and the object field's value")
                fields.append((name, self.value(is_const, depth + 1)))
            return Value("object", tuple(fields))
        self.unexpected("a value")


def parse_graphql(text: Any) -> Document:
    """Parses an executable document: one or more operations and fragment definitions.

    ``text`` is a ``str`` (or UTF-8 ``bytes``).  Raises :class:`GraphqlParseError` and nothing else.
    """
    if isinstance(text, (bytes, bytearray, memoryview)):
        try:
            text = bytes(text).decode("utf-8")
        except UnicodeDecodeError:
            raise GraphqlParseError("the document is not valid UTF-8", Pos(1, 1)) from None
    if not isinstance(text, str):
        raise GraphqlParseError("the document must be text", Pos(1, 1))
    try:
        parser = _Parser(text)
        doc = Document()
        while True:
            parser.definition(doc)
            if parser.tok == EOF:
                return doc
    except RecursionError:       # not reachable within MAX_DEPTH on a default stack; a small stack is the caller's
        raise GraphqlParseError("the document is nested too deeply", Pos(1, 1)) from None
