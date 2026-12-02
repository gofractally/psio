> **Status.** This is the normative text of pjson, wire revision 2, as the
> public C++, Rust and JS/TS codecs implement it. Where a section describes
> something those codecs do not implement, it says so at its head; the list
> is in [Implementation status](#implementation-status) below. The supported
> release profile is in [wire contract](wire-contract.md) and
> [compatibility](compatibility.md).

# pjson — Binary JSON with Zero-Copy Random Access

For anyone looking for a more compact, faster, self-describing
format that can losslessly represent any valid JSON grammar —
including large integers and perfect floating-point round-trip.
Single-pass JSON transcoding at simdjson speeds (no intermediate
value tree); canonical-typed field reads at memcpy speeds on the
resulting binary.

Implementations: `cpp/include/psio/pjson*.hpp`, `rust/psio/src/pjson*.rs`,
`js/src/pjson.ts`. They are held to the same bytes by the shared vectors of
`conformance/cpp-golden.json` and by `tools/check-pjson-validation.py`.

### Implementation status

| Section | Status |
|---|---|
| §3–§6 tags, scalars, containers | implemented in C++, Rust, JS |
| §4.6 `ieee_float` bit 3 (notation hint) | read and ignored; never written in canonical form; the lazy transcode may set it. Whether it stays is open |
| §4.6 binary128 | **not implemented**: rejected |
| §4.8 `numeric_string` | **not implemented**: rejected by every validator; never canonical |
| §4.10 `bytes` presentation hints 1..3 | **not implemented**: the low nibble must be 0; JSON text is standard base64 |
| §4.11, §13.1 `extension` | **not implemented**: rejected |
| §7 JSON round trip | C++ (needs simdjson for JSON → pjson) and Rust; JS has no JSON-text path |
| §7.5 emitter options | **not implemented** |
| §12.1 canonical and lazy transcode | implemented in C++ and Rust |
| §15 canonical encoding | implemented in C++, Rust, JS: one encoding per value of a given type; every encoder writes it and `validate` accepts nothing else |
| §16 type caps | C++ `maxDynamicData` only |
| pjson → I-JSON | **not implemented** |
| Python | **no pjson** |

**Audience:** anyone implementing a pjson parser, encoder, or
interoperable consumer in another language.

---

## 1. Purpose and Position

pjson is a binary serialization format for **schemaless data** —
documents whose structure is not known to the consumer at compile
time. It is the binary peer of JSON: it can losslessly carry any value
JSON's grammar can express, and it can be converted to JSON text and
back.

### Design invariants

pjson is built around three properties that drive every wire-format
choice:

1. **Encode once, read many.** The encoder pays the cost of layout
   discipline — sorted offsets, hash bytes, adaptive widths, canonical
   numeric forms. Every reader thereafter projects out of the buffer
   at constant cost. The asymmetry is deliberate: encode happens once
   per value, reads happen continuously.

2. **Bounded work per read.** Each access — typed field read, dynamic
   key lookup, type-class dispatch — is a fixed number of operations
   regardless of buffer size or surrounding structure. No tag-walking
   to locate a field, no value-tree allocation to consult a child, no
   size discovery to know where a value ends.

3. **Dynamic-dispatch friendly.** A consumer without compile-time
   schema knowledge incurs the same per-operation bound as one with
   it, modulo a single tag-byte switch. The tag-byte layout (§3) is
   organized so type-class predicates collapse to range tests; a
   generic interpreter is fast by construction, not just a code-
   generated typed reader.

These cut directly against varint-tagged formats (where field N
depends on field N-1's value to locate) and tagged-value formats
(where any value can carry an arbitrary "consult a registry"
wrapper). pjson trades the byte savings and runtime extensibility
those buy for predictable performance — and supplies a bounded
extension framework (§4.11) for cases where new types are genuinely
needed.

### Headline numbers

**Wire size — the big wins.** pjson collapses to compact dedicated
forms when JSON has structure: arrays of homogeneous-shape objects
(`row_array`, §5.2.1) and dense primitive arrays (`typed_array`,
§5.1.1). These two shapes dominate API responses, database query
results, and bulk transit:

| shape                                                  | JSON     | pjson    | ratio |
|--------------------------------------------------------|----------|----------|-------|
| 100 × `{"x":1,"y":2,"z":3}` as row_array               | 2 001 B  | 823 B    | 0.41× |
| 1 000-element `u16` typed_array (`[1,2,…,1000]`)       | 3 894 B  | 2 003 B  | 0.51× |
| 10-element `u8` typed_array (`[1,2,…,10]`)             | 22 B     | 13 B     | 0.59× |
| Single `User` record with 6 fields (mixed types)       | 96 B     | 83 B     | 0.86× |
| Single `{"x":1,"y":2,"z":3}` (no shape repetition)     | 19 B     | 19 B     | 1.00× |

(Bytes computed from the encoding rules in this document. The
bench at `cpp/benchmarks/bench_pjson_walk.cpp` prints the live
`pjson size: NNN bytes (X.X% of JSON)` ratio for representative
API payloads in its corpus.)

Heterogeneous one-off objects roughly tie compact JSON — the
slot-table overhead amortizes poorly over 3 single-character
fields. The format pays off the moment a shape is repeated or
elements are densely typed.

**Read latency — constant time regardless of payload size.** A
canonical-typed view runs a single `memcmp` against a precomputed
schema-hash template, then indexes the offset table directly:

| shape (canonical, in cache) | bytes | `view_one` ns |
|-----------------------------|-------|---------------|
| Point                       | 16    | 4.9           |
| NameRecord                  | 35    | 5.4           |
| FlatRecord                  | 51    | 4.1           |
| Record                      | 59    | 4.2           |
| Validator                   | 169   | 4.1           |

(Apple M3, clang 22.1, Release; bench snapshot
`perf_20260429T064728Z_7dfb0fb.csv` rows tagged `view_one`. Read
latency is flat across a > 10× payload size range — the lookup
is a fixed memcmp plus an offset-table index.)

Schemaless reads through `pjson_view` (no precomputed template)
run the hash-prefilter scan from §11 in ~15–25 ns on cached
buffers — no JSON re-parse, no DOM allocation.

**Transcode at simdjson speed.** JSON → pjson uses simdjson's
on-demand parser to drive a single forward-write pjson encoder —
no intermediate value tree, no DOM allocation. pjson → JSON walks
the buffer once. Both directions run at simdjson-class parse
speeds.

### Wire size: canonical and lazy

pjson has one encoding per value of a given type, the **canonical form**
(§15). A typed encoder writes its type's; for JSON text that is not a type
the canonical transcode chooses the compact forms from the data — a typed
array (§5.1.1) for numbers, a row array (§5.2.1) for objects with the same
member names. Measured against compact JSON text (C++, the shapes of
§Headline numbers):

| Document | JSON | canonical pjson | lazy transcode |
|---|---|---|---|
| 100 × `{"x":1,"y":2,"z":3}` | 2 001 B | 823 B (41 %) | 2 104 B (105 %) |
| `[1, 2, …, 1000]` | 3 894 B | 2 003 B (51 %) | 4 734 B (122 %) |
| API document, 700 records of 7 members | 96 050 B | 50 178 B (52 %) | 90 407 B (94 %) |
| 100 objects of two alternating shapes | 2 101 B | 2 354 B (112 %) | 2 354 B (112 %) |

The canonical transcode has to look at every array. The **lazy transcode**
(§12.1) does not: it copies what it parses, is about the size of the text,
and is not canonical.
The last row is the document with nothing to compact: generic objects carry
a hash and a slot per member.

The format is designed for:

* **Efficient random-access reads** by name or by index — sub-20 ns
  lookups on cached buffers in practice (see §11 for the algorithm and
  why a hash-prefilter scan outperforms binary-search-of-strings at
  realistic JSON field counts).
* **Order-preserving.** Fields appear on the wire in the order the
  producer emitted them. pjson does **not** impose a key-sort rule.
  Slot-by-index iteration returns fields in declaration / encounter
  order, which matches what consumers of typed records, JSON
  re-emitters, and presentation-layer iterators expect. Applications
  that want sort-based canonicalization (e.g. for cross-producer
  byte-equality) run that sort in their own layer before encoding;
  pjson's role is to preserve whatever order the layer above
  declared as significant. See §15.4.
* **Single-allocation, single-pass encode** — no DOM tape, no
  intermediate value tree. The encoder appends children forward and
  writes the index at the tail.
* **Persistence and transit** — pjson is a single self-contained byte
  string, suitable for database rows, file storage, RPC payloads, and
  content-addressed hashing.

Compared with:

* **JSON text** — pjson supports random access; JSON text requires a
  re-parse on every read.
* **Postgres `jsonb`** — pjson is publicly specified; `jsonb` is a
  Postgres-internal layout with no third-party readers.
* **MessagePack / CBOR / BSON** — pjson supports indexed lookup by
  hash, where these formats require a linear scan per object.
* **simdjson DOM** — pjson is a persistent byte form that does not
  reference the original JSON text. simdjson DOM cannot exist
  separated from its source buffer.

---

## 2. Conventions

* All multi-byte integers are **little-endian**.
* `u8`, `u16`, `u32`, `u64`, `i8`, `i32`, `i64` denote their usual
  fixed-width unsigned/signed integer types.
* `i128` is a 128-bit signed integer in two's complement.
* Bit positions are MSB = bit 7 within a byte unless otherwise stated.
* Byte ranges are written `[start, end)` (start inclusive, end
  exclusive).
* "Caller" means whatever code provides the buffer to the parser. The
  caller is always responsible for telling the parser the buffer's
  total size; pjson values do not store their own length except where
  noted.

A pjson **value** is a contiguous byte sequence whose total length is
known to the consumer. The first byte is always the **tag**.

---

## 3. Tag Byte

```
bit 7 6 5 4 3 2 1 0
    └─type─┘ └─low─┘
```

The high nibble (`bits 7..4`) is the **type code**. The low nibble
(`bits 3..0`) is **payload-specific** — for some types it carries
encoded data; for others it is reserved.

| code | type             | low nibble use                                                                    | raw bits after tag |
|------|------------------|-----------------------------------------------------------------------------------|--------------------|
| 0    | `null`           | reserved (must be 0)                                                              | 0 bytes |
| 1    | `bool`           | the boolean value: 0 = false, 1 = true (others reserved)                          | 0 bytes |
| 2    | `uint_inline`    | unsigned value 0..15 (the integer)                                                | 0 bytes |
| 3    | `nint_inline`    | magnitude 1..15; value = −low_nibble; low_nibble 0 reserved                       | 0 bytes |
| 4    | `uint`           | magnitude byte count − 1 (range 1..16)                                            | `bc` bytes (raw LE unsigned magnitude) |
| 5    | `negint`         | magnitude byte count − 1 (range 1..16); all-zero payload reserved                 | `bc` bytes (raw LE unsigned `\|value\|`) |
| 6    | `ieee_float`     | bits 2..0 = `log₂(byte_count)` — 1 = binary16, 2 = binary32, 3 = binary64, 4 = binary128 (others reserved); bit 3 = reserved (must be 0). See §4.6. | 2 / 4 / 8 / 16 bytes (raw IEEE-754, LE) |
| 7    | `decimal`        | mantissa byte count − 1 (range 1..16)                                             | `bc` mantissa bytes + varscale (1..4 bytes) |
| 8    | `numeric_string` | reserved (must be 0); body is an inner pjson value of one of the numeric types    | inner pjson value (its own tag + payload) |
| 9    | `string`         | encoding flag (see §4.9); 0..1 valid, others reserved                             | (size − 1) bytes (length implicit from `size`) |
| 10 (A) | `bytes`        | JSON-emit encoding hint (0 = base64, 1 = hex, 2 = base58, 3 = base64url, 4..15 reserved) — see §4.10 | (size − 1) bytes (raw octets) |
| 11 (B) | `array`        | layout selector — see §5.1: 0 = generic, 1..10 = typed homogeneous (element type code = low_nibble − 1), 11..15 reserved | container body — see §5 |
| 12 (C) | `object`       | layout selector — see §5.2: 0 = single object, 1 = row_array (homogeneous-shape array of objects), 2..15 reserved | container body — see §5 |
| 13 (D) | `extension`    | sub-type id (0..15); body is opaque bytes — see §4.11 | (size − 1) bytes (sub-type-specific payload) |
| 14–15  | reserved       |                                                                                   | — |

Implementations must reject (return error) on any reserved tag code or
non-zero low-nibble bits in tags that mark them reserved.

### Bit structure that falls out of the ordering

Codes are laid out so that type-class membership is a single range
test, and a few useful sub-properties drop out of the bit pattern.

```
is_atom              = code <= 1
is_integer           = 2 <= code <= 5
is_real              = 6 <= code <= 7
is_numeric_value     = 2 <= code <= 7        // pure numeric body
is_number_projectable= 2 <= code <= 8        // includes numeric_string
is_json_string_emit  = 8 <= code <= 10       // numeric_string + string + bytes
is_aggregate         = 11 <= code <= 12
is_extension         = code == 13
is_reserved          = code >= 14
```

The two `code == 8` overlaps (numeric_string is both `is_number_projectable`
and `is_json_string_emit`) reflect its dual-form nature: the wire body is
a numeric value, the JSON projection is a quoted string. Sitting on the
boundary lets a parser handle both worlds with no special-case branches.

Within `is_integer` (codes 2..5), two further sub-bits are predictable:

```
bit 0 = sign                (0 = unsigned, 1 = signed)
bit 1 = inline form         (1 = inline, 0 = full-magnitude payload)
```

So `is_negative_int = is_integer && (code & 1)`, and
`is_inline_int = is_integer && (code & 2)`.

---

## 4. Scalar Encodings

### 4.1 `null` (code 0)

Tag byte `0x00` alone. Container `size` is exactly 1 byte.

### 4.2 `bool` (code 1)

Single byte. The low nibble carries the boolean value:

```
0x10  →  false
0x11  →  true
```

Low-nibble values 2..15 are reserved and must cause a parse error.
Container `size` is exactly 1 byte.

### 4.3 `uint_inline` (code 2)

Tag byte alone. The value is the **unsigned** integer encoded in the
low nibble (range `0..15`). Container `size` is exactly 1 byte.

The name reflects the encoding: only non-negative values 0..15 fit
this form. Non-negative values ≥ 16 use `uint` (code 4); small
negative values −1..−15 use `nint_inline` (code 3); larger negative
values use `negint` (code 5).

### 4.4 `nint_inline` (code 3)

Tag byte alone. The value is the **signed** integer `−low_nibble`,
where `low_nibble ∈ 1..15` (so values `−1..−15`). Container `size`
is exactly 1 byte.

`low_nibble = 0` is **reserved**: there is no distinct "negative
zero" integer (mirrors the all-zero-payload rule for `negint`).
Decoders must reject `0x30`. Zero must be encoded as
`uint_inline` (`0x20`).

Bit pattern: `is_inline_int && is_negative` is `(code == 3)` =
`(code & 2) && (code & 1)` — falls out of the integer-block layout
described in §3.

### 4.5 `uint` (code 4) and `negint` (code 5)

Two parallel tags carry arbitrary-magnitude integers. The tag code
encodes the sign; the payload carries the magnitude as raw little-
endian unsigned bytes. There is no zigzag step, no per-value bit
transform.

```
uint   tag (1 B):  high = 4, low = bc − 1   where bc ∈ {1..16}
negint tag (1 B):  high = 5, low = bc − 1   where bc ∈ {1..16}
payload (bc B):    magnitude as raw little-endian unsigned bytes
```

A `uint` value is the unsigned integer in the payload. A `negint`
value is the negation of the unsigned integer in the payload — e.g.,
a `negint` with payload `1` decodes to logical value `−1`, payload
`128` decodes to `−128`.

For `bc ≤ 8` the magnitude fits `u64` (so `uint` covers the full
`u64` range and `negint` covers `[−2⁶³ .. −1]` plus down to
`−2⁶⁴ + 1`). For `bc ∈ 9..16` the magnitude extends through 128
unsigned bits.

`negint` with all-zero payload is **reserved**: there is no distinct
"negative zero" integer. Decoders must reject this form.

Encoders should choose the **smallest `bc`** that exactly represents
the magnitude. Decoders must accept any `bc ∈ 1..16`. There is no
canonical-encoding requirement at the format level — see §15.2 for
canonical rules.

The inline forms (`uint_inline` for `0..15`, `nint_inline` for
`−1..−15`) are preferred over `uint`/`negint` for values they can
represent.

**Encode / decode is a pure raw-byte copy.** A typed unsigned source
(`u32`, `u64`, `usize`) maps unambiguously to `uint`; a typed signed
source inspects its sign and dispatches to `uint` or `negint`. No
zigzag arithmetic, no branchy bit-fiddling — the bulk-decode
SWAR/SIMD paths in §10 handle the payload as a fixed-width unsigned
load. The split mirrors Postgres numeric, BSON, WIT canonical-ABI,
and SSZ practice — sign in the type tag, magnitude in the bytes.

### 4.6 `ieee_float` (code 6)

```
tag (1 B):  high = 6
            bits 2..0 = log₂(byte_count)
            bit  3    = reserved (must be 0)
bits (N B): IEEE-754 binary{N×8}, little-endian
```

The low nibble carries a **width selector** (bits 2..0). The payload
is the raw little-endian bit pattern of the selected format, copied
byte-for-byte:

| `low` | width bits | byte_count | type        |
|-------|------------|------------|-------------|
| 1     | 0b001      | 2          | binary16    |
| 2     | 0b010      | 4          | binary32    |
| 3     | 0b011      | 8          | binary64    |
| 4     | 0b100      | 16         | binary128   |

Width-selector codes 0 and 5..7 are reserved; decoders **must**
reject. Bit 3 of the low nibble is reserved (must be 0); decoders
must reject low-nibble values 8..15.

The bytes are the raw IEEE-754 little-endian representation; no
endian swap, no padding. Producers without native support for a
given width may emit only the widths their language exposes — a
C-only producer typically emits binary32 and binary64; a producer
on a platform with native `_Float16` may also emit binary16.

NaN and Infinity are representable in every IEEE width but are
forbidden in JSON text. pjson encoders sourced from JSON will not
produce NaN or Infinity values; pjson encoders sourced from other
inputs may emit them. For deterministic / content-addressable
output, NaN and ±Inf use a **canonical bit pattern** specified in
§15.2 — without that rule, a NaN value has many valid bit
patterns and two encoders given "the same NaN" can produce
byte-different output.

### 4.7 `decimal` (code 7)

```
tag (1 B):       high = 7, low = bc − 1   where bc ∈ {1..16}
mantissa (bc B): zigzag-encoded mantissa, little-endian
varscale (1..4 B): scale, see §4.7.1
```

Represents `mantissa × 10^scale` as an exact decimal value.

#### 4.7.1 Varscale — 2-bit-prefix variable-length signed integer

The scale uses a compact variable-length encoding. The first byte's
top 2 bits give the total byte count of the varscale; the remaining
bits hold zigzag-encoded scale data, little-endian.

> **Note: this is NOT the QUIC variable-length integer encoding.**
> QUIC (RFC 9000) uses a 1/2/4/8-byte length ladder (length codes
> map to byte counts 2⁰/2¹/2²/2³). Our encoding uses a 1/2/3/4-byte
> linear ladder. Both share the "top-2-bits-encode-length" idea
> in the first byte, but the length values and per-form capacities
> differ. We chose the linear ladder because pjson's typical values
> (decimal scale, long-key excess) cluster in the 1-3-byte range
> where the linear ladder is more byte-efficient than QUIC's
> power-of-2 jumps.

```
First byte:
   bits 7..6: total byte count − 1   (0 → 1 byte, 1 → 2, 2 → 3, 3 → 4)
   bits 5..0: low 6 bits of zigzag(scale)

Subsequent bytes (if any): bits 6..(6 + 8·(n-1)) of zigzag(scale).
```

Capacities:

| total bytes | zigzag bits | scale range          |
|-------------|-------------|----------------------|
| 1           | 6           | −32..31              |
| 2           | 14          | −8 192..8 191        |
| 3           | 22          | −2 097 152..2 097 151 |
| 4           | 30          | −536 870 912..536 870 911 |

Encoders must use the smallest byte count that fits the value.

#### 4.7.2 Decimal vs IEEE float

A floating-point value may be encoded either as `decimal`
(mantissa × 10^scale) or `ieee_float` (raw IEEE-754 binary{16,32,
64,128} — see §4.6). When both encodings can represent the value
exactly:

* If the **decimal form is shorter** in bytes than the smallest
  ieee_float width that round-trips the value, encoders **should**
  choose `decimal`.
* Otherwise encoders **should** choose `ieee_float` at the
  smallest width that round-trips the value bit-exact.

Decoders must accept either form for any numeric value.

Round-tripping a JSON number through pjson preserves the **value**,
not the **textual form**. Trailing zeros (`100.00`) and scientific
notation (`1.5e10`) are normalized away — for textual forms that
need to survive, see §4.8 (`numeric_string`).

### 4.8 `numeric_string` (code 8)

```
tag (1 B):  high = 8, low = 0 (reserved)
body:       a single inner pjson value (its own tag + payload),
            restricted to a numeric type:
            uint_inline, nint_inline, uint, negint, ieee_float,
            or decimal.
```

A `numeric_string` is a **dual-form value**: its wire body holds a
binary numeric value, and its JSON projection is that value rendered
in canonical decimal form, surrounded by `"`. The wrapper preserves
the JSON-string type contract for consumers that distinguish
`typeof === "string"` from `typeof === "number"` — common in APIs
that ship 64-bit integer IDs through JavaScript clients (Twitter
snowflake IDs, Discord, GitHub, Stripe), where JSON's f64-precision
ceiling forces large integers to ride as quoted strings.

Stored as a number means **no string-parse is required to read it
numerically** — the View API exposes both projections directly:

```
view.field("id").as_uint()    // 123456789012345678   (binary read)
view.field("id").as_string()  // "123456789012345678" (decimal render)
```

Decoders **must** reject any inner tag whose code is not in
{2, 3, 4, 5, 6, 7} (the numeric type-class). Aggregates, strings,
and `null`/`bool` cannot be wrapped.

The container `size` covers the wrapper tag plus the inner value's
full bytes.

**Encoder rule.** When a JSON string's content matches the JSON-
number grammar AND its canonical decimal rendering equals the
original content (`canonical_decimal(parse(content)) == content`),
the encoder **should** emit `numeric_string` wrapping the
appropriate numeric encoding. Type fidelity is preserved
unconditionally — encoders **should not** gate the lift on whether
the wrapped form is shorter on the wire; the value of dual-form
access is independent of byte savings. See §7.1 for the
form-fidelity edge cases that fall through to plain `string`.

### 4.9 `string` (code 9)

```
tag (1 B): high = 9, low = encoding flag
content (size − 1 B): UTF-8 text; interpretation per the flag
```

The low nibble carries an **encoding flag** that tells the JSON
emitter what to do with the stored text bytes.

| flag | name          | meaning                                                       |
|------|---------------|---------------------------------------------------------------|
| 0    | `raw_text`    | UTF-8 text NOT in JSON-escape form. JSON emit must run a per-character escape pass (handle `"`, `\`, control chars, etc.). |
| 1    | `escape_form` | Text already in JSON-escape form (`\"`, `\n`, `\uXXXX` etc are LITERAL bytes). JSON emit just wraps in surrounding quotes — no per-byte work. |
| 2..15 | reserved     | Implementations must reject.                                  |

The string length is always `size − 1` (no length prefix).

**Canonical form.** A string's canonical encoding is `raw_text` (flag 0)
holding valid UTF-8 (§15.3): one text, one encoding. `escape_form` is
written only by the lazy JSON transcode (§12.1), which copies the bytes
between the quotes without unescaping them; a reader takes both. Bytes in
`escape_form` that are not a JSON string body — a bad escape, a lone
surrogate, an unescaped quote or control character — are not text, and the
frame has no canonical form.

**Member names** have no flag: a name is always raw text, in an object and
in a row array. Both JSON transcodes unescape a name that carries an escape,
and the JSON emitter escapes names as it escapes strings.

Raw binary blobs are NOT a string sub-flag — they have their own
`bytes` tag (§4.10).

### 4.10 `bytes` (code 10)

```
tag (1 B): high = A, low = JSON-emit encoding hint (see table)
content (size − 1 B): raw binary octets
```

The `bytes` tag carries a contiguous run of raw binary octets. There
is no length prefix; the length is `size − 1` from the caller-
provided value `size`.

The low nibble is a **JSON-emit encoding hint** — when this value is
rendered to JSON text, the hint tells the emitter which textual
encoding to use. The wire bytes themselves are always raw octets
regardless of hint:

| flag | name        | meaning                                              |
|------|-------------|------------------------------------------------------|
| 0    | `base64`    | Standard base64 with `+`/`/` and `=` padding (default). |
| 1    | `hex`       | Lowercase hexadecimal, no separators.                |
| 2    | `base58`    | Bitcoin-alphabet base58 (no `0`/`O`/`I`/`l`).        |
| 3    | `base64url` | URL-safe base64 with `-`/`_`, no padding.            |
| 4..15 | reserved   | Implementations must reject.                         |

A v1 conforming JSON emitter **must** support flag 0 (base64). It
**should** support flags 1–3; encoding-aware applications can use
the appropriate flag at encode time and rely on the emitter to render
in matching form. JSON parsers feeding pjson encoders pick the flag
based on a key-suffix convention (`.b64`/`.hex`/`.base58`/`.b64u`,
see §7.4) or schema annotation; in the absence of a signal, the
default is `base64` (flag 0).

**JSON round-trip.** JSON has no native binary literal. The hint
plus suffix vocabulary (§7.4) gives a complete round-trip:
`{"avatar.b64": "iVBOR..."}` → `bytes` with hint = base64 → same
JSON form on decode (the suffix may be reattached by the emitter
based on the hint, or carried literally in the key — either is
spec-conforming).

**Why a separate tag (not a `string` sub-flag).** Text and binary
are conceptually distinct: text is interpreted as UTF-8 codepoints
and re-encoded for JSON; binary is opaque octets. Carrying them as
separate tags keeps the type discrimination explicit at the wire
layer and removes the binary value from the per-string flag table.

### 4.11 `extension` (code 13)

```
tag (1 B): high = D, low = sub-type id (0..15)
content (size − 1 B): opaque sub-type-specific payload
```

The `extension` tag is pjson's **soft-evolution** path: it lets
applications and future spec versions introduce new value types
without burning a top-level type code per type, and without breaking
parsers that don't know the new sub-type.

**Skip-on-unknown.** Because every pjson value's size is known from
its surrounding container slot (not from a length prefix in the
value), a parser that does not recognize sub-type id `N` can treat
the value as opaque bytes and continue. It does not need a sub-type
handler to advance through the buffer; structural parsing of the
enclosing container is unaffected.

**Sub-type id space (low nibble).** v1 of this spec assigns no
sub-type ids — the framework is provided, the registry is empty.
Applications and future minor revisions of the spec may populate
ids 0..15 without a wire-format break. Once an id is published in a
spec revision, its semantics are fixed; experimental or
application-private ids should be selected from the upper half (8..15)
to leave the lower half (0..7) for blessed assignments.

**Body.** The body's bytes are sub-type-specific. The framework
imposes no structure: a sub-type may interpret its body as raw
bytes, as a fixed-format struct, as a string, or as another pjson
value embedded as a flat blob. Sub-types **must not** rely on the
parser to navigate into the body — that is, an extension is a leaf
from the format's perspective. (A sub-type that wants nesting may
encode its inner value as a nested pjson value at a fixed offset
within its body, but that's a sub-type contract, not a framework
feature.)

**JSON projection of an unknown extension.** When the JSON emitter
does not have a handler registered for the sub-type id, it **should**
render the value as an opaque envelope object so that the round-trip
preserves both id and bytes:

```json
{"__pjson_ext": {"subtype": 5, "bytes_b64": "qwf3..."}}
```

A subsequent encoder that also lacks a handler MAY round-trip the
envelope back to the same `extension` tag with the same id and
bytes. Strict / canonicalizing emitters MAY instead reject unknown
extensions; this is an emitter-policy choice, not a format
requirement.

When an extension **is** known, the sub-type's handler renders it
in whatever JSON form the application has assigned (e.g.
`"550e8400-e29b-41d4-a716-446655440000"` for a UUID sub-type). On
the encode side, the handler decides which JSON forms map to its
sub-type — typically via a key-suffix convention (§7.4) or a schema
annotation.

**Why this and not generic tagged values.** A CBOR-style tag wrapper
that can attach to any value would force every value-traversal
through a "did I hit a tag? consult a registry?" branch — directly
contradicting the bounded-work-per-read invariant (§1). The
extension framework is bounded by design: one top-level dispatch
arm, 16 sub-type ids, payload-is-opaque-bytes. New value types live
inside the extension framework, not as wrappers around existing
values.

---

## 5. Containers

Containers (`array`, `object`) use a **tail-indexed** layout: child
values are written first, the index is appended at the tail. The
caller-provided `size` of the container is required to locate the
index by walking backward from the end.

The `array` tag (code 11) has **two layout variants** selected by
the low nibble:

* **Generic array** — low nibble = 0. Children may be any pjson
  value. Per-element tags + slot table. See §5.1.
* **Typed homogeneous array** — low nibble = 1..10. Children are
  all the same fixed-width primitive type. No per-element tags,
  no slot table. See §5.1.1.

The remaining low-nibble values (11..15) are reserved.

### 5.1 Generic array layout (tag = 0xB0)

```
[tag: u8 = 0xB0]
[width byte: u8]                 low 2 bits = slot_w_code (0=u8, 1=u16,
                                  2=u24, 3=u32); bits 2..7 reserved (0)
[value_data: variable]
   for each i in 0..N:
      [child value: tag + raw bits]
[slot[N]: N × slot_w bytes]      offset within value_data, LE
[count: u16 LE]                  N — number of children
```

`count` is the **last 2 bytes** of the container.

The encoder picks `slot_w_code` from the actual `value_data` size of
*this* container — independently of any outer container. A small
sub-array inside a 1 MiB document still uses `slot_w = u8` if its own
value_data fits in 256 bytes. This recursion is the highest-leverage
size optimization in pjson: most overhead bytes are slot-table bytes,
and most containers are small.

Each child's byte range within the container is:

```
child_i_start = container_start + 2 + slot[i]    // +2: skip tag + width byte
child_i_end   = container_start + 2 + (i + 1 < N
                                       ? slot[i+1]
                                       : value_data_size)
child_i_size  = child_i_end − child_i_start
```

where `value_data_size = container_size − 2 − slot_w·N − 2`
(subtracting tag, width byte, slot table, and count).

### 5.1.1 Typed homogeneous array layout (tag = 0xB{1..A})

```
[tag: u8 = 0xB{code+1}]              code ∈ {0..9}
[element_0 .. element_{N-1}]         N × element_size raw bytes, LE
[count: u16 LE]                      N — number of elements
```

The wire low-nibble is `code + 1` (so that low_nibble = 0 stays
reserved for the generic-array layout). The element type code is
recovered as `low_nibble − 1`.

Total size: `1 + N × element_size + 2`. Random access reduces to a
single offset computation: `element_i = container_start + 1 + i ×
element_size`. There is no per-element tag and no slot table.

**Element type codes** (low_nibble − 1):

| code | element type | bytes | range / format             |
|------|--------------|-------|----------------------------|
| 0    | `i8`         | 1     | −128..127                  |
| 1    | `i16`        | 2     | −32 768..32 767            |
| 2    | `i32`        | 4     | −2³¹..2³¹−1                |
| 3    | `i64`        | 8     | −2⁶³..2⁶³−1                |
| 4    | `u8`         | 1     | 0..255                     |
| 5    | `u16`        | 2     | 0..65 535                  |
| 6    | `u32`        | 4     | 0..2³²−1                   |
| 7    | `u64`        | 8     | 0..2⁶⁴−1                   |
| 8    | `f32`        | 4     | IEEE-754 binary32          |
| 9    | `f64`        | 8     | IEEE-754 binary64          |
| 10–14 | reserved    | —     | implementations must reject (low_nibble values 11..15) |

Implementations must reject reserved codes.

**When to use vs. generic.** A producer may always encode a
homogeneous primitive array as the generic form instead — the
format does not require typed. The choice is producer-side
**density vs. encoder work**:

| producer                                                | typical choice |
|---------------------------------------------------------|----------------|
| typed-struct encoder with declared fixed-width array    | typed (zero scan — element type known statically) |
| JSON parser, default mode                               | generic (no homogeneity scan) |
| JSON parser, **strict canonical** mode (§15)            | typed when all elements fit one primitive type, smallest type that fits |
| RPC / DB writer with already-typed columns              | typed |

Wire-size comparison for an `i32[100]`:

| encoding | bytes |
|---|---|
| generic with per-element `uint`/`negint` tags | 1 (tag) + ≤ 5×100 (per-element tag+payload) + 4×100 (slot) + 2 = ~903 |
| typed `i32`                         | 1 + 4×100 + 2 = 403 |

A decoder must accept both forms for any homogeneous primitive
array. Random access is faster on the typed form (constant-stride
pointer arithmetic) than the generic form (slot-table indirect
read), but the time difference is small for small N.

**Encoding rules.**

* Element bytes are little-endian, fixed-width per the element
  type code. Floats use IEEE-754 binary representation as raw
  bytes.
* `count` is `u16 LE` (max 65 535 elements), matching §5.5.
* Element bytes need not be aligned in the wire stream; readers
  must use byte-by-byte copy rather than direct typed loads.

**JSON emission.** A typed array emits to JSON as a JSON array of
numbers. Integer codes (0..7) emit as decimal-integer text; float
codes (8, 9) emit as shortest-round-trippable decimal text. There
is no JSON-side marker indicating the array was stored as typed —
JSON consumers see a plain `[..]` of numbers.

**JSON ingestion.** A JSON parser **may** detect homogeneous
primitive arrays and emit the typed form; a default-mode parser
typically emits generic (simpler, no scan pass). When detection
runs, the parser picks the smallest signed/unsigned/float type
that holds every element exactly. A canonical encoder (§15)
**must** emit the typed form when applicable.

### 5.2 Object layout (code 12)

```
[tag: u8 = 0xC0]
[width byte: u8]                 low 2 bits = slot_w_code (0=u8, 1=u16,
                                  2=u24, 3=u32); bits 2..7 reserved (0)
[value_data: variable]
   for each i in 0..N (in encounter order):
      if slot[i].key_size <  0xFF:
         [key bytes (slot[i].key_size B)][child value]
      else (long-key escape):
         [key_excess: 2-bit-prefix varuint]
         [key bytes (0xFF + key_excess B)][child value]
[hash[N]: N × u8]
[slot[N]: N × (slot_w + 1) bytes]   offset (slot_w bytes LE) + key_size (1 byte)
[count: u16 LE]                  N — number of fields
```

`count` is the **last 2 bytes** of the container.

Each `slot[i]` is `slot_w + 1` bytes:

```
bytes [0 .. slot_w):  offset within value_data (LE)
byte  [slot_w]:       key_size (0..0xFE inline, 0xFF long-key escape)
```

The encoder picks `slot_w_code` per container from this container's
own value_data size. Recursive: a small sub-object inside a large
document uses `slot_w = u8` regardless of the outer document's size.

`hash[i]` is the 8-bit prefilter hash for field `i`'s key (see §5.3).

Each entry's byte range:

```
entry_i_start = container_start + 2 + slot[i].offset    // +2: skip tag + width
entry_i_end   = container_start + 2 + (i + 1 < N
                                       ? slot[i+1].offset
                                       : value_data_size)
```

where `value_data_size = container_size − 2 − (slot_w + 1)·N − N − 2`
(subtracting tag, width byte, slot table, hash table, and count).

Within an entry:

```
if slot[i].key_size != 0xFF:
   key_bytes        = entry[0 ..  slot[i].key_size)
   child_value_starts at entry[slot[i].key_size]

else (long-key):
   varuint excess at entry[0]
   varuint_size = 1..4 (per §4.7.1, but encoding 'unsigned' — see §5.4)
   key_size = 0xFF + excess
   key_bytes = entry[varuint_size .. varuint_size + key_size)
   child_value_starts at entry[varuint_size + key_size]
```

Field encounter order is preserved (no canonical sort).

### 5.2.1 Row-array layout (tag = 0xC1)

A **row_array** is a homogeneous-shape array of objects: every record
has the same K keys in the same order. The shared schema (key bytes
+ key prefilter hashes) lives **once** at the array level instead of
being repeated in every record. This is the dominant case for
JSON-over-API payloads (lists of records, query results, log lines)
and removes substantial per-element overhead.

```
[tag: u8 = 0xC1]
[width byte: bit 0..1 = slot_w, bit 2..3 = recoff_w, bits 4..7 reserved (must be 0)]
                width code: 0 = u8, 1 = u16, 2 = u24, 3 = u32
[K: 2-bit-prefix varuint (number of fields per record)]
[shared key slots: K × u32 LE]      packed { key_offset:24, key_size:8 }
                                     (offsets into the keys area)
[hash[K]: K × u8]                    shared 8-bit prefilter hashes
[shared keys area: contiguous key bytes, length = sum of key_sizes]
[records body: variable]
   for each i in 0..N:
      [value_data_i]                contiguous value bytes
      [slot_i[K]: K × slot_w bytes] per-record value offsets
                                     (relative to value_data_i start)
[record_offsets[N]: N × recoff_w bytes]   start of record i
                                           (relative to records-body start)
[count: u16 LE]                      N — number of records
```

`count` is the **last 2 bytes** of the container, matching §5.1 / §5.2.

#### 5.2.1.1 Adaptive widths

The encoder picks `slot_w`, `recoff_w` to fit the largest value in
each width-scaled field, packing them into the single width byte:

| width code | bytes | max value |
|---|---|---|
| 0 | 1 | 255 |
| 1 | 2 | 65 535 |
| 2 | 3 | 16 777 215 |
| 3 | 4 | 4 294 967 295 |

`slot_w` scales with the **largest single record's body size** (since
slot offsets are relative to record start). `recoff_w` scales with
the **total records-body size** (since record offsets are relative
to the records-body start).

For a 1000-record array of small objects (each ≤ 256 B, total body
< 64 KB): `slot_w = u8`, `recoff_w = u16` — minimal overhead. For
arrays beyond 16 MB body: `recoff_w = u32`.

The shared key slots use a fixed `u32` width (24-bit offset + 8-bit
size, matching the §5.2 single-object slot format) — keys areas are
always small (≤ a few KB), so adaptive width here adds complexity
without measurable benefit.

#### 5.2.1.2 Per-record body

Each record carries its own slot table at the **tail** of its body:

```
record_i_size = (i + 1 < N
                 ? record_offsets[i+1]
                 : records_body_size) − record_offsets[i]

slot_i_pos    = record_i_start + record_i_size − K × slot_w
value_data_i  = record_i_start[0 .. slot_i_pos)
```

Slot `slot_i[j]` is the offset (within record i's value_data) where
field j's value begins. Field j's value extends to the next slot's
offset (or to `slot_i_pos` for the last field).

#### 5.2.1.3 Lookup `arr[i][key]`

```
1. Read N from the last 2 bytes; compute records-body extents.
2. Read width byte → (slot_w, recoff_w).
3. record_i_start = records_body_start + record_offsets[i].
4. Hash-prefilter the SHARED hash[K] for `key_hash8(key)`. On hit,
   verify the candidate via the shared keys area → field index j.
5. Read slot_i[j] from record i's tail.
6. Value bytes live at record_i_start[slot_i[j] .. slot_i[j+1] or
   record_i_size − K·slot_w).
```

The hash-prefilter scan happens **once per array**, not once per
record — this is the primary lookup-perf win over generic `t_object`
× N elements.

#### 5.2.1.4 Wire savings vs. generic

For an array of N records with K fields each, fixed key bytes
totalling Kb bytes of keys, and fixed value sizes totalling Vb
bytes of values:

| layout | bytes (excl. constant overhead) |
|---|---|
| generic `array` of `object` | N × (1 + Kb + K + 4K + 2 + Vb) + 4N + 3 |
| `row_array` | 4K + K + Kb + N × (Vb + K·slot_w) + N·recoff_w + 4 |

The savings are `N × (1 + Kb + K + 2 + 4K − K·slot_w) − 4N + ...`,
dominated by removing per-record key bytes (`N × Kb`) and per-record
hash table (`N × K`). For typical small records the row_array form
is 30–50% smaller.

#### 5.2.1.5 Encoder rule

An array is a row array in canonical form (§15.2) exactly when it has at
least one element and every element is a single object with:
- the same number of names K ≥ 1,
- the same K names (byte-equal) in the same order,
- every name under 255 bytes.

A typed encoder of a list of records knows this from the type and emits the
row array without looking (an empty list is the generic empty array). The
canonical JSON transcode compares each object's names with the first
object's. The lazy transcode (§12.1) emits a generic array of objects.

### 5.3 Key prefilter hash

Each object's `hash[i]` byte is the **low 8 bits of XXH3-64** computed
over the field's key with any **trailing `.tag` suffix stripped**.

```
key_hash8(k):
   strip k from the last '.' onward (if any)   // "amount.decimal" → "amount"
   return XXH3_64(stripped) & 0xFF
```

Suffix stripping enables presentation-tag-suffix matching: a stored key
`"amount.decimal"` and a query key `"amount"` hash to the same byte,
allowing a fast prefilter to find candidates regardless of suffix
attachment. A full byte-equality compare on the matching slot
distinguishes them.

Decoders **must** verify the stored hash byte matches `key_hash8` of
the stored key bytes; mismatch is an error.

#### Collision behavior

The hash is 8 bits — there are 256 possible values. For an object of
N fields with random keys, the expected number of hash collisions per
query is ≈ N/256. Typical JSON objects have N ≤ 30, so the average
lookup hits one hash candidate, runs one byte-equal-string-compare,
and returns. For very wide objects (N ≈ 256) you'd expect ~1 false
positive per query — still cheap.

The lookup algorithm (§11) handles collisions correctly: on a hash
hit that fails the byte-equal key check, it advances and re-scans
the remainder. So worst-case N collisions degrade lookup to O(N) of
**string compares** rather than just O(N) of byte compares. For
N ≤ 1000 this remains acceptable (microseconds, not milliseconds).

**Adversarial / hash-flooding inputs.** An attacker who controls the
JSON keys can construct N keys that all hash to the same byte (only
~256 attempts to find one collision; finding N colliders by birthday
attack is `O(N · √256) = O(16N)` work for the attacker — trivial
preprocessing). This degrades a single lookup to N string compares.
For pjson's intended use cases (database storage of API request
payloads, internal RPC, configuration files) JSON keys are typically
**schema-defined by the application**, not attacker-controlled, so
this attack vector is rare.

If keys ARE attacker-controlled in your deployment (e.g., a generic
key-value store storing user dictionaries), an implementation may:

* Switch to a **seeded** hash. XXH3-64 takes a 64-bit seed; pick a
  random seed at process startup and use it for every `key_hash8`
  computation. Attackers can no longer precompute colliders.
  Producers and consumers in the same process share the seed; if
  pjson values are persisted across processes (database, file)
  the seed must also be persisted alongside the value or recomputed
  per-doc.
* Cap the max fields per container at the application layer below
  pjson's 65535 hard limit, bounding worst-case lookup work.
* Skip hash verification on read (see §9 errors) and rely solely on
  byte-equal key compare. Drops to O(N) per lookup unconditionally
  but eliminates the hash-flood asymmetry; ~3-5× slower for typical
  workloads.

The reference C++ implementation does **not** seed the hash —
`key_hash8` is deterministic, which makes content-addressable
hashing (two pjson buffers from the same logical input hash to the
same content-id) work cleanly. This is the right tradeoff when
keys are not attacker-controlled. Deployments that need both
deterministic hashing AND attacker-resistance should canonicalize
inputs at a higher layer (e.g., reject objects with > K fields, or
hash the key set externally).

### 5.4 Long-key escape

If a key's byte length is ≥ 255, the slot's `key_size` byte is set to
`0xFF` and the actual key length is encoded inline in the entry's
value_data region as a 2-bit-prefix **unsigned** varuint (same
encoding as §4.7.1 minus the zigzag step) for the **excess**:

```
actual_key_length = 0xFF + varuint_excess_value
```

The varuint is read forward starting at the entry's first byte. After
it, the key bytes start, then the value bytes.

Capacities (varuint of `excess`):

| varuint bytes | excess range | actual key length |
|---|---|---|
| 1 | 0..63 | 255..318 |
| 2 | 0..16 383 | 255..16 638 |
| 3 | 0..2²² − 1 | up to ≈ 4 M + 255 |
| 4 | 0..2³⁰ − 1 | up to ≈ 1 G + 255 |

In practice, JSON keys are short identifiers; the long-key escape is
defensive. Encoders should assume keys < 255 chars in the common path.

### 5.5 `count` width

The count field is a fixed `u16 LE` (2 bytes), supporting up to 65 535
fields per container. Implementations **must** reject containers with
counts beyond this on the wire. (For deeper limits, see §8 — pjson is
not designed for million-field containers.)

### 5.6 Offset width and container size limit

The `offset` field within each `slot` is **adaptive** — `slot_w` bytes
per slot, where `slot_w ∈ {1, 2, 3, 4}` is selected by the encoder
per container from the width byte's `slot_w_code` (low 2 bits — see
§5.1, §5.2). The encoder picks the smallest width that fits the
container's actual `value_data` size, so each container pays only
for the bytes it needs:

| `slot_w_code` | `slot_w` (offset bytes) | max `value_data` |
|---------------|-------------------------|------------------|
| 0             | 1 (`u8`)                | 256 B            |
| 1             | 2 (`u16`)               | 64 KiB           |
| 2             | 3 (`u24`)               | 16 MiB           |
| 3             | 4 (`u32`)               | 4 GiB            |

Picking `u8` for a small container saves 3 × N bytes versus a fixed
`u32` slot table; the cost is one branch on container open to decode
`slot_w` and a variable-width load to read each offset (typically 1–3
cycles per offset, amortized over the lookup-vs.-walk path). Canonical
typed views (§11.1) compile the width into the schema-hash template
and pay zero runtime cost for adaptivity.

Documents whose largest container exceeds 4 GiB must split into
multiple top-level containers; pjson does not currently spec a
`u64`-offset extension.

---

## 6. Document — top-level

A pjson document **is** a single value. There is no envelope, magic
number, or version marker. The format defines no document framing of
its own; consumers know they are reading pjson because their
application protocol said so (HTTP `Content-Type`, file extension,
database column type, etc.).

A consumer parses a pjson document by being given a `(ptr, size)` pair
of bytes. The first byte is the tag, and the value occupies all `size`
bytes.

If multi-document framing is needed at the application layer, a simple
prefix scheme works:

```
[size: 2-bit-prefix varuint][document bytes]    repeated
```

This framing is application-defined and not part of pjson.

---

## 7. JSON Round-trip

### 7.1 Value-preserving, not byte-preserving

JSON ↔ pjson round-trips preserve **values**, not source-text
byte-for-byte. Specifically:

* Whitespace and indentation are not preserved by default; the
  emitter exposes `pretty` / `indent` options (§7.5) for callers
  that want indented output.
* Trailing zeros in decimals are normalized (`100.00` → `100`).
* Scientific notation in number tokens is **not** preserved: `1.5e10` is
  the number 15000000000 and is written so: integers in full, other
  numbers in plain notation while that stays short and `d.ddde±x`
  otherwise. A float is written as its shortest digits at its stored
  width (§15.6).
* A JSON string stays a string, even when its content looks like a number
  (`numeric_string`, §4.8, is not implemented).
* A JSON number keeps its value exactly or is an error: a number with more
  significant digits than a 127-bit mantissa holds has no pjson form.
* A member name and a string are their text: `"\u00e9"` and `"é"` are the
  same value. The lazy transcode keeps a string as it was spelled (§4.9).
* Field encounter order **is** preserved.

For applications requiring byte-identical round-trip (e.g., signature
verification on the exact source JSON), pjson is insufficient — use a
canonical-JSON form on both sides, or keep the original text alongside
the pjson.

### 7.2 Type mappings

| JSON | pjson tag |
|---|---|
| `null` | 0 (null) |
| `false` | 1 (bool, low nibble = 0) |
| `true` | 1 (bool, low nibble = 1) |
| integer 0..15 | 2 (uint_inline) |
| integer −15..−1 | 3 (nint_inline) |
| integer ≥ 16, fits `u128` | 4 (uint) with smallest bc |
| integer ≤ −16, fits `i128` magnitude | 5 (negint) with smallest bc on `\|v\|` |
| fractional / exponent | 7 (decimal) when shortest, else 6 (ieee_float) |
| `"<digits>"` matching JSON-number grammar with canonical form | 8 (numeric_string) wrapping the appropriate numeric tag |
| `"..."` (other) | 9 (string) — bytes between quotes, escape-form preserved |
| `[ ... ]` (heterogeneous) | 11 (array, low nibble = 0 — generic) |
| `[ ... ]` (homogeneous primitive, canonical mode) | 11 (array, low nibble = code+1 — typed) |
| `{ ... }` | 12 (object) |

There is no JSON literal for `bytes`. JSON encoders may emit them as
base64-encoded strings under a key-suffix convention:

```
// JSON form
{"avatar.b64": "iVBORw0KGgo..."}

// pjson form
object with key "avatar" (suffix stripped on lookup hash) whose value
is a `bytes` tag holding the base64-decoded raw bytes.
```

This convention is established at the application layer; pjson stores
the bytes raw regardless of how they were textually represented.

### 7.3 Unrepresentable JSON values

JSON forbids `NaN`, `+Infinity`, `−Infinity`. pjson encoders sourcing
from JSON will not emit these. Decoders converting pjson to JSON must
reject them or signal an error.

### 7.4 Suffix vocabulary (recommended)

| suffix | meaning | typical pjson tag |
|---|---|---|
| `.b64` | base64-encoded binary | bytes (10) |
| `.hex` | lowercase hex string | bytes (10) |
| `.base58` | base58 string | bytes (10) |
| `.decimal` | decimal-digit string | uint (4), negint (5), or decimal (7) |
| `.rfc3339` | RFC 3339 timestamp | uint (4) — nanoseconds since epoch |
| `.unix_ms` | milliseconds since Unix epoch | uint (4) |
| `.unix_us` | microseconds since Unix epoch | uint (4) |

The suffix is purely a JSON-side hint: pjson stores the binary form;
the consumer reattaches the suffix when emitting JSON. The hash byte
strips the suffix so `view["amount"]` and a stored key
`"amount.decimal"` land in the same hash bucket.

### 7.5 JSON emitter options

A conforming pjson → JSON emitter **should** expose at minimum the
following options. Defaults are chosen to match the existing
"compact, no quoting of bare numbers" behavior so callers that pass
no options get byte-identical output to prior versions.

| option | type | default | meaning |
|---|---|---|---|
| `pretty` | bool | `false` | If `false`, no whitespace between tokens. If `true`, each array element and object key on its own line, indented per `indent`. |
| `indent` | u8 | `2` | Spaces per indent level when `pretty=true`. `0` indicates tab-indent. Ignored when `pretty=false`. |
| `int_string_mode` | enum | `Never` | Whether to quote bare integer values to preserve precision for f64-bound consumers (e.g. JavaScript `Number`). See below. |

`int_string_mode` values:

* **`Never`** — emit every bare integer unquoted. Default; matches
  the JSON grammar without modification.
* **`LargeOnly`** — emit integers whose magnitude exceeds
  `Number.MAX_SAFE_INTEGER` (2⁵³ − 1) as quoted strings; smaller
  integers stay bare. Threshold is symmetric (`v > 2⁵³ − 1` or
  `v < −(2⁵³ − 1)` quotes; otherwise bare). Standard policy for
  APIs targeting browser/JS clients.
* **`All`** — emit every integer as a quoted string regardless of
  magnitude. Matches systems that uniformly stringify integer IDs.

The mode **only** governs the integer type-class
(`uint_inline`, `nint_inline`, `uint`, `negint`). `ieee_float` and
`decimal` are unaffected: their canonical decimal renderings are
already JSON-grammar-conformant, and quoting them would not recover
precision that the consumer's f64 parser had already lost.

`numeric_string` (§4.8) is **always** emitted quoted regardless of
the mode, because the originating JSON value was already a string —
quoting is the type contract, not a precision hint. A round-trip
`JSON → pjson → JSON` therefore preserves the JSON type of every
value across any choice of `int_string_mode`.

---

## 8. Limits

| limit | value |
|---|---|
| max fields per container | 65 535 (`u16` count) |
| max value_data bytes per container | 4 294 967 295 at `slot_w = u32`; 16 MiB at `u24`; 64 KiB at `u16`; 256 B at `u8` (encoder picks per container — see §5.6) |
| max key length | unbounded via long-key escape (§5.4); short-key path covers 0..254 bytes |
| max integer magnitude | 128 unsigned bits (16-byte raw LE) per `uint` / `negint` |
| max decimal scale | ±536 870 911 (4-byte varscale) |
| max nesting depth | implementation-defined; suggested cap: 256 |

---

## 9. Errors

A parser must detect and reject:

* Tag with reserved type code (14–15). Code 13 is `extension`
  (§4.11) and is **not** an error; an unknown sub-type id is a
  policy decision (skip / envelope / reject) rather than a wire
  error.
* Tag with reserved low-nibble bits: `bool` low nibble > 1;
  `nint_inline` low nibble = 0 (negative zero); `ieee_float` low
  nibble bit 3 set, or width-selector ∈ {0, 5, 6, 7};
  `numeric_string` low nibble != 0; `string` low nibble > 1;
  `bytes` low nibble ∈ 4..15; `array` low nibble 11..15; `object`
  low nibble 2..15.
* `uint`, `negint`, or `decimal` with bc < 1 or bc > 16; `negint`
  with all-zero payload (negative-zero, reserved).
* `numeric_string` whose inner value's tag is not a numeric type
  (codes 2..7).
* Container with stated count yielding `slot_table_pos < 1` or
  `value_data_size > size − overhead`.
* `slot[i].offset` ≥ `value_data_size`, or `slot[i].offset` ≥
  `slot[i+1].offset` (children must be ordered, no overlap).
* `hash[i] != key_hash8(stored_key_bytes_for_i)`.
* `varscale` or long-key varuint with claimed length exceeding the
  remaining buffer.
* Invalid UTF-8 in a string (parser may opt to reject; the spec does
  not mandate UTF-8 validation, but consumers needing it should
  validate).

---

## 10. Reference Algorithm — Read

```
parse_value(ptr, size) -> Value:
   tag  = ptr[0]
   type = tag >> 4
   low  = tag & 0x0F

   case type of
   0: return Null()                                       // tag 0x00
   1: assert low ≤ 1                                      // 0x10 = false, 0x11 = true
      return Bool(low == 1)
   2: return UInt(low)                                    // uint_inline 0..15
   3: assert low ≥ 1                                      // nint_inline; 0x30 reserved
      return NegInt(low)                                  // logical value = −low
   4: bc = low + 1                                        // uint
      assert 1 + bc == size
      mag = read_le_uint(ptr + 1, bc)
      return UInt(mag)
   5: bc = low + 1                                        // negint
      assert 1 + bc == size
      mag = read_le_uint(ptr + 1, bc)
      assert mag != 0                                      // negative-zero reserved
      return NegInt(mag)                                   // logical value = −mag
   6: width_bits = low & 0x07
      assert (low & 0x08) == 0                             // bit 3 reserved
      assert width_bits ∈ {1, 2, 3, 4}                     // 1..4 = log₂(byte_count)
      w = 1 << width_bits                                  // 2, 4, 8, or 16
      assert 1 + w == size
      return Float(read_le_float(ptr + 1, w))
   7: bc = low + 1                                        // decimal
      mantissa_zz = read_le_uint(ptr + 1, bc)
      (scale, scale_bytes) = read_varscale(ptr + 1 + bc, size - 1 - bc)
      assert 1 + bc + scale_bytes == size
      return Decimal(zz_decode(mantissa_zz), scale)
   8: assert low == 0                                     // numeric_string
      inner = parse_value(ptr + 1, size - 1)
      assert is_numeric_value(inner)                      // codes 2..7 only
      return NumericString(inner)
   9: assert low ≤ 1                                      // string
      return String(ptr[1 .. size), encoding_flag = low)
   10: assert low ≤ 3                                    // bytes encoding hint: 0..3
       return Bytes(ptr[1 .. size), encoding_hint = low)
   11: if low == 0:
          return parse_array(ptr, size)                   // generic
       else if 1 ≤ low ≤ 10:
          return parse_typed_array(ptr, size, code = low − 1)
       else:
          error                                           // reserved
   12: if low == 0:
          return parse_object(ptr, size)                  // single object
       else if low == 1:
          return parse_row_array(ptr, size)
       else:
          error                                           // reserved
   13: return Extension(subtype = low,
                        bytes   = ptr[1 .. size))         // §4.11
   else: error                                            // codes 14, 15 reserved

parse_array(ptr, size):
   N = read_u16_le(ptr + size − 2)
   slot_table = ptr + size − 2 − 4·N
   value_data_start = ptr + 1
   value_data_size = (slot_table − ptr) − 1

   for i in 0..N:
      off_i    = slot_offset(read_u32_le(slot_table + i·4))
      off_next = (i+1 < N)
                  ? slot_offset(read_u32_le(slot_table + (i+1)·4))
                  : value_data_size
      child = parse_value(value_data_start + off_i, off_next − off_i)
      append child

parse_typed_array(ptr, size, code):
   element_size = sizeof_for_code(code)                   // 1, 2, 4, or 8
   assert element_size > 0
   N = read_u16_le(ptr + size − 2)
   assert 1 + N·element_size + 2 == size
   for i in 0..N:
      element_bytes = ptr[1 + i·element_size .. 1 + (i+1)·element_size)
      append decode_element(element_bytes, code)

parse_object(ptr, size):
   N = read_u16_le(ptr + size − 2)
   slot_table = ptr + size − 2 − 4·N
   hash_table = slot_table − N
   value_data_start = ptr + 1
   value_data_size = (hash_table − ptr) − 1

   for i in 0..N:
      slot     = read_u32_le(slot_table + i·4)
      off_i    = slot & 0x00FFFFFF
      key_size_byte = slot >> 24
      off_next = (i+1 < N)
                  ? slot_offset(read_u32_le(slot_table + (i+1)·4))
                  : value_data_size
      entry      = value_data_start + off_i
      entry_size = off_next − off_i

      if key_size_byte != 0xFF:
         klen, klen_bytes = key_size_byte, 0
      else:
         excess, klen_bytes = read_varuint(entry, entry_size)
         klen = 0xFF + excess

      key   = entry[klen_bytes .. klen_bytes + klen)
      assert hash_table[i] == key_hash8(key)
      child = parse_value(entry + klen_bytes + klen,
                          entry_size − klen_bytes − klen)
      append (key, child)
```

## 11. Reference Algorithm — Object Lookup by Key

```
find(ptr, size, query_key) -> Value or NotFound:
   if (ptr[0] >> 4) != 12: return NotFound
   N          = read_u16_le(ptr + size − 2)
   slot_table = ptr + size − 2 − 4·N
   hash_table = slot_table − N
   value_data_start = ptr + 1
   value_data_size  = (hash_table − ptr) − 1
   want = key_hash8(query_key)

   i = 0
   while i < N:
      // Hash prefilter — SIMD scan equivalent
      skip = position of first byte == want in hash_table[i .. N)
      if skip not found: return NotFound
      i = i + skip

      // Slot read
      slot     = read_u32_le(slot_table + i·4)
      off_i    = slot & 0x00FFFFFF
      key_size_byte = slot >> 24
      off_next = (i+1 < N)
                   ? slot_offset(read_u32_le(slot_table + (i+1)·4))
                   : value_data_size
      entry      = value_data_start + off_i
      entry_size = off_next − off_i

      if key_size_byte != 0xFF:
         klen, klen_bytes = key_size_byte, 0
      else:
         excess, klen_bytes = read_varuint(entry, entry_size)
         klen = 0xFF + excess

      // Verify
      stored_key = entry[klen_bytes .. klen_bytes + klen)
      if klen == |query_key| and stored_key == query_key:
         return parse_value(entry + klen_bytes + klen,
                            entry_size − klen_bytes − klen)

      // Hash collision — advance and re-scan
      i = i + 1
   return NotFound
```

### 11.1 Why this is fast

Object key lookup is **O(N) per level**, where N is the field count of
the one object being searched. In the asymptotic sense binary search
on sorted keys would be O(log N), but in practice the hash-prefilter
linear scan beats it at every realistic JSON field count:

* The prefilter scans N **single bytes** sequentially. Implementations
  use SWAR (8 bytes per cycle, branchless) or SIMD intrinsics. For an
  object of 25 fields the entire scan touches one cache line.
* On a hash hit (rare; ~1/256 false-positive rate per byte), one
  string compare. For typical-sized identifier keys this is also a
  single cache-line read.
* No sorted-key data structure → no dependent-load chain, no branchy
  tree traversal.

A balanced binary-search-of-strings at the same N pays log₂(N)
**string** compares, each with a data-dependent branch and pointer
chase to a non-adjacent node — all cache-unfriendly. The reference
implementation measures ~17 ns per object lookup on a 25-field object;
a comparable tree-of-strings implementation lands in the 50–100 ns
range. The asymptotic crossover where a sorted/tree-based structure
would actually win is thousands of fields per object — far beyond
what JSON documents contain in practice.

The format trades the asymptotic optimality of log(N) for cache-
locality optimality at small-to-medium N, which is where every
realistic JSON object lives.

## 12. Reference Algorithm — Encode

```
encode_value(value, out: byte buffer):
   case value of
      Null()        -> append 0x00
      Bool(false)   -> append 0x10
      Bool(true)    -> append 0x11
      Int(v) where 0 ≤ v ≤ 15:                         // uint_inline
         append 0x20 | v
      Int(v) where −15 ≤ v ≤ −1:                       // nint_inline
         append 0x30 | (−v)              // low_nibble = magnitude 1..15
      Int(v) where v ≥ 16:                             // uint
         bc = byte_count(v)             // smallest bc ∈ 1..16 fitting v
         append 0x40 | (bc − 1)
         append v as bc bytes LE
      Int(v) where v ≤ −16:                            // negint
         mag = −v                       // unsigned magnitude
         bc  = byte_count(mag)          // smallest bc ∈ 1..16
         append 0x50 | (bc − 1)
         append mag as bc bytes LE
      Float(f):                                            // any IEEE binary{16,32,64,128}
         w   = byte_count_of(format_of(f))                  // 2, 4, 8, or 16
         lo  = log2(w)                                      // 1, 2, 3, or 4
         append 0x60 | lo
         append f as w IEEE bytes LE
      Decimal(m, s):
         zz = zz_encode(m)
         bc = byte_count(zz)
         append 0x70 | (bc − 1)
         append zz as bc bytes LE
         append varscale(s)
      NumericString(inner):                            // inner is a numeric Value
         append 0x80
         encode_value(inner, out)
      String(text, encoding_flag):                       // flag ∈ {0, 1}
         append 0x90 | encoding_flag
         append text
      Bytes(b, encoding_hint):                           // hint ∈ {0..3}
         append 0xA0 | encoding_hint
         append b
      Extension(subtype, body_bytes):                    // subtype ∈ {0..15}
         append 0xD0 | subtype
         append body_bytes
      Array(children):                                    // generic form
         append 0xB0
         start = out.position
         records = []
         for child in children:
            records.append((offset = out.position − (start + 1)))
            encode_value(child, out)
         for r in records:
            append slot_pack(r.offset, 0) as u32 LE
         append count = |children| as u16 LE
      TypedArray(elements, code):                         // code ∈ {0..9}
         append 0xB0 | (code + 1)                         // low_nibble = code + 1
         for e in elements:
            append e as element_size(code) bytes LE
         append count = |elements| as u16 LE
      Object(fields):
         append 0xC0
         start = out.position
         records = []
         for (key, child) in fields:
            records.append((hash = key_hash8(key),
                            offset = out.position − (start + 1),
                            key_size = min(|key|, 0xFF)))
            if |key| ≥ 0xFF:
               append varuint(|key| − 0xFF)
            append key bytes
            encode_value(child, out)
         for r in records:
            append r.hash as u8
         for r in records:
            append slot_pack(r.offset, r.key_size) as u32 LE
         append count = |fields| as u16 LE
```

The encoder is **single-pass forward-write**. No memmove, no
header reservation, no backpatching beyond writing the index at the
tail.

### 12.1 Typed encoders, the canonical transcode and the lazy transcode

**A typed encoder** (a reflected record, a list of a known element type)
writes what its type says (§15.1) and does not look at the data: a list of
numbers is one copy at its declared element width, a float is its bits, a
list of records is a row array, a string is raw text, members are in
declaration order, an absent optional is `null`.

**JSON text of a known type** is read as the type and encoded by the typed
encoder: it is not either of the two transcodes below.

**JSON text that is not a type** has two transcodes, and the caller says
which:

* **Canonical** (`pjson_json::from_json`, `psio::pjson`). The compact forms
  are chosen from the data (§15.2): the narrowest integer width, decimal or
  binary64, typed arrays, row arrays. It looks at every array. This is the
  one place where a pass over the values is paid, because it was asked for.
* **Lazy** (`pjson_json::from_json_lazy`, `psio::pjson_lazy`). What is
  parsed is copied as it comes: strings in `escape_form`, arrays generic,
  numbers as spelled where that is exact. The result is well-formed and
  about the size of the text; it is **not canonical**, and it is the only
  writer of which that is true. `canonicalize` turns such a frame into the
  canonical one.

`psio::pjson` validates and decodes canonical frames only (§15.5);
`psio::pjson_lazy` takes any well-formed frame. The untyped view (§10, §11)
and the JSON emitter read both.

Measured (C++, `clang -O3`, Apple M-series; the canonical transcode is the
lazy one followed by `canonicalize`):

| Document | lazy | canonical |
|---|---|---|
| 100 × `{"x":1,"y":2,"z":3}` | 6.1 µs | 12.4 µs |
| `[1, 2, …, 1000]` | 15.3 µs | 28.6 µs |
| API document, 700 records | 160 µs | 313 µs |

## 13. Versioning

This is **pjson v1**. The format provides two distinct evolution
paths, deliberately separated so casual additions don't require a
wire-format break and genuine wire-format breaks aren't ambiguous
with extensions.

### 13.1 Soft evolution — the `extension` framework (code 13)

New value types should be added through the `extension` framework
(§4.11). A parser that does not know a given sub-type id can skip
the value cleanly and continue parsing the surrounding container.
This applies to:

* New scalar types (UUIDs, IP addresses, durations, monotonic
  timestamps, content-addressed references, application-coined
  types).
* Domain-specific encodings whose semantics live above the format
  (cryptographic signatures, public keys, content hashes).
* Spec-blessed types added in v1.x that don't justify a top-level
  code.

A v1.x release adding a sub-type id is **forward-compatible** with
v1.0 readers: older parsers see the value as opaque bytes and
either skip it or render it through the unknown-extension envelope
(§4.11).

### 13.2 Hard evolution — reserved codes 14, 15

Reserved codes 14 and 15 are kept for genuine wire-format changes
that v1 parsers cannot reasonably handle:

* Restructuring an existing type (e.g. changing how `decimal`'s
  varscale works).
* Introducing a new tag layout that changes the high-nibble /
  low-nibble split.
* Anything that makes existing v1 buffers parseable in two
  different ways.

A v1 parser encountering tag `0xE0` or `0xF0` **must reject** —
soft skip is not safe because the parser may misinterpret the
value's size or surrounding structure. The fast-path predicate is
`(tag >> 4) >= 14`, a single comparison.

### 13.3 Discoverability

The pjson value format itself does not carry a version byte. Major
version transitions (v1 → v2) are detectable through application-
layer means:

* Container file headers (e.g. a magic string + version field at
  the head of a `.pjson` file).
* MIME types (`application/pjson; v=2`).
* RPC protocol versions (negotiated separately from the pjson
  payload).

These are out of scope for the value format itself — the same
buffer that round-trips today must round-trip across version
boundaries because pjson is a value format, not a document format.

---

## 14. Conformance Tests

A conforming implementation must round-trip the following corpus
byte-for-byte through encode → decode → encode:

* All primitive values: `null`, `true`, `false`, the inline integer
  forms (`uint_inline` 0..15, `nint_inline` −1..−15), full-magnitude
  integers covering each `byte_count` from 1 to 16 for both `uint`
  and `negint`, decimals with each varscale tier (1, 2, 3, 4 bytes),
  IEEE values at every supported width (binary16, binary32, binary64,
  binary128) including 0.0, 1.0, ±Inf, NaN (encoded only — JSON
  forbids), small / medium / large strings, raw byte blobs of varying
  sizes, empty arrays, empty objects.
* `numeric_string` round-trips: at minimum `"0"`, `"42"`,
  `"123456789012345678"` (snowflake-class), `"-1"`, and a decimal
  form like `"3.14"`. Each must wrap the appropriate inner numeric
  type (`uint_inline`, `uint`, `nint_inline`, `negint`, `decimal`)
  and re-emit JSON with surrounding quotes intact.
* `numeric_string` rejection: decoders **must** reject a wrapper
  whose inner tag's high nibble is not in {2..7} (e.g. wrapping a
  string, array, or object).
* Reserved-tag rejection: tag bytes whose high nibble is in {14, 15}
  must be rejected without partial decode.
* Extension framework round-trip (§4.11): for at least three sub-type
  ids drawn from {0..15}, encode an extension value with a 0-byte,
  16-byte, and 1024-byte payload; verify byte-exact round-trip
  through encode → decode → re-encode without registering a
  sub-type handler. Verify the decoder exposes both `subtype` and
  `bytes` to the caller.
* Extension within an object: an object containing a known field
  ("a" → `uint_inline 1`) and an unknown extension field
  ("b" → `extension(subtype=7, payload=0x...)`) must round-trip
  byte-exact, and key-lookup of "a" must succeed without the
  extension's sub-type being known.
* `bytes` encoding hint: round-trip a 32-byte payload at each of the
  four defined hints (base64, hex, base58, base64url); JSON emit
  must produce the corresponding textual encoding. Reject `bytes`
  with low-nibble values 4..15.
* Random nested structures up to depth 8 with mixed types.
* Object key collision on the hash byte (multiple fields share the
  same hash byte; lookup must return the right one for each).
* Long-key escape: object with a key of 254 bytes (no escape) and a
  key of 255 bytes (escape).
* Typed homogeneous arrays for each element code (i8, i16, i32, i64,
  u8, u16, u32, u64, f32, f64), including empty (N=0) and non-empty
  forms.
* JSON emitter options (§7.5): for each of `Never`, `LargeOnly`, and
  `All`, encode an object containing both a small bare integer and a
  large bare integer (above `Number.MAX_SAFE_INTEGER`); verify the
  emitted JSON matches the documented quoting policy. Verify
  `numeric_string` values stay quoted regardless of mode.

A reference test corpus lives at `cpp/tests/pjson_tests.cpp`
(with parallel Rust coverage in `#[cfg(test)]` modules across
`rust/psio/src/pjson*.rs`, including
`rust/psio/src/pjson_cross_validation_tests.rs`).

---

## 15. Canonical Encoding

**Canonical means one encoding per value of a given type.** A typed encoder
is deterministic and writes what its type says, with no look at the data;
what it writes is what `validate` accepts for that type. So two values of
one type are equal exactly when their bytes are — for hashing, signatures,
deduplication and comparison by `memcmp`.

A document **without** types (JSON text that is not a type, an array of a
dynamic value) has no declared widths. Its compact forms are chosen **from
the data**, by the canonical pass, which the caller asks for (§12.1). The
result is canonical too, and is the one encoding of that document.

Byte equality therefore holds within a type, and within untyped documents,
not across the two: `vector<u32>{1,2,3}` is three 32-bit elements, and the
JSON text `[1,2,3]` is three 8-bit ones. Both read back as 1, 2, 3.

The one writer of non-canonical frames is the lazy JSON transcode (§12.1),
read under its own name.

### 15.1 Typed values

| Type | Encoding | Cost |
|---|---|---|
| null, bool | one byte | |
| integer of any width | `uint_inline` (0..15), `nint_inline` (−15..−1), else `uint` / `negint` with the fewest bytes. A `u16` 5 and a `u64` 5 are both `25` | one look at the value |
| `f32` | `ieee_float` binary32: its bits | none |
| `f64` | `ieee_float` binary64: its bits | none |
| string | `raw_text` (flag 0): the string's bytes (§15.3) | one copy |
| bytes | tag `A0` | one copy |
| list of an integer or float type | typed array (§5.1.1) of the **declared** element code, in one copy: a `vector<u32>` is `u32` elements whatever they hold | one copy, no scan |
| list of records | row array (§5.2.1), smallest `slot_w` and `recoff_w` | |
| any other list | generic array | |
| an empty list of anything | the generic empty array `B0 00 00 00` | |
| record | object, members in declaration order, smallest slot width | |
| absent optional | `null`, with its name present | |

A float is stored as the float it is. There is no conversion through
decimal and a double is never narrowed. As a scalar, a NaN is the quiet NaN
of its width (§15.2.1); a list is copied whole, bit for bit.

The reader's type gives the width back: an integer member reads any number
that is an integer and fits; a float member reads any number; a list reads a
typed array of any element code, and the generic empty array.

### 15.2 Values without a type

These rules are applied by the canonical pass (§12.1) and by the encoders of
dynamic values, to what carries no type.

**A number** is a decimal value — an integer or `mantissa × 10^scale` — or
−0:

| Number | Encoding |
|---|---|
| an integer of magnitude below 2^128 | the integer forms with the fewest bytes |
| any other finite number | the smaller of `decimal` with a mantissa that is not a multiple of 10, and binary64 **if binary64 carries it**; a tie goes to the float |
| −0 | binary64 |

binary64 *carries* a number when the double nearest it has that number as
its shortest digits (the fewest significant digits that read back to the
double, times a power of ten). So `0.1` is the decimal `70 02 01` (3 bytes),
`0.3333333333333333` is binary64 (9 bytes; the decimal would be 10), and
`1e400` or a 36-digit fraction, which no double is, stays decimal. `100.00`
and `1e2` are the integer `40 64`.

A float frame met on this path — when a frame is canonicalized as an untyped
document — is the shortest decimal that reads back to it **at its own
width**: a binary32 holding 0.1 is the number 0.1.

**An array**, in this order:

1. empty: the generic empty array;
2. every element an integer of at most 64 bits: a typed array of the
   **narrowest** code that holds every element — `u8`, `u16`, `u32`, `u64`
   if none is negative, else `i8`, `i16`, `i32`, `i64`;
3. every element a number binary64 carries, and the typed array not larger
   than the generic one would be: typed `f64`;
4. every element a single object with the same member names in the same
   order — at least one name, each under 255 bytes: a row array, with the
   smallest widths. One element is enough;
5. otherwise generic, each element in canonical form.

So untyped `[1, 2, 3]` is `B5 01 02 03 03 00`; `[0.1, 0.2]` is a generic
array of two decimals (12 bytes; typed `f64` would be 19); three doubles
with 16 digits each are typed `f64`.

The canonical pass never writes binary32 or binary16: a number without a
type has no reason to be one.

#### 15.2.1 NaN and infinity

A scalar float NaN is written as the quiet NaN of its width (`0x7FC00000`,
`0x7FF8000000000000`; binary16 `0x7E00`), and the validator refuses any
other. Elements of a typed array are the list's bits as they are. A NaN or
an infinity has no JSON text (§7.3).

### 15.3 Strings, names and bytes

* A string is `raw_text` (flag 0) and valid UTF-8. Text that is not UTF-8
  has no canonical form.
* A member name is raw UTF-8 text (§4.9).
* Bytes are tag `A0`; the low nibble is 0.

**Who checks.** The two writes of PSIO apply (annotations 7.2, "Reading
and writing: the two modes"):

* The ordinary write is the **fast write**: the value is the writer's own
  and is not held to anything. A string and a member name are copied, not
  checked. It always gives a well-formed frame; if the text was not UTF-8,
  it is a frame the validator refuses. That is the caller's
  responsibility, as with pssz.
* The **validated write** (`to_pjson_checked` / `encode_pjson_checked`,
  `pjson::encode_checked`; Rust `try_to_pjson`, `pjson::try_encode`; JS
  `pjsonEncodeChecked`) refuses exactly when the validating read of the
  fast-written bytes would.
* The **validating read** (`validate`, `decode`, the typed `from_pjson`)
  checks UTF-8: outside bytes are not one's own data. So do the JSON
  transcodes, which read outside text: the JSON grammar, UTF-8, and that
  every escape names text.

### 15.4 Objects and widths

* An object is generic (§5.2); its members are in the order given and a
  repeated name is kept. pjson does not sort names: order is part of the
  value.
* The slot width of a generic array or object, and the `slot_w` and
  `recoff_w` of a row array, are the smallest that fit.
* Slot offsets ascend and cover the value data with no gaps; hash bytes are
  the low byte of XXH3-64 of the name before its last dot (§5.3).

### 15.5 What the validator accepts

`validate` (and so `decode`, and the typed validating read) accepts a frame
exactly when it is well-formed (§9) and every construct in it is the one
encoding of its value **in the type it is written in**:

| Construct | Accepted |
|---|---|
| integer | the fewest bytes for its value |
| decimal | mantissa not a multiple of 10; not an integer below 2^128 |
| float | binary16, binary32 or binary64, any value; bit 3 clear; a NaN the quiet one |
| string | `raw_text`, valid UTF-8 |
| typed array | **any element code**, at least one element. A `u32` array holding small values is the encoding of a list of `u32`, so every typed encoder's output validates; `f32` and `f64` elements are both accepted |
| generic array | not empty unless it is `B0 00 00 00`; not one the rules of §15.2 turn into a typed or a row array; smallest slot width |
| row array | at least one record; smallest `slot_w` and `recoff_w` |
| object | smallest slot width; names UTF-8 |

There is one accepted encoding per type: a `u32` list cannot also be
written with padding, wider slots or a longer count. What is refused is the
alternative encodings of one value — an integer in more bytes than it
needs, a decimal with a trailing zero, a string in `escape_form`, a generic
array of integers, an empty typed array, the notation hint. `psio::pjson`
refuses them; `psio::pjson_lazy` accepts any well-formed frame.

"The one encoding" also fixes the layout, which the table leaves unsaid: the
elements of an array, the entries of an object, and the records, fields and
names of a row array are contiguous from offset 0 in the order of their
tables; a decimal's mantissa and scale, a long key's length (§5.4) and a row
array's name count take the fewest bytes; an empty array or object holds no
bytes that nothing addresses.

**The check need not write.** The definition is "writing the frame again in
its canonical form gives the same bytes", and a validator may decide that
without the encoder: every row above, and the layout, is a property of the
bytes. The rule of §15.2 for a generic array of numbers is the one that
needs arithmetic — whether binary64 carries a decimal asks for the float
nearest it and that float's shortest digits — and that takes an integer of
about 1200 bits, no table. Rust's `psio::pjson::validate` is such a check
(`psio::pjson_check`: one pass in place, no allocation, no encoder, no
formatting; in a wasm32 build about a hundred bytes of stack per level of
nesting and a kilobyte while a float is converted); the
re-encoding (`validate_by_reencoding`) is kept as the definition it is
tested against, and `canonicalize` is for a caller that wants the canonical
bytes.

The untyped view and the JSON emitter read any well-formed frame. A typed
view's access by member index needs the canonical shape of its type and
looks members up by name otherwise.

### 15.6 Floats as JSON text, and across widths

A float is written to JSON as the shortest digits that read back to it **at
its stored width**: a binary32 holding 0.1 prints `0.1`, a binary64 prints
its own shortest digits. A binary32 read as an `f64` is the float widened —
a plain cast. So an `f32` written to JSON text and read back as an `f64` is
the double nearest that text, not the float widened; the two differ, and
that is inherent in printing a float by its own digits.

### 15.7 Reaching the canonical form

| Encoder | How |
|---|---|
| typed (a reflected type) | written as its type says (§15.1), with no pass over the data |
| dynamic value (`pjson_value`, `Value`, a JS value) | each number in the type its variant names; an array, which has no element type, by §15.2. A JS `number` is a JSON number (§15.2) |
| JSON text of a known type | read as the type, written by the typed encoder |
| JSON text that is not a type | the canonical transcode (§12.1): §15.2 throughout |
| any well-formed frame, as an untyped document | `canonicalize` |

### 15.8 Conformance

`conformance/cpp-golden.json` carries, for C++, Rust and JS:

* `pjson`, `pjson_extra`: dynamic values and their canonical bytes;
* `pjson_typed`: typed records — lists at their declared width, floats as
  their bits, empty lists — and their bytes;
* `pjson_f64`, `pjson_list_i64`, `pjson_list_f64`: numbers and lists
  **without** a type and the form their values give them;
* `pjson_to_json`: well-formed frames, each with its JSON text, whether it
  is canonical (`canonical`), and what the canonical pass gives for it as
  an untyped document (`canonical_hex`);
* `pjson_invalid`: bytes that are not a frame.

`tools/check-pjson-validation.py` runs the three implementations over
mutations of those frames and random bytes and requires the same verdict
from both validators and the same bytes from the canonical pass.

## 16. Type-level caps

pjson honors two type-level annotations declared in `psio/annotate.hpp`
and emitted via `PSIO_REFLECT(...)`:

* `maxFields(N)` — caps the number of declared fields on a reflected
  record (`max_fields_spec`); N is at most 255 and a record with more
  than N fields does not compile (`pssz-spec.md` §16). Surfaced through
  `psio::max_fields_v<T>`; `psio::effective_max_fields_v<T>` is that cap
  when declared and the current field count otherwise.
* `maxDynamicData(N)` — caps the total encoded payload size in bytes
  (`max_dynamic_data_spec`). Surfaced through
  `psio::max_dynamic_data_v<T>`. `psio::effective_max_dynamic_v<T>` is
  that cap when the type declares one — an explicit cap always rules
  (`pssz-spec.md` §3.1) — and otherwise the bound `inferred_bound<T>`
  infers from the per-field `length_bound`s.

### 7.1 Encoder behavior

`psio::to_pjson(t, out)` and `psio::from_struct(t)` compute the encoded
total before allocation. If `psio::max_dynamic_data_v<T>` is present
and the total exceeds the cap, the encoder throws
`psio::codec_exception` carrying `format_name = "pjson"`. Silent
widening would defeat predictable wire size; honest failure is the
contract.

### 7.2 Decoder / view behavior

* `psio::view<T, pjson_format>::from_pjson(raw)` takes the input span
  unchecked; downstream call sites that accept untrusted pjson should
  use `view<T, pjson_format>::from_pjson_checked(raw)`, which calls
  `enforce_max_dynamic_cap<T>(raw.size(), "pjson")` before constructing
  the typed view. Oversized buffers are rejected up front rather than
  pulling field accessors over partially-validated bytes.

### 7.3 Width selection

Slot-table and offset widths in §5.1.1, §5.2, §5.2.1.1, and §5.6 are
selected at runtime from the actual encoded body size. The cap acts as
a ceiling, not a forced narrower-width selector — the encoder still
picks the smallest width that addresses the actual content. The cap's
job is to bound that content; the width selector's job is to address
it efficiently within that bound.

### 7.4 Schema-form surfacing

When a Schema IR is produced from C++ reflection (via
`psio::schema_builder`), the caps surface as `Attribute{name="maxFields",
value="N"}` and `Attribute{name="maxDynamicData", value="N"}` on the
record's `Object` / `Struct` IR node, alongside the existing
`definitionWillNotChange` attribute. Downstream emitters render these
per their target IDL conventions: WIT → `@maxFields(N)` native
attribute; capnp / protobuf / fbs → preceding-line comments
(`# @maxFields(N)` / `// @maxFields(N)`).

End of spec.
## Appendix A. Glossary

| term | meaning |
|---|---|
| **value_data** | the contiguous bytes between the container's tag byte and its tail index, holding all child values (and inline keys, for objects). |
| **slot** | a packed `u32` per child holding `{ offset (24 bits), key_size (8 bits) }`. The high byte is the key length for objects, unused (must be 0) for arrays. |
| **slot table** | the array of N slots at the tail of a generic container. Per-slot stride = `slot_w` for arrays, `slot_w + 1` for objects (offset + key_size). slot_w is encoded in the width byte at byte 1 of the container. |
| **width byte** | byte 1 of every generic-array (`0xB0`) and generic-object (`0xC0`) container. Low 2 bits encode `slot_w_code` (0=u8 .. 3=u32); high 6 bits reserved. Picked per container from value_data size; recursive. |
| **hash table** | the array of N hash bytes (objects only), located immediately before the slot table. |
| **count** | the `u16 LE` at the last 2 bytes of every container, giving N. |
| **canonical layout** | for an object, `hash[i] == key_hash8(field_i_name)` in declaration order matches a producer's expected order, enabling byte-equal fast-path validation against a precomputed hash array. |
| **suffix stripping** | the hash function ignores any trailing `.<suffix>` on the key, supporting presentation-tag conventions. |

## Appendix B. Worked Example

Compact JSON `{"a":1,"b":"two"}` (17 bytes) encodes as **20 bytes** of pjson:

```
0xC0                       tag: object
                           ── value_data (10 bytes) ──
0x61                       'a' (key for entry 0; key_size in slot)
0x21                       uint_inline 1 (entry 0 value)
0x62                       'b' (key for entry 1)
0x90                       string tag (entry 1 value tag)
0x74 0x77 0x6F             't', 'w', 'o' (string content)
                           ── hash[2] (2 bytes) ──
0xH1                       low byte of XXH3_64("a")
0xH2                       low byte of XXH3_64("b")
                           ── slot[2] (8 bytes) ──
0x00 0x00 0x00 0x01        slot[0]: offset=0, key_size=1
0x02 0x00 0x00 0x01        slot[1]: offset=2, key_size=1
                           ── count (2 bytes) ──
0x02 0x00                  N = 2
```

Reading this back from an arbitrary `(ptr, size = 20)`:

```
N      = read_u16_le(ptr + 18) = 2
slot_table = ptr + 18 − 8 = ptr + 10
hash_table = ptr + 10 − 2 = ptr + 8
value_data_start = ptr + 1
value_data_size  = 8 − 1 = 7
```

Field `"a"`:
* hash[0] at `ptr[8]`, slot[0] at `ptr[10..14]` → offset 0, key_size 1.
* entry at `ptr+1`, key bytes `ptr[1..2)` = `'a'`.
* value at `ptr+2`, size = (slot[1].offset − slot[0].offset) − 1 = 1 byte.
* `parse_value(ptr+2, 1)` → tag `0x21` → uint_inline = 1.

Field `"b"`:
* hash[1] at `ptr[9]`, slot[1] at `ptr[14..18]` → offset 2, key_size 1.
* entry at `ptr+3`, key bytes `ptr[3..4)` = `'b'`.
* value at `ptr+4`, size = value_data_size − slot[1].offset − 1 = 4 bytes.
* `parse_value(ptr+4, 4)` → tag `0x90` → string with content `"two"`.

---

## Appendix C. Reference shapes used in §1 numbers

The "view_one ns" latency table in §1 references five reflected
record shapes drawn from the pjson benchmark suite. They are
reproduced here in schema notation so this document is self-
contained. The C++ definitions used to generate the perf snapshot
live at `cpp/benchmarks/shapes.hpp`.

### Point — 8 B fixed, DWNC

```
record Point {
    x : i32
    y : i32
} dwnc
```

Two signed 32-bit integers. DWNC ("definition will not change"),
so encoders skip the extensibility header and the canonical-typed
view's memcmp template covers the entire payload.

### NameRecord — 16 B fixed, DWNC

```
record NameRecord {
    account : u64
    limit   : u64
} dwnc
```

Two unsigned 64-bit integers. Same DWNC fast path as Point.

### FlatRecord — variable, extensible

```
record FlatRecord {
    id     : u32
    label  : String
    values : Vector(u16)
}
```

Mixed fixed + variable: a numeric ID, a UTF-8 label, and a
homogeneous `u16` array. Carries the extensibility header.

### Record — variable, extensible, with optional

```
record Record {
    id     : u32
    label  : String
    values : Vector(u16)
    score  : Optional(u32)
}
```

`FlatRecord` plus an optional trailing field. Exercises
trailing-default pruning and the `Optional` encoding.

### Validator — packed, DWNC

```
record Validator {
    pubkey_lo          : u64
    pubkey_hi          : u64
    withdrawal_lo      : u64
    withdrawal_hi      : u64
    effective_balance  : u64
    slashed            : bool
    activation_epoch   : u64
    exit_epoch         : u64
    withdrawable_epoch : u64
} dwnc, packed
```

The canonical Ethereum beacon-state Validator entry — eight `u64`
fields plus a `bool`. The reflected layout is **packed**: total
in-memory bytes equal the sum of field sizes (no platform
alignment padding), so a memcpy of the live struct produces the
canonical wire bytes byte-for-byte. This matches the layout used
by pssz / ssz / bin DWNC memcpy fast paths and lets the
canonical-typed view validate via a single memcmp against a
precomputed schema-hash template.

The 169-byte pjson size in §1 reflects the wire form for a
populated Validator (object header, per-field key bytes, value
encodings at the encoder's smallest-`bc` choice for each field,
hash table, slot table, count). A field-by-field byte budget is
out of scope for this appendix; the live bench corpus computes
the exact byte count for each populated instance.
