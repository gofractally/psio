"""PSSZ bytes straight to JSON / I-JSON text, for a value known only by its Schema IR.

    reader = psio.PsszJsonTranscoder(schema.type("Transfer"))     # once per type
    text = reader.to_json(data)                                  # per value

A port of Rust ``psio::pssz::dynamic::transcode::JsonTranscoder`` (and of
``js/src/pssz-transcode.ts``).  ``SchemaType.pssz_to_json`` decodes the bytes
into a value tree and then writes the tree.  A :class:`PsszJsonTranscoder`
reads the type once into one closure per node, and then walks the bytes of
each value and builds its text as it goes: no tree.  It is meant for a client
that turns many responses of one type into JSON (``psio.pql.read_answer``).

The text is the text ``pssz_to_json`` writes, and the bytes it accepts are
the bytes ``pssz_to_json`` accepts (under the same options); only the error
messages differ.  The type is read into two kinds of node:

* direct: integers (1 to 256 bits), floats, ``bool``, ``char``, enums over 8
  to 64 bits, time values (a time point with an RFC 3339 form, a duration, a
  monotonic time point), ``string`` / ``utf8`` (bounded or not), ``hex``,
  optionals, lists, bounded lists and arrays, tuples, records (extensible or
  not) with no cap, no ``tuple`` attribute and no attribute on a member,
  variants (tagged and ``untagged``), "box" and custom types with no handler
  (the inner type), and a custom type whose handler has a text form over a
  fixed-size wire type of integers (the codec decodes that value and runs
  the checks; the handler writes);
* deferred: everything else (maps and sets, bit types, nested values, "json"
  values, a record with a cap or with a member bound / integer form, an
  argument list, a list of zero-size elements, a handler with a ``check`` and
  no text form, a handler with a text form over anything else, a custom type
  under a strict registry that has no handler).  A deferred node's bytes are
  decoded and written by the codec ``pssz_to_json`` uses, so its text and its
  errors are that function's.

A type that is recursive, or nests deeper than half the codec's depth limit,
or is read under an explicit width profile, or carries root constraints (a
method result), or is bound to Python classes (the typed layer), is deferred
whole: ``to_json`` is then exactly ``pssz_to_json``.  With that, no depth
limit can be reached in a direct node, a deferred node may start its own
count, and every direct node is at the root position (spec 3.6) with the
natural integer form.

Every read is bounds-checked: malformed bytes are a ``PsioError``.
"""

from __future__ import annotations

import struct
from typing import Any, Callable, Dict, List, NoReturn, Optional, Tuple

from ._core import MAX_DEPTH, ROOT, Codec, Ctx, Node, ReadLimits, _bytes, validating
from ._json import _ESCAPE, SAFE_INTEGER, format_float, quote, value_to_json
from ._time import text_of
from .errors import DecodeError, EncodeError, InternalError, PsioError, SchemaError
from .schema import SchemaType, _as_bytes

__all__ = ["PsszJsonTranscoder"]

#: ``(data, start, end) -> text``: the text of the value in ``data[start:end]``.  The caller
#: guarantees ``0 <= start <= end <= len(data)``.
Emit = Callable[[bytes, int, int], str]

_INT_CODES = {(1, False): "B", (1, True): "b", (2, False): "H", (2, True): "h",
              (4, False): "I", (4, True): "i", (8, False): "Q", (8, True): "q"}
_OFFSET_CODES = {1: "B", 2: "H", 4: "I"}
_INF = float("inf")
_BOOL = ("false", "true")
_escapes = _ESCAPE.search
_from_bytes = int.from_bytes
_unpack_from = struct.unpack_from


class _NoText:
    """A name whose JSON string the writer refuses (a noncharacter under I-JSON)."""

    __slots__ = ("reason",)

    def __init__(self, reason: str) -> None:
        self.reason = reason


def _malformed(what: str) -> NoReturn:
    raise DecodeError("pssz transcode: " + what)


def _no_text(what: str) -> NoReturn:
    raise EncodeError(what)


class _Whole(Exception):
    """The type cannot be prepared: all of it is ``pssz_to_json``'s."""


def _height(node: Node, memo: Dict[int, float]) -> float:
    """The deepest nesting below ``node``, every node counted (a wrapper too): no depth counter of the
    codec or of the writer advances faster.  Infinity for a recursive type."""
    key = id(node)
    known = memo.get(key)
    if known is not None:
        return known        # in progress: infinity
    memo[key] = _INF
    below = -1.0
    for child in (node.text_child, node.inner):
        if child is not None:
            below = max(below, _height(child, memo))
    for member in node.members:
        below = max(below, _height(member.text, memo))
    memo[key] = below + 1
    return below + 1


def _plain_fixed(codec: Codec, node: Node, depth: int = 0) -> bool:
    """A fixed-size wire type made of integers, ``bool`` and ``char`` only: decoding the encoding of a
    decoded value gives that value again."""
    if depth > MAX_DEPTH:
        return False
    k = node.kind
    if k == "int":
        return node.time is None
    if k in ("bool", "char"):
        return True
    if k == "array":
        return node.count > 0 and _plain_fixed(codec, node.child, depth + 1)
    if k == "record":
        return (node.stable and node.cap is None and node.tuple is None and len(node.members) > 0
                and all(m.bound is None and _plain_fixed(codec, m.node, depth + 1) for m in node.members))
    return False


class _Builder:
    def __init__(self, codec: Codec, ijson: bool, allow_unknown: bool) -> None:
        self.codec = codec
        self.ijson = ijson
        self.format = "ijson" if ijson else "json"
        self.allow_unknown = allow_unknown
        self.ctx = Ctx(allow_unknown)
        self.direct = 0
        self.deferred = 0
        self.memo: Dict[int, Emit] = {}

    # ── Nodes ────────────────────────────────────────────────────────────────

    def node(self, ref: Node) -> Emit:
        """The emitter of ``ref`` (a type as written).  Whatever cannot be prepared is deferred."""
        known = self.memo.get(id(ref))
        if known is not None:
            return known
        before = (self.direct, self.deferred)
        try:
            built = self.build(ref)
        except PsioError:
            # The codec refuses something about the type (a layout, a width), or a name has no JSON
            # text: `pssz_to_json` decides what that means.
            self.direct, self.deferred = before
            built = None
        if built is not None:
            self.direct += 1
        else:
            built = self.defer(ref)
            self.deferred += 1
        self.memo[id(ref)] = built
        return built

    def defer(self, ref: Node) -> Emit:
        codec, format, ctx = self.codec, self.format, self.ctx
        dec = codec.decoder(ref, ROOT)

        def emit(data: bytes, start: int, end: int) -> str:
            # The decode ran the handlers' checks; the writer need not repeat them.
            return value_to_json(codec, ref, format, dec(data, start, end, 0, ctx), False)

        # A member the writer of a record left out is the value None, which is not decoded.
        emit.absent = lambda: value_to_json(codec, ref, format, None, False)    # type: ignore[attr-defined]
        emit.deferred = True                                                    # type: ignore[attr-defined]
        return emit

    def through(self, inner: Node) -> Optional[Emit]:
        """A wrapper that adds nothing to the bytes or the text: its inner node.  (``node`` counts it; a
        deferred inner type is deferred as itself.)"""
        emit = self.node(inner)
        if getattr(emit, "deferred", False):
            self.deferred -= 1
            return None
        self.direct -= 1
        return emit

    def build(self, ref: Node) -> Optional[Emit]:
        """The direct emitter of ``ref``, or None: deferred."""
        k = ref.kind
        if k == "int":
            return self.integer(ref)
        if k == "float":
            return self.float(ref)
        if k == "bool":
            return self.bool()
        if k == "char":
            return self.char()
        if k == "string":
            return None if ref.json else self.text(ref)
        if k == "hex":
            return self.hex(ref)
        if k == "option":
            return self.option(ref)
        if k in ("list", "array"):
            return self.sequence(ref)
        if k in ("tuple", "record"):
            return self.record(ref)
        if k == "variant":
            return self.variant(ref)
        if k == "custom":
            return self.custom(ref)
        return None     # nested values, bit types

    # ── Scalars ──────────────────────────────────────────────────────────────
    #
    # A scalar of 1 / 2 / 4 / 8 bytes also has `emit.scalar = (code, text)`: its `struct` code and the
    # text of the unpacked value, so that a record or a list reads a run of them in one call.

    def scalar(self, size: int, code: str, text: Callable[[Any], str], what: str) -> Emit:
        unpack = struct.Struct("<" + code).unpack_from

        def emit(data: bytes, start: int, end: int) -> str:
            if end - start != size:
                _malformed(what + " of the wrong size")
            return text(unpack(data, start)[0])
        emit.scalar = (code, text)      # type: ignore[attr-defined]
        return emit

    def integer_text(self, bits: int) -> Callable[[int], str]:
        """The text of a plain integer of 8 to 64 bits: a string beyond 2^53 - 1 under I-JSON."""
        if bits != 64 or not self.ijson:
            return str
        safe = SAFE_INTEGER

        def text(v: int) -> str:
            return str(v) if -safe <= v <= safe else '"%d"' % v
        return text

    def integer(self, ref: Node) -> Optional[Emit]:
        bits, size, signed = ref.bits, ref.size, ref.signed
        ijson = self.ijson
        if ref.time is not None and ref.time.point:
            # RFC 3339 text; a unit that has none is the writer's error.
            digits = ref.time_digits
            if digits < 0:
                return None

            def time_text(v: int) -> str:
                text = text_of(v, digits)
                if isinstance(text, str):
                    _no_text(text)
                return '"' + text[0] + '"'
            return self.scalar(size, _INT_CODES[size, signed], time_text, "a time point")
        # (a duration or a monotonic time point is its tick count)
        if ref.enumerators is not None:
            if bits < 8 or bits > 64:
                return None
            # A listed value is its first name.
            names: Dict[int, Any] = {}
            low, high = (-(1 << (bits - 1)), 1 << (bits - 1)) if signed else (0, 1 << bits)
            for member in ref.enumerators:
                # The integer of the type whose 64 two's-complement bits are the listed value.
                value = member["value"]
                if type(value) is not int or not 0 <= value < 1 << 64:
                    return None
                if signed and value >= 1 << 63:
                    value -= 1 << 64
                if not low <= value < high or value in names:
                    continue
                try:
                    names[value] = quote(member["name"], ijson)
                except PsioError as e:
                    names[value] = _NoText(e.reason)
            plain = self.integer_text(bits)
            name_of = names.get

            def enum_text(v: int) -> str:
                name = name_of(v)
                if name is None:
                    return plain(v)
                if type(name) is _NoText:
                    _no_text(name.reason)
                return name     # type: ignore[no-any-return]
            return self.scalar(size, _INT_CODES[size, signed], enum_text, "an enum")
        if bits == 1:
            one, one_text = (0xFF, "-1") if signed else (1, "1")

            def emit_bit(data: bytes, start: int, end: int) -> str:
                if end - start != 1:
                    _malformed("an integer of the wrong size")
                raw = data[start]
                if raw == 0:
                    return "0"
                if raw != one:
                    _malformed("a one-bit integer out of range")
                return one_text
            return emit_bit
        if bits > 64:
            # 128 / 256 bits: a decimal string under I-JSON, a bare number under JSON.
            form = '"%d"' if ijson else "%d"

            def emit_wide(data: bytes, start: int, end: int) -> str:
                if end - start != size:
                    _malformed("an integer of the wrong size")
                return form % _from_bytes(data[start:end], "little", signed=signed)
            return emit_wide
        return self.scalar(size, _INT_CODES[size, signed], self.integer_text(bits), "an integer")

    def float(self, ref: Node) -> Emit:
        single = ref.size == 4
        reason = self.format + ": non-finite float has no JSON text"

        def text(v: float) -> str:
            if v != v or v == _INF or v == -_INF:
                _no_text(reason)
            return format_float(v, single)
        return self.scalar(ref.size, "f" if single else "d", text, "a float")

    def bool(self) -> Emit:
        def text(v: int) -> str:
            if v > 1:
                _malformed("a bool that is not 0 or 1")
            return _BOOL[v]
        return self.scalar(1, "B", text, "a bool")

    def char(self) -> Emit:
        return self.scalar(1, "B", str, "a char")

    # ── Bytes ────────────────────────────────────────────────────────────────

    def byte_bound(self, ref: Node, text: bool) -> Optional[Callable[[int, Any], None]]:
        container = ref.child
        return self.codec._byte_bound(container, text) if container.kind == "array" or container.bounded else None

    def text(self, ref: Node) -> Emit:
        check = self.byte_bound(ref, True)
        ijson = self.ijson

        def emit(data: bytes, start: int, end: int) -> str:
            if check is not None:
                check(end - start, _bytes)
            try:
                s = data[start:end].decode("utf-8")
            except UnicodeDecodeError:
                _malformed("a string that is not valid UTF-8")
            # ASCII with nothing to escape: the text between quotes.
            if s.isascii() and _escapes(s) is None:
                return '"' + s + '"'
            return quote(s, ijson)
        return emit

    def hex(self, ref: Node) -> Emit:
        check = self.byte_bound(ref, False)
        if self.ijson:
            def emit(data: bytes, start: int, end: int) -> str:
                if check is not None:
                    check(end - start, _bytes)
                return '"' + data[start:end].hex().upper() + '"'
            return emit

        def emit_array(data: bytes, start: int, end: int) -> str:
            if check is not None:
                check(end - start, _bytes)
            return "[" + ",".join(map(str, data[start:end])) + "]"
        return emit_array

    def custom(self, ref: Node) -> Optional[Emit]:
        codec = self.codec
        assert ref.inner is not None
        # "box", and a custom type that neither presents nor checks its value: the inner type.
        if ref.boxed:
            return self.through(ref.inner)
        handler = ref.handler
        if handler is None:
            return None if codec.require_handlers else self.through(ref.inner)
        to_text = handler.to_text
        if to_text is None:
            # A check alone: the codec runs it, and writes the inner type.
            return None if handler.check is not None else self.through(ref.inner)
        # A text form over a fixed-size wire type of integers: the value the handler is given is the
        # value the codec decodes (the writer's round trip through the encoding changes nothing), and
        # the codec runs the checks on the way.
        wire = ref
        for _ in range(4097):
            if wire.kind != "custom":
                break
            assert wire.inner is not None
            wire = wire.inner
        if wire.kind == "custom" or not _plain_fixed(codec, wire):
            return None
        dec = codec.decoder(ref, ROOT)
        ctx, ijson = self.ctx, self.ijson
        reason = "json: custom handler has no text for the value"

        def emit(data: bytes, start: int, end: int) -> str:
            value = dec(data, start, end, 0, ctx)
            try:
                text = to_text(value)
            except Exception:
                _no_text(reason)
            if type(text) is not str:
                _no_text(reason)
            return quote(text, ijson)
        return emit

    # ── Containers ───────────────────────────────────────────────────────────

    def option(self, ref: Node) -> Emit:
        codec = self.codec
        selector = codec.can_be_empty(ref.child)
        info = codec.layout(ref.child)
        fixed_size = info[1] if info[0] else None
        child = self.node(ref.text_child)
        if selector:
            def emit_selected(data: bytes, start: int, end: int) -> str:
                if start == end:
                    _malformed("an optional without its selector")
                tag = data[start]
                if tag == 0:
                    if end - start != 1:
                        _malformed("bytes after an empty optional")
                    return "null"
                if tag != 1:
                    _malformed("an optional selector that is not 0 or 1")
                return child(data, start + 1, end)
            return emit_selected

        def emit(data: bytes, start: int, end: int) -> str:
            if start == end:
                return "null"
            if fixed_size is not None and end - start != fixed_size:
                _malformed("an optional of the wrong size")
            return child(data, start, end)
        return emit

    def sequence(self, ref: Node) -> Optional[Emit]:
        if ref.assoc:
            return None
        codec = self.codec
        fixed, each, _ = codec.layout(ref.child)
        if fixed and each == 0:
            return None
        bounded, exact, limit = ref.bounded, ref.exact, ref.count
        child = self.node(ref.text_child)
        if fixed:
            scalar: Optional[Tuple[str, Callable[[Any], str]]] = getattr(child, "scalar", None)
            code, text = scalar if scalar is not None else ("", str)
            # (a list of bytes is its bytes)
            byte_run = scalar is not None and code == "B"

            def emit_fixed(data: bytes, start: int, end: int) -> str:
                size = end - start
                if exact:
                    count = limit
                    if count * each != size:
                        _malformed("an array of the wrong size")
                elif size == 0:
                    return "[]"
                else:
                    if size % each:
                        _malformed("a list that is not a whole number of elements")
                    count = size // each
                    if bounded and count > limit:
                        _malformed("a sequence past its bound")
                if scalar is None:
                    return "[" + ",".join([child(data, at, at + each) for at in range(start, end, each)]) + "]"
                if byte_run:
                    return "[" + ",".join(map(text, data[start:end])) + "]"
                return "[" + ",".join(map(text, _unpack_from("<%d%s" % (count, code), data, start))) + "]"
            return emit_fixed

        w = codec.width_of(ref, ROOT)
        offset_code = _OFFSET_CODES[w]

        def emit(data: bytes, start: int, end: int) -> str:
            size = end - start
            if exact:
                count = limit
                if count > size // w:
                    _malformed("an array offset table cut short")
                if not count:
                    if size:
                        _malformed("bytes in an array of no elements")
                    return "[]"
            elif size == 0:
                return "[]"
            else:
                if w > size:
                    _malformed("a list offset table cut short")
                first = _from_bytes(data[start:start + w], "little")
                if not first or first % w or first > size:
                    _malformed("a malformed list offset table")
                count = first // w
                if bounded and count > limit:
                    _malformed("a sequence past its bound")
            # `count * w <= size`: the table lies inside the value.
            offsets = _unpack_from("<%d%s" % (count, offset_code), data, start)
            begin = offsets[0]
            if begin != count * w:
                _malformed("a malformed list offset table")
            parts = []
            append = parts.append
            for stop in offsets[1:]:
                if stop < begin:
                    _malformed("list offsets out of order")
                if stop > size:
                    _malformed("list offsets out of order")
                append(child(data, start + begin, start + stop))
                begin = stop
            if begin > size:
                _malformed("list offsets out of order")
            append(child(data, start + begin, end))
            return "[" + ",".join(parts) + "]"
        return emit

    def record(self, ref: Node) -> Optional[Emit]:
        codec = self.codec
        is_record = ref.kind == "record"
        if is_record and (ref.cap is not None or ref.tuple is not None):
            return None
        for member in ref.members:
            if member.bound is not None or member.json_int != "natural" or member.ijson_int != "natural":
                return None
        w = codec.width_of(ref, ROOT)
        stable = is_record and ref.stable
        opening, closing = ("{", "}") if is_record else ("[", "]")
        layouts = codec.field_layouts(ref, w)
        count = len(layouts)

        # Per field: (lead, emit, size, variable, optional, selector, at, next, absent).  `lead` is what
        # precedes the value: `"name":` (a record) or nothing (a tuple), after a comma from the second on.
        # `size`: bytes in the fixed region (the inline size, or the width of an offset slot).  `next`: the
        # next field with an offset slot, whose offset ends this payload; -1: none.  `absent`: the text of
        # a member that was not written, when it is not `null`.
        fields: List[Tuple[str, Emit, int, bool, bool, bool, int, int, Any]] = []
        at = 0
        for i, (member, (size, variable, optional)) in enumerate(zip(ref.members, layouts)):
            # An optional member is an Option on the wire.
            selector = optional and codec.can_be_empty(member.node.child)
            lead = ("," if i else "") + (quote(member.name, False) + ":" if is_record else "")
            emit = self.node(member.text)
            fields.append((lead, emit, size, variable, optional, selector, at, -1, getattr(emit, "absent", None)))
            at += size
        known = at
        following = -1
        for i in range(count - 1, -1, -1):
            fields[i] = fields[i][:7] + (following, fields[i][8])
            if fields[i][3]:
                following = i

        # When the header says every known field was written and nothing more (always, for a record
        # with no header), the fixed region is read in one `struct` call: one item per scalar field and
        # per offset slot.  A step is (lead, kind, emit / text, a, b): kind 0, a scalar, the item `a`;
        # kind 1, a payload from the offset in item `a` to the one in item `b` (-1: the end); kind 2,
        # any other fixed field, at the bytes [a, b) of the fixed region.
        steps: List[Tuple[str, int, Any, int, int]] = []
        layout_code = "<"
        items = 0
        first_slot = -1
        last_slot = -1
        for lead, emit, size, variable, _optional, _selector, at, _next, _absent in fields:
            scalar = getattr(emit, "scalar", None)
            if variable:
                if last_slot >= 0:
                    previous = steps[last_slot]
                    steps[last_slot] = previous[:4] + (items,)
                else:
                    first_slot = items
                last_slot = len(steps)
                steps.append((lead, 1, emit, items, -1))
                layout_code += _OFFSET_CODES[w]
                items += 1
            elif scalar is not None:
                steps.append((lead, 0, scalar[1], items, 0))
                layout_code += scalar[0]
                items += 1
            else:
                steps.append((lead, 2, emit, at, at + size))
                layout_code += "%dx" % size
        try:
            unpack = struct.Struct(layout_code).unpack_from
        except struct.error:
            # A fixed region `struct` will not describe (a schema can declare one of any size): the
            # record is `pssz_to_json`'s, whose refusal of it is the one reported.
            raise _Whole() from None
        if struct.calcsize(layout_code) != known:
            raise SchemaError("pssz transcode: a record layout that does not add up")
        # Pruning is mandatory: the last slot a writer emits is never an absent optional.
        prune = not stable and count > 0 and fields[count - 1][4]
        prune_selector = prune and fields[count - 1][5]
        allow_unknown = self.allow_unknown

        def partial(data: bytes, fixed_start: int, end: int, fixed_size: int) -> str:
            """A record whose header is not that of its type: ``Codec.record_spans``, a field at a time."""
            payload = end - fixed_start
            unknown = fixed_size > known
            if unknown:
                if (fixed_size - known) % w:
                    _malformed("a record header that cuts an unknown field")
                if not allow_unknown:
                    _malformed("a record with fields its type does not list")
            # Offsets ascend, and the first is the end of the fixed region.
            previous = fixed_size
            seen = False
            cursor = 0
            missing = False
            parts = []
            for i, (lead, emit, size, variable, optional, selector, _at, following, absent) in enumerate(fields):
                if missing or size > fixed_size - cursor:
                    # Not written: a pruned trailing optional.
                    if cursor != fixed_size:
                        _malformed("a record header that cuts a field")
                    if not optional or stable:
                        _malformed("a record without a required field")
                    missing = True
                    parts.append(lead + ("null" if absent is None else absent()))
                    continue
                if not variable:
                    parts.append(lead + emit(data, fixed_start + cursor, fixed_start + cursor + size))
                    cursor += size
                    continue
                slot = fixed_start + cursor
                begin = _from_bytes(data[slot:slot + w], "little")
                if begin > payload or begin < previous or (not seen and begin != fixed_size):
                    _malformed("record offsets out of order")
                seen = True
                previous = begin
                # The payload ends where the next one starts: the next written field with a slot, else
                # the first unknown slot, else the end.
                stop = payload
                if following >= 0 and fields[following][6] + w <= fixed_size:
                    slot = fixed_start + fields[following][6]
                    stop = _from_bytes(data[slot:slot + w], "little")
                elif unknown:
                    slot = fixed_start + known
                    stop = _from_bytes(data[slot:slot + w], "little")
                if stop < begin or stop > payload:
                    _malformed("record offsets out of order")
                start, to = fixed_start + begin, fixed_start + stop
                # A frame with unknown appended slots is not judged.
                if (optional and not stable and not unknown
                        and not (i + 1 < count and fields[i + 1][6] + fields[i + 1][2] <= fixed_size)
                        and (to == start or (selector and to - start == 1 and data[start] == 0))):
                    _malformed("a trailing absent optional that was not pruned")
                parts.append(lead + emit(data, start, to))
                cursor += w
            if unknown:
                for slot in range(fixed_start + known, fixed_start + fixed_size, w):
                    begin = _from_bytes(data[slot:slot + w], "little")
                    if begin > payload or begin < previous or (not seen and begin != fixed_size):
                        _malformed("record offsets out of order")
                    seen = True
                    previous = begin
            if not seen and payload != fixed_size:
                _malformed("bytes after the last field of a record")
            return opening + "".join(parts) + closing

        def emit_record(data: bytes, start: int, end: int) -> str:
            if stable:
                fixed_start = start
            else:
                if end - start < w:
                    _malformed("a record header cut short")
                fixed_size = _from_bytes(data[start:start + w], "little")
                fixed_start = start + w
                if fixed_size != known:
                    if fixed_size > end - fixed_start:
                        _malformed("a record header past the end of the record")
                    return partial(data, fixed_start, end, fixed_size)
            payload = end - fixed_start
            if known > payload:
                _malformed("a record header past the end of the record")
            if first_slot < 0:
                if payload != known:
                    _malformed("bytes after the last field of a record")
                if not items:
                    return opening + "".join([lead + emit(data, fixed_start + a, fixed_start + b)
                                              for lead, _kind, emit, a, b in steps]) + closing
            values = unpack(data, fixed_start)
            if first_slot >= 0 and values[first_slot] != known:
                _malformed("record offsets out of order")
            parts = []
            append = parts.append
            for lead, kind, emit, a, b in steps:
                if kind == 0:
                    append(lead + emit(values[a]))
                elif kind == 1:
                    begin = values[a]
                    stop = payload if b < 0 else values[b]
                    if stop < begin or stop > payload:
                        _malformed("record offsets out of order")
                    if b < 0 and prune and (stop == begin or (
                            prune_selector and stop - begin == 1 and data[fixed_start + begin] == 0)):
                        _malformed("a trailing absent optional that was not pruned")
                    append(lead + emit(data, fixed_start + begin, fixed_start + stop))
                else:
                    append(lead + emit(data, fixed_start + a, fixed_start + b))
            return opening + "".join(parts) + closing
        return emit_record

    def variant(self, ref: Node) -> Emit:
        ijson = self.ijson
        leads = []
        members = []
        for i, member in enumerate(ref.members):
            leads.append("" if ref.untagged else "{" + quote(member.name, False) + ":" if ijson else "[%d," % i)
            members.append(self.node(member.text))
        closing = "" if ref.untagged else "}" if ijson else "]"
        count = len(members)

        def emit(data: bytes, start: int, end: int) -> str:
            if start == end:
                _malformed("a variant without its selector")
            selector = data[start]
            if selector >= count:
                _malformed("a variant selector out of range")
            return leads[selector] + members[selector](data, start + 1, end) + closing
        return emit


class PsszJsonTranscoder:
    """A type prepared for :meth:`to_json`: PSSZ bytes straight to JSON / I-JSON text.

    ``type`` is a :class:`psio.SchemaType` (``schema.type(...)``; its handlers
    are the schema's).  The text, and the bytes that are refused, are those
    of ``type.pssz_to_json(data, format, reject_unknown=reject_unknown)``;
    only the error messages differ.  Build it once per type and use it for
    every value.
    """

    __slots__ = ("_type", "_format", "_reject_unknown", "_root", "_ctx", "_counts")

    def __init__(self, type: SchemaType, format: str = "ijson", *, reject_unknown: bool = False) -> None:
        if not isinstance(type, SchemaType):
            raise SchemaError("pssz transcode: a psio.SchemaType is required")
        if format not in ("json", "ijson"):
            raise SchemaError('pssz transcode: format must be "json" or "ijson"')
        self._type = type
        self._format = format
        self._reject_unknown = bool(reject_unknown)
        #: None: the whole type is given to ``pssz_to_json``.
        self._root: Optional[Emit] = None
        self._ctx: Optional[Ctx] = None
        self._counts = (0, 1)
        codec, ref = type._codec, type._ref
        try:
            # The depth limits of the codec and of the writer count the levels of one value.  A deferred
            # node starts that count again, so a type that can nest near the limit (a recursive type) is
            # deferred whole: then the limit is `pssz_to_json`'s, exactly.  So is a type whose bytes or
            # text depend on more than the type: a width profile, a root position, Python classes.
            if (type.__class__ is not SchemaType or codec.W != 0 or type._pos != ROOT or codec.bindings
                    or _height(ref, {}) > MAX_DEPTH // 2):
                raise _Whole()
            builder = _Builder(codec, format == "ijson", not reject_unknown)
            # The nodes given to the codec read under this context: its limits are set for each read.
            self._ctx = builder.ctx
            root = builder.node(ref)
            if getattr(root, "deferred", False):
                raise _Whole()
        except (_Whole, PsioError, RecursionError):
            return
        self._root = root
        self._counts = (builder.direct, builder.deferred)

    @property
    def nodes(self) -> Tuple[int, int]:
        """``(direct, deferred)``: how many nodes of the type are written directly, and how many are given
        to the codec of ``pssz_to_json``."""
        return self._counts

    def to_json(self, data: Any, *, limits: Optional[ReadLimits] = None) -> str:
        """The JSON / I-JSON text of the value ``data``.  Raises a ``PsioError`` for bytes ``pssz_to_json``
        refuses.  ``limits``: what the read may do (``ReadLimits``, counted down in the object given: one
        budget for the value); the defaults, for this read alone, when none are given.

        Not for two threads at once: the limits of a read, like its record of unknown fields, are held in
        the transcoder for the length of the call."""
        root = self._root
        if root is None:
            return self._type.pssz_to_json(data, self._format, reject_unknown=self._reject_unknown, limits=limits)
        assert self._ctx is not None
        self._ctx.limits = limits if limits is not None else ReadLimits()
        raw = data if type(data) is bytes else _as_bytes(data)
        try:
            return validating(lambda: root(raw, 0, len(raw)))      # type: ignore[no-any-return, misc]
        except PsioError:
            raise
        except RecursionError:
            raise DecodeError("pssz: max depth exceeded") from None
        except Exception as e:  # nothing known reaches here: malformed bytes are refused above
            raise InternalError(f"pssz transcode: {type(e).__name__}: {e}") from e
