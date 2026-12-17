"""psio.pql: connections whose cursor is not text, and a schema whose service has descriptions.

Against the shared corpora the Rust service records (docs/pql.md, sections 10 and 11):

* ``conformance/pql/{cursor-schema.bin,cursor-schema.graphql,cursors.json}``
  (``rust/psio/tests/graphql_typed_cursors.rs``): a cursor is a leaf of the type the schema gives
  it. The fault this catches is a client that takes a cursor for text: that packs ``after`` as a
  string or reads ``cursor`` as one.
* ``conformance/pql/described-schema.{bin,bare.graphql}``
  (``rust/psio/tests/graphql_descriptions.rs``): the bytes of a schema whose service has
  descriptions carry none, and are read and written as any schema is. (This client does not read
  descriptions from the service's SDL yet: ``described-schema.graphql`` and
  ``described-introspection.json`` are for the clients that do.)
"""

from __future__ import annotations

import json
import os
import unittest
from typing import Any

from support import CONFORMANCE

from psio import pql


def load(name: str) -> bytes:
    with open(os.path.join(CONFORMANCE, "pql", name), "rb") as f:
        return f.read()


def text(name: str) -> str:
    with open(os.path.join(CONFORMANCE, "pql", name), encoding="utf-8", newline="") as f:
        return f.read()


class TypedCursors(unittest.TestCase):
    def test_the_published_schema(self) -> None:
        self.assertEqual(pql.to_sdl(pql.load_schema(load("cursor-schema.bin"))), text("cursor-schema.graphql"))

    def test_every_query_and_call_of_the_corpus(self) -> None:
        schema = pql.load_schema(load("cursor-schema.bin"))
        corpus: Any = json.loads(text("cursors.json"))
        calls = 0
        for case in corpus["queries"]:
            name = case["name"]
            query = pql.prepare(schema, case["text"], case["bound"])
            self.assertEqual(query.pql.hex(), case["query"], name)
            self.assertEqual(query.signature.to_bytes(8, "little").hex(), case["signature"], name)
            self.assertEqual(
                [{"name": p.name, "type": p.type_name, "required": p.required, "nullable": p.nullable,
                  "default": p.has_default} for p in query.parameters],
                case["parameters"], name)
            self.assertEqual(pql.to_graphql(schema, query), case["graphql"], name)
            for call in case["calls"]:
                what = "%s %s" % (name, call["variables"])
                self.assertEqual(pql.prepared_request(schema, query, call["variables"]).hex(), call["request"], what)
                self.assertEqual(pql.read_answer(schema, query, bytes.fromhex(call["answer"])), call["response"], what)
                calls += 1
        self.assertEqual(len(corpus["queries"]), 4)
        self.assertEqual(calls, 13)

    def test_a_cursor_that_is_not_of_its_type_is_not_sent(self) -> None:
        schema = pql.load_schema(load("cursor-schema.bin"))
        corpus: Any = json.loads(text("cursors.json"))
        query = pql.prepare(schema, corpus["queries"][0]["text"])
        for refused in ('{"after":"c1"}', '{"after":-1}', '{"after":1.5}'):
            with self.assertRaises(pql.PqlError, msg=refused):
                pql.prepared_request(schema, query, refused)


class DescribedSchema(unittest.TestCase):
    def test_the_bytes_say_nothing_and_read_as_any_schema(self) -> None:
        schema = pql.load_schema(load("described-schema.bin"))
        self.assertEqual(pql.to_sdl(schema), text("described-schema.bare.graphql"))


if __name__ == "__main__":
    unittest.main()
