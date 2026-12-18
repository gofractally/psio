# Method numbers, version 2

A method number is an unsigned 64-bit value. It identifies an action, event or reflected method in its own lookup scope. It occupies eight bytes, little-endian in PSSZ and big-endian when encoded as an integer key. In JavaScript keep it as a bigint. The identifier coder in `name.hpp` and any account codec are separate.

## Text

Valid identifiers contain 1 through 256 ASCII letters, digits or underscores. Convert A–Z to a–z. Retain every digit and underscore. For example, `closeP2P` reads back as `closep2p`, and `buy_disk` remains distinct from `buyqdisk`. The empty string and ID zero represent a missing method. The low-level conversion functions return zero for malformed input. Reject zero when a method is required.

Bit 63 is clear for direct codes. For overflow, set it on the result of SeaHash of the **whole lowercase ASCII identifier**. Initialize lanes to 0x16f11fe89b0d677c, 0xb480a793d8e6c86c, 0x6fe2e5aaf078ebc9 and 0x14f994a4c5259381. For each successive little-endian 8-byte word, zero-extend the last partial word, XOR into the next lane in rotation and mix that lane. To mix, multiply by 0x6eed0e9da4d94a4f, XOR the product with `(product >> 32) >> (product >> 60)`, and multiply by the same constant. All arithmetic wraps modulo 2^64. Mix the XOR of all four final lanes and the input length in bytes.

Every nonzero ID has exactly one text, and that text reads back as the ID.

* Zero has the empty text.
* An ID that is the direct code of an identifier has that identifier, in lowercase, as its text. Such an ID *has a name*.
* Every other ID prints as `#` and 13 digits of the lowercase RFC 4648 base32 alphabet `abcdefghijklmnopqrstuvwxyz234567`, 14 characters in all. The digits are the whole ID, most significant first. The first digit is the top 4 bits, so it is one of `a` through `p`. Each of the other 12 is the next 5 bits. This covers every ID with bit 63 set, which includes every hash, and every ID with bit 63 clear that is not the complete canonical code of an identifier.

Reading text is the inverse. Text starting with `#` must be exactly `#` and those 13 digits. It gives the ID the digits spell, unless that ID is zero (`#aaaaaaaaaaaaa`) or has a name; then it gives zero, because the name is that ID's only text. Upper-case letters, a first digit after `p`, a different length and any other character give zero. So `number(text(n)) == n` for every unsigned 64-bit `n`, and no two texts give the same nonzero ID except identifiers that differ only in ASCII case.

A schema can provide the original name of a hash. Hashes are identifiers with a finite range. Reject duplicate IDs within a dispatch scope, including names identical after case folding.

Version 1 wrote `#` and 16 lowercase hex digits, gave the empty text to an ID with bit 63 clear that has no name, and accepted `#` text only with bit 63 set. The hex form is no longer read: it gives zero. The ID of every identifier is the same in both versions.

| Input | ID | Text without a schema |
| --- | --- | --- |
| `Transfer` | `0x77e0000000000000` | `transfer` |
| `getSymbolType` | `0x481ed021d9a00000` | `getsymboltype` |
| `someVeryLongMethodNameThatHashes` | `0xd1a24054a986cd32` | `#ndisaksuyntjs` |
| `#ndisaksuyntjs` | `0xd1a24054a986cd32` | `#ndisaksuyntjs` |
| `#aaaaaaaaaaaab` | `0x0000000000000001` | `#aaaaaaaaaaaab` |
| `#p777777777777` | `0xffffffffffffffff` | `#p777777777777` |
| `#hpyaaaaaaaaaa` | 0, since `0x77e0000000000000` has the name `transfer` | |
| `#aaaaaaaaaaaaa` | 0 | |
| `#q777777777777` | 0, more than 64 bits | |
| `#d1a24054a986cd32` | 0, the hex form of version 1 | |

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
