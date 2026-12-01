"""Reading pql answers: ``pssz_to_json`` (decode, then write) against ``psio.PsszJsonTranscoder``.

Reported, never failing on timing.  The answers are recorded ones of the pql
corpora (``conformance/pql``, ``rust/psio/tests/fixtures``), and one of them
with its lists made long.  Two numbers per answer:

* data: the response data alone, ``SchemaType.pssz_to_json`` against
  ``PsszJsonTranscoder.to_json`` (both prepared once);
* read_answer: ``psio.pql.read_answer`` as it was (a codec for the response
  type per call, decode, write) against as it is (the transcoder the query
  holds).

    PYTHONPATH=src python3 bench/bench_pql_transcode.py
"""

from __future__ import annotations

import json
import os
import sys
import time
from typing import Any, Callable, List, Optional, Tuple

import psio
from psio import pql

HERE = os.path.dirname(os.path.abspath(__file__))
CONFORMANCE = os.path.join(HERE, "..", "..", "conformance", "pql")
RUST_FIXTURES = os.path.join(HERE, "..", "..", "rust", "psio", "tests", "fixtures")


def load(path: str) -> bytes:
    with open(path, "rb") as f:
        return f.read()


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


def read_answer_decoded(schema: pql.PqlSchema, query: pql.PqlQuery, answer: bytes, handlers: Any) -> str:
    """``read_answer`` reading the data through ``pssz_to_json``, as it did before the transcoder."""
    class Decoded:
        def __init__(self, t: psio.SchemaType) -> None:
            self.t = t

        def to_json(self, data: bytes) -> str:
            return self.t.pssz_to_json(data, "ijson")

    held = pql._reader_of
    pql._reader_of = lambda s, q, h, plain: Decoded(s.wire_schema(h).type(q.response_type))    # type: ignore[assignment]
    try:
        return pql.read_answer(schema, query, answer, handlers=handlers)
    finally:
        pql._reader_of = held


def longer(value: Any, count: int) -> Any:
    """``value`` with every list that has elements repeated to ``count`` of them (the outermost ones)."""
    if isinstance(value, list) and value:
        return [value[i % len(value)] for i in range(count)]
    if isinstance(value, dict):
        return {k: longer(v, count) for k, v in value.items()}
    if isinstance(value, psio.Variant):
        return psio.Variant(value.type, longer(value.value, count))
    return value


def account_from_text(text: str) -> int:
    number = psio.name_to_number(text)
    if number == 0:
        raise ValueError("not an account name")
    return number


def cases() -> List[Tuple[str, pql.PqlSchema, Any, pql.PqlQuery, bytes]]:
    out = []
    schema = pql.load_schema(load(os.path.join(CONFORMANCE, "schema.bin")))
    with open(os.path.join(CONFORMANCE, "cases.json"), encoding="utf-8") as f:
        corpus = {c["name"]: c for c in json.load(f)}
    for name in ("scalars and flatten", "a union and __typename", "a connection", "field errors with paths"):
        case = corpus[name]
        query = pql.compile_query(schema, case["text"], variables=case["variables"])
        out.append((name, schema, None, query, bytes.fromhex(case["answer"])))
    handlers = {"AccountNumber": psio.Handler(to_text=psio.number_to_name, from_text=account_from_text)}
    schema = pql.load_schema(load(os.path.join(RUST_FIXTURES, "gql_schema_rtokens.bin")))
    with open(os.path.join(RUST_FIXTURES, "pql_rust_rtokens.json"), encoding="utf-8") as f:
        rtokens = {c["name"]: c for c in json.load(f)}
    for name in ("userBalances", "balChanges", "explorer balChanges"):
        case = rtokens[name]
        query = pql.compile_query(schema, case["text"], handlers=handlers)
        out.append(("rtokens " + name, schema, handlers, query, bytes.fromhex(case["answer"])))
    # The same with no handler: the scalar is its wire type (the handler's own time is most of the rows above).
    for name in ("balChanges",):
        case = rtokens[name]
        query = pql.compile_query(schema, case["text"], handlers=handlers)
        out.append(("rtokens " + name + ", no handler", schema, None, query, bytes.fromhex(case["answer"])))
    # The same answers with 200 elements in each list.
    for name, schema, handlers, query, answer in list(out):
        if name not in ("a connection", "rtokens explorer balChanges"):
            continue
        length = int.from_bytes(answer[1:5], "little")
        t = schema.wire_schema(handlers).type(query.response_type)
        data = t.to_pssz(longer(t.from_pssz(answer[5:5 + length]), 200))
        out.append((name + " x200", schema, handlers, query,
                    b"\x00" + len(data).to_bytes(4, "little") + data + answer[5 + length:]))
    return out


def main() -> None:
    print(f"python {sys.version.split()[0]}")
    print(f"{'answer':34} {'bytes':>6} {'nodes':>7} | {'data: decode':>12} {'transcode':>10} {'ratio':>6} | "
          f"{'read_answer: was':>16} {'is':>8} {'ratio':>6}")
    for name, schema, handlers, query, answer in cases():
        length = int.from_bytes(answer[1:5], "little")
        data = answer[5:5 + length]
        t = schema.wire_schema(handlers).type(query.response_type)
        reader = psio.PsszJsonTranscoder(t, "ijson")
        expected = t.pssz_to_json(data)
        assert reader.to_json(data) == expected, name
        assert pql.read_answer(schema, query, answer, handlers=handlers) == \
            read_answer_decoded(schema, query, answer, handlers), name
        decode = measure(lambda: t.pssz_to_json(data))
        transcode = measure(lambda: reader.to_json(data))
        was = measure(lambda: read_answer_decoded(schema, query, answer, handlers))
        now = measure(lambda: pql.read_answer(schema, query, answer, handlers=handlers))
        done, deferred = reader.nodes
        print(f"{name:34} {len(answer):6} {f'{done}+{deferred}':>7} | {decode:10.1f}us {transcode:8.1f}us "
              f"{decode / transcode:5.1f}x | {was:14.1f}us {now:6.1f}us {was / now:5.1f}x")


if __name__ == "__main__":
    main()
