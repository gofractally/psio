"""Making a pql request: compiling the text with its variables per call against a prepared query.

Reported, never failing on timing.  The queries are those of the prepared
corpus (``conformance/pql/prepared.json``), each with the variables of the
recorded call that gives the most of them.  Per query:

* compile: ``psio.pql.compile_query(schema, text, variables=...).request`` —
  the text is parsed and compiled for every request;
* parsed: the same from a document parsed once (``parse_graphql``): what the
  compiler alone costs;
* prepared: ``psio.pql.prepared_request(schema, query, variables)`` on a
  query prepared once (``psio.pql.prepare``): only the values are encoded.

    PYTHONPATH=src python3 bench/bench_pql_prepared.py
"""

from __future__ import annotations

import json
import os
import sys
import time
from typing import Any, Callable

from psio import pql

HERE = os.path.dirname(os.path.abspath(__file__))
CONFORMANCE = os.path.join(HERE, "..", "..", "conformance", "pql")


def measure(run: Callable[[], Any], seconds: float = 0.25) -> float:
    """Best microseconds per call over several batches."""
    run()
    count = 1
    while True:
        start = time.perf_counter()
        for _ in range(count):
            run()
        elapsed = time.perf_counter() - start
        if elapsed > seconds / 8:
            break
        count *= 4
    best = elapsed / count
    for _ in range(5):
        start = time.perf_counter()
        for _ in range(count):
            run()
        best = min(best, (time.perf_counter() - start) / count)
    return best * 1e6


def main() -> None:
    with open(os.path.join(CONFORMANCE, "prepared-schema.bin"), "rb") as f:
        schema = pql.load_schema(f.read())
    with open(os.path.join(CONFORMANCE, "prepared.json"), encoding="utf-8") as f:
        corpus = json.load(f)
    print(f"python {sys.version.split()[0]}")
    print(f"{'query':58} {'P':>2} {'bytes':>5} | {'compile':>9} {'ops/s':>8} | {'parsed':>9} {'ops/s':>8} | "
          f"{'prepared':>9} {'ops/s':>8} | {'ratio':>6}")
    for case in corpus["queries"]:
        if case.get("prepares") is False or not case["parameters"]:
            continue
        calls = [c for c in case["calls"] if c.get("sent") is not False]
        if not calls:
            continue
        call = max(calls, key=lambda c: len(json.loads(c["variables"])))       # the first that gives the most
        text, bound = case["text"], json.loads(case["bound"])
        variables = json.loads(call["variables"])
        every = dict(variables, **bound)        # (a bound variable is not a request's to give)
        document = pql.parse_graphql(text)
        query = pql.prepare(schema, text, bound)
        request = pql.prepared_request(schema, query, variables)
        assert request.hex() == call["request"], case["name"]
        # The request compiled per call asks the same thing: one signature (its bytes hold the values).
        assert pql.compile_query(schema, text, variables=every).signature == query.signature, case["name"]
        compiled = measure(lambda: pql.compile_query(schema, text, variables=every).request)
        parsed = measure(lambda: pql.compile_query(schema, document, variables=every).request)
        prepared = measure(lambda: pql.prepared_request(schema, query, variables))
        print(f"{case['name'][:58]:58} {len(query.parameters):2} {len(request):5} | {compiled:7.1f}us "
              f"{1e6 / compiled:8.0f} | {parsed:7.1f}us {1e6 / parsed:8.0f} | {prepared:7.1f}us "
              f"{1e6 / prepared:8.0f} | {compiled / prepared:5.1f}x")


if __name__ == "__main__":
    main()
