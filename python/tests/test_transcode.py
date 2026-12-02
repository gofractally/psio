"""psio.PsszJsonTranscoder: PSSZ bytes straight to JSON text, held against ``SchemaType.pssz_to_json``.

The transcoder promises the text of ``pssz_to_json`` and its accept / reject
decision, for every type and every input.  So the tests are differential:

* every automatic-profile vector of ``conformance/pssz-vectors.json`` (valid,
  rejected, with unknown fields), under three handler registries, both text
  formats and both unknown-field rules, and truncations and bit flips of it;
* random values of hand-written types that cover what the fixture is thin on
  (time values, enums, wide and one-bit integers, floats, fixed runs,
  untagged variants, handlers over odd wire types), mutated the same way;
* every recorded answer of the pql corpora through ``psio.pql.read_answer``,
  against the same function reading through ``pssz_to_json``.
"""

from __future__ import annotations

import dataclasses
import os
import random
import unittest
from typing import Any, Callable, Dict, Iterator, List, Optional, Tuple
from unittest import mock

from support import CONFORMANCE, FIXTURE_HANDLERS, fixture

import psio
from psio import PsioError, PsszJsonTranscoder, ir, pql
from psio._core import Node

import test_pql
from test_pql import CPP_HANDLERS, RTOKENS_HANDLERS, RUST_FIXTURES

FORMATS = ("json", "ijson")


def mutations(rng: random.Random, good: bytes, cuts: int, flips: int) -> Iterator[bytes]:
    """Truncations (all of them, or ``cuts`` chosen ones), bit flips, and bytes added."""
    if len(good) <= cuts:
        for cut in range(len(good)):
            yield good[:cut]
    else:
        for cut in sorted(rng.sample(range(len(good)), cuts)):
            yield good[:cut]
    if good:
        for _ in range(flips):
            bad = bytearray(good)
            for _ in range(rng.randrange(1, 3)):
                bad[rng.randrange(len(bad))] ^= 1 << rng.randrange(8)
            yield bytes(bad)
        # A byte set to a value an offset or a selector is likely to take.
        for _ in range(flips // 4):
            bad = bytearray(good)
            bad[rng.randrange(len(bad))] = rng.choice((0, 1, 2, 4, 8, len(good) & 0xFF, 0xFF))
            yield bytes(bad)
    yield good + b"\x00"
    yield good + b"\x01"


class Differential(unittest.TestCase):
    maxDiff = None

    def setUp(self) -> None:
        self.accepted = self.rejected = 0

    def outcome(self, run: Callable[[], str], name: str) -> Optional[str]:
        """The text, or None: refused (by a typed error that is not a defect)."""
        try:
            return run()
        except PsioError as e:
            self.assertNotEqual(e.kind, "internal", f"{name}: {e}")
            return None

    def same(self, t: psio.SchemaType, reader: PsszJsonTranscoder, format: str, reject_unknown: bool,
             data: bytes, name: str) -> None:
        expected = self.outcome(lambda: t.pssz_to_json(data, format, reject_unknown=reject_unknown), name)
        got = self.outcome(lambda: reader.to_json(data), name)
        if expected != got:
            self.fail(f"{name} [{format}, reject_unknown={reject_unknown}] {data.hex()}: "
                      f"pssz_to_json {expected!r}, transcoder {got!r}")
        if expected is None:
            self.rejected += 1
        else:
            self.accepted += 1


class Vectors(Differential):
    """conformance/pssz-vectors.json, the automatic profile."""

    def test_every_automatic_vector_and_mutations_of_it(self) -> None:
        fx = fixture("pssz-vectors.json")
        raw_ir = bytes.fromhex(fx["schema_ir"])
        plain = psio.Schema.from_pssz(raw_ir)
        registries = {
            "plain": plain,
            "handled": plain.with_handlers(handlers=FIXTURE_HANDLERS),
            "strict": psio.Schema.from_pssz(raw_ir, require_handlers=True),
        }
        # Per (registry, type): the type and its four transcoders.
        prepared: Dict[Tuple[str, str], Any] = {}
        whole = partly = direct = 0
        for row in fx["types"]:
            for tag, schema in registries.items():
                t = schema.type(row["id"])
                readers = {(f, r): PsszJsonTranscoder(t, f, reject_unknown=r) for f in FORMATS for r in (False, True)}
                prepared[tag, row["id"]] = (t, readers)
                if tag == "handled":
                    done, deferred = readers["ijson", False].nodes
                    whole += done == 0
                    partly += done > 0 and deferred > 0
                    direct += done > 0 and deferred == 0
        # Most fixture types are written without the codec, some in part, some not at all.
        self.assertEqual(whole + partly + direct, len(fx["types"]))
        self.assertGreater(direct, 150)
        self.assertGreater(partly, 20)
        self.assertGreater(whole, 20)

        rng = random.Random(7)
        vectors = mutated = 0
        for row in fx["vectors"]:
            if row["format"] != "auto":
                continue
            vectors += 1
            name, data = row["name"], bytes.fromhex(row["hex"])
            for tag in registries:
                t, readers = prepared[tag, row["type"]]
                for (format, reject_unknown), reader in readers.items():
                    self.same(t, reader, format, reject_unknown, data, f"{name} ({tag})")
            # Hostile bytes: with the handlers (the checks run), unknown fields allowed and not.
            t, readers = prepared["handled", row["type"]]
            for bad in mutations(rng, data, 12, 8):
                mutated += 1
                format = FORMATS[mutated & 1]
                reject_unknown = bool(mutated & 2)
                self.same(t, readers[format, reject_unknown], format, reject_unknown, bad, f"{name} (mutated)")
        self.assertEqual(vectors, sum(1 for v in fx["vectors"] if v["format"] == "auto"))
        self.assertGreater(vectors, 1800)
        self.assertGreater(mutated, 30_000)
        # Both outcomes are well represented (a mutation that is still a value is the interesting one).
        self.assertGreater(self.accepted, 15_000)
        self.assertGreater(self.rejected, 20_000)

    def test_a_type_that_is_not_at_the_root_position_is_given_to_pssz_to_json(self) -> None:
        fx = fixture("pssz-vectors.json")
        schema = psio.Schema.from_pssz(bytes.fromhex(fx["schema_ir"]))
        compared = 0
        for row in fx["vectors"]:
            if row["format"] != "pssz16" or row["class"] != "corpus" or compared >= 60:
                continue
            t = schema.type(row["type"], width=2)
            reader = PsszJsonTranscoder(t, "ijson")
            self.assertEqual(reader.nodes, (0, 1), row["name"])
            self.same(t, reader, "ijson", False, bytes.fromhex(row["hex"]), row["name"])
            compared += 1
        self.assertEqual(compared, 60)


# ── Hand-written types ───────────────────────────────────────────────────────

def _custom(t: Any, id: str) -> Any:
    return ir.custom_of(t, id)


UNTAGGED = ir.attribute("untagged", "")
POINT = {"Struct": {"x": ir.U32, "y": ir.I64, "ok": ir.BOOL, "f": ir.F64}}

SHAPES: Dict[str, Any] = {
    "Point": POINT,
    "Pair": {"Struct": {"major": ir.U16, "minor": ir.U16}},
    "Color": {"Enum": {"type": ir.U8, "members": {"red": 0, "green": 1, "blue": 255, "again": 1}}},
    "Signed": {"Enum": {"type": ir.I16, "members": {"minus": -1, "lowest": -32768, "seven": 7}}},
    "Big": {"Enum": {"type": ir.U64, "members": {"top": (1 << 64) - 1, "none": 0, "edge": 1 << 53}}},
    "BigSigned": {"Enum": {"type": ir.I64, "members": {"low": -(1 << 63), "one": 1}}},
    # A name the I-JSON writer refuses (a noncharacter).
    "Unwritable": {"Enum": {"type": ir.U8, "members": {"￾": 1, "fine": 2}}},
    "Seconds": _custom(ir.I64, "time-point-seconds"),
    "Millis": _custom(ir.I64, "time-point-millis"),
    "Nanos": _custom(ir.U64, "time-point-nanos"),
    "Short": _custom(ir.U32, "time-point-seconds"),
    "Thirds": _custom(ir.I64, "time-point-1/3"),          # no RFC 3339 form
    "Span": _custom(ir.I64, "duration-micros"),
    "Clock": _custom(ir.U64, "monotonic-nanos"),
    "Bit": ir.int_type(1, False),
    "SignedBit": ir.int_type(1, True),
    "Scalars": {"Object": {
        "b": ir.BOOL, "c": ir.CHAR, "u8": ir.U8, "i8": ir.I8, "u16": ir.U16, "i16": ir.I16, "u32": ir.U32,
        "i32": ir.I32, "u64": ir.U64, "i64": ir.I64, "u128": ir.U128, "i128": ir.I128, "u256": ir.U256,
        "f32": ir.F32, "f64": ir.F64, "bit": "Bit", "sbit": "SignedBit"}},
    "Fixed": {"Struct": {"a": ir.U8, "p": "Point", "color": "Color", "at": "Seconds", "wide": ir.U128,
                         "run": ir.array_of(ir.I16, 3), "id": _custom(ir.array_of(ir.U8, 4), "hex"),
                         "tag": _custom(ir.array_of(ir.U8, 3), "utf8"), "v": "Version"}},
    "Version": _custom("Pair", "Version"),
    "Checked": _custom(ir.U32, "Even"),                     # a check alone
    "Named": _custom(ir.U64, "Account"),                    # a text form and a check
    "Maybe": _custom(ir.option_of(ir.U32), "Maybe"),        # a text form over an optional
    "Label": _custom(ir.STRING, "Label"),                   # a text form over a string
    "Plain": _custom(ir.list_of(ir.U16), "Unregistered"),   # no handler: the inner type
    "Boxed": _custom("Point", "box"),
    "Text": {"Object": {
        "s": ir.STRING, "raw": ir.RAW_STRING, "short": _custom(ir.bounded_list_of(ir.U8, 4), "utf8"),
        "fixed": _custom(ir.array_of(ir.U8, 3), "utf8"), "bytes": ir.BYTES,
        "few": _custom(ir.bounded_list_of(ir.U8, 3), "hex"), "any": ir.JSON}},
    "Options": {"Object": {
        "n": ir.option_of(ir.U32), "s": ir.option_of(ir.STRING), "nn": ir.option_of(ir.option_of(ir.U8)),
        "l": ir.option_of(ir.list_of(ir.U16)), "p": ir.option_of("Point"), "e": ir.option_of("Color"),
        "m": "Maybe", "v": ir.option_of("Version")}},
    "Lists": {"Object": {
        "u8": ir.list_of(ir.U8), "i8": ir.list_of(ir.I8), "i16": ir.list_of(ir.I16), "u64": ir.list_of(ir.U64),
        "f32": ir.list_of(ir.F32), "f64": ir.list_of(ir.F64), "flags": ir.list_of(ir.BOOL),
        "chars": ir.list_of(ir.CHAR), "names": ir.list_of(ir.STRING), "holes": ir.list_of(ir.option_of(ir.U32)),
        "few": ir.bounded_list_of(ir.U32, 3), "two": ir.array_of(ir.STRING, 2), "three": ir.array_of(ir.U16, 3),
        "points": ir.list_of("Point"), "rows": ir.list_of(ir.list_of(ir.U32)), "colors": ir.list_of("Color"),
        "times": ir.list_of("Millis"), "wide": ir.list_of(ir.U128), "versions": ir.list_of("Version"),
        "bits": ir.list_of("Bit"), "empty": ir.list_of({"Struct": {}}),
        "nothing": ir.array_of({"Struct": {}}, 2)}},
    "Tuple": ir.tuple_of(ir.U32, ir.STRING, "Point", ir.option_of(ir.U8), ir.option_of(ir.STRING)),
    "Tagged": {"Variant": {"a": ir.U32, "b": ir.STRING, "c": "Point", "d": ir.list_of("Tagged0")}},
    "Tagged0": {"Variant": {"x": ir.U8, "y": ir.STRING}},
    "Bare": {"Variant": {"members": [ir.member("n", ir.U32), ir.member("s", ir.STRING), ir.member("p", "Point"),
                                     ir.member("l", ir.list_of(ir.U8))], "attributes": [UNTAGGED]}},
    # Alternatives a reader could not tell apart: the writer writes them all the same.
    "Ambiguous": {"Variant": {"members": [ir.member("a", ir.U32), ir.member("b", ir.U64)],
                              "attributes": [UNTAGGED]}},
    "Narrow": {"Object": {"id": ir.U32, "name": ir.STRING, "note": ir.option_of(ir.STRING),
                          "m": "Maybe", "last": ir.option_of(ir.U32)}},
    # `Narrow` as a later version writes it: its bytes hold fields `Narrow` does not list.
    "Wide": {"Object": {"id": ir.U32, "name": ir.STRING, "note": ir.option_of(ir.STRING),
                        "m": "Maybe", "last": ir.option_of(ir.U32), "more": ir.option_of(ir.STRING),
                        "most": ir.option_of(ir.list_of(ir.U32))}},
    "Inside": {"Object": {"n": ir.nested_of("Narrow"), "p": ir.nested_of("Point"), "after": ir.U8}},
    "Bounded": {"Object": {"members": [ir.member("s", ir.STRING, ir.attribute("lengthBound", "max=4")),
                                       ir.member("n", ir.U64)], "attributes": []}},
    # Small frames, for bytes drawn from a small alphabet: one-byte and two-byte offsets.
    "Tiny1": {"Object": {"s": _custom(ir.bounded_list_of(ir.U8, 8), "utf8"), "n": ir.option_of(ir.U8),
                         "t": ir.option_of(_custom(ir.bounded_list_of(ir.U8, 8), "utf8")),
                         "l": ir.option_of(ir.bounded_list_of(ir.U8, 2))}},
    "Tiny2": {"Object": {"s": _custom(ir.bounded_list_of(ir.U8, 300), "utf8"), "n": ir.option_of(ir.U8)}},
    "TinyList": ir.bounded_list_of(_custom(ir.bounded_list_of(ir.U8, 4), "utf8"), 4),
    "TinyTuple": ir.tuple_of(ir.U8, _custom(ir.bounded_list_of(ir.U8, 4), "hex"), ir.option_of(ir.BOOL)),
    "TinyArray": ir.array_of(ir.option_of(_custom(ir.bounded_list_of(ir.U8, 4), "hex")), 2),
    "TinyVariant": {"Variant": {"a": "Tiny1", "b": "TinyList", "c": ir.option_of("TinyTuple")}},
    "Everything": {"Object": {
        "scalars": "Scalars", "fixed": "Fixed", "text": "Text", "options": "Options", "lists": "Lists",
        "tuple": "Tuple", "tagged": "Tagged", "bare": "Bare", "narrow": "Narrow", "inside": "Inside",
        "checked": "Checked", "named": "Named", "label": "Label", "plain": "Plain", "boxed": "Boxed",
        "times": ir.tuple_of("Seconds", "Millis", "Nanos", "Short", "Span", "Clock"),
        "enums": ir.tuple_of("Color", "Signed", "Big", "BigSigned"), "bounded": ir.option_of("Bounded")}},
}

SHAPE_HANDLERS = {
    "Version": psio.Handler(to_text=lambda v: f"{v['major']}.{v['minor']}"),
    "Even": psio.Handler(check=lambda v: None if v % 2 == 0 else "Even: odd"),
    "Account": psio.Handler(to_text=lambda v: "a\"%dé" % v if v % 5 else 5,     # a text, or no text
                            check=lambda v: None if v % 3 else "Account: a multiple of three"),
    "Maybe": psio.Handler(to_text=lambda v: "nothing" if v is None else f"just {v}"),
    "Label": psio.Handler(to_text=lambda v: v.upper()),
}

_STRINGS = ("", "a", "plain text", "quo\"te", "back\\slash", "line\nfeed\ttab", "\x00\x1f", "café",
            "日本", "\U0001f600", "￾", "﷐x", "abc", "abcd", "a longer string of plain ASCII text")
_BYTES = (b"", b"\x00", b"abc", b"\xff\xfe", b"\xc3\xa9", b"\xc3", b"\xed\xa0\x80", b"abcd", b"\x01\x02\x03\x04\x05")
_FLOATS = (0.0, -0.0, 1.0, -1.5, 0.1, 1e21, 1e-7, 123456789.125, 3.4028234663852886e38, 5e-324,
           1.7976931348623157e308, float("inf"), float("-inf"), float("nan"), 0.30000000000000004, 2.5, 16777217.0)
_TIMES = (0, 1, -1, 1_700_000_000, 1_700_000_000_123, 253402300799, 253402300800, -62167219200, -62167219201,
          1 << 40, -(1 << 40), 951782400, 999, 1_000_000_007)


class Generator:
    """Random values of a type, in the dynamic model, chosen to reach the corners of the text."""

    def __init__(self, rng: random.Random) -> None:
        self.rng = rng

    def integer(self, node: Node) -> int:
        rng = self.rng
        low, high = (-(1 << (node.bits - 1)), (1 << (node.bits - 1)) - 1) if node.signed else (0, (1 << node.bits) - 1)
        if node.enumerators is not None and rng.random() < 0.7:
            value = rng.choice(node.enumerators)["value"]
            if node.signed and value >= 1 << 63:
                value -= 1 << 64
            if low <= value <= high:
                return value        # type: ignore[no-any-return]
        if node.time is not None:
            return max(low, min(high, rng.choice(_TIMES) * rng.choice((1, 1, 1000, 1_000_000_000))))
        edges = [low, high, 0, 1, (1 << 53) - 1, 1 << 53, -(1 << 53), -(1 << 53) + 1, rng.randrange(low, high + 1)]
        return max(low, min(high, rng.choice(edges)))

    def value(self, ref: Node, depth: int = 0) -> Any:
        rng = self.rng
        node = ref
        while node.kind == "custom":
            assert node.inner is not None
            node = node.inner
        k = node.kind
        if k == "int":
            return self.integer(node)
        if k == "float":
            return rng.choice(_FLOATS) if rng.random() < 0.8 else rng.uniform(-1e6, 1e6)
        if k == "bool":
            return rng.random() < 0.5
        if k == "char":
            return rng.randrange(256)
        if k in ("string", "hex"):
            container = node.child
            limit = container.count if container.bounded or container.kind == "array" else None
            if node.json:
                return rng.choice((None, True, 7, "x", [1, "two", None], {"k": [1.5], "z": {}}))
            if k == "string" and not node.raw:
                options = [s for s in _STRINGS if limit is None or len(s.encode()) <= limit]
                text = rng.choice(options)
                if container.kind == "array":
                    text += " " * (container.count - len(text.encode()))
                return text
            data = rng.choice([b for b in _BYTES if limit is None or len(b) <= limit])
            return data.ljust(limit, b"\x07") if container.kind == "array" else data    # type: ignore[arg-type]
        if k == "option":
            if rng.random() < 0.4:
                return None
            inner = self.value(node.text_child, depth + 1)
            return psio.Some(inner) if node.child.kind == "option" else inner
        if k in ("list", "array"):
            count = node.count if node.exact else rng.choice((0, 0, 1, 2, 3, 5))
            if node.bounded and not node.exact:
                count = min(count, node.count)
            if depth > 3 and not node.exact:
                count = min(count, 1)
            if node.child.kind == "record" and not node.child.members and not node.exact:
                count = 0       # (a list of zero-size elements is empty)
            return [self.value(node.text_child, depth + 1) for _ in range(count)]
        if k == "tuple":
            return tuple(self.value(m.text, depth + 1) for m in node.members)
        if k == "record":
            return {m.name: self.value(m.text, depth + 1) for m in node.members}
        if k == "variant":
            member = rng.choice(node.members)
            return psio.Variant(member.name, self.value(member.text, depth + 1))
        if k == "nested":
            return self.value(node.text_child, depth + 1)
        raise AssertionError(k)


@dataclasses.dataclass
class Account:
    id: psio.u64
    owner: str
    tags: List[psio.u16]


class Shapes(Differential):
    def schemas(self) -> Dict[str, psio.Schema]:
        plain = psio.Schema(SHAPES)
        return {"plain": plain, "handled": plain.with_handlers(handlers=SHAPE_HANDLERS),
                "strict": plain.derive(handlers=SHAPE_HANDLERS, require_handlers=True)}

    def test_what_is_written_directly(self) -> None:
        handled = self.schemas()["handled"]

        def nodes(name: str, format: str = "ijson") -> Tuple[int, int]:
            return PsszJsonTranscoder(handled.type(name), format).nodes

        # Nothing of these is given to the codec.
        for name in ("Point", "Color", "Signed", "Big", "Seconds", "Nanos", "Span", "Clock", "Bit", "Scalars",
                     "Fixed", "Version", "Plain", "Boxed", "Tuple", "Tagged", "Bare", "Ambiguous", "Unwritable"):
            done, deferred = nodes(name)
            self.assertTrue(done > 0 and deferred == 0, f"{name}: {(done, deferred)}")
        # These are, in part or whole.
        for name, expected in (("Thirds", (0, 1)), ("Checked", (0, 1)), ("Maybe", (0, 1)), ("Label", (0, 1)),
                               ("Bounded", (0, 1))):
            self.assertEqual(nodes(name), expected, name)
        for name in ("Text", "Options", "Lists", "Narrow", "Inside", "Everything"):
            done, deferred = nodes(name)
            self.assertTrue(done > 0 and deferred > 0, f"{name}: {(done, deferred)}")
        # A recursive type is given to `pssz_to_json` whole.
        recursive = psio.Schema({"Tree": {"Object": {"value": ir.U32, "children": ir.list_of("Tree")}}}).type("Tree")
        reader = PsszJsonTranscoder(recursive)
        self.assertEqual(reader.nodes, (0, 1))
        data = recursive.to_pssz({"value": 1, "children": [{"value": 2, "children": []}]})
        self.assertEqual(reader.to_json(data), '{"value":1,"children":[{"value":2,"children":[]}]}')
        # So is a record whose fixed region is larger than `struct` can describe: a schema may declare
        # any size (gofractally/psio#24), and the refusal is `pssz_to_json`'s, a PsioError.
        wide: Any = ir.U64
        for _ in range(4):
            wide = {"Array": {"type": wide, "len": 1 << 21}}
        huge = psio.Schema({"Huge": {"Object": {"a": wide, "b": wide}}}).type("Huge")
        reader = PsszJsonTranscoder(huge)
        self.assertEqual(reader.nodes, (0, 1))
        with self.assertRaises(PsioError):
            reader.to_json(b"\x00" * 16)
        # The limit on zero-size elements is the reader's (gofractally/psio#24): the defaults refuse
        # 3,003,000 of them, a reader that says so reads them, one object is one budget across calls,
        # and bytes that are wrong are not a refusal under the limits.
        empties = psio.Schema({
            "Empty": {"Struct": {}},
            "Small": {"Array": {"type": {"Array": {"type": "Empty", "len": 100}}, "len": 30}},   # 3,030
            "Outer": {"Array": {"type": {"Array": {"type": "Empty", "len": 1000}}, "len": 3000}},
            "Deep": {"Array": {"type": {"Array": {"type": "Empty", "len": 1 << 20}}, "len": 1 << 20}},
        })
        for name in ("Outer", "Deep"):
            with self.assertRaises(psio.ReadLimitError) as refused:
                empties.type(name).from_pssz(b"")
            self.assertEqual(str(refused.exception), psio.READ_LIMIT)
            self.assertNotIsInstance(refused.exception, psio.DecodeError)
            with self.assertRaises(psio.ReadLimitError):
                PsszJsonTranscoder(empties.type(name)).to_json(b"")
        small = empties.type("Small")
        self.assertEqual(len(small.from_pssz(b"")), 30)                      # within the defaults
        with self.assertRaises(psio.ReadLimitError):
            small.from_pssz(b"", limits=psio.ReadLimits(3_000))
        self.assertEqual(len(small.from_pssz(b"", limits=psio.ReadLimits.none())), 30)
        budget = psio.ReadLimits(5_000)
        small.pssz_to_json(b"", "json", limits=budget)
        self.assertEqual(budget.zero_size_elements, 5_000 - 3_030)
        with self.assertRaises(psio.ReadLimitError):
            PsszJsonTranscoder(small).to_json(b"", limits=budget)
        with self.assertRaises(psio.DecodeError):
            small.from_pssz(b"\x00")
        # So is a type bound to Python classes.
        typed = psio.codec(Account)
        reader = PsszJsonTranscoder(typed)
        self.assertEqual(reader.nodes, (0, 1))
        data = psio.to_pssz(Account(7, "alice", [3, 4]))
        self.assertEqual(reader.to_json(data), '{"id":7,"owner":"alice","tags":[3,4]}')
        self.assertEqual(reader.to_json(data), typed.pssz_to_json(data))

    def test_the_text(self) -> None:
        handled = self.schemas()["handled"]

        def text(name: str, value: Any, format: str = "ijson") -> str:
            t = handled.type(name)
            data = t.to_pssz(value)
            got = PsszJsonTranscoder(t, format).to_json(data)
            self.assertEqual(got, t.pssz_to_json(data, format), name)
            return got

        self.assertEqual(text("Point", {"x": 1, "y": -(1 << 60), "ok": True, "f": 0.5}),
                         '{"x":1,"y":"-1152921504606846976","ok":true,"f":0.5}')
        self.assertEqual(text("Point", {"x": 1, "y": -(1 << 60), "ok": True, "f": 0.5}, "json"),
                         '{"x":1,"y":-1152921504606846976,"ok":true,"f":0.5}')
        self.assertEqual(text("Tagged", psio.Variant("b", "hi")), '{"b":"hi"}')
        self.assertEqual(text("Tagged", psio.Variant("b", "hi"), "json"), '[1,"hi"]')
        self.assertEqual(text("Bare", psio.Variant("l", [1, 2])), "[1,2]")
        self.assertEqual(text("Version", {"major": 3, "minor": 14}), '"3.14"')
        self.assertEqual(text("Seconds", 951782400), '"2000-02-29T00:00:00Z"')
        self.assertEqual(text("Big", (1 << 64) - 1), '"top"')
        self.assertEqual(text("Big", (1 << 64) - 2), '"18446744073709551614"')
        self.assertEqual(text("Signed", -1), '"minus"')
        self.assertEqual(text("Color", 1), '"green"')
        self.assertEqual(text("Narrow", {"id": 1, "name": "n", "note": None, "m": None, "last": None}),
                         '{"id":1,"name":"n","note":null,"m":"nothing","last":null}')
        for bad in (b"", b"\x05", "text", None, 5):
            with self.assertRaises(PsioError):
                PsszJsonTranscoder(handled.type("Point")).to_json(bad)
        reader = PsszJsonTranscoder(handled.type("Point"))
        data = handled.type("Point").to_pssz({"x": 1, "y": 2, "ok": False, "f": 1.0})
        self.assertEqual(reader.to_json(bytearray(data)), reader.to_json(memoryview(data)))
        with self.assertRaises(PsioError):
            PsszJsonTranscoder(handled.type("Point"), "yaml")
        with self.assertRaises(PsioError):
            PsszJsonTranscoder("Point")     # type: ignore[arg-type]

    def test_random_values_and_mutations_of_their_bytes(self) -> None:
        rng = random.Random(11)
        generator = Generator(rng)
        schemas = self.schemas()
        values = mutated = 0
        for name in SHAPES:
            prepared = {tag: (schema.type(name), {(f, r): PsszJsonTranscoder(schema.type(name), f, reject_unknown=r)
                                                  for f in FORMATS for r in (False, True)})
                        for tag, schema in schemas.items()}
            writer = schemas["plain"].type(name)
            for _ in range(60 if name == "Everything" else 24):
                data = writer.to_pssz(generator.value(writer._ref))
                values += 1
                for tag, (t, readers) in prepared.items():
                    for (format, reject_unknown), reader in readers.items():
                        self.same(t, reader, format, reject_unknown, data, f"{name} ({tag})")
                t, readers = prepared["handled"]
                for bad in mutations(rng, data, 16, 16):
                    mutated += 1
                    format = FORMATS[mutated & 1]
                    reject_unknown = bool(mutated & 2)
                    self.same(t, readers[format, reject_unknown], format, reject_unknown, bad, f"{name} (mutated)")
        self.assertGreater(values, 900)
        self.assertGreater(mutated, 25_000)
        self.assertGreater(self.accepted, 8_000)
        self.assertGreater(self.rejected, 20_000)

    def test_small_frames_of_bytes_from_a_small_alphabet(self) -> None:
        # Headers, offsets and selectors are small numbers: bytes drawn from a few of them reach the frames
        # a bit flip of a valid encoding does not (a header of another version, a slot cut in two).
        rng = random.Random(19)
        handled = self.schemas()["handled"]
        for name, widths in (("Tiny1", 1), ("Tiny2", 2), ("TinyList", 1), ("TinyTuple", 1), ("TinyArray", 1),
                             ("TinyVariant", 1)):
            t = handled.type(name)
            self.assertEqual(t.width, widths, name)
            readers = {(f, r): PsszJsonTranscoder(t, f, reject_unknown=r) for f in FORMATS for r in (False, True)}
            self.assertEqual(readers["json", False].nodes[1], 0, name)
            before = self.accepted
            for trial in range(20_000):
                alphabet = (0, 1, 2, 3, 4, 5, 6, 7) if trial & 1 else (0, 0, 0, 1, 2, 3, 4, 5, 6, 8, 9, 97)
                data = bytes(rng.choice(alphabet) for _ in range(rng.randrange(1, 13)))
                if widths == 2:
                    # (two-byte headers and slots: small numbers, now and then cut by a byte)
                    words = b"".join(rng.choice((2, 3, 4, 5, 6, 7, 8)).to_bytes(2, "little")
                                     for _ in range(rng.randrange(1, 4)))
                    data = words + data[:rng.randrange(0, 7)]
                format = FORMATS[trial >> 1 & 1]
                reject_unknown = bool(trial & 4)
                self.same(t, readers[format, reject_unknown], format, reject_unknown, data, name)
            self.assertGreater(self.accepted - before, 8, name)
        self.assertGreater(self.accepted, 2_000)

    def test_fields_the_type_does_not_list_and_fields_left_out(self) -> None:
        rng = random.Random(13)
        generator = Generator(rng)
        handled = self.schemas()["handled"]
        wide, narrow = handled.type("Wide"), handled.type("Narrow")
        readers = {(f, r): PsszJsonTranscoder(narrow, f, reject_unknown=r) for f in FORMATS for r in (False, True)}
        unknown = 0
        for _ in range(300):
            data = wide.to_pssz(generator.value(wide._ref))
            unknown += narrow.validate_pssz(data).has_unknown
            for trial in [data] + list(mutations(rng, data, 8, 8)):
                for (format, reject_unknown), reader in readers.items():
                    self.same(narrow, reader, format, reject_unknown, trial, "Wide as Narrow")
        self.assertGreater(unknown, 100)
        self.assertLess(unknown, 300)       # (and bytes with every unlisted field pruned)
        # A header that is not the type's: every count of written fields, and the slots a later version adds.
        t = handled.type("Narrow")
        for value in ({"id": 1, "name": "n", "note": None, "m": None, "last": None},
                      {"id": 1, "name": "n", "note": "x", "m": None, "last": None},
                      {"id": 1, "name": "n", "note": None, "m": 4, "last": None},
                      {"id": 1, "name": "n", "note": None, "m": None, "last": 9}):
            data = t.to_pssz(value)
            for header in range(0, 40):
                for trial in (bytes([header]) + data[1:], data[:4] + bytes([header]) + data[5:]):
                    for (format, reject_unknown), reader in readers.items():
                        self.same(narrow, reader, format, reject_unknown, trial, "Narrow, another header")


# ── pql ──────────────────────────────────────────────────────────────────────

class _Decoded:
    """What ``read_answer`` read the data with before the transcoder: decode, then write."""

    def __init__(self, t: psio.SchemaType, format: str) -> None:
        self.t = t
        self.format = format

    def to_json(self, data: bytes, *, limits: Any = None) -> str:
        return self.t.pssz_to_json(data, self.format)


def _decoded_reader(schema: pql.PqlSchema, query: pql.PqlQuery, handlers: Any, plain: bool) -> _Decoded:
    return _Decoded(schema.wire_schema(handlers).type(query.response_type), "json" if plain else "ijson")


class Pql(unittest.TestCase):
    maxDiff = None

    def corpora(self) -> Iterator[Tuple[str, pql.PqlSchema, Any, pql.PqlQuery, bytes]]:
        """Every recorded answer: (name, schema, handlers, query, answer)."""
        loaded = test_pql.schema()
        for case in test_pql.corpus():
            if case.get("compiles") is False:
                continue
            query = pql.compile_query(loaded, case["text"], variables=case["variables"])
            yield "corpus: " + case["name"], loaded, None, query, bytes.fromhex(case["answer"])
        loaded = test_pql.rtokens_schema()
        for case in test_pql.rtokens():
            query = pql.compile_query(loaded, case["text"], handlers=RTOKENS_HANDLERS)
            yield "rtokens: " + case["name"], loaded, RTOKENS_HANDLERS, query, bytes.fromhex(case["answer"])
        for model in ("gqlt", "gqls"):
            def lines(kind: str) -> List[str]:
                path = os.path.join(RUST_FIXTURES, f"pql_cpp_{model}_{kind}.tsv")
                with open(path, encoding="utf-8", newline="") as f:
                    return f.read().split("\n")[:-1]
            loaded = pql.load_schema(test_pql.load(os.path.join(RUST_FIXTURES, f"pql_cpp_{model}_schema.bin")))
            for case, result in zip(lines("cases"), lines("results")):
                text = case.split("\t")[0]
                query = pql.compile_query(loaded, text, handlers=CPP_HANDLERS)
                yield f"{model}: {text}", loaded, CPP_HANDLERS, query, bytes.fromhex(result.split("\t", 1)[0])
        loaded = pql.load_schema(test_pql.load(os.path.join(RUST_FIXTURES, "pql_cpp_schema.bin")))
        handlers = {"AccountNumber": psio.Handler(
            to_text=lambda v: psio.number_to_name(v["value"]),
            from_text=lambda text: {"value": test_pql._account_from_text(text)})}
        with open(os.path.join(RUST_FIXTURES, "pql_cpp_answers.tsv"), encoding="utf-8", newline="") as f:
            answers = [line.split("\t") for line in f.read().split("\n")[:-1]]
        for case, (_, answer) in zip(test_pql.rtokens(), answers):
            query = pql.compile_query(loaded, case["text"], handlers=handlers)
            yield "cpp: " + case["name"], loaded, handlers, query, bytes.fromhex(answer)

    def outcome(self, run: Callable[[], str]) -> Optional[str]:
        try:
            return run()
        except pql.PqlAnswerError:
            return None

    def test_every_recorded_answer_and_mutations_of_it(self) -> None:
        rng = random.Random(17)
        answers = trials = accepted = with_errors = null_data = 0
        direct = partly = whole = 0
        for name, loaded, handlers, query, good in self.corpora():
            answers += 1
            for plain in (False, True):
                def read(answer: bytes) -> Optional[str]:
                    return self.outcome(
                        lambda: pql.read_answer(loaded, query, answer, handlers=handlers, plain=plain))

                inputs = [good] + list(mutations(rng, good, 32, 24 if len(good) > 12 else 12))
                got = [read(answer) for answer in inputs]
                with mock.patch.object(pql, "_reader_of", _decoded_reader):
                    expected = [read(answer) for answer in inputs]
                for answer, a, b in zip(inputs, got, expected):
                    self.assertEqual(a, b, f"{name}: {answer.hex()}")
                text = got[0]
                assert text is not None, name
                if not plain:
                    with_errors += '"errors"' in text
                    null_data += text.startswith('{"data":null')
                trials += len(inputs)
                accepted += sum(1 for a in got if a is not None)
            # One reader per text format, built once.
            self.assertEqual(len(query._readers), 2 if good[:5] != bytes(5) else 0, name)
            held = list(query._readers)
            pql.read_answer(loaded, query, good, handlers=handlers)
            pql.read_answer(loaded, query, good, handlers=handlers, plain=True)
            self.assertEqual(len(query._readers), len(held), name)
            self.assertTrue(all(a is b for a, b in zip(held, query._readers)), name)
            for _, _, reader in held[:1]:
                done, deferred = reader.nodes
                direct += done > 0 and deferred == 0
                partly += done > 0 and deferred > 0
                whole += done == 0
        self.assertEqual(answers, 21 + 10 + 193 + 164 + 10)
        self.assertGreater(trials, 30_000)
        self.assertGreater(accepted, 2_000)
        self.assertLess(accepted, trials // 2)
        self.assertGreater(with_errors, 80)
        self.assertGreater(null_data, 60)
        # The responses of every corpus are written without the codec, but for the custom scalars a
        # handler presents over a wire type that is not a fixed run of integers.
        self.assertEqual(whole, 0)
        self.assertGreater(direct, 200)

    def test_the_reader_is_that_of_the_schema_and_handlers_given(self) -> None:
        loaded = test_pql.rtokens_schema()
        case = next(c for c in test_pql.rtokens() if c["name"] == "balChanges")
        query = pql.compile_query(loaded, case["text"], handlers=RTOKENS_HANDLERS)
        answer = bytes.fromhex(case["answer"])
        with_names = pql.read_answer(loaded, query, answer, handlers=RTOKENS_HANDLERS)
        self.assertEqual(with_names, case["response"])
        # No handlers: the scalar is its wire type.  Other handlers: their text.  Then the first again.
        bare = pql.read_answer(loaded, query, answer)
        shouted = {"AccountNumber": psio.Handler(to_text=lambda v: psio.number_to_name(v).upper())}
        loud = pql.read_answer(loaded, query, answer, handlers=shouted)
        self.assertEqual(len({with_names, bare, loud}), 3)
        for handlers, expected in ((None, bare), (shouted, loud), (RTOKENS_HANDLERS, with_names), (None, bare)):
            with mock.patch.object(pql, "_reader_of", _decoded_reader):
                self.assertEqual(pql.read_answer(loaded, query, answer, handlers=handlers), expected)
            self.assertEqual(pql.read_answer(loaded, query, answer, handlers=handlers), expected)
        self.assertLessEqual(len(query._readers), 4)
        # A query is still equal to, and hashes as, the query of the same text.
        again = pql.compile_query(loaded, case["text"], handlers=RTOKENS_HANDLERS)
        self.assertEqual(again, query)
        self.assertNotIn("_readers", repr(query))


if __name__ == "__main__":
    unittest.main()
