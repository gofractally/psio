"""psio.pql: prepared queries with parameters (docs/pql.md, sections 3 and 4).

The acceptance test is the corpus the Rust service recorded
(``conformance/pql/prepared.json``, written by
``rust/psio/tests/graphql_prepared.rs``): every prepared query byte for byte,
its signature, its parameters and its text; every request byte for byte, or
refused; every answer read to the recorded response.
"""

from __future__ import annotations

import dataclasses
import json
import os
import random
import unittest
from typing import Any, Dict, List

from support import CONFORMANCE

from psio import pql
from psio.graphql_parser import Value
from psio.pql import PqlCompileError, PqlError, PqlRequestError, parse_graphql

from test_pql import RTOKENS_HANDLERS, corpus, load, rtokens_schema, schema as corpus_schema

# The least the corpus holds (rows are added to it; none is taken away).
QUERIES = 28
ANSWERED = 51
NOT_SENT = 20
NOT_PREPARED = 12
NOT_COMPILED = 8
REQUESTS = 29


def prepared_corpus() -> Any:
    with open(os.path.join(CONFORMANCE, "pql", "prepared.json"), encoding="utf-8") as f:
        return json.load(f)


def schema() -> pql.PqlSchema:
    return pql.load_schema(load(os.path.join(CONFORMANCE, "pql", "prepared-schema.bin")))


def signature(query: pql.PqlQuery) -> bytes:
    return query.signature.to_bytes(8, "little")


def units_of(pql_bytes: bytes) -> List[int]:
    count = pql_bytes[4] | pql_bytes[5] << 8
    return [pql_bytes[at] | pql_bytes[at + 1] << 8 for at in range(8, 8 + 2 * count, 2)]


class PreparedCorpus(unittest.TestCase):
    maxDiff = None

    def test_the_published_schema(self) -> None:
        data = load(os.path.join(CONFORMANCE, "pql", "prepared-schema.bin"))
        loaded = pql.load_schema(data)
        self.assertEqual(loaded.to_bytes(), data)
        with open(os.path.join(CONFORMANCE, "pql", "prepared-schema.graphql"), encoding="utf-8", newline="") as f:
            self.assertEqual(pql.to_sdl(loaded), f.read())

    def test_every_query_and_call_of_the_corpus(self) -> None:
        loaded = schema()
        recorded = prepared_corpus()
        self.assertGreaterEqual(len(recorded["queries"]), QUERIES)
        answered = not_sent = not_prepared = not_compiled = 0
        for case in recorded["queries"]:
            name = case["name"]
            if case.get("prepares") is False:
                with self.assertRaises(PqlCompileError, msg=name) as refused:
                    pql.prepare(loaded, case["text"], case["bound"])
                # In the words every client has for it.
                self.assertEqual(refused.exception.message, case["message"], name)
                not_prepared += 1
                # Compiled for one request with these values, the text is refused as well, and for the
                # same reason.
                if "inline" in case:
                    for variables in (case["inline"], json.loads(case["inline"])):
                        with self.assertRaises(PqlCompileError, msg=name) as refused:
                            pql.compile_query(loaded, case["text"], variables=variables)
                        self.assertEqual(refused.exception.message, case["message"], name)
                    not_compiled += 1
                continue
            query = pql.prepare(loaded, case["text"], case["bound"])
            self.assertEqual(query.pql.hex(), case["query"], name)
            self.assertEqual(signature(query).hex(), case["signature"], name)
            self.assertEqual([{"name": p.name, "type": p.type_name, "required": p.required, "nullable": p.nullable,
                               "default": p.has_default} for p in query.parameters], case["parameters"], name)
            self.assertEqual(query.pql[3], len(query.parameters), name)
            # The bound variables as a mapping are the bound variables as text.
            self.assertEqual(pql.prepare(loaded, case["text"], json.loads(case["bound"])), query, name)
            # Back to text, and the text prepares to the same query.
            text = pql.to_graphql(loaded, query)
            self.assertEqual(text, case["graphql"], name)
            again = pql.prepare(loaded, text)
            self.assertEqual((again.pql, again.signature, again.keys), (query.pql, query.signature, query.keys), name)
            # (A default is the literal the text has.)
            self.assertEqual([dataclasses.replace(p, default=None) for p in again.parameters],
                             [dataclasses.replace(p, default=None) for p in query.parameters], name)
            self.assertEqual([p.has_default for p in again.parameters], [p.has_default for p in query.parameters])
            # Without the names the parameters are numbered, and that text too is the same query.
            bare = pql.to_graphql(loaded, dataclasses.replace(query, parameters=()))
            numbered = pql.prepare(loaded, bare)
            self.assertEqual((numbered.pql, numbered.keys), (query.pql, query.keys), name)
            self.assertEqual([p.name for p in numbered.parameters], [f"p{n}" for n in range(len(query.parameters))])
            # The response type does not depend on the parameters.
            self.assertEqual(pql.derive_response(loaded, query.pql, query.keys), query.response_type, name)
            for call in case["calls"]:
                what = f"{name}: {call['variables']}"
                if call.get("sent") is False:
                    for variables in (call["variables"], json.loads(call["variables"])):
                        with self.assertRaises(PqlRequestError, msg=what):
                            pql.prepared_request(loaded, query, variables)
                    not_sent += 1
                    continue
                request = pql.prepared_request(loaded, query, call["variables"])
                self.assertEqual(request.hex(), call["request"], what)
                self.assertEqual(pql.prepared_request(loaded, query, json.loads(call["variables"])), request, what)
                values = pql.prepared_values(loaded, query, call["variables"]) if query.parameters else b""
                self.assertEqual(request, signature(query) + query.pql + values, what)
                answer = bytes.fromhex(call["answer"])
                self.assertEqual(pql.read_answer(loaded, query, answer), call["response"], what)
                answered += 1
        for count, least in zip((answered, not_sent, not_prepared, not_compiled),
                                (ANSWERED, NOT_SENT, NOT_PREPARED, NOT_COMPILED)):
            self.assertGreaterEqual(count, least)

    def test_every_request_no_client_writes(self) -> None:
        loaded = schema()
        recorded = prepared_corpus()
        queries = {case["name"]: case for case in recorded["queries"]}
        self.assertGreaterEqual(len(recorded["requests"]), REQUESTS)
        for row in recorded["requests"]:
            case = queries[row["query"]]
            query = pql.prepare(loaded, case["text"], case["bound"])
            self.assertEqual(pql.read_answer(loaded, query, bytes.fromhex(row["answer"])), row["response"],
                             row["name"])

    def test_a_query_without_parameters_prepares_to_the_query_it_always_was(self) -> None:
        loaded = corpus_schema()
        count = 0
        for case in corpus():
            if case.get("compiles") is False:
                continue
            # Variables that are all given a value when it is prepared: the query compiled for one request.
            # (A variable left to its default is a parameter, so its default is given as its value here.)
            operation = parse_graphql(case["text"]).operations[0]
            bound = dict({v.name: v.default for v in operation.variables if v.default is not None},
                         **json.loads(case["variables"]))
            plain = pql.compile_query(loaded, case["text"], variables=case["variables"])
            query = pql.prepare(loaded, case["text"], bound)
            self.assertEqual(query, plain, case["name"])
            self.assertEqual(query.parameters, ())
            self.assertEqual(query.request.hex(), case["request"], case["name"])
            self.assertEqual(pql.prepared_request(loaded, query).hex(), case["request"], case["name"])
            self.assertEqual(pql.prepared_request(loaded, query, {"other": 1}).hex(), case["request"])
            count += 1
        self.assertEqual(count, 21)


class Prepare(unittest.TestCase):
    maxDiff = None

    def setUp(self) -> None:
        self.schema = schema()

    def why(self, text: str, bound: Any = None) -> str:
        with self.assertRaises(PqlCompileError, msg=text) as raised:
            pql.prepare(self.schema, text, bound)
        return raised.exception.message

    def test_the_bytes_of_a_prepared_query(self) -> None:
        query = pql.prepare(self.schema, 'query($first: Int = 3, $id: Int!) { page(first: $first) { nodes { id } } '
                                         "item(id: $id) { id } }")
        raw = query.pql
        self.assertEqual(raw[:4], b"p\x01\x00\x02")                       # 'p', 1, a query, two parameters
        units = units_of(raw)
        self.assertEqual(len(raw), 8 + 2 * len(units) + 4 * 2 + (raw[6] | raw[7] << 8))
        # page(first: $first): argument 0, src 3, parameter 0, the last argument given.
        self.assertEqual(units[2], 0x8000 | 0 << 10 | pql.PARAMETER << 8 | 0)
        # item(id: $id): parameter 1.
        self.assertIn(0x8000 | pql.PARAMETER << 8 | 1, units)
        table = raw[8 + 2 * len(units):][:8]
        self.assertEqual(table, bytes((pql.PARAM_DEFAULT, 0, 0, 0, pql.PARAM_REQUIRED, 0, 0, 0)))
        self.assertEqual(raw[8 + 2 * len(units) + 8:], (3).to_bytes(4, "little"))     # the default, a u32
        # The same text with its values in it: one signature, one response type.
        inline = pql.compile_query(self.schema, "{ page(first: 3) { nodes { id } } item(id: 1) { id } }")
        self.assertEqual(query.signature, inline.signature)
        self.assertEqual(query.response_type, inline.response_type)
        self.assertEqual(query.keys, inline.keys)
        self.assertEqual(query.parameters[0], pql.Parameter("first", "Int", query.parameters[0].ty, False, True,
                                                            Value("int", "3")))
        self.assertTrue(query.parameters[0].has_default)
        self.assertFalse(query.parameters[1].has_default)

    def test_why_a_query_cannot_be_prepared(self) -> None:
        self.assertEqual(self.why("query($a: Int!) { sum(values: [$a, 2]) }"),
                         'Variable "$a" is inside a list or an input object: a parameter is a whole argument value. '
                         "Give it a value when the query is prepared, or pass the whole argument as one variable.")
        self.assertIn("is inside a list or an input object",
                      self.why("query($m: Int!) { items(filter: {min: $m, tags: []}) { id } }"))
        self.assertEqual(self.why("query($more: Boolean!) { item(id: 1) { id name @include(if: $more) } }"),
                         'Variable "$more" decides what is selected, and so the type of the answer: it cannot be a '
                         "parameter. Give it a value when the query is prepared.")
        self.assertIn("decides what is selected", self.why("query($s: Boolean!) { count @skip(if: $s) }"))
        self.assertEqual(self.why("query($id: String!) { item(id: $id) { id } }"),
                         'Variable "$id" is declared "String" and argument "id" of field "item" takes "Int".')
        self.assertEqual(self.why("query($id: [Int!]!) { item(id: $id) { id } }"),
                         'Variable "$id" is declared "[Int!]" and argument "id" of field "item" takes "Int".')
        self.assertEqual(self.why("query($v: [Int]!) { sum(values: $v) }"),
                         'Variable "$v" is declared "[Int]" and argument "values" of field "sum" takes "[Int!]".')
        self.assertEqual(self.why("query($id: Int) { item(id: $id) { id } }"),
                         'Variable "$id" may be null and argument "id" of field "item" is required: declare it '
                         '"Int!" or give it a default.')
        self.assertIn("may be null", self.why("query($id: Int = null) { item(id: $id) { id } }"))
        self.assertEqual(self.why("query($n: Int!) { pair(a: $n, b: $n) item(id: $n) { id } }"),
                         'Variable "$n" is given to arguments of different types ("a" and "id"): a parameter has one.')
        self.assertEqual(self.why("query($a: Int!) { pair(a: $a, b: $b) }"), 'Variable "$b" is not defined.')
        self.assertEqual(self.why('query($id: Int = "x") { item(id: $id) { id } }'),
                         'Argument "id" of field "item" has an invalid value: "x"')
        self.assertEqual(self.why("query($a: Int = 256, $b: Int!) { ints(a: $a, b: $b, c: 1, d: 1, e: 1, f: 1, g: 1, "
                                  "h: 1) }"), 'Argument "a" of field "ints" has an invalid value: 256')
        self.assertIn("found end of document", self.why("query($id: Int!) { item(id: $id) { id }"))
        self.assertEqual(self.why("mutation($by: Int!) { bump(by: $by) } query Q { count }"),
                         "The document has no operation to run, or several and no name.")
        # Compiling for one request is as it was: the variable needs its value.
        with self.assertRaises(PqlCompileError) as raised:
            pql.compile_query(self.schema, "query($id: Int!) { item(id: $id) { id } }")
        self.assertEqual(raised.exception.message, 'Variable "$id" is required.')

    def test_bound_variables_are_compiled_in(self) -> None:
        text = "query($more: Boolean!, $id: Int!, $tag: String!) { item(id: $id) { id name @include(if: $more) } " \
               "items(filter: {min: 1, tags: [$tag]}) { id } }"
        query = pql.prepare(self.schema, text, {"more": False, "tag": "t1"})
        self.assertEqual([p.name for p in query.parameters], ["id"])
        self.assertEqual(query.keys, ("item", "id", "items", "id"))
        # All of them bound: the query compiled for one request.
        bound = pql.prepare(self.schema, text, {"more": False, "tag": "t1", "id": 4})
        self.assertEqual(bound, pql.compile_query(self.schema, text, variables={"more": False, "tag": "t1", "id": 4}))
        # A bound null is null in the query, not a parameter.
        null = pql.prepare(self.schema, "query($n: Int, $s: String) { opt(n: $n, s: $s) }", {"n": None})
        self.assertEqual([p.name for p in null.parameters], ["s"])
        self.assertEqual(pql.to_graphql(self.schema, null), "query($s: String) {\n  opt(n: null, s: $s)\n}")

    def test_numbering_is_definition_order_among_the_variables_used(self) -> None:
        query = pql.prepare(self.schema, "query($b: Int!, $unused: Int, $a: Int!) { x: pair(a: $a, b: $b) "
                                         "count @skip(if: true) }")
        self.assertEqual([p.name for p in query.parameters], ["b", "a"])
        self.assertEqual(units_of(query.pql)[1:3], [0 << 10 | 3 << 8 | 1, 0x8000 | 1 << 10 | 3 << 8 | 0])
        # A variable only a skipped field uses is not a parameter.
        skipped = pql.prepare(self.schema, "query($a: Int!, $s: String!) { pair(a: $a, b: 1) text(s: $s) "
                                           "@include(if: false) }")
        self.assertEqual([p.name for p in skipped.parameters], ["a"])
        # Through a fragment and an operation chosen by name.
        text = "query A { count } query B($id: Int!) { ...F } fragment F on Query { item(id: $id) { id } }"
        named = pql.prepare(self.schema, text, operation_name="B")
        self.assertEqual([p.name for p in named.parameters], ["id"])
        self.assertEqual(pql.prepare(self.schema, parse_graphql(text), operation_name="B"), named)

    def test_the_default_is_in_the_heap_where_the_first_use_is(self) -> None:
        query = pql.prepare(self.schema, 'query($s: String = "dd", $w: [String!] = ["a"]) '
                                         '{ a: text(s: "first") b: text(s: $s) c: join(words: $w, sep: $s) }')
        raw = query.pql
        heap = raw[len(raw) - (raw[6] | raw[7] << 8):]
        self.assertTrue(heap.startswith(b"\x05\x00first\x02\x00dd"))
        table = raw[8 + 2 * len(units_of(raw)):][:8]
        self.assertEqual(table, bytes((pql.PARAM_DEFAULT, 0, 7, 0, pql.PARAM_DEFAULT, 0, 11, 0)))
        # `sep` may be null and `s` of `text` may not: null is not a value of the parameter.
        self.assertEqual([(p.name, p.nullable) for p in query.parameters], [("s", False), ("w", False)])
        text = pql.to_graphql(self.schema, query)
        self.assertEqual(text, 'query($s: String = "dd", $w: [String!] = ["a"]) {\n  a: text(s: "first")\n'
                               "  b: text(s: $s)\n  c: join(words: $w, sep: $s)\n}")
        self.assertEqual(pql.prepare(self.schema, text).pql, raw)

    def test_at_most_255_parameters(self) -> None:
        def text(count: int) -> str:
            return ("query(" + ", ".join(f"$v{n}: Boolean!" for n in range(count)) + ") { "
                    + " ".join(f"f{n}: flag(on: $v{n})" for n in range(count)) + " }")

        query = pql.prepare(self.schema, text(255))
        self.assertEqual((query.pql[3], len(query.parameters)), (255, 255))
        self.assertEqual(pql.prepare(self.schema, pql.to_graphql(self.schema, query)).pql, query.pql)
        request = pql.prepared_request(self.schema, query, {f"v{n}": n % 2 == 0 for n in range(255)})
        values = request[8 + len(query.pql):]
        self.assertEqual(len(values), 2 + 2 * 255 + 255)
        self.assertEqual(values[:4], bytes((255, 0)) + (2 + 2 * 255).to_bytes(2, "little"))
        self.assertEqual(self.why(text(256)), "The query has more parameters than a query can have (255).")

    def test_a_custom_scalar_as_a_parameter(self) -> None:
        loaded = rtokens_schema()
        text = "query($user: AccountNumber!, $first: Int = 2) { userBalances(user: $user, first: $first) " \
               "{ edges { cursor } } }"
        query = pql.prepare(loaded, text, handlers=RTOKENS_HANDLERS)
        self.assertEqual([(p.name, p.type_name) for p in query.parameters], [("user", "AccountNumber"), ("first", "Int")])
        back = pql.to_graphql(loaded, query, handlers=RTOKENS_HANDLERS)
        self.assertTrue(back.startswith("query($user: AccountNumber!, $first: Int = 2) {\n"), back)
        self.assertEqual(pql.prepare(loaded, back, handlers=RTOKENS_HANDLERS).pql, query.pql)
        request = pql.prepared_request(loaded, query, {"user": "alice"}, handlers=RTOKENS_HANDLERS)
        inline = pql.compile_query(loaded, '{ userBalances(user: "alice") { edges { cursor } } }',
                                   handlers=RTOKENS_HANDLERS)
        # The value in the request is the value the same text has in its heap.
        self.assertEqual(request[8 + len(query.pql):], bytes((2, 0, 6, 0, 0, 0)) + inline.pql[-8:])
        self.assertEqual(query.signature, inline.signature)
        with self.assertRaises(PqlRequestError):
            pql.prepared_request(loaded, query, {"user": "Not A Name!"}, handlers=RTOKENS_HANDLERS)


class Requests(unittest.TestCase):
    maxDiff = None

    def setUp(self) -> None:
        self.schema = schema()

    def refused(self, query: pql.PqlQuery, values: Any, message: str) -> None:
        with self.assertRaises(PqlRequestError, msg=message) as raised:
            pql.prepared_request(self.schema, query, values)
        self.assertEqual(str(raised.exception), message)

    def test_the_values_block(self) -> None:
        query = pql.prepare(self.schema, 'query($n: Int, $s: String = "d", $c: Color, $on: Boolean) '
                                         "{ opt(n: $n, s: $s, c: $c, on: $on) }")
        prefix = signature(query) + query.pql
        self.assertEqual(pql.prepared_request(self.schema, query), prefix + bytes((4, 0, 0, 0, 0, 0, 0, 0, 0, 0)))
        self.assertEqual(pql.prepared_request(self.schema, query, {}), pql.prepared_request(self.schema, query))
        request = pql.prepared_request(self.schema, query, {"n": -2, "s": "héllo", "c": None, "on": True})
        # count; offsets: n at 10, s at 14, c null, on at 22; an i32; a counted string; a bool.
        self.assertEqual(request[len(prefix):], bytes((4, 0, 10, 0, 14, 0, 1, 0, 22, 0)) + (-2).to_bytes(4, "little", signed=True)
                         + b"\x06\x00h\xc3\xa9llo" + b"\x01")
        self.assertEqual(pql.prepared_values(self.schema, query, {"on": False}),
                         bytes((4, 0, 0, 0, 0, 0, 0, 0, 10, 0, 0)))
        # GraphQL values (what the parser gives) are values too.
        self.assertEqual(pql.prepared_values(self.schema, query, {"c": Value("enum", "GREEN"), "n": Value("null")}),
                         pql.prepared_values(self.schema, query, {"c": "GREEN", "n": None}))
        # `query.request` is for a query whose arguments are all in it.
        with self.assertRaises(PqlRequestError):
            query.request

    def test_wide_integers_as_numbers_and_as_strings(self) -> None:
        text = "query($g: UInt64!, $h: Int64!) { ints(a: 1, b: 1, c: 1, d: 1, e: 1, f: 1, g: $g, h: $h) }"
        query = pql.prepare(self.schema, text)
        for g, h in ((18446744073709551615, -9223372036854775808), (9007199254740993, -9007199254740993), (7, -8)):
            numbers = pql.prepared_values(self.schema, query, {"g": g, "h": h})
            self.assertEqual(numbers[6:], g.to_bytes(8, "little") + h.to_bytes(8, "little", signed=True))
            self.assertEqual(pql.prepared_values(self.schema, query, {"g": str(g), "h": str(h)}), numbers)
            self.assertEqual(pql.prepared_values(self.schema, query, json.dumps({"g": g, "h": h})), numbers)
            # As the same values are in a query compiled for one request.
            inline = pql.compile_query(self.schema, text, variables={"g": str(g), "h": str(h)})
            self.assertEqual(inline.pql[-16:], numbers[6:])
            if g > 255:     # (a small integer that is a number is in the argument's unit)
                self.assertEqual(inline, pql.compile_query(self.schema, text, variables={"g": g, "h": h}))
        self.refused(query, {"g": 18446744073709551616, "h": 1},
                     'Variable "$g" has an invalid value: "18446744073709551616"')
        self.refused(query, {"g": "x", "h": 1}, 'Variable "$g" has an invalid value: "x"')
        self.refused(query, {"g": 1.5, "h": 1}, 'Variable "$g" has an invalid value: 1.5')

    def test_a_member_its_type_does_not_have_is_not_sent(self) -> None:
        """An input object's members are the ones its type has: one that is not is refused, not dropped."""
        argument = 'Argument "filter" of field "items" has a member "{}" that its type does not have.'
        for text, variables, member in [
            ("{ items(filter: {min: 1, tags: [], limit: 5}) { id } }", None, "limit"),
            # The first one, in the order the value has them; names are compared exactly.
            ("{ items(filter: {min: 1, Min: 2, tags: [], zzz: 1}) { id } }", None, "Min"),
            ("query($f: Filter = {min: 1, tags: [], limit: 5}) { items(filter: $f) { id } }", None, "limit"),
            ("query($f: Filter!) { items(filter: $f) { id } }", {"f": {"min": 1, "tags": [], "x": None}}, "x"),
            # Through a variable inside the value.
            ("query($c: Color) { items(filter: {min: 1, tags: [], colour: $c}) { id } }", {"c": "RED"}, "colour"),
        ]:
            with self.assertRaises(PqlCompileError, msg=text) as raised:
                pql.compile_query(self.schema, text, variables=variables)
            self.assertEqual(raised.exception.message, argument.format(member), text)
            with self.assertRaises(PqlCompileError, msg=text) as raised:
                pql.prepare(self.schema, text, variables)
            self.assertEqual(raised.exception.message, argument.format(member), text)
        query = pql.prepare(self.schema, "query($f: Filter!, $g: Filter) { items(filter: $f) { id } "
                                         "filtered(filter: $g) }")
        good = {"min": 1, "tags": []}
        self.refused(query, {"f": {"min": 1, "tags": [], "limit": 5}},
                     'Variable "$f" has a member "limit" that its type does not have.')
        self.refused(query, {"f": good, "g": {"min": 1, "tags": [], "color": "RED", "Min": 2}},
                     'Variable "$g" has a member "Min" that its type does not have.')
        self.assertEqual(pql.prepared_request(self.schema, query, {"f": good, "g": good})[:8],
                         query.signature.to_bytes(8, "little"))
        # A value that is not an object is the encoder's to refuse, as before.
        self.refused(query, {"f": [{"limit": 1}]}, 'Variable "$f" has an invalid value: [{"limit":1}]')

    def test_a_request_needs_the_values_of_its_parameters(self) -> None:
        query = pql.prepare(self.schema, "query($id: Int!) { item(id: $id) { id } }")
        for asked in (query, dataclasses.replace(query, parameters=())):
            with self.assertRaises(PqlRequestError) as raised:
                asked.request
            self.assertEqual(str(raised.exception), "the query has parameters: a request needs their values")
        self.assertEqual(pql.NEEDS_VALUES, "the query has parameters: a request needs their values")
        # A query without parameters has the request it always had, by either way of asking.
        plain = pql.prepare(self.schema, "{ count }")
        self.assertEqual(plain.request, plain.signature.to_bytes(8, "little") + plain.pql)
        self.assertEqual(pql.prepared_request(self.schema, plain), plain.request)

    def test_a_declared_type_is_checked_however_the_text_is_compiled(self) -> None:
        """A variable given to an argument whole is held to its declaration whether its value is compiled in,
        bound when the query is prepared, or each request's: the same text is refused in the same words."""
        declared = 'Variable "$id" is declared "String" and argument "id" of field "item" takes "Int".'
        nullable = ('Variable "$id" may be null and argument "id" of field "item" is required: declare it "Int!" '
                    "or give it a default.")
        for text, values, message in [
            ("query($id: String!) { item(id: $id) { id } }", {"id": 3}, declared),
            ("query($id: String = \"3\") { item(id: $id) { id } }", {}, declared),
            ("query($id: Int) { item(id: $id) { id } }", {"id": 3}, nullable),
            ("query($id: Int = null) { item(id: $id) { id } }", {"id": 3}, nullable),
            ("query($v: [Int]!) { sum(values: $v) }", {"v": [1]},
             'Variable "$v" is declared "[Int]" and argument "values" of field "sum" takes "[Int!]".'),
        ]:
            for compile_it in (lambda: pql.compile_query(self.schema, text, variables=values),
                               lambda: pql.prepare(self.schema, text, values),
                               lambda: pql.prepare(self.schema, text)):
                with self.assertRaises(PqlCompileError, msg=text) as raised:
                    compile_it()
                self.assertEqual(raised.exception.message, message, text)
        # What is declared as the argument is compiles as it did; a non-null variable may feed a nullable
        # argument, and a nullable one a required argument when it has a default.
        for text, values in [("query($id: Int!) { item(id: $id) { id } }", {"id": 3}),
                             ("query($id: Int = 3) { item(id: $id) { id } }", {}),
                             ("query($n: Int!) { page(first: $n) { nodes { id } } }", {"n": 3}),
                             ("query($v: [Int!]!) { sum(values: $v) }", {"v": [1]})]:
            self.assertEqual(pql.compile_query(self.schema, text, variables=values).pql[3], 0, text)
        # A variable inside a list or an input object is part of a value, and not declared as the argument.
        self.assertEqual(pql.compile_query(self.schema, "query($a: Int!) { sum(values: [$a, 2]) }",
                                           variables={"a": 1}).pql,
                         pql.compile_query(self.schema, "{ sum(values: [1, 2]) }").pql)

    def test_what_is_not_sent(self) -> None:
        query = pql.prepare(self.schema, 'query($s: String!, $id: Int = 1, $sep: String) { text(s: $s) '
                                         "item(id: $id) { id } join(words: [], sep: $sep) }")
        self.assertEqual([(p.required, p.nullable, p.has_default) for p in query.parameters],
                         [(True, False, False), (False, False, True), (False, True, False)])
        self.refused(query, {}, 'Variable "$s" is required.')
        self.refused(query, None, 'Variable "$s" is required.')
        self.refused(query, {"s": None}, 'Variable "$s" cannot be null.')
        self.refused(query, {"s": "x", "id": None}, 'Variable "$id" cannot be null.')
        self.refused(query, {"s": 1}, 'Variable "$s" has an invalid value: 1')
        self.refused(query, {"s": "x", "id": -1}, 'Variable "$id" has an invalid value: -1')
        self.refused(query, {"s": "x", "id": [1]}, 'Variable "$id" has an invalid value: [1]')
        self.refused(query, {"s": "x", "sep": {"a": 1}}, 'Variable "$sep" has an invalid value: {"a":1}')
        self.refused(query, {"s": Value("variable", "s")}, "A variable's value cannot hold a variable.")
        self.refused(query, {"s": "x" * 65536}, "the parameter values are larger than a request can carry")
        self.refused(query, {"s": "x" * 65526}, "the parameter values are larger than a request can carry")
        self.refused(query, {"s": "x" * 40000, "sep": "y" * 40000},
                     "the parameter values are larger than a request can carry")
        self.assertEqual(len(pql.prepared_values(self.schema, query, {"s": "x" * 65525})), pql.MAX_VALUE_BYTES)
        self.refused(query, 5, "variables must be a JSON object")
        self.refused(query, "[1]", "variables must be a JSON object")
        with self.assertRaises(PqlRequestError):
            pql.prepared_request(self.schema, query, "{")
        # Names the query does not have are not looked at.
        self.assertEqual(pql.prepared_request(self.schema, query, {"s": "x", "other": object()}),
                         pql.prepared_request(self.schema, query, {"s": "x"}))
        # The parameters must be the query's.
        self.refused(dataclasses.replace(query, parameters=query.parameters[:2]), {"s": "x"},
                     "the parameters are not one per parameter of the query")
        self.refused(dataclasses.replace(query, parameters=()), {"s": "x"},
                     "the parameters are not one per parameter of the query")
        with self.assertRaises(PqlRequestError):
            pql.prepared_request(self.schema, object(), {})       # type: ignore[arg-type]

    def test_hostile_values_raise_only_the_typed_error(self) -> None:
        query = pql.prepare(self.schema, "query($f: Filter!, $x: Float!, $s: String!, $w: [String!]!) "
                                         "{ items(filter: $f) { id } floats(x: $x, y: 1) text(s: $s) join(words: $w) }")
        good: Dict[str, Any] = {"f": {"min": 1, "tags": []}, "x": 1.5, "s": "s", "w": []}
        pql.prepared_request(self.schema, query, good)
        deep: Any = 1
        for _ in range(100_000):
            deep = [deep]
        for name, value in (("f", deep), ("f", object()), ("f", {"min": float("nan"), "tags": []}), ("f", {1: 2}),
                            ("f", b"bytes"), ("x", float("nan")),
                            ("x", float("inf")), ("x", "1.5"), ("x", 10 ** 400), ("s", "\ud800"), ("s", b"s"),
                            ("w", ["a", None]), ("w", "a"), ("w", [["a"]]), ("w", ["x" * 70_000]), ("w", {"a"})):
            with self.assertRaises(PqlRequestError, msg=f"{name}: {type(value).__name__}"):
                pql.prepared_request(self.schema, query, dict(good, **{name: value}))
        with self.assertRaises(PqlRequestError):
            pql.prepared_request(self.schema, query, '{"f": ' + "[" * 100_000)


class PreparedText(unittest.TestCase):
    maxDiff = None

    def setUp(self) -> None:
        self.schema = schema()

    def refused(self, query: Any, message: str) -> None:
        with self.assertRaises(PqlError, msg=message) as raised:
            pql.to_graphql(self.schema, query)
        self.assertEqual(str(raised.exception), message)

    def test_a_prepared_query_as_text_names_its_parameters_again(self) -> None:
        query = pql.prepare(self.schema, 'mutation($by: Int!, $id: Int!, $name: String = "anon") '
                                         "{ a: bump(by: $by) rename(id: $id, name: $name) }")
        self.assertEqual(pql.to_graphql(self.schema, query),
                         'mutation($by: Int!, $id: Int!, $name: String = "anon") {\n  a: bump(by: $by)\n'
                         "  rename(id: $id, name: $name)\n}")
        self.assertEqual(pql.to_graphql(self.schema, pql.PqlQuery(query.pql, query.keys, (), (), None, 0)),
                         'mutation($p0: Int!, $p1: Int!, $p2: String = "anon") {\n  a: bump(by: $p0)\n'
                         "  rename(id: $p1, name: $p2)\n}")
        # Defaults of every kind are literals of the text.
        text = ('query($f: Filter = {min: 2, tags: ["a", "b"], color: RED}, $v: [Int!] = [1, 2], $x: Float = 1.5, '
                '$on: Boolean = true, $g: UInt64 = 18446744073709551615) {\n  items(filter: $f) {\n    id\n  }\n'
                "  sum(values: $v)\n  floats(x: $x, y: 2)\n  flag(on: $on)\n"
                "  ints(a: 1, b: 1, c: 1, d: 1, e: 1, f: 1, g: $g, h: 1)\n}")
        defaults = pql.prepare(self.schema, text)
        self.assertEqual(pql.to_graphql(self.schema, defaults), text)

    def test_every_kind_of_value_is_written_as_the_literal_graphql_has(self) -> None:
        """An enum's value is its name and a wide integer an integer, wherever the type says so and nowhere
        else; the text compiles to the same bytes."""
        text = ('{\n  ints(a: 1, b: -2, c: 300, d: -300, e: 70000, f: -70000, g: 18446744073709551615, '
                'h: -9223372036854775808)\n  color(c: GREEN)\n  opt(n: null, s: "RED", c: RED, on: false)\n'
                '  join(words: ["GREEN", "18446744073709551615", "true"], sep: "RED")\n'
                '  items(filter: {min: 1, tags: ["RED"], color: GREEN}) {\n    id\n  }\n'
                "  filtered(filter: {min: 2, tags: [], color: null})\n}")
        query = pql.compile_query(self.schema, text)
        self.assertEqual(pql.to_graphql(self.schema, query), text)
        # A string literal for an enum, or for a wide integer, is the same value and so the same bytes.
        quoted = (text.replace("c: GREEN", 'c: "GREEN"').replace("c: RED", 'c: "RED"')
                  .replace("color: GREEN", 'color: "GREEN"').replace("g: 18446744073709551615",
                                                                     'g: "18446744073709551615"'))
        self.assertNotEqual(quoted, text)
        self.assertEqual(pql.compile_query(self.schema, quoted).pql, query.pql)
        # A value with fields its type does not have cannot be written: the corpus has one, as a later
        # version of `Filter` would write it, in a request's values.  Here it is in a query's heap.
        row = next(r for r in prepared_corpus()["requests"]
                   if r["name"] == "an input object with a member its type does not have")
        case = next(c for c in prepared_corpus()["queries"] if c["name"] == row["query"])
        body = bytes.fromhex(row["request"])
        values = body[8 + len(bytes.fromhex(case["query"])):]
        at = values[2] | values[3] << 8
        later = values[at:at + 2 + (values[at] | values[at + 1] << 8)]
        plain = pql.compile_query(self.schema, "{ filtered(filter: {min: 1, tags: []}) }")
        units = plain.pql[8:8 + 2 * (plain.pql[4] | plain.pql[5] << 8)]
        bad = plain.pql[:6] + len(later).to_bytes(2, "little") + units + later
        with self.assertRaises(PqlError) as raised:
            pql.to_graphql(self.schema, dataclasses.replace(plain, pql=bad))
        self.assertEqual(str(raised.exception), "an argument value with fields its type does not have")

    def test_what_is_not_a_prepared_query_of_the_schema(self) -> None:
        query = pql.prepare(self.schema, "query($a: Int!, $b: Int = 5) { pair(a: $a, b: $b) }")
        raw = query.pql
        self.assertEqual(raw.hex(), "70010002" "0300" "0400" "0b20" "0003" "0187" "01000000" "02000000" "05000000")

        def patched(at: int, value: int, names: Any = query.parameters) -> pql.PqlQuery:
            bad = bytearray(raw)
            bad[at] = value
            return pql.PqlQuery(bytes(bad), query.keys, (), (), None, 0, names)

        self.refused(patched(12, 2), "no such parameter")                       # pair(b: $2)
        self.refused(patched(10, 200), "no such parameter")
        self.refused(patched(12, 0), "a parameter that no argument uses")       # both arguments are $a
        self.refused(patched(14, 5), "malformed pql")                           # an unknown flag
        self.refused(patched(14, 0), "a parameter that may be null for an argument that is required")
        self.refused(patched(16, 1), "malformed pql")                           # a default offset without DEFAULT
        self.refused(patched(20, 1), "an argument value outside the heap")      # the default runs past the heap
        self.refused(patched(3, 1), "the size does not match the header")
        self.refused(patched(3, 3), "the size does not match the header")
        self.refused(patched(0, 0x70, query.parameters[:1]), "the parameter names are not one per parameter")
        self.refused(patched(0, 0x70, (pql.Parameter("a b", "Int", None, True, False), query.parameters[1])),
                     "the parameter name 'a b' is not a GraphQL name")
        self.refused(patched(0, 0x70, (object(), object())), "the parameter name None is not a GraphQL name")
        self.refused(patched(0, 0x70, 5), "not a pql query")
        # A table entry less, and the header saying so: the argument names a parameter that is not there.
        short = pql.PqlQuery(raw[:3] + b"\x01" + raw[4:18] + raw[22:], query.keys, (), (), None, 0)
        self.refused(short, "no such parameter")
        with self.assertRaises(PqlError) as raised:
            pql.derive_response(self.schema, short.pql, query.keys)
        self.assertEqual(str(raised.exception), "malformed pql")
        for bad in (patched(12, 2), patched(10, 200)):
            with self.assertRaises(PqlError):
                pql.derive_response(self.schema, bad.pql, query.keys)
        # A query without parameters has no argument that names one.
        inline = pql.compile_query(self.schema, "{ pair(a: 1, b: 2) }")
        bad = bytearray(inline.pql)
        bad[11] |= 3
        self.refused(pql.PqlQuery(bytes(bad), inline.keys, (), (), None, 0), "no such parameter")
        with self.assertRaises(PqlError):
            pql.derive_response(self.schema, bytes(bad), inline.keys)
        # One parameter for two arguments that are not of one type.
        two = pql.prepare(self.schema, "query($a: Int!, $s: String!) { pair(a: $a, b: 1) text(s: $s) }")
        bad = bytearray(two.pql)
        self.assertEqual(units_of(two.pql)[4], 0x8000 | 3 << 8 | 1)
        bad[16] = 0
        self.refused(pql.PqlQuery(bytes(bad), two.keys, (), (), None, 0),
                     "a parameter given to arguments of different types")

    def test_malformed_prepared_pql_raises_only_the_typed_error(self) -> None:
        """Every truncation, bytes flipped in the parameter table, arguments that name a parameter that is not
        there, and garbled units: given to the decompiler and to the response-type derivation."""
        rng = random.Random(23)
        loaded = self.schema
        written = refused = derived = underived = 0
        for case in prepared_corpus()["queries"]:
            if case.get("prepares") is False:
                continue
            query = pql.prepare(loaded, case["text"], case["bound"])
            good = query.pql
            count = len(units_of(good))
            table_at, heap_at = 8 + 2 * count, 8 + 2 * count + 4 * good[3]
            trials = [good[:cut] for cut in range(len(good))]
            # Every bit of the parameter table, and every byte of it at a few other values.
            for at in range(table_at, heap_at):
                for bit in range(8):
                    bad = bytearray(good)
                    bad[at] ^= 1 << bit
                    trials.append(bytes(bad))
                for _ in range(4):
                    bad = bytearray(good)
                    bad[at] = rng.randrange(256)
                    trials.append(bytes(bad))
            # Every unit that has the bits of an argument naming a parameter, naming every other one — and the
            # header's count at every value at or below the numbers the units name.
            for at in range(count):
                unit = good[8 + 2 * at] | good[9 + 2 * at] << 8
                if (unit >> 8) & 3 == pql.PARAMETER:
                    for number in (good[3], good[3] + 1, 0xFF, (unit + 1) & 0xFF, rng.randrange(256)):
                        bad = bytearray(good)
                        bad[8 + 2 * at] = number
                        trials.append(bytes(bad))
            for parameters in range(good[3] + 2):
                bad = bytearray(good)
                bad[3] = parameters
                trials.append(bytes(bad))
                # ... with the table cut or grown to fit, so that the size matches the header.
                trials.append(bytes(bad[:table_at]) + bytes(4 * parameters) + good[heap_at:])
                trials.append(bytes(bad[:table_at]) + (good[table_at:heap_at] * 2)[:4 * parameters] + good[heap_at:])
            for _ in range(300):
                bad = bytearray(good)
                for _ in range(rng.randrange(1, 3)):
                    bad[rng.randrange(len(bad))] ^= 1 << rng.randrange(8)
                trials.append(bytes(bad))
            # A consistent header over garbled units, table and heap: the walk itself is what is tested.
            for _ in range(200):
                bad = bytearray(good)
                for _ in range(rng.randrange(1, 4)):
                    bad[rng.randrange(8, len(bad))] = rng.randrange(256)
                trials.append(bytes(bad))
            for bad in trials:
                for names in (query.parameters, ()):
                    try:
                        text = pql.to_graphql(loaded, pql.PqlQuery(bad, query.keys, (), (), None, 0, names))
                    except PqlError:
                        refused += 1
                        continue
                    parse_graphql(text)
                    written += 1
                try:
                    pql.derive_response(loaded, bad, query.keys)
                    derived += 1
                except PqlError:
                    underived += 1
                # What makes a request reads only the header.
                try:
                    pql.prepared_request(loaded, dataclasses.replace(query, pql=bad), {})
                except PqlRequestError:
                    pass
        self.assertGreater(refused, 10_000)
        self.assertGreater(written, 500)
        self.assertGreater(underived, 3_000)
        self.assertGreater(derived, 500)

    def test_text_that_is_written_from_mutated_bytes_prepares_or_is_refused(self) -> None:
        """Bytes the decompiler accepts are text the compiler takes or refuses with its own error."""
        rng = random.Random(29)
        loaded = self.schema
        for case in prepared_corpus()["queries"]:
            if case.get("prepares") is False:
                continue
            query = pql.prepare(loaded, case["text"], case["bound"])
            good = query.pql
            for _ in range(150):
                bad = bytearray(good)
                bad[rng.randrange(8, len(bad))] ^= 1 << rng.randrange(8)
                try:
                    text = pql.to_graphql(loaded, dataclasses.replace(query, pql=bytes(bad)))
                except PqlError:
                    continue
                try:
                    pql.prepare(loaded, text)
                except PqlCompileError:
                    pass

    def test_hostile_text_raises_only_the_typed_error(self) -> None:
        rng = random.Random(31)
        junk = '{}[]()!$:=@|&.#",\\\n\0 éaZ_09-eE'
        loaded = self.schema
        for case in prepared_corpus()["queries"]:
            text = case["text"]
            texts = [text[:cut] for cut in range(len(text))]
            for _ in range(150):
                at = rng.randrange(len(text))
                texts.append(text[:at] + rng.choice(junk) + text[at + rng.randrange(2):])
            for mutated in texts:
                try:
                    query = pql.prepare(loaded, mutated, case["bound"])
                except PqlCompileError:
                    continue
                self.assertEqual(pql.prepare(loaded, pql.to_graphql(loaded, query)).pql, query.pql, mutated)
        for text, bound in (("{" * 100_000, None), (12, None), (None, None), ("{ count }", 5),
                            ("query($f: Filter!) { items(filter: $f) { id } }", {"f": object()}),
                            ("query($f: Filter!) { items(filter: $f) { id } }", '{"f": ' + "[" * 100_000)):
            with self.assertRaises(PqlCompileError, msg=repr(text)[:60]):
                pql.prepare(loaded, text, bound)


if __name__ == "__main__":
    unittest.main()
