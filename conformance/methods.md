# Method numbers, version 3

A method number is an unsigned 64-bit value. It identifies an action, event or reflected method in its own lookup scope. It occupies eight bytes, little-endian in PSSZ and big-endian when encoded as an integer key. In JavaScript keep it as a bigint. The identifier coder in `name.hpp` and any account codec are separate.

## Text

Valid identifiers contain 1 through 256 ASCII letters, digits or underscores. Convert A–Z to a–z. Retain every digit and underscore. For example, `closeP2P` reads back as `closep2p`, and `buy_disk` remains distinct from `buyqdisk`. The empty string and ID zero represent a missing method. The low-level conversion functions return zero for malformed input. Reject zero when a method is required.

Bit 63 is clear for direct codes. For overflow, set it on the result of XXH64, the 64-bit xxHash, with seed 0, of the **whole lowercase ASCII identifier**: the ID is bit 63 and the low 63 bits of the hash. This is not XXH32 or XXH3.

XXH64 is specified in [xxhash_spec.md](https://github.com/Cyan4973/xxHash/blob/dev/doc/xxhash_spec.md). All arithmetic wraps modulo 2^64, words are little-endian, and `rotl` rotates left. The primes are P1 = 0x9E3779B185EBCA87, P2 = 0xC2B2AE3D27D4EB4F, P3 = 0x165667B19E3779F9, P4 = 0x85EBCA77C2B2AE63 and P5 = 0x27D4EB2F165667C5. Let `round(a, w) = rotl(a + w * P2, 31) * P1`.

* An input of 32 bytes or more starts four accumulators at P1 + P2, P2, 0 and -P1. Each whole 32-byte stripe is four 8-byte words, and accumulator `i` becomes `round(accumulator i, word i)`. Then `h = rotl(v1, 1) + rotl(v2, 7) + rotl(v3, 12) + rotl(v4, 18)`, and for each accumulator in order `h = (h ^ round(0, v)) * P1 + P4`. A shorter input starts with `h = P5`.
* Add the input length in bytes to `h`.
* For each remaining whole 8-byte word `w`: `h = rotl(h ^ round(0, w), 27) * P1 + P4`. For a remaining 4-byte word `w`: `h = rotl(h ^ (w * P1), 23) * P2 + P3`. For each remaining byte `b`: `h = rotl(h ^ (b * P5), 11) * P1`.
* Finish with `h ^= h >> 33`, `h *= P2`, `h ^= h >> 29`, `h *= P3`, `h ^= h >> 32`.

Identifiers are 1 through 256 bytes, so both the path below 32 bytes and the striped path occur. Check values of XXH64 with seed 0: the empty input gives `0xef46db3751d8e999`, `a` gives `0xd24ec4f1a98c6e5b`, `abc` gives `0x44bc2cf5ad770999`, and the 32 bytes `abcdefghijklmnopqrstuvwxyzabcdef` give `0x4da6cbe536cf55c7`.

Every nonzero ID has exactly one text, and that text reads back as the ID.

* Zero has the empty text.
* An ID that is the direct code of an identifier has that identifier, in lowercase, as its text. Such an ID *has a name*.
* Every other ID prints as `#` and 13 digits of the lowercase RFC 4648 base32 alphabet `abcdefghijklmnopqrstuvwxyz234567`, 14 characters in all. The digits are the whole ID, most significant first. The first digit is the top 4 bits, so it is one of `a` through `p`. Each of the other 12 is the next 5 bits. This covers every ID with bit 63 set, which includes every hash, and every ID with bit 63 clear that is not the complete canonical code of an identifier.

Reading text is the inverse. Text starting with `#` must be exactly `#` and those 13 digits. It gives the ID the digits spell, unless that ID is zero (`#aaaaaaaaaaaaa`) or has a name; then it gives zero, because the name is that ID's only text. Upper-case letters, a first digit after `p`, a different length and any other character give zero. So `number(text(n)) == n` for every unsigned 64-bit `n`, and no two texts give the same nonzero ID except identifiers that differ only in ASCII case.

A schema can provide the original name of a hash. Hashes are identifiers with a finite range. Reject duplicate IDs within a dispatch scope, including names identical after case folding.

Version 1 wrote `#` and 16 lowercase hex digits, gave the empty text to an ID with bit 63 clear that has no name, and accepted `#` text only with bit 63 set. The hex form is no longer read: it gives zero. Versions 1 and 2 hashed an identifier that overflows with SeaHash; version 3 uses XXH64, so the ID of every such identifier changed. The direct code of every identifier is the same in all three versions.

| Input | ID | Text without a schema |
| --- | --- | --- |
| `Transfer` | `0x77e0000000000000` | `transfer` |
| `getSymbolType` | `0x481ed021d9a00000` | `getsymboltype` |
| `someVeryLongMethodNameThatHashes` | `0xaa2477df01860b76` | `#kujdx34aymc3w` |
| `#kujdx34aymc3w` | `0xaa2477df01860b76` | `#kujdx34aymc3w` |
| `#aaaaaaaaaaaab` | `0x0000000000000001` | `#aaaaaaaaaaaab` |
| `#p777777777777` | `0xffffffffffffffff` | `#p777777777777` |
| `#hpyaaaaaaaaaa` | 0, since `0x77e0000000000000` has the name `transfer` | |
| `#aaaaaaaaaaaaa` | 0 | |
| `#q777777777777` | 0, more than 64 bits | |
| `#aa2477df01860b76` | 0, sixteen hex digits are not read | |

## Statistical model

[method-model.json](method-model.json) contains all protocol data. Its fingerprint is SHA-256 of the UTF-8 JSON with sorted keys, no insignificant whitespace and no trailing newline. The runtimes consume the integer model directly.

* Symbol 0 ends the identifier. Symbols 1–37 are `abcdefghijklmnopqrstuvwxyz0123456789_` in that order. Symbol 38 selects a dictionary entry.
* At every position take the **longest** matching dictionary prefix of the remaining canonical input. This is independent of capitalization or word boundaries. Encode symbol 38 followed by a uniform zero-based index in the sorted dictionary. If nothing matches, encode one literal symbol.
* The initial context is 0. Every symbol selects the next row, including 38 after a dictionary match. A dictionary index never becomes a context.
* Each row has 39 positive frequencies. Frequency `i` is 1 shifted left by exponent `i`. Pack adjacent four-bit exponents low nibble first, zero the unused nibble, and append the 16-bit little-endian sum. Each sum is at most 32,768.
* The 39 rows occupy 858 bytes. The 340 words use 2,527 ASCII bytes plus 341 two-byte offsets. This totals 4,067 bytes before the C++ string terminator. Language-specific object overhead varies.

## Arithmetic code

Start with inclusive bounds `L = 0, H = 2^32 - 1`. For the next interval with cumulative frequencies `a` and `b` and total `T`, let `W = H - L + 1`. Update both bounds from their old values using exact integer intermediates.

```
H' = L + floor(W * b / T) - 1
L' = L + floor(W * a / T)
```

For a dictionary index i use a = i, b = i + 1 and T equal to the word count. Renormalize after **each** interval, including escape, index and end. While the bounds lie in the bottom half, output 0. In the upper half output 1 and subtract half from both bounds. Otherwise, if both bounds lie in the middle half, defer one bit and subtract one quarter from both. Otherwise stop. After each successful step double both bounds and add 1 to the upper bound. Every output bit is followed immediately by the complement repeated once per deferred bit, clearing the deferred count.

After the end symbol defer one more bit and output 0 if L is below one quarter, otherwise 1. Each renormalization costs one bit including deferred bits. Finalization costs two. A 62nd renormalization requires fallback. Right-pad a complete code with zeros to 63 bits and place its first bit at bit 62.

Decode with the first 32 bits as the code register, reading trailing zeros as needed. Select the interval containing `floor(((code - L + 1) * T - 1) / W)`. Subtract and shift the register along with the bounds, shifting in the next bit. Stop on symbol 0. An ID has a name only if this yields 1 through 256 characters whose complete canonical encoding is the ID. Overlong output, empty output and any decoded text that encodes to a different ID mean the ID has no name, and its text is the `#` form. This last check rejects alternative tokenizations, unfinished codes and noncanonical padding. An ID with bit 63 set never has a name.

## Updating a development network

Changing the model or the rules changes dispatch IDs, signatures and serialized fixtures. Coordinate the PSIO revision, its clients, boot packages and node. Rebuild all services and start a fresh development chain or migrate existing data before switching. No per-action format byte is present.

Regenerate the runtime files with `python3 tools/method_model.py` and verify them with `--check`. Rebuild the C++ `psio_name_conformance_emit` target and run it with `conformance/name-vectors.json` as its output. Review the complete ID changes before accepting regenerated fixtures. Run the [four-language check](README.md#name-coders) and the SDK tests. The Psibase repository contains the corpus, evaluation and retraining policy in `tools/methods/`.
