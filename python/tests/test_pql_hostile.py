"""psio.pql given hostile schemas together with hostile answers (gofractally/psio#24).

The shared fixtures of ``conformance/pql/hostile``, written by
``cpp/tests/graphql_pql_hostile_schema_tests.cpp`` and read by the tests of all
four clients.  Each schema is read or refused as the manifest says.  On those
that are read every entry point runs, with the recorded answers whole, cut short
and changed: an answer or a ``PsioError``, in bounded time.  Two answers read
under one ``ReadLimits`` share its budget.
"""

from __future__ import annotations

import json
import os
import time
import unittest
from typing import Any, Callable, Optional

from support import CONFORMANCE

import psio
from psio import PsioError, pql

HOSTILE = os.path.join(CONFORMANCE, "pql", "hostile")
INTROSPECTION = ("{ __schema { queryType { name } types { kind name fields { name args { name type { kind name "
                 "ofType { kind name } } } type { kind name ofType { kind name ofType { kind name } } } } "
                 "possibleTypes { name } } } }")


def _load(name: str) -> bytes:
    with open(os.path.join(HOSTILE, name), "rb") as f:
        return f.read()


class Hostile(unittest.TestCase):
    def setUp(self) -> None:
        with open(os.path.join(HOSTILE, "manifest.json")) as f:
            self.manifest = json.load(f)
        with open(os.path.join(CONFORMANCE, "pql", "cases.json")) as f:
            self.cases = json.load(f)

    def call(self, what: str, file: str, f: Callable[[], Any]) -> Optional[Any]:
        """``f()``, or None for a ``PsioError``.  Any other exception, or a slow call, fails the test."""
        start = time.perf_counter()
        out = None
        try:
            out = f()
        except PsioError:
            pass
        except Exception as e:  # noqa: BLE001 - the point of the test
            self.fail(f"{file}: {what} raised {type(e).__name__}: {e}")
        took = time.perf_counter() - start
        self.assertLess(took, 10.0, f"{file}: {what}")
        return out

    def test_each_schema_is_read_or_refused_as_recorded_and_what_is_read_holds(self) -> None:
        read = refused = 0
        for item in self.manifest["schemas"]:
            file, reads = item["file"], item["reads"]
            data = _load(file)
            schema = self.call("load_schema", file, lambda: pql.load_schema(data))
            self.assertEqual(schema is not None, reads, f"{file}: {item['about']}")
            if schema is None:
                refused += 1
                continue
            read += 1
            self.call("to_sdl", file, lambda: pql.to_sdl(schema))
            self.call("introspect", file, lambda: pql.introspect(schema, INTROSPECTION))
            for c in self.cases:
                query = self.call("compile_query", file,
                                  lambda: pql.compile_query(schema, c["text"], variables=c.get("variables") or None))
                if query is None:
                    continue
                self.call("to_graphql", file, lambda: pql.to_graphql(schema, query))
                answer = bytes.fromhex(c.get("answer") or "")

                def offer(data: bytes) -> None:
                    self.call("read_answer", file,
                              lambda: pql.read_answer(schema, query, data, plain=len(data) % 2 == 0))

                offer(answer)
                for cut in (0, 1, 5, len(answer) // 2, max(0, len(answer) - 1)):
                    offer(answer[:cut])
                for at in range(min(len(answer), 24)):
                    damaged = bytearray(answer)
                    damaged[at] ^= 0xFF
                    offer(bytes(damaged))
        self.assertTrue(read > 0 and refused > 0)

    def test_two_answers_read_under_one_read_limits_share_its_budget(self) -> None:
        budget = self.manifest["budget"]
        schema = pql.load_schema(_load(budget["schema"]))
        query = pql.compile_query(schema, budget["query"])
        answer = bytes.fromhex(budget["answer"])
        shared = psio.ReadLimits(1000)
        pql.read_answer(schema, query, answer, limits=shared)
        self.assertEqual(shared.zero_size_elements, 1000 - budget["elements"])
        # The second is refused, as a refusal: its cause is a ReadLimitError, raised with the message
        # the constant names.
        with self.assertRaises(pql.PqlAnswerError) as refused:
            pql.read_answer(schema, query, answer, limits=shared)
        self.assertIsInstance(refused.exception.__cause__, psio.ReadLimitError)
        self.assertEqual(str(refused.exception.__cause__), psio.READ_LIMIT)
        self.assertEqual(shared.zero_size_elements, 1000 - budget["elements"])    # a refused read uses nothing
        # Given no limits, each answer has the defaults to itself.
        pql.read_answer(schema, query, answer)
        pql.read_answer(schema, query, answer)


if __name__ == "__main__":
    unittest.main()
