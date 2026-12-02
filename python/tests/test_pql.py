"""psio.pql: the GraphQL parser, the pql compiler and the answer reader.

The acceptance test is the recorded corpus the Rust reference wrote
(``conformance/pql``): every request byte for byte, every response character
for character.  The parser tests are the unit tests of
``rust/psio/src/graphql/parser.rs``.
"""

from __future__ import annotations

import json
import os
import random
import unittest
from typing import Any, List

from support import CONFORMANCE, HERE

import psio
from psio import PsioError, pql
from psio.graphql_parser import MAX_DEPTH, Field, FragmentSpread, InlineFragment, Pos, TypeExpr, Value
from psio.pql import GraphqlParseError, PqlAnswerError, PqlCompileError, PqlError, PqlSchemaError, parse_graphql

RUST_FIXTURES = os.path.join(HERE, "..", "..", "rust", "psio", "tests", "fixtures")

CASES = 33
COMPILED = 21
REFUSED = 12
RTOKENS_CASES = 10


def load(path: str) -> bytes:
    with open(path, "rb") as f:
        return f.read()


def corpus() -> Any:
    with open(os.path.join(CONFORMANCE, "pql", "cases.json"), encoding="utf-8") as f:
        return json.load(f)


def schema() -> pql.PqlSchema:
    return pql.load_schema(load(os.path.join(CONFORMANCE, "pql", "schema.bin")))


def _account_from_text(text: str) -> int:
    number = psio.name_to_number(text)
    if number == 0:
        raise ValueError("not an account name")
    return number


#: The custom scalar of the rtokens schema: a u64 on the wire, a name in text (graphql_rtokens.rs).
RTOKENS_HANDLERS = {"AccountNumber": psio.Handler(to_text=psio.number_to_name, from_text=_account_from_text)}


def rtokens() -> Any:
    with open(os.path.join(RUST_FIXTURES, "pql_rust_rtokens.json"), encoding="utf-8") as f:
        return json.load(f)


def rtokens_schema() -> pql.PqlSchema:
    return pql.load_schema(load(os.path.join(RUST_FIXTURES, "gql_schema_rtokens.bin")))


# ── The parser ───────────────────────────────────────────────────────────────

def p(line: int, column: int) -> Pos:
    return Pos(line, column)


def s(text: str) -> Value:
    return Value("string", text)


def i(text: str) -> Value:
    return Value("int", text)


class Parser(unittest.TestCase):
    maxDiff = None

    def err(self, text: str) -> GraphqlParseError:
        with self.assertRaises(GraphqlParseError, msg=repr(text)) as raised:
            parse_graphql(text)
        return raised.exception

    def err_at(self, text: str, pos: Pos, *parts: str) -> None:
        e = self.err(text)
        self.assertEqual(e.pos, pos, f"{text!r}: {e.message}")
        self.assertEqual((e.line, e.column), tuple(pos))
        for part in parts:
            self.assertIn(part, e.message, repr(text))

    def val(self, text: str) -> Value:
        doc = parse_graphql("{f(a: %s)}" % text)
        return doc.operations[0].selection[0].arguments[0][1]       # type: ignore[union-attr]

    def val_err(self, text: str, column: int, part: str) -> None:
        """``{f(a: X)}`` puts X at column 7."""
        e = self.err("{f(a: %s)}" % text)
        self.assertEqual(e.pos, p(1, column), f"{text!r}: {e.message}")
        self.assertIn(part, e.message, repr(text))

    def names(self, text: str) -> List[str]:
        return [f.name for f in parse_graphql(text).operations[0].selection]    # type: ignore[union-attr]

    def test_operations(self) -> None:
        doc = parse_graphql("{ a }")
        self.assertEqual(doc.fragments, [])
        op = doc.operations[0]
        self.assertEqual((op.kind, op.name, op.variables, op.directives, op.pos), ("query", None, [], [], p(1, 1)))
        doc = parse_graphql("query A { a } mutation B { b } subscription C { c } query { d }")
        self.assertEqual([(o.kind, o.name) for o in doc.operations],
                         [("query", "A"), ("mutation", "B"), ("subscription", "C"), ("query", None)])
        # Keywords are ordinary names elsewhere.
        self.assertEqual(self.names("{ query mutation fragment on type true null }"),
                         ["query", "mutation", "fragment", "on", "type", "true", "null"])
        op = parse_graphql("query Q @a @b(x: 1) { f }").operations[0]
        self.assertEqual([(d.name, d.arguments) for d in op.directives], [("a", []), ("b", [("x", i("1"))])])

    def test_variable_definitions(self) -> None:
        op = parse_graphql('query Q($a: Int, $b: [String!]! = ["x"], $c: T = {k: 1} @d) { f }').operations[0]
        self.assertEqual([(v.name, v.ty, v.default) for v in op.variables], [
            ("a", TypeExpr("named", "Int"), None),
            ("b", TypeExpr("non_null", TypeExpr("list", TypeExpr("non_null", TypeExpr("named", "String")))),
             Value("list", (s("x"),))),
            ("c", TypeExpr("named", "T"), Value("object", (("k", i("1")),))),
        ])
        self.assertEqual(op.variables[1].pos, p(1, 18))
        self.err_at("query () { a }", p(1, 8), "variable definition", "found ')'")
        self.err_at("query Q($a) { a }", p(1, 11), "expected ':'", "found ')'")
        self.err_at("query Q(a: Int) { a }", p(1, 9), 'found name "a"')
        self.err_at("query Q($a: ) { a }", p(1, 13), "expected a type name", "found ')'")
        self.err_at("query Q($a: [Int) { a }", p(1, 17), "expected ']'", "found ')'")
        self.err_at("query Q($a: Int!!) { a }", p(1, 17), "found '!'")
        self.err_at("query Q($a: Int = ) { a }", p(1, 19), "expected a value", "found ')'")
        self.err_at("query Q($a: Int = $b) { a }", p(1, 19), "constant", "'$'")
        self.err_at("query Q($a: [Int] = [1, $b]) { a }", p(1, 25), "constant")
        self.err_at("query Q($a: Int @d(x: $b)) { a }", p(1, 23), "constant")
        self.err_at("query Q($a: Int { a }", p(1, 17), "found '{'")
        self.err_at("query Q($: Int) { a }", p(1, 10), "variable name", "found ':'")

    def test_types(self) -> None:
        def ty(text: str) -> TypeExpr:
            return parse_graphql("query($v: %s) { a }" % text).operations[0].variables[0].ty

        named, lst, non_null = (lambda n: TypeExpr("named", n)), (lambda t: TypeExpr("list", t)), (
            lambda t: TypeExpr("non_null", t))
        self.assertEqual(ty("Int"), named("Int"))
        self.assertEqual(ty("Int!"), non_null(named("Int")))
        self.assertEqual(ty("[Int!]"), lst(non_null(named("Int"))))
        self.assertEqual(ty("[Int]!"), non_null(lst(named("Int"))))
        self.assertEqual(ty("[ [ Int! ]! ]!"), non_null(lst(non_null(lst(non_null(named("Int")))))))
        self.assertEqual(ty("[[[T]]]"), lst(lst(lst(named("T")))))

    def test_fields(self) -> None:
        doc = parse_graphql('{ a b: c d(x: 1, y: "s") @skip(if: true) { e } }')
        a, b, d = doc.operations[0].selection
        assert isinstance(a, Field) and isinstance(b, Field) and isinstance(d, Field)
        self.assertEqual((a.alias, a.name, a.arguments, a.selection, a.pos), (None, "a", [], [], p(1, 3)))
        self.assertEqual((b.alias, b.name, b.pos), ("b", "c", p(1, 5)))
        self.assertEqual(d.arguments, [("x", i("1")), ("y", s("s"))])
        self.assertEqual([(x.name, x.arguments) for x in d.directives], [("skip", [("if", Value("boolean", True))])])
        self.assertEqual([f.name for f in d.selection], ["e"])       # type: ignore[union-attr]
        self.err_at("{}", p(1, 2), "expected a selection", "found '}'")
        self.err_at("{ a {} }", p(1, 6), "expected a selection", "found '}'")
        self.err_at("{ a() }", p(1, 5), "expected an argument name", "found ')'")
        self.err_at("{ a @d() }", p(1, 8), "expected an argument name", "found ')'")
        self.err_at("{ a: }", p(1, 6), "field name", "found '}'")
        self.err_at("{ a(b: ) }", p(1, 8), "expected a value", "found ')'")
        self.err_at("{ a(b) }", p(1, 6), "expected ':'", "found ')'")
        self.err_at("{ a(1: 2) }", p(1, 5), "argument name", "found number 1")
        self.err_at("{ a @ }", p(1, 7), "directive name", "found '}'")
        self.err_at("{ a", p(1, 4), "found end of document")
        self.err_at("{ a(b: 1", p(1, 9), "found end of document")
        self.err_at("{ a } }", p(1, 7), "operation or fragment definition", "found '}'")
        self.err_at("{ 1 }", p(1, 3), "expected a selection", "found number 1")
        self.err_at('{ "a" }', p(1, 3), "found a string")
        self.err_at("query Q", p(1, 8), "expected '{'", "found end of document")
        self.err_at("query Q a", p(1, 9), "expected '{'", 'found name "a"')
        self.err_at("{\n  a: b\n  ?\n}", p(3, 3), "unexpected character '?'")
        self.err_at("{ a | b }", p(1, 5), "found '|'")
        self.err_at("{ a & b }", p(1, 5), "found '&'")
        self.err_at("{ a = b }", p(1, 5), "found '='")

    def test_fragments(self) -> None:
        doc = parse_graphql("{ ...F @d ... on T { a } ... @d { b } ... { c } }\nfragment F on T @x { y }")
        spread, on, bare, plain = doc.operations[0].selection
        assert isinstance(spread, FragmentSpread) and isinstance(on, InlineFragment)
        assert isinstance(bare, InlineFragment) and isinstance(plain, InlineFragment)
        self.assertEqual((spread.name, [d.name for d in spread.directives], spread.pos), ("F", ["d"], p(1, 3)))
        self.assertEqual((on.type_condition, on.directives, on.pos), ("T", [], p(1, 11)))
        self.assertEqual((bare.type_condition, [d.name for d in bare.directives]), (None, ["d"]))
        self.assertEqual((plain.type_condition, plain.directives), (None, []))
        fragment, = doc.fragments
        self.assertEqual((fragment.name, fragment.type_condition, [d.name for d in fragment.directives], fragment.pos),
                         ("F", "T", ["x"], p(2, 1)))
        self.err_at("{ ...on }", p(1, 9), "type name after 'on'", "found '}'")
        self.err_at("{ ... on T }", p(1, 12), "expected '{'", "found '}'")
        self.err_at("{ a ... }", p(1, 9), "after '...'", "found '}'")
        self.err_at("{ ... 1 }", p(1, 7), "after '...'", "found number 1")
        self.err_at("{ ... @d }", p(1, 10), "expected '{'")
        self.err_at("{ a .. }", p(1, 5), "expected '...'")
        self.err_at("{ a . }", p(1, 5), "expected '...'")
        self.err_at("{ ... {} }", p(1, 8), "expected a selection")
        self.err_at("fragment on on T { a }", p(1, 10), "fragment name", 'found name "on"')
        self.err_at("fragment on T { a }", p(1, 10), "not a valid fragment name")
        self.err_at("fragment F { a }", p(1, 12), "expected 'on'", "found '{'")
        self.err_at("fragment F on { a }", p(1, 15), "type name", "found '{'")
        self.err_at("fragment F on T", p(1, 16), "expected '{'", "found end of document")
        self.err_at("fragment { a }", p(1, 10), "fragment name", "found '{'")
        self.err_at("fragment F on T {}", p(1, 18), "expected a selection")

    def test_documents(self) -> None:
        self.err_at("", p(1, 1), "operation or fragment definition", "found end of document")
        self.err_at("  \n ", p(2, 2), "found end of document")
        self.err_at("# only a comment\n,,,", p(2, 4), "found end of document")
        self.err_at("﻿", p(1, 2), "found end of document")
        for text in ("type Foo { a: Int }", "schema { query: Q }", "scalar S", "interface I { a: Int }",
                     "union U = A | B", "enum E { A }", "input I { a: Int }", "directive @d on FIELD",
                     "extend type Foo { a: Int }", '"description" type Foo { a: Int }'):
            self.err_at(text, p(1, 1), "type-system definitions are not supported")
        self.err_at("{ a }\ntype Foo { a: Int }", p(2, 1), "not supported", 'found name "type"')
        self.err_at("foo { a }", p(1, 1), "operation or fragment definition", 'found name "foo"')
        self.err_at("Query { a }", p(1, 1), 'found name "Query"')

    def test_ignored_tokens(self) -> None:
        self.assertEqual(self.names("{a b c}"), ["a", "b", "c"])
        # Commas, comments, a BOM and any whitespace change nothing but positions.
        self.assertEqual(
            self.names('﻿{,,a,# comment } " \\ é\n\tb\r\n,c # trailing comment without newline\r}#'),
            ["a", "b", "c"])
        self.assertEqual(self.val("[,1,,2,]"), self.val("[1 2]"))
        self.assertEqual(self.names("{a﻿b﻿ c}"), ["a", "b", "c"])

    def test_positions(self) -> None:
        # \n, \r\n and a bare \r each end a line.
        doc = parse_graphql("{\n  a\r\n   b\r    c\n}")
        self.assertEqual([f.pos for f in doc.operations[0].selection], [p(2, 3), p(3, 4), p(4, 5)])
        # Columns count scalar values, not bytes or UTF-16 units.
        self.err_at('{ a(s: "héé") ? }', p(1, 15), "'?'")
        self.err_at('{ a(s: "\U0001F600") ? }', p(1, 13), "'?'")
        self.err_at("{ a # \U0001F600é\n ? }", p(2, 2), "'?'")
        self.err_at("# \U0001F600é", p(1, 5), "end of document")
        # A BOM is one column.
        self.assertEqual(parse_graphql("﻿{ a }").operations[0].pos, p(1, 2))
        # Lines inside a block string count.
        self.err_at('{ a(s: """\n\r\n\r""") ? }', p(4, 6), "'?'")
        # Escapes are counted as written.
        self.err_at('{ a(s: "\\u0041\\n") ? }', p(1, 20), "'?'")
        # A non-ASCII character outside a string or comment is not a token.
        self.err_at("{ é }", p(1, 3), "unexpected character 'é'")
        self.err_at("{ a b }", p(1, 4), "unexpected character")
        self.err_at("{ a \0 }", p(1, 5), "unexpected character")

    def test_names_and_numbers(self) -> None:
        self.assertEqual(self.names("{ _ __a _1 aZ09_ }"), ["_", "__a", "_1", "aZ09_"])
        self.err_at("{ a-b }", p(1, 5), "expected a digit", "'b'")
        self.err_at("{ a%b }", p(1, 4), "unexpected character '%'")
        for text in ("0", "-0", "7", "123", "-12", "9223372036854775808123456789"):
            self.assertEqual(self.val(text), i(text))
        self.assertEqual(self.val("[1-2]"), Value("list", (i("1"), i("-2"))))
        for text in ("1.5", "-1.5e3", "1e10", "1E-2", "0.0", "-0.0", "1.5e+3", "0e0", "123.456E789", "0.000001",
                     "6.0221413e23"):
            self.assertEqual(self.val(text), Value("float", text))
        for text, column, part in (
                ("01", 8, "leading zero"), ("-01", 9, "leading zero"), ("00", 8, "leading zero"),
                ("1.", 9, "expected a digit"), (".5", 7, "expected '...'"), ("1e", 9, "expected a digit"),
                ("1e+", 10, "expected a digit"), ("1.e3", 9, "expected a digit"), ("1.0e", 11, "expected a digit"),
                ("-", 8, "expected a digit"), ("- 1", 8, "expected a digit"), ("+1", 7, "unexpected character '+'"),
                ("--1", 8, "expected a digit"), ("0x1F", 8, "end of the number"), ("1a", 8, "end of the number"),
                ("1_0", 8, "end of the number"), ("1.5x", 10, "end of the number"), ("1.2.3", 10, "end of the number"),
                ("1e3.4", 10, "end of the number"), ("1e3e4", 10, "end of the number"), ("1.0E", 11, "expected a digit"),
                ("0.", 9, "expected a digit"), ("1...", 9, "expected a digit"), ("123abc", 10, "found 'a'"),
                # Digits are ASCII digits.
                ("1٣", 8, "unexpected character")):
            self.val_err(text, column, part)

    def test_strings(self) -> None:
        self.assertEqual(self.val('""'), s(""))
        self.assertEqual(self.val('" white space "'), s(" white space "))
        self.assertEqual(self.val(r'"a\"b\\c\/d\b\f\n\r\te"'), s("a\"b\\c/d\b\f\n\r\te"))
        self.assertEqual(self.val(r'"Aéé￿\u0000"'), s("Aéé￿\0"))
        self.assertEqual(self.val('"unescaped é \U0001F600 # , { }"'), s("unescaped é \U0001F600 # , { }"))
        self.assertEqual(self.val('"a\tb\x7f"'), s("a\tb\x7f"))
        self.assertEqual(self.val(r'"😀"'), s("\U0001F600"))
        self.assertEqual(self.val(r'"😀!"'), s("\U0001F600!"))
        self.assertEqual(self.val(r'"𐀀􏿿"'), s("\U00010000\U0010FFFF"))
        self.assertEqual(self.val(r'"\u{41}\u{1F600}\u{0}\u{10FFFF}\u{00000041}\u{e9}"'),
                         s("A\U0001F600\0\U0010FFFFAé"))
        self.assertEqual(self.val('["" "a"]'), Value("list", (s(""), s("a"))))
        for text, column, part in (
                ('"abc', 7, "unterminated string"), ('"abc\ndef"', 7, "unterminated string"),
                ('"abc\rdef"', 7, "unterminated string"), ('"abc\\"', 7, "unterminated string"),
                ('"\\', 8, "invalid escape sequence"), (r'"a\x"', 9, "invalid escape sequence"),
                (r'"\a"', 8, "found 'a'"), ('"\\é"', 8, "invalid escape sequence"),
                (r'"\U0041"', 8, "invalid escape sequence"), (r'"\u12G4"', 8, "four hex digits"),
                (r'"\u123"', 8, "four hex digits"), (r'"\u"', 8, "four hex digits"), ('"\\u', 8, "four hex digits"),
                (r'"\uD83D"', 8, "lone surrogate"), (r'"\uDE00"', 8, "lone surrogate"),
                (r'"\uD83Dx"', 8, "lone surrogate"), (r'"\uD83D\n"', 8, "lone surrogate"),
                (r'"\uD83DA"', 8, "lone surrogate"), (r'"\uD83D\uD83D"', 8, "lone surrogate"),
                (r'"\uDE00\uD83D"', 8, "lone surrogate"), (r'"\uD83D\u{DE00}"', 8, "lone surrogate"),
                (r'"ab\uD83D\uDE0"', 10, "four hex digits"), (r'"\u{D800}"', 8, "surrogate"),
                (r'"\u{DFFF}"', 8, "surrogate"), (r'"\u{110000}"', 8, "beyond U+10FFFF"),
                (r'"\u{FFFFFFFFFFFFFFFFFFFF}"', 8, "beyond U+10FFFF"), (r'"\u{}"', 8, "expected a hex digit"),
                (r'"\u{41"', 8, "expected a hex digit or '}'"), (r'"\u{4 1}"', 8, "expected a hex digit or '}'"),
                (r'"\u{g}"', 8, "expected a hex digit"), ('"\\u{', 8, "expected a hex digit in"),
                ('"a\x01"', 9, "control character"), ('"\0"', 8, "control character"),
                ('"a\x1f"', 9, "control character"), ('"\b"', 8, "control character"),
                ('"\f"', 8, "control character")):
            self.val_err(text, column, part)

    def test_block_strings(self) -> None:
        def b(body: str) -> Value:
            return self.val('"""%s"""' % body)

        self.assertEqual(b(""), s(""))
        self.assertEqual(b(" white space "), s(" white space "))
        self.assertEqual(b('contains " quote'), s('contains " quote'))
        self.assertEqual(b('two "" quotes'), s('two "" quotes'))
        self.assertEqual(b('contains \\""" triple quote'), s('contains """ triple quote'))
        self.assertEqual(b('\\"""'), s('"""'))
        # No other escape is interpreted.
        self.assertEqual(b('unescaped \\n\\r\\b\\t\\f\\u1234 \\\\ \\" x'), s('unescaped \\n\\r\\b\\t\\f\\u1234 \\\\ \\" x'))
        self.assertEqual(b("multi\rline\r\nnormalized"), s("multi\nline\nnormalized"))
        self.assertEqual(b("unicode é \U0001F600"), s("unicode é \U0001F600"))
        # Common indentation is removed, and leading and trailing blank lines.
        self.assertEqual(b("\n    Hello,\n      World!\n\n    Yours,\n      GraphQL.\n  "),
                         s("Hello,\n  World!\n\nYours,\n  GraphQL."))
        self.assertEqual(b("\n\n    spans\n      multiple\n        lines\n\n    "), s("spans\n  multiple\n    lines"))
        # The first line does not count toward the indent, and keeps its own.
        self.assertEqual(b("  first\n    second\n   third"), s("  first\n second\nthird"))
        self.assertEqual(b("  x"), s("  x"))
        self.assertEqual(b("\n\t\ta\n\t\t\tb\n"), s("a\n\tb"))
        # Blank lines inside are kept; whitespace-only lines lose the indent.
        self.assertEqual(b("\n  a\n \n      \n  b\n"), s("a\n\n    \nb"))
        self.assertEqual(b("\n   \n\t\n"), s(""))
        self.assertEqual(b("   "), s(""))
        self.assertEqual(b("\n  a  \n  b\t\n"), s("a  \nb\t"))
        self.assertEqual(b("\n    a\nb\n"), s("    a\nb"))
        self.assertEqual(self.val('["""""" 1]'), Value("list", (s(""), i("1"))))
        self.err_at('{f(a: """abc)}', p(1, 7), "unterminated block string")
        self.err_at('{f(a: """abc"")}', p(1, 7), "unterminated block string")
        self.err_at('{f(a: """abc\\""")}', p(1, 7), "unterminated block string")
        self.err_at('{f(a: """\n\n', p(1, 7), "unterminated block string")
        self.err_at('{f(a: """a\x01""")}', p(1, 11), "control character")
        self.err_at('{f(a: """\n\0""")}', p(2, 1), "control character")
        # Four closing quotes: the block ends at the first three.
        self.err_at('{f(a: """a"""")}', p(1, 14), "unterminated string")

    def test_values(self) -> None:
        self.assertEqual(self.val("$v"), Value("variable", "v"))
        self.assertEqual(self.val("$ v"), Value("variable", "v"))
        self.assertEqual(self.val("true"), Value("boolean", True))
        self.assertEqual(self.val("false"), Value("boolean", False))
        self.assertEqual(self.val("null"), Value("null"))
        for name in ("RED", "True", "nulls", "on"):
            self.assertEqual(self.val(name), Value("enum", name))
        self.assertEqual(self.val("[]"), Value("list", ()))
        self.assertEqual(self.val("{}"), Value("object", ()))
        self.assertEqual(self.val('[1, 2.0, "x", true, null, E, $v, [], {}]'), Value("list", (
            i("1"), Value("float", "2.0"), s("x"), Value("boolean", True), Value("null"), Value("enum", "E"),
            Value("variable", "v"), Value("list", ()), Value("object", ()))))
        self.assertEqual(self.val("{a: 1, b: {c: [$v]} true: false, a: 2}"), Value("object", (
            ("a", i("1")), ("b", Value("object", (("c", Value("list", (Value("variable", "v"),))),))),
            ("true", Value("boolean", False)), ("a", i("2")))))
        for text, column, part in (
                ("$", 8, "variable name"), ("$1", 8, "variable name"), ("[1", 9, "expected a value, found ')'"),
                ("[1}", 9, "expected a value, found '}'"), ("{a}", 9, "expected ':'"),
                ("{a: }", 11, "expected a value, found '}'"), ("{a: 1", 12, "object field name or '}'"),
                ("{1: 1}", 8, "object field name"), ('{"a": 1}', 8, "found a string"), ("{$a: 1}", 8, "found '$'"),
                ("@d", 7, "expected a value, found '@'"), (":", 7, "expected a value, found ':'"),
                ("!", 7, "expected a value, found '!'"), ("...", 7, "expected a value, found '...'")):
            self.val_err(text, column, part)

    def test_nesting_limits(self) -> None:
        def selection(depth: int) -> str:
            return "{a" * depth + "}" * depth

        def inline(depth: int) -> str:
            return "{a" + "...{a" * (depth - 1) + "}" * (depth - 1) + "}"

        def lists(depth: int) -> str:
            return "{f(a: " + "[" * depth + "]" * depth + ")}"

        def objects(depth: int) -> str:
            return "{f(a: " + "{k:" * depth + "1" + "}" * depth + ")}"

        def types(depth: int) -> str:
            return "query($v: " + "[" * depth + "T" + "]!" * depth + "){a}"

        for make in (selection, inline, lists, objects, types):
            parse_graphql(make(MAX_DEPTH))
        parse_graphql("fragment F on T " + selection(MAX_DEPTH))
        # The error is at the opening token that goes one too deep.
        self.err_at(selection(MAX_DEPTH + 1), p(1, 2 * MAX_DEPTH + 1), "selection sets are nested more than 64 deep")
        self.assertIn("selection sets", self.err(inline(MAX_DEPTH + 1)).message)
        self.err_at(lists(MAX_DEPTH + 1), p(1, 7 + MAX_DEPTH), "list and object values are nested more than 64 deep")
        self.assertIn("list and object values", self.err(objects(MAX_DEPTH + 1)).message)
        self.assertIn("list types", self.err(types(MAX_DEPTH + 1)).message)
        self.assertIn("selection sets", self.err("fragment F on T " + selection(MAX_DEPTH + 1)).message)
        # Mixed lists and objects share the one limit.
        self.assertIn("list and object values", self.err("{f(a: " + "[{k:" * 33 + "}]" * 33 + ")}").message)
        parse_graphql("{f(a: " + "[{k:" * 32 + "1" + "}]" * 32 + ")}")
        # The limit is on depth, not on size.
        parse_graphql("{" + "a{b{c}} " * 5000 + "}")
        parse_graphql("{f(a: [" + "[[1]] " * 5000 + "])}")

    def test_hostile_text_raises_only_the_typed_error(self) -> None:
        n = 200_000
        for text in ("{" * n, "{a" * n, "{f(a: " + "[" * n, "{f(a: " + "{k:" * n, "query($v: " + "[" * n,
                     "{..." * n, "{ a(x: \"" + "\\" * n, "#" * n, "\"" * n, "{ a @d" * n, "query Q(" * n,
                     "fragment F on T " + "{...{" * n, 12, None, b"\xff{ a }", "{ a \ud800 }"):
            with self.assertRaises(GraphqlParseError):
                parse_graphql(text)
        self.assertEqual(self.names(b"{ a b }"), ["a", "b"])        # type: ignore[arg-type]
        # Every truncation and a spread of mutations of a document using the whole grammar.
        sink = ('query Q($a: [Int!]! = [1, 2] @d, $b: T = {k: "v\\u0041\\n", e: E}) @dir(x: $a) {\n'
                '  alias: field(arg: $a, s: """block\n  "quoted" \\""" text""", f: -1.5e3, n: null) @skip(if: true) {\n'
                "    ...Frag @include(if: false)\n    ... on Type { a b }\n    ... @d { c }\n  }\n}\n"
                "fragment Frag on Type @d { x y { z } } # comment é\n"
                "mutation M { m(v: [true, false, {a: [1]}]) }")
        parse_graphql(sink)
        rng = random.Random(7)
        junk = '{}[]()!$:=@|&.#",\\\n\r\t\0 ﻿é\U0001F600aZ_09-+eE"""'
        texts = [sink[:cut] for cut in range(len(sink))]
        for _ in range(3000):
            at = rng.randrange(len(sink))
            texts.append(sink[:at] + rng.choice(junk) + sink[at + rng.randrange(2):])
        for text in texts:
            try:
                parse_graphql(text)
            except GraphqlParseError as e:
                self.assertTrue(e.line >= 1 and e.column >= 1 and e.message)


# ── The corpus ───────────────────────────────────────────────────────────────

class Corpus(unittest.TestCase):
    maxDiff = None

    def test_signature_fold(self) -> None:
        self.assertEqual(pql.fold(0, 0), 0)
        self.assertEqual(pql.fold(0, 1), 0x100000001B3 << 23)              # the multiply, then the rotation
        self.assertEqual(pql.fold(1 << 63, 0), 1 << 22)                    # (2^63 * odd) mod 2^64 = 2^63, rotated
        self.assertTrue(all(0 <= pql.fold(x, y) < 1 << 64 for x in (0, 1, (1 << 64) - 1) for y in (0, (1 << 64) - 1)))
        self.assertEqual(pql.member_signature(3), 0x6F6E000000000003)
        # `{ count }` of the corpus: one field, its signature folded into the start.
        loaded = schema()
        found = loaded.objects[loaded.query].field("count")
        assert found is not None
        query = pql.compile_query(loaded, "{ count }")
        self.assertEqual(query.signature, pql.fold(pql.SIGNATURE_START, found[1].signature))
        self.assertEqual(query.signature, int.from_bytes(bytes.fromhex("235dbdf894592ac2"), "little"))   # as recorded
        self.assertEqual(query.request, query.signature.to_bytes(8, "little") + query.pql)

    def test_the_published_schemas_decode_and_encode_identically(self) -> None:
        for path in (os.path.join(CONFORMANCE, "pql", "schema.bin"),
                     os.path.join(RUST_FIXTURES, "gql_schema_rtokens.bin"),
                     os.path.join(RUST_FIXTURES, "pql_cpp_schema.bin")):
            data = load(path)
            loaded = pql.load_schema(data)
            self.assertEqual(loaded.to_bytes(), data, path)
            self.assertEqual(loaded.hash, pql.schema_hash(data))
        loaded = schema()
        self.assertEqual([o.name for o in loaded.objects],
                         ["Query", "Item", "Shop", "ItemConnection", "ItemEdge", "PageInfo", "Mutation"])
        self.assertEqual((loaded.query, loaded.mutation), (0, 6))
        self.assertEqual([(u.name, u.members) for u in loaded.unions], [("SearchResult", (1, 2))])
        item = loaded.objects[1]
        self.assertIsNone(item.slots[8])                                   # a hidden slot keeps its place
        self.assertEqual(item.field("note")[0], 9)                         # type: ignore[index]
        self.assertIsNone(item.field("secret"))
        self.assertIsNone(rtokens_schema().mutation)

    def test_every_case_of_the_corpus(self) -> None:
        loaded = schema()
        cases = corpus()
        self.assertEqual(len(cases), CASES)
        compiled = refused = 0
        for case in cases:
            name = case["name"]
            if case.get("compiles") is False:
                with self.assertRaises((PqlCompileError, GraphqlParseError), msg=name):
                    pql.compile_query(loaded, case["text"], variables=case["variables"])
                refused += 1
                continue
            query = pql.compile_query(loaded, case["text"], variables=case["variables"])
            self.assertEqual(query.request.hex(), case["request"], name)
            answer = bytes.fromhex(case["answer"])
            self.assertEqual(pql.read_answer(loaded, query, answer), case["response"], name)
            # The variables as a mapping are the variables as text.
            again = pql.compile_query(loaded, case["text"], variables=json.loads(case["variables"]))
            self.assertEqual(again, query, name)
            self.assertEqual(len(query.keys), len(query.units), name)
            self.assertEqual(len(query.keys), len(query.positions), name)
            # The plain text is the same value: only 64-bit integers are written differently.
            plain = pql.read_answer(loaded, query, answer, plain=True)
            self.assertEqual(json.loads(plain, parse_int=str), json.loads(case["response"], parse_int=str), name)
            compiled += 1
        self.assertEqual((compiled, refused), (COMPILED, REFUSED))

    def test_every_case_of_the_parameter_corpus(self) -> None:
        """Queries with parameters (``conformance/pql/parameters.json``): every kind of argument, written
        in the query and given through a variable, and the values a client refuses."""
        loaded = schema()
        with open(os.path.join(CONFORMANCE, "pql", "parameters.json"), encoding="utf-8") as f:
            cases = json.load(f)
        compiled = refused = 0
        for case in cases:
            name = case["name"]
            if case.get("compiles") is False:
                with self.assertRaises((PqlCompileError, GraphqlParseError), msg=name):
                    pql.compile_query(loaded, case["text"], variables=case["variables"])
                refused += 1
                continue
            query = pql.compile_query(loaded, case["text"], variables=case["variables"])
            self.assertEqual(query.request.hex(), case["request"], name)
            self.assertEqual(pql.read_answer(loaded, query, bytes.fromhex(case["answer"])), case["response"], name)
            again = pql.compile_query(loaded, case["text"], variables=json.loads(case["variables"]))
            self.assertEqual(again, query, name)
            compiled += 1
        self.assertTrue(compiled > 40 and refused > 15, (compiled, refused))

    def test_plain_json_writes_wide_integers_as_numbers(self) -> None:
        loaded = schema()
        case = next(c for c in corpus() if c["name"] == "scalars and flatten")
        query = pql.compile_query(loaded, case["text"])
        answer = bytes.fromhex(case["answer"])
        self.assertIn('"big":"18446744073709551612"', pql.read_answer(loaded, query, answer))
        self.assertIn('"big":18446744073709551612,', pql.read_answer(loaded, query, answer, plain=True))

    def test_the_rtokens_corpus_with_a_custom_scalar(self) -> None:
        loaded = rtokens_schema()
        cases = rtokens()
        self.assertEqual(len(cases), RTOKENS_CASES)
        for case in cases:
            name = case["name"]
            query = pql.compile_query(loaded, case["text"], handlers=RTOKENS_HANDLERS)
            self.assertEqual(query.request.hex(), case["request"], name)
            response = pql.read_answer(loaded, query, bytes.fromhex(case["answer"]), handlers=RTOKENS_HANDLERS)
            self.assertEqual(response, case["response"], name)
        # The scalar's text form is its handler's: a text that is not a name is refused.
        with self.assertRaises(PqlCompileError) as raised:
            pql.compile_query(loaded, '{ userSettings(user: "Not A Name") { settings { autoDebit } } }',
                              handlers=RTOKENS_HANDLERS)
        self.assertIn('Argument "user" of field "userSettings" has an invalid value: "Not A Name"',
                      raised.exception.message)


def _decimal_text(prefix: str) -> Any:
    def from_text(text: str) -> Any:
        digits = text[len(prefix):]
        if not text.startswith(prefix) or not digits.isascii() or not digits.isdigit() or int(digits) >> 64:
            raise ValueError("not the text of the type")
        return {"value": int(digits)}
    return from_text


#: The custom scalars of the C++ fixtures (graphql_cpp_interop.rs): each a record of one u64 on the wire.
CPP_HANDLERS = {
    "AccountName": psio.Handler(to_text=lambda v: f"acct-{v['value']}", from_text=_decimal_text("acct-")),
    "AccountNumber": psio.Handler(to_text=lambda v: f"a{v['value']}", from_text=_decimal_text("a")),
}
#: Per model: 150 generated queries, then those with arguments (``with_arguments`` in the Rust test).
CPP_CASES = {"gqlt": 193, "gqls": 164}
#: Per model: the answers with field errors, and those of them whose data is null.
CPP_ERRORS = {"gqlt": (88, 75), "gqls": (0, 0)}


class CppCorpus(unittest.TestCase):
    """The C++ service's fixtures: its published schema, queries, and for each the pql answer it gave and
    the response of its text engine (``the_cpp_fixtures_answer_as_their_text_engine_does``)."""

    maxDiff = None

    def model(self, name: str) -> None:
        def lines(kind: str) -> List[str]:
            with open(os.path.join(RUST_FIXTURES, f"pql_cpp_{name}_{kind}.tsv"), encoding="utf-8", newline="") as f:
                return f.read().split("\n")[:-1]

        data = load(os.path.join(RUST_FIXTURES, f"pql_cpp_{name}_schema.bin"))
        loaded = pql.load_schema(data)
        self.assertEqual(loaded.to_bytes(), data)
        cases, results = lines("cases"), lines("results")
        self.assertEqual((len(cases), len(results)), (CPP_CASES[name], CPP_CASES[name]))
        with_errors = null_data = 0
        for case, result in zip(cases, results):
            text, request = case.split("\t")
            answer, response = result.split("\t", 1)
            query = pql.compile_query(loaded, text, handlers=CPP_HANDLERS)
            self.assertEqual(query.request.hex(), request, text)
            got = pql.read_answer(loaded, query, bytes.fromhex(answer), handlers=CPP_HANDLERS)
            self.assertEqual(got, response, text)
            with_errors += '"errors"' in got
            null_data += got.startswith('{"data":null,')
        self.assertEqual((with_errors, null_data), CPP_ERRORS[name])

    def test_gqlt(self) -> None:
        self.model("gqlt")

    def test_gqls(self) -> None:
        self.model("gqls")

    def test_the_rust_queries_against_the_cpp_schema_of_the_same_service(self) -> None:
        # a_rust_client_queries_the_cpp_service: the requests and the answers the C++ service gave.
        def rows(name: str) -> List[List[str]]:
            with open(os.path.join(RUST_FIXTURES, name), encoding="utf-8", newline="") as f:
                return [line.split("\t") for line in f.read().split("\n")[:-1]]

        loaded = pql.load_schema(load(os.path.join(RUST_FIXTURES, "pql_cpp_schema.bin")))
        # The same 8 bytes; in the C++ schema the scalar is a record of one u64, not a bare u64.
        handlers = {"AccountNumber": psio.Handler(to_text=lambda v: psio.number_to_name(v["value"]),
                                                  from_text=lambda text: {"value": _account_from_text(text)})}
        requests, answers, cases = rows("pql_cpp_requests.tsv"), rows("pql_cpp_answers.tsv"), rtokens()
        self.assertEqual((len(requests), len(answers)), (RTOKENS_CASES, RTOKENS_CASES))
        for case, (name, request), (answered, answer) in zip(cases, requests, answers):
            self.assertEqual((name, answered), (case["name"], case["name"]))
            query = pql.compile_query(loaded, case["text"], handlers=handlers)
            self.assertEqual(query.request.hex(), request, name)
            self.assertEqual(pql.read_answer(loaded, query, bytes.fromhex(answer), handlers=handlers),
                             case["response"], name)


# ── The compiler ─────────────────────────────────────────────────────────────

class Compiler(unittest.TestCase):
    maxDiff = None

    def setUp(self) -> None:
        self.schema = schema()

    def refused(self, text: Any, message: str, pos: Any = None, **options: Any) -> PqlCompileError:
        with self.assertRaises(PqlCompileError, msg=repr(text)) as raised:
            pql.compile_query(self.schema, text, **options)
        e = raised.exception
        self.assertEqual(e.message, message)
        if pos is not None:
            self.assertEqual((e.line, e.column), pos)
        self.assertEqual(str(e), f"{message} (line {e.line}, column {e.column})")
        return e

    def same(self, a: str, b: str, **options: Any) -> None:
        self.assertEqual(pql.compile_query(self.schema, a, **options).request,
                         pql.compile_query(self.schema, b).request)

    def test_the_messages_of_the_reference(self) -> None:
        r = self.refused
        r("{ nope }", 'Cannot query field "nope" on type "Query".', (1, 3))
        r("{ item { id } }", 'Argument "id" of field "item" is required.', (1, 3))
        r("{ item(id: null) { id } }", 'Argument "id" of field "item" is required.')
        r("{ item(id: 1, id: 2) { id } }", 'Argument "id" is given twice.')
        r("{ item(id: 1, x: 2) { id } }", 'Unknown argument "x" on field "item".')
        r("{ item(id: 1) { id { x } } }", 'Field "id" has no subfields to select.', (1, 17))
        r("{ item(id: 1) }", 'Field "item" needs a selection of subfields.')
        r("{ item(id: 4294967296) { id } }", 'Argument "id" of field "item" has an invalid value: 4294967296')
        r('{ item(id: "1") { id } }', 'Argument "id" of field "item" has an invalid value: "1"')
        r("{ items(filter: {min: 1, tags: [], color: BLUE}) { id } }",
          'Argument "filter" of field "items" has an invalid value: {"min":1,"tags":[],"color":"BLUE"}')
        r('{ search(text: "x") { id } }',
          'Field "id" cannot be selected on the union "SearchResult": select it in a fragment on a member type.')
        r('{ search(text: "x") { ... on Query { count } } }', '"Query" is not a member of the union "SearchResult".')
        r('{ search(text: "x") { ... on Item @skip(if: true) { id } } }', 'Nothing is selected on "SearchResult".')
        r("{ count @skip(if: true) }", 'Nothing is selected on "Query".', (1, 1))
        r("query($id: Int!) { item(id: $id) { id } }", 'Variable "$id" is required.', (1, 7))
        r("{ item(id: $id) { id } }", 'Variable "$id" is not defined.')
        r("subscription { count }", "Subscriptions are not supported.", (1, 1))
        r("{ a: item(id: 1) { id } a: item(id: 2) { id } }",
          'Fields "a" conflict: they select different fields or arguments.', (1, 25))
        r("{ a: count a: scale(by: 1) }", 'Fields "a" conflict: they select different fields or arguments.')
        r("{ item(id: 1) { id }", "expected a selection (a field name or '...'), found end of document", (1, 21))
        r("{ count @x }", 'Unknown directive "@x".', (1, 9))
        r("{ count @skip }", 'Directive "@skip" needs the argument "if".')
        r("{ count @include(if: 1) }", 'Directive "@include" needs a Boolean "if".')
        r("{ ...F }", 'Unknown fragment "F".', (1, 3))
        r("{ ...F } fragment F on Query { ...F }", 'Fragment "F" spreads itself.')
        r("{ ...F } fragment F on Query { ...G } fragment G on Query { count ...F }", 'Fragment "F" spreads itself.')
        r("{ ...F } fragment F on Item { id }", 'Fragment "F" is on "Item" and cannot be spread on "Query".')
        r("{ ... on Item { id } }", 'A fragment on "Item" cannot be spread on "Query".')
        r("{ __typename(x: 1) }", '"__typename" takes no arguments and has no subfields.')
        r("{ __schema { types { name } } }",
          '"__schema" is answered from the schema, not by the service (see introspection).')
        r("{ count } { count }", "The document has no operation to run, or several and no name.", (1, 1))
        r("query A { count } query B { count }", "The document has no operation to run, or several and no name.",
          operation_name="C")
        r("{ scale(by: [" + "[" * 40 + "]" * 40 + "]) }", "The value is nested too deeply.")
        r("{ count }", "variables must be a JSON object", variables="[1]")
        self.assertTrue(r("{ count }", "variables: Expecting value: line 1 column 1 (char 0)", variables="?"))
        with self.assertRaises(PqlCompileError):
            pql.compile_query(rtokens_schema(), "mutation { x }")       # "This service has no mutations."

    def test_a_parse_error_is_a_compile_error(self) -> None:
        e = self.refused("{ a ? }", "unexpected character '?'", (1, 5))
        self.assertIsInstance(e.__cause__, GraphqlParseError)
        self.assertIsInstance(e, PsioError)
        self.assertIsInstance(e, PqlError)

    def test_operations_are_chosen_by_name(self) -> None:
        text = "query A { count } query B { a: count } mutation M { bump(by: 1) }"
        self.assertEqual(pql.compile_query(self.schema, text, operation_name="A").keys, ("count",))
        self.assertEqual(pql.compile_query(self.schema, text, operation_name="B").keys, ("a",))
        mutation = pql.compile_query(self.schema, text, operation_name="M")
        self.assertEqual(mutation.pql[:4], b"p\x01\x01\x00")
        # A document already parsed compiles as its text does.
        self.assertEqual(pql.compile_query(self.schema, parse_graphql(text), operation_name="M"), mutation)

    def test_fragments_variables_and_directives_are_resolved_before_sending(self) -> None:
        plain = "{ item(id: 5) { id note } scale(by: 2.5) }"
        fancy = """
            query Q($id: Int!, $more: Boolean = false, $by: Float!, $unused: String) {
              ...Root
              scale(by: $by)
            }
            fragment Root on Query { item(id: $id) { ...Fields ... on Item { note @skip(if: $more) } } }
            fragment Fields on Item { id name @include(if: $more) }
        """
        self.same(fancy, plain, variables={"id": 5, "by": 2.5})
        self.same(fancy, plain, variables='{"id": 5, "by": 2.5, "more": false}')
        self.same(fancy, "{ item(id: 5) { id name } scale(by: 2.5) }", variables={"id": 5, "by": 2.5, "more": True})
        # A variable with no value and no default: the argument is not given; a null one is null.
        self.same("query($n: Int) { page(first: $n) { nodes { id } } }", "{ page { nodes { id } } }")
        self.same("query($n: Int) { page(first: $n) { nodes { id } } }", "{ page(first: null) { nodes { id } } }",
                  variables={"n": None})
        self.same("query($n: Int = 2) { page(first: $n) { nodes { id } } }", "{ page(first: 2) { nodes { id } } }")
        # A variable inside a value.
        self.same("query($m: Int, $c: Color) { items(filter: {min: $m, tags: [], color: $c}) { id } }",
                  "{ items(filter: {min: 1, tags: [], color: RED}) { id } }", variables={"m": 1, "c": "RED"})
        # Fields with one response key merge, their selections in order.
        self.same("{ item(id: 7) { id } item(id: 7) { name id } }", "{ item(id: 7) { id name } }")
        # The order arguments are written in does not matter.
        self.same("{ scale(color: GREEN, by: 2) }", "{ scale(by: 2, color: GREEN) }")

    def test_a_query_that_expands_without_bound_is_too_large(self) -> None:
        # Fragments that each spread the next one twice: 2^25 selections from twenty-five lines.  The
        # compiler stops at a million (as the Rust one does).
        text = "{ item(id: 1) { ...F0 } }\n" + "".join(
            f"fragment F{i} on Item {{ ...F{i + 1} ...F{i + 1} }}\n" for i in range(25)) + "fragment F25 on Item { id }\n"
        self.assertEqual(pql.MAX_SELECTIONS, 1_000_000)
        for compile_it in (lambda: pql.compile_query(self.schema, text), lambda: pql.prepare(self.schema, text)):
            with self.assertRaises(PqlCompileError) as raised:
                compile_it()
            self.assertEqual(raised.exception.message, "The query is too large.")
            self.assertEqual(raised.exception.pos, pql.Pos(1, 1))
        # Under the limit the same shape compiles: 2^10 spreads of one field are one field.
        small = "{ item(id: 1) { ...F0 } }\n" + "".join(
            f"fragment F{i} on Item {{ ...F{i + 1} ...F{i + 1} }}\n" for i in range(10)) + "fragment F10 on Item { id }\n"
        self.assertEqual(pql.compile_query(self.schema, small).pql,
                         pql.compile_query(self.schema, "{ item(id: 1) { id } }").pql)

    def test_integers_in_the_unit_and_beyond_i_json(self) -> None:
        def units(text: str, **options: Any) -> List[int]:
            q = pql.compile_query(self.schema, text, **options).pql
            return [int.from_bytes(q[at:at + 2], "little") for at in range(8, 8 + 2 * int.from_bytes(q[4:6], "little"), 2)]

        # 0..=255 for an integer type is in the unit; anything else is on the heap.
        self.assertEqual(units("{ big(n: 7, m: 255) }"), [7 | pql.ARGS, 7, 0x8000 | 1 << 10 | 255])
        self.assertEqual(units("{ big(n: 256, m: -1) }"), [7 | pql.ARGS, 1 << 8, 0, 0x8000 | 1 << 10 | 1 << 8, 8])
        self.assertEqual(units("query($n: UInt64!) { big(n: $n, m: 0) }", variables={"n": 9}),
                         [7 | pql.ARGS, 9, 0x8000 | 1 << 10])
        # A float type takes no immediate.
        self.assertEqual(units("{ scale(by: 2) }"), [6 | pql.ARGS, 0x8000 | 1 << 8, 0])
        # An integer beyond 2^53 - 1 is written as GraphQL has it, a plain literal, or as I-JSON has it.
        heap = pql.compile_query(self.schema, "{ big(n: 18446744073709551615, m: -9007199254740993) }").pql[-16:]
        self.assertEqual(heap, bytes.fromhex("ffffffffffffffffffffffffffffdfff"))
        self.same("{ big(n: 18446744073709551615, m: -9007199254740993) }",
                  '{ big(n: "18446744073709551615", m: "-9007199254740993") }')
        self.same("query($n: UInt64!, $m: Int64!) { big(n: $n, m: $m) }",
                  "{ big(n: 18446744073709551615, m: -9007199254740993) }",
                  variables={"n": 18446744073709551615, "m": -9007199254740993})
        with self.assertRaises(PqlCompileError):
            pql.compile_query(self.schema, "{ big(n: 18446744073709551616, m: 0) }")
        with self.assertRaises(PqlCompileError):
            pql.compile_query(self.schema, "{ big(n: %s, m: 0) }" % ("9" * 5000))

    def test_the_response_type_is_derived_from_the_units(self) -> None:
        query = pql.compile_query(self.schema, '{ a: count search(text: "x") { __typename ... on Shop { title } } }')
        self.assertEqual(pql.derive_response(self.schema, query.pql, query.keys), query.response_type)
        self.assertEqual(query.keys, ("a", "search", "__typename", "__typename", "title"))
        root = query.response_type["value"]
        self.assertEqual((root.type, [m["name"] for m in root.value["members"]]), ("Object", ["a", "search"]))
        union = root.value["members"][1]["type"]["value"].value["type"]["value"]
        self.assertEqual((union.type, [m["name"] for m in union.value["members"]], union.value["attributes"]),
                         ("Variant", ["Item", "Shop"], [{"name": "untagged", "value": None}]))
        with self.assertRaises(PqlError):
            pql.derive_response(self.schema, query.pql, query.keys[:-1])        # fewer keys than fields

    def test_malformed_pql_never_derives_a_type_by_accident(self) -> None:
        rng = random.Random(11)
        for case in corpus():
            if case.get("compiles") is False:
                continue
            query = pql.compile_query(self.schema, case["text"], variables=case["variables"])
            good = query.pql
            trials = [good[:cut] for cut in range(len(good))]
            for _ in range(300):
                bad = bytearray(good)
                bad[rng.randrange(len(bad))] ^= 1 << rng.randrange(8)
                trials.append(bytes(bad))
            for bad in trials:
                try:
                    pql.derive_response(self.schema, bad, query.keys)
                except PqlError:
                    pass

    def test_hostile_text_raises_only_the_typed_error(self) -> None:
        rng = random.Random(3)
        junk = '{}[]()!$:=@|&.#",\\\n\0 éaZ_09-eE'
        for case in corpus():
            text = case["text"]
            texts = [text[:cut] for cut in range(len(text))]
            for _ in range(200):
                at = rng.randrange(len(text))
                texts.append(text[:at] + rng.choice(junk) + text[at + rng.randrange(2):])
            for mutated in texts:
                try:
                    pql.compile_query(self.schema, mutated, variables=case["variables"])
                except PqlCompileError:
                    pass
        deep: Any = 1
        for _ in range(100_000):
            deep = [deep]
        for text, options in (
                ("{" * 100_000, {}), (12, {}), (None, {}), ("{ a \ud800 }", {}),
                ('{ search(text: "\\uD800") { __typename } }', {}),
                ("{ item(id: 1) " + "{ ... " * 70 + "{ id }" + "}" * 70 + " }", {}),
                ("query($f: Filter!) { items(filter: $f) { id } }", {"variables": {"f": deep}}),
                ("query($f: Filter!) { items(filter: $f) { id } }", {"variables": '{"f": ' + "[" * 100_000}),
                ("query($f: Filter!) { items(filter: $f) { id } }", {"variables": {"f": object()}}),
                ("query($f: Filter!) { items(filter: $f) { id } }", {"variables": {"f": float("nan")}}),
                ("query($f: String!) { search(text: $f) { __typename } }", {"variables": {"f": "\ud800"}}),
                ("{ count }", {"variables": 5}),
                ("{ count }", {"handlers": {"utf8": psio.Handler()}})):
            with self.assertRaises((PqlCompileError, PqlError), msg=repr(text)[:60]):
                pql.compile_query(self.schema, text, **options)
        # The fragment-depth limit is the compiler's own.
        chain = "{ ...F0 } " + " ".join(f"fragment F{n} on Query {{ ...F{n + 1} }}" for n in range(40))
        self.refused(chain + " fragment F40 on Query { count }", 'Fragment "F33" spreads itself.')


# ── The answer ───────────────────────────────────────────────────────────────

class Hardening(unittest.TestCase):
    """The client does not write what the service refuses: an integer that is no value of the
    argument's type is an error where the query is compiled (rust/psio/tests/graphql_hardening.rs
    writes the schema)."""

    def test_integer_out_of_range_does_not_compile(self) -> None:
        loaded = pql.load_schema(load(os.path.join(RUST_FIXTURES, "pql_hardening_schema.bin")))
        for text in ["{ tiny(v: 128) }", "{ tiny(v: 200) }", "{ tiny(v: 255) }", "{ tiny(v: -129) }",
                     "{ maybe(v: 200) }", "{ byte(v: 256) }", "{ byte(v: -1) }", "mutation { step(by: 200) }"]:
            with self.subTest(text=text):
                with self.assertRaises(psio.PsioError):
                    pql.compile_query(loaded, text)
        for text in ["{ tiny(v: 127) }", "{ tiny(v: -128) }", "{ byte(v: 255) }", "{ small(v: 200) }"]:
            with self.subTest(text=text):
                self.assertGreater(len(pql.compile_query(loaded, text).pql), 8)


class Answer(unittest.TestCase):
    maxDiff = None

    def test_refusals_and_the_envelope(self) -> None:
        loaded = schema()
        query = pql.compile_query(loaded, "{ count }")
        self.assertEqual(pql.read_answer(loaded, query, b"\x01no \"such\" slot\n"),
                         '{"errors":[{"message":"no \\"such\\" slot\\n"}]}')
        self.assertEqual(pql.read_answer(loaded, query, b"\x02"),
                         '{"errors":[{"message":"the query was compiled for other definitions of the fields it uses"}]}')
        self.assertEqual(pql.request_error("a\tb\x01é\\"), '{"errors":[{"message":"a\\tb\\u0001é\\\\"}]}')
        good = bytes.fromhex("00050000000405000000")
        self.assertEqual(pql.read_answer(loaded, query, good), '{"data":{"count":5}}')
        self.assertEqual(pql.read_answer(loaded, query, bytearray(good)), '{"data":{"count":5}}')
        # No data bytes: a non-nullable field failed with nothing nullable above it, and `data` is null.
        failed = b"\x00\x00\x00\x00\x00" + psio.Schema({"E": {"Object": {"message": psio.ir.STRING, "path": {"List": psio.ir.U32}}}}
                                                  ).type({"List": "E"}).to_pssz([{"message": "no", "path": [0]}])
        self.assertEqual(pql.read_answer(loaded, query, failed),
                         '{"data":null,"errors":[{"message":"no","locations":[{"line":1,"column":3}],"path":["count"]}]}')
        for bad in (b"", b"\x00", b"\x00\x05\x00\x00", b"\x03", b"\x01\xff", good[:-1], good + b"\x00",
                    b"\x00\xff\xff\xff\xff" + good[5:], "text", None):
            with self.assertRaises(PqlAnswerError, msg=repr(bad)):
                pql.read_answer(loaded, query, bad)

    def test_field_errors_have_locations_and_paths(self) -> None:
        loaded = schema()
        case = next(c for c in corpus() if c["name"] == "field errors with paths")
        query = pql.compile_query(loaded, case["text"])
        response = json.loads(pql.read_answer(loaded, query, bytes.fromhex(case["answer"])))
        self.assertEqual(response["errors"], [
            {"message": "it failed", "locations": [{"line": 3, "column": 3}], "path": ["bad"]},
            {"message": "bad cell", "locations": [{"line": 4, "column": 3}], "path": ["matrix", 1, 0]},
        ])

    def test_truncated_and_mutated_answers_raise_only_the_typed_error(self) -> None:
        rng = random.Random(5)
        read = accepted = 0
        for loaded, cases, handlers in ((schema(), corpus(), None), (rtokens_schema(), rtokens(), RTOKENS_HANDLERS)):
            for case in cases:
                if case.get("compiles") is False:
                    continue
                query = pql.compile_query(loaded, case["text"], variables=case.get("variables"), handlers=handlers)
                good = bytes.fromhex(case["answer"])
                trials = [good[:cut] for cut in range(len(good))]
                for _ in range(400):
                    bad = bytearray(good)
                    for _ in range(rng.randrange(1, 3)):
                        bad[rng.randrange(len(bad))] ^= 1 << rng.randrange(8)
                    trials.append(bytes(bad))
                trials += [good + b"\x00", good + good, good[:5] + good[6:]]
                for bad in trials:
                    read += 1
                    try:
                        text = pql.read_answer(loaded, query, bad, handlers=handlers)
                    except PqlAnswerError:
                        continue
                    # What is accepted is a GraphQL response.
                    self.assertTrue(set(json.loads(text)) <= {"data", "errors"})
                    accepted += 1
                # No truncation is read as the whole answer.
                for cut in range(len(good)):
                    try:
                        self.assertNotEqual(pql.read_answer(loaded, query, good[:cut], handlers=handlers),
                                            case["response"])
                    except PqlAnswerError:
                        pass
        self.assertGreater(read, 10_000)
        self.assertLess(accepted, read)

    def test_bytes_that_are_not_a_schema(self) -> None:
        good = load(os.path.join(CONFORMANCE, "pql", "schema.bin"))
        rng = random.Random(9)
        trials: List[Any] = [good[:cut] for cut in range(0, len(good), 7)] + [b"", good + b"\x00", "text", None]
        for _ in range(300):
            bad = bytearray(good)
            bad[rng.randrange(len(bad))] ^= 1 << rng.randrange(8)
            trials.append(bytes(bad))
        loaded = refused = 0
        for bad in trials:
            try:
                candidate = pql.load_schema(bad)
            except PqlSchemaError:
                refused += 1
                continue
            loaded += 1
            # A schema that loads is one the compiler can walk: typed errors only.
            for case in corpus():
                try:
                    query = pql.compile_query(candidate, case["text"], variables=case["variables"])
                    if "answer" in case:
                        pql.read_answer(candidate, query, bytes.fromhex(case["answer"]))
                except PqlError:
                    pass
        self.assertGreater(refused, 100)
        # Indices the compiler follows are checked when the schema is loaded.
        value = dict(schema().value)
        value["query"] = 99
        with self.assertRaises(PqlSchemaError):
            pql.PqlSchema(value)
        with self.assertRaises(PqlSchemaError):
            pql.PqlSchema({"objects": []})


# ── Introspection ────────────────────────────────────────────────────────────

INTROSPECTION_CASES = 14


def introspection() -> Any:
    with open(os.path.join(CONFORMANCE, "pql", "introspection.json"), encoding="utf-8") as f:
        return json.load(f)


class Introspection(unittest.TestCase):
    maxDiff = None

    def test_every_recorded_case(self) -> None:
        loaded = schema()
        cases = introspection()
        self.assertEqual(len(cases), INTROSPECTION_CASES)
        errors = 0
        for case in cases:
            self.assertEqual(pql.introspect(loaded, case["text"], variables=case["variables"]), case["response"],
                             case["name"])
            self.assertTrue(pql.is_introspection(case["text"]), case["name"])
            errors += case["response"].startswith('{"errors"')
        self.assertEqual(errors, 2)

    def test_what_is_an_introspection_query(self) -> None:
        for text in ("{ __typename }", "{ __schema { types { name } } }", '{ a: __type(name: "X") { name } }',
                     "query Q { ...F ... { __typename } } fragment F on Query { __schema { description } }"):
            self.assertTrue(pql.is_introspection(text), text)
        for text in ("{ count }", "{ __schema { types { name } } count }", "{ __typename", "", 7,
                     "mutation { __typename }", "{ __typename } { __typename }", "{ ...F }",
                     "{ ...F } fragment F on Query { ...F }", "{ ... { count } }", "{ __other }"):
            self.assertFalse(pql.is_introspection(text), repr(text))
        loaded = schema()
        not_one = pql.request_error(
            'Not an introspection query: one query that selects only "__schema", "__type" or "__typename".')
        self.assertEqual(pql.introspect(loaded, "{ count }"), not_one)
        self.assertEqual(pql.introspect(loaded, "{ __schema { types { name } } count }"), not_one)
        self.assertEqual(pql.introspect(loaded, "{ __typename"), pql.request_error(
            "expected a selection (a field name or '...'), found end of document (line 1, column 13)"))

    def test_the_content_rules(self) -> None:
        def ask(loaded: pql.PqlSchema, text: str, **options: Any) -> Any:
            response = json.loads(pql.introspect(loaded, text, **options))
            self.assertNotIn("errors", response, text)
            return response["data"]

        loaded = schema()
        # A fragment on the service's query type is one on the root; `includeDeprecated` is accepted and ignored.
        self.assertEqual(
            ask(loaded, "{ ...R ... on Query { __typename } } fragment R on Query { t: __type(name: \"Shop\") "
                        "{ __typename fields(includeDeprecated: false) { __typename name isDeprecated } "
                        "interfaces { name } enumValues { name } inputFields { name } possibleTypes { name } } }"),
            {"t": {"__typename": "__Type", "fields": [
                {"__typename": "__Field", "name": "title", "isDeprecated": False},
                {"__typename": "__Field", "name": "items", "isDeprecated": False}],
                "interfaces": [], "enumValues": None, "inputFields": None, "possibleTypes": None},
             "__typename": "Query"})
        # A reference expands as deep as the query goes: Query.matrix is [[Item]!]!, and Item has fields again.
        deep = ask(loaded, '{ __type(name: "Query") { fields { name type { kind ofType { kind ofType { kind ofType '
                           "{ kind ofType { kind name fields { name type { ofType { name fields { name } } } } } } } } } } } }")
        matrix = next(f for f in deep["__type"]["fields"] if f["name"] == "matrix")["type"]
        kinds = []
        while matrix is not None and "kind" in matrix:
            kinds.append(matrix["kind"])
            last, matrix = matrix, matrix.get("ofType")
        self.assertEqual(kinds, ["NON_NULL", "LIST", "NON_NULL", "LIST", "OBJECT"])
        self.assertEqual(last["name"], "Item")
        self.assertEqual(last["fields"][0], {"name": "id", "type": {"ofType": {"name": "Int", "fields": None}}})
        # Directives, skip / include and variables are the compiler's.
        self.assertEqual(ask(loaded, "query($on: Boolean!) { __schema { queryType { name @skip(if: $on) kind } "
                                     "directives @include(if: $on) { name isRepeatable description } } }",
                             variables={"on": True}),
                         {"__schema": {"queryType": {"kind": "OBJECT"}, "directives": [
                             {"name": "skip", "isRepeatable": False,
                              "description": "Leaves out the field or fragment when `if` is true."},
                             {"name": "include", "isRepeatable": False,
                              "description": "Keeps the field or fragment only when `if` is true."}]}})
        # A schema with no mutation root; its custom scalar is listed after GraphQL's own.
        tokens = rtokens_schema()
        data = ask(tokens, "{ __schema { mutationType { name } subscriptionType { name } types { kind name } } }")
        self.assertIsNone(data["__schema"]["mutationType"])
        names = [t["name"] for t in data["__schema"]["types"]]
        self.assertEqual(names[:len(tokens.objects)], [o.name for o in tokens.objects])
        scalars = [t["name"] for t in data["__schema"]["types"] if t["kind"] == "SCALAR"]
        self.assertEqual(scalars[:5], ["Int", "Float", "String", "Boolean", "ID"])
        self.assertIn("AccountNumber", scalars)
        self.assertEqual(len(names), len(set(names)))
        # An argument's type is its GraphQL type text read back.
        for type_name, optional, expected in (
                ("Int", False, ["NON_NULL", "SCALAR"]), ("Int", True, ["SCALAR"]),
                ("[String!]", False, ["NON_NULL", "LIST", "NON_NULL", "SCALAR"]),
                ("[String!]", True, ["LIST", "NON_NULL", "SCALAR"]), ("[[Int]!]", True, ["LIST", "NON_NULL", "LIST", "SCALAR"]),
                ("[Int", False, ["NON_NULL", "SCALAR"]), ("Int!", True, ["NON_NULL", "SCALAR"])):
            wrappers, named = pql._type_of_arg(pql.Arg("a", None, type_name, optional))
            self.assertEqual(list(wrappers) + [named[0]], expected, type_name)

    def test_hostile_text_is_an_error_response(self) -> None:
        loaded = schema()
        rng = random.Random(13)
        junk = '{}()!$:@.",\\\n aZ_'
        for case in introspection():
            text = case["text"]
            texts = [text[:cut] for cut in range(0, len(text), 3)]
            for _ in range(60):
                at = rng.randrange(len(text))
                texts.append(text[:at] + rng.choice(junk) + text[at + rng.randrange(2):])
            for mutated in texts:
                self.assertTrue(set(json.loads(pql.introspect(loaded, mutated, variables=case["variables"])))
                                <= {"data", "errors"})
        for text, variables in (("{" * 100_000, None), (None, None), ("{ __typename }", "?"),
                                ("{ __type(name: 5) { name } }", None),
                                ("{ __schema " + "{ types { ofType " * 40 + "{ name }" + "} }" * 40 + " }", None)):
            self.assertEqual(list(json.loads(pql.introspect(loaded, text, variables=variables))), ["errors"])


# ── Back as text ─────────────────────────────────────────────────────────────

TEXT_CASES = 21


class Text(unittest.TestCase):
    maxDiff = None

    def test_the_schema_definition_language(self) -> None:
        with open(os.path.join(CONFORMANCE, "pql", "schema.graphql"), encoding="utf-8", newline="") as f:
            self.assertEqual(pql.to_sdl(schema()), f.read())
        # No mutation root, and a custom scalar declared first.
        sdl = pql.to_sdl(rtokens_schema())
        self.assertTrue(sdl.startswith("scalar AccountNumber\n\nscalar UInt64\n\ntype Query {\n"), sdl[:80])
        self.assertTrue(sdl.endswith("}\n") and not sdl.endswith("\n\n"))
        self.assertNotIn("schema {", sdl)
        # Roots that are not found by name need a `schema` block; a type with no fields is written bare.
        value = json.loads(json.dumps(schema().value, default=lambda v: {"__variant": [v.type, v.value]}),
                           object_hook=lambda d: psio.Variant(*d["__variant"]) if "__variant" in d else d)
        value["objects"][0]["name"] = "Root"
        value["objects"][2]["slots"] = [None]
        sdl = pql.to_sdl(pql.PqlSchema(value))
        self.assertTrue(sdl.startswith("schema {\n  query: Root\n  mutation: Mutation\n}\n\nscalar Filter\n\n"))
        self.assertIn("\n\ntype Shop\n\ntype ItemConnection {\n", sdl)
        value["mutation"] = None        # a type named Mutation that is not the mutation root
        value["objects"][0]["name"] = "Query"
        self.assertTrue(pql.to_sdl(pql.PqlSchema(value)).startswith("schema {\n  query: Query\n}\n\n"))

    def test_every_compiled_query_back_as_text(self) -> None:
        loaded = schema()
        cases = {case["name"]: case for case in corpus()}
        with open(os.path.join(CONFORMANCE, "pql", "text.json"), encoding="utf-8") as f:
            recorded = json.load(f)
        self.assertEqual(len(recorded), TEXT_CASES)
        for row in recorded:
            name = row["name"]
            case = cases[name]
            query = pql.compile_query(loaded, case["text"], variables=case["variables"])
            self.assertEqual(query.request.hex(), row["request"], name)
            text = pql.to_graphql(loaded, query)
            self.assertEqual(text, row["graphql"], name)
            again = pql.compile_query(loaded, text)
            self.assertEqual(again.request.hex(), row["request"], name)
            self.assertEqual(again.keys, query.keys, name)

    def test_the_other_corpora_compile_back_to_the_same_bytes(self) -> None:
        count = 0
        loaded = rtokens_schema()
        for case in rtokens():
            query = pql.compile_query(loaded, case["text"], handlers=RTOKENS_HANDLERS)
            text = pql.to_graphql(loaded, query, handlers=RTOKENS_HANDLERS)
            again = pql.compile_query(loaded, text, handlers=RTOKENS_HANDLERS)
            self.assertEqual((again.request, again.keys), (query.request, query.keys), case["name"])
            count += 1
        for model in ("gqlt", "gqls"):
            loaded = pql.load_schema(load(os.path.join(RUST_FIXTURES, f"pql_cpp_{model}_schema.bin")))
            with open(os.path.join(RUST_FIXTURES, f"pql_cpp_{model}_cases.tsv"), encoding="utf-8", newline="") as f:
                for line in f.read().split("\n")[:-1]:
                    query = pql.compile_query(loaded, line.split("\t")[0], handlers=CPP_HANDLERS)
                    again = pql.compile_query(loaded, pql.to_graphql(loaded, query, handlers=CPP_HANDLERS),
                                              handlers=CPP_HANDLERS)
                    self.assertEqual((again.request, again.keys), (query.request, query.keys), line[:60])
                    count += 1
        self.assertEqual(count, RTOKENS_CASES + sum(CPP_CASES.values()))

    def test_what_is_not_a_query_of_the_schema(self) -> None:
        loaded = schema()
        query = pql.compile_query(loaded, "{ a: count }")

        def refused(pql_bytes: Any, keys: Any, message: str, against: Any = loaded) -> None:
            with self.assertRaises(PqlError, msg=message) as raised:
                pql.to_graphql(against, pql.PqlQuery(pql_bytes, keys, (), (), None, 0))
            self.assertEqual(str(raised.exception), message)

        good = query.pql
        self.assertEqual(pql.to_graphql(loaded, query), "{\n  a: count\n}")
        refused(good[:7], ("a",), "not a pql query")
        refused(b"q" + good[1:], ("a",), "not a pql query")
        refused(good[:2] + b"\x02" + good[3:], ("a",), "not a pql query")
        refused(good + b"\x00", ("a",), "the size does not match the header")
        refused(good, (), "fewer keys than fields")
        refused(good, ("a", "b"), "more keys than fields")
        refused(good, ("a b",), "the response key 'a b' is not a GraphQL name")
        refused(good[:2] + b"\x01" + good[3:], ("a",), "a mutation for a schema that has none", rtokens_schema())
        refused(b"p\x01\x00\x00\x00\x00\x00\x00", (), "an empty selection set")
        refused(b"p\x01\x00\x00\x01\x00\x00\x00\x08\x30", ("a",), "a selection set exactly where a field is an object")
        refused(b"p\x01\x00\x00\x01\x00\x00\x00\x07\x00", ("a",), "a required argument is missing")
        refused(b"p\x01\x00\x00\x01\x00\x00\x00\x63\x00", ("a",), "no such field")
        refused(b"p\x01\x00\x00\x02\x00\x00\x00\x06\x20\x05\x80", ("a",),
                "an immediate for an argument that is not an integer")
        refused(b"p\x01\x00\x00\x03\x00\x00\x00\x06\x20\x00\x81\x09\x00", ("a",), "an argument value outside the heap")
        with self.assertRaises(PqlError):
            pql.to_graphql(loaded, object())

    def test_truncated_and_mutated_pql_is_refused_or_is_text_that_parses(self) -> None:
        rng = random.Random(17)
        written = refused = 0
        for loaded, cases, handlers in ((schema(), corpus(), None), (rtokens_schema(), rtokens(), RTOKENS_HANDLERS)):
            for case in cases:
                if case.get("compiles") is False:
                    continue
                query = pql.compile_query(loaded, case["text"], variables=case.get("variables"), handlers=handlers)
                good = query.pql
                trials = [good[:cut] for cut in range(len(good))]
                for _ in range(500):
                    bad = bytearray(good)
                    for _ in range(rng.randrange(1, 3)):
                        bad[rng.randrange(len(bad))] ^= 1 << rng.randrange(8)
                    trials.append(bytes(bad))
                # A consistent header over garbled units: the walk itself is what is tested.
                for _ in range(200):
                    bad = bytearray(good)
                    for _ in range(rng.randrange(1, 4)):
                        bad[rng.randrange(8, len(bad))] = rng.randrange(256)
                    trials.append(bytes(bad))
                for bad in trials:
                    try:
                        text = pql.to_graphql(loaded, pql.PqlQuery(bad, query.keys, (), (), None, 0),
                                              handlers=handlers)
                    except PqlError:
                        refused += 1
                        continue
                    parse_graphql(text)
                    written += 1
        self.assertGreater(refused, 10_000)
        self.assertGreater(written, 100)


# ── The client ───────────────────────────────────────────────────────────────

class Service:
    """A recorded service: the corpus's answers by request, behind the transport a client is given."""

    def __init__(self, schema_bytes: bytes) -> None:
        self.schema_bytes = schema_bytes
        self.answers = {bytes.fromhex(c["request"]): bytes.fromhex(c["answer"]) for c in corpus() if "request" in c}
        self.posts: List[str] = []

    def post(self, kind: str, body: bytes) -> bytes:
        self.posts.append(kind)
        if kind == "schema":
            return self.schema_bytes
        return self.answers.get(body, bytes((pql.OTHER_SCHEMA,)))


class Client(unittest.TestCase):
    maxDiff = None

    def setUp(self) -> None:
        self.schema_bytes = load(os.path.join(CONFORMANCE, "pql", "schema.bin"))

    def stale(self) -> bytes:
        """The schema of the service before `count` had the definition it has now."""
        value = json.loads(json.dumps(schema().value, default=lambda v: {"__variant": [v.type, v.value]}),
                           object_hook=lambda d: psio.Variant(*d["__variant"]) if "__variant" in d else d)
        value["objects"][0]["slots"][8]["signature"] ^= 1
        return pql.PqlSchema(value).to_bytes()

    def test_text_in_json_out(self) -> None:
        service = Service(self.schema_bytes)
        client = pql.PqlClient(service.post)
        self.assertIsNone(client.schema)
        for case in corpus():
            if case.get("compiles") is False:
                outcome = client.try_graphql(case["text"], case["variables"])
                self.assertFalse(outcome.compiled, case["name"])
                self.assertEqual(client.graphql(case["text"], case["variables"]), pql.request_error(outcome.text))
            else:
                self.assertEqual(client.graphql(case["text"], case["variables"]), case["response"], case["name"])
        # The schema is fetched once, and once more for each query that did not compile (it may be stale).
        self.assertEqual(service.posts.count("schema"), 1 + 2 * REFUSED)
        self.assertEqual(service.posts.count("query"), COMPILED)
        assert client.schema is not None
        self.assertEqual(client.schema.hash, pql.schema_hash(self.schema_bytes))

    def test_plain_json(self) -> None:
        client = pql.PqlClient(Service(self.schema_bytes).post, plain=True)
        self.assertEqual(client.graphql('{ big(n: "18446744073709551615", m: -9007199254740993) }'),
                         '{"data":{"big":"18446744073709551615 -9007199254740993"}}')
        self.assertIn('"big":18446744073709551612,',
                      client.graphql("{ item(id: 3) { id name color tags weight ratio big neg note } }"))

    def test_one_retry_after_the_service_was_upgraded(self) -> None:
        service = Service(self.stale())
        client = pql.PqlClient(service.post)
        self.assertEqual(client.graphql("{ item(id: 4) { id note } }"), '{"data":{"item":{"id":4,"note":null}}}')
        # The held schema is stale for `count`: the service answers 2, the client fetches again and compiles again.
        service.schema_bytes = self.schema_bytes
        self.assertEqual(client.graphql("{ count }"), '{"data":{"count":5}}')
        self.assertEqual(service.posts, ["schema", "query", "query", "schema", "query"])

    def test_no_second_retry(self) -> None:
        # The service keeps publishing the schema the client holds and keeps refusing: asked once, then told.
        service = Service(self.stale())
        client = pql.PqlClient(service.post)
        self.assertEqual(client.graphql("{ count }"), pql.request_error(
            "the service refused the query as compiled for other field definitions than the ones it publishes"))
        self.assertEqual(service.posts, ["schema", "query", "schema"])
        # It publishes another schema each time and still refuses: one retry, then the refusal.
        service = Service(self.stale())
        client = pql.PqlClient(service.post)
        client.graphql("{ item(id: 4) { id note } }")
        service.schema_bytes = load(os.path.join(RUST_FIXTURES, "gql_schema_rtokens.bin"))
        self.assertEqual(client.try_graphql("{ count }"),
                         pql.Outcome(False, 'Cannot query field "count" on type "Query". (line 1, column 3)'))

    def test_a_stale_schema_is_refreshed_before_a_query_is_refused(self) -> None:
        service = Service(load(os.path.join(RUST_FIXTURES, "gql_schema_rtokens.bin")))
        client = pql.PqlClient(service.post)
        self.assertFalse(client.try_graphql("{ count }").compiled)
        service.schema_bytes = self.schema_bytes
        self.assertEqual(client.graphql("{ count }"), '{"data":{"count":5}}')
        self.assertEqual(service.posts, ["schema", "schema", "schema", "query"])

    def test_what_cannot_be_read(self) -> None:
        with self.assertRaises(PqlAnswerError) as raised:
            pql.PqlClient(lambda kind, body: b"not a schema").graphql("{ count }")
        self.assertIn("the service's schema cannot be read", str(raised.exception))
        service = Service(self.schema_bytes)
        client = pql.PqlClient(lambda kind, body: service.post(kind, body) if kind == "schema" else b"\x07")
        with self.assertRaises(PqlAnswerError):
            client.graphql("{ count }")

        def down(kind: str, body: bytes) -> bytes:
            raise ConnectionError("down")

        with self.assertRaises(ConnectionError):        # the transport's own errors are the caller's
            pql.PqlClient(down).graphql("{ count }")

    def test_introspection_is_answered_from_the_schema(self) -> None:
        service = Service(self.schema_bytes)
        client = pql.PqlClient(service.post)
        for case in introspection():
            self.assertEqual(client.graphql(case["text"], case["variables"]), case["response"], case["name"])
            self.assertTrue(client.try_graphql(case["text"], case["variables"]).compiled)
        self.assertEqual(service.posts, ["schema"])                 # nothing is sent for them
        # Mixed with the service's own fields it is not an introspection query: the compiler says why.
        self.assertEqual(client.try_graphql("{ __schema { types { name } } count }"), pql.Outcome(
            False, '"__schema" is answered from the schema, not by the service (see introspection). (line 1, column 3)'))


if __name__ == "__main__":
    unittest.main()
