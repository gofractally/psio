# A wasm client with one prepared query

What a client plugin links when its query is prepared at build time
(`pql_query!`, docs/pql.md section 6): the query as a constant, a struct of
variables that packs a request, structs that decode the answer. No GraphQL
parser, no compiler, no schema.

```sh
cargo build --release --target wasm32-unknown-unknown                              # prepared at build time
cargo build --release --target wasm32-unknown-unknown --features runtime-compile   # compiles the text when it runs
```

Measured (rustc stable, `opt-level = "z"`, LTO, `panic = "abort"`, stripped):

| | `.wasm` | after `wasm-opt -Oz` | gzip -9 |
|---|---:|---:|---:|
| prepared at build time | 31 797 | 27 809 | 12 779 |
| compiling at run time (`runtime-compile`) | 298 920 | 268 423 | 118 063 |

The prepared module holds none of the parser's or the compiler's messages
(`strings` finds no "Unknown directive", "Cannot query field", …); what is
left is the allocator, the PSSZ decoder of the answer's types and the
encoder of three values.

`src/lib.rs` exports `request(user, first)` (the request bytes, into a
buffer) and `total(len)` (reads the answer in the buffer). The schema file
is `../../tests/holdings-schema.bin`, which the test
`tests/holdings_schema.rs` keeps equal to what the service publishes.
