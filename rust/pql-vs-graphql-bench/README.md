# pql against GraphQL text

One query service (`src/lib.rs`), the same rows and the same four queries,
answered three ways:

| | request | answer | engine |
|---|---|---|---|
| **pql** | pql request | PSSZ | `psio::graphql::service::answer` |
| **psio text** | GraphQL text | JSON | `psio::graphql::run`: the text is compiled to pql *in the service*, executed by the pql executor, and the PSSZ answer written as JSON |
| **async-graphql** | GraphQL text | JSON | async-graphql 7.0.17 (no default features) + `serde_json`: the text engine psibase's Rust query services are written for |

The rows (`Data`) and the resolvers' logic (its methods) are written once;
each engine has a query root that calls them. The record types derive both
`psio::GraphqlObject` and `async_graphql::SimpleObject`. A row has 20
fields; the service holds 1000 rows and 100 groups of 10 members, in
memory.

| case | query |
|---|---|
| object | `{ row(id: 7) { id name balance } }` — 3 of 20 fields |
| list100 | `{ rows(first: 100) { id name balance } }` — 3 of 20 fields |
| connection100 | `{ page(first: 100, after: "199") { edges { node { id name balance } cursor } pageInfo { hasNextPage endCursor } } }` |
| nested100x10 | `{ groups(first: 100) { id members { id score } } }` |

**Plan caches.** Neither text path has one. `psio::graphql::run` parses and
compiles the text for every request; async-graphql parses and validates for
every request. (`psio::graphql::Client::preparing` keeps prepared queries,
but that is the *client* of a pql service.) The row "compiled query kept"
below is what such a cache would leave of the psio text path: it is
measured by keeping the `Query` in the benchmark, not by anything the
library does. A psibase service also keeps nothing between requests, so the
rows "schema built per request" add building the engine's schema to each
request; "schema kept" leaves it out.

## Checks: the same data both ways

Run in every process before anything is timed (111 checks, all `ok` in all
9 runs: 3 native, 3 psitest, 3 wasmtime). Per case:

* async-graphql's JSON and psio's text JSON, parsed, equal the answer built
  directly from the service's rows;
* psio's text JSON equals async-graphql's JSON byte for byte;
* the pql answer is data with no field errors, and rendered to JSON
  (`Query::response_json`) equals async-graphql's JSON byte for byte;
* the answer to the prepared request (parameter values) equals the answer
  to the request with the values in the query, byte for byte;
* the pql answer decoded into the `pql_query!` structs, field by field,
  equals the service's rows;
* the typed request (`Variables::request`) equals the schema-driven
  prepared request, byte for byte;
* async-graphql given the query with variables answers the same JSON;

and once: `schema.bin`, which the typed clients are compiled against, is
the schema the service publishes.

## Results

Measured 2026-12-06 on a Mac17,6 (Apple M5 Max, 18 cores, 128 GB), macOS
26.3.1, rustc 1.100.0, on `fe1b43a` plus this directory. **The machine was
loaded throughout** (1-minute load average 26 at the start of the timing
runs, 13 to 26 during them; 22 during the size builds): treat differences
under about 15% as noise.

### Service time per request

ns per request. Each cell is `min / median`: the minimum over three runs of
each run's fastest batch, and the median over three runs of each run's
median batch (15 batches of about 20 ms per run; the clock is
`std::time::Instant` around each batch, inside the module for wasm: the
WASI monotonic clock). The slowest batch seen is in `summarize.py`'s
output; within a run it was at most 1.6× the run's median natively, 3.2× under psitest and 5.5× under the wasmtime CLI.

* **native**: aarch64-apple-darwin.
* **psizam**: the wasm32-wasip1 module under psibase's `psitest` 0.29.0,
  which runs it on psizam's wasmtime backend (wasmtime 51.0.0 fork,
  Cranelift-compiled, the compiled module cached), the engine the node runs
  services on. A test module is not run under a service's limits: no stack
  metering, no CPU or memory limit.
* **wasmtime**: the same module under the wasmtime CLI 43.0.0 (Cranelift,
  compiled when the process starts), as a cross-check.

| case | path | native | psizam | wasmtime |
|---|---|---:|---:|---:|
| object | async-graphql, schema kept | 4 325 / 4 754 | 6 845 / 7 734 | 7 757 / 9 104 |
| | async-graphql, schema built per request | 27 403 / 31 171 | 35 047 / 46 225 | 40 729 / 45 812 |
| | psio text, schema kept | 3 223 / 3 594 | 4 779 / 5 649 | 6 208 / 6 792 |
| | psio text, schema built per request | 7 526 / 8 671 | 11 616 / 12 956 | 12 864 / 14 102 |
| | psio text, compiled query kept (no such cache) | 2 310 / 2 480 | 3 450 / 4 030 | 4 517 / 5 157 |
| | **pql**, values in the query | 131 / 150 | 234 / 268 | 327 / 373 |
| | **pql**, prepared, parameter values | 139 / 150 | 244 / 282 | 430 / 475 |
| list100 | async-graphql, schema kept | 43 007 / 49 995 | 63 725 / 74 104 | 96 858 / 111 866 |
| | async-graphql, schema built per request | 71 055 / 76 827 | 87 778 / 107 616 | 125 866 / 160 126 |
| | psio text, schema kept | 14 503 / 16 496 | 25 121 / 28 558 | 43 428 / 49 957 |
| | psio text, schema built per request | 20 118 / 21 592 | 32 681 / 37 958 | 49 819 / 53 897 |
| | psio text, compiled query kept (no such cache) | 13 935 / 15 088 | 24 553 / 27 340 | 42 281 / 44 249 |
| | **pql**, values in the query | 3 174 / 3 519 | 5 670 / 6 949 | 11 027 / 12 421 |
| | **pql**, prepared, parameter values | 3 097 / 3 438 | 5 968 / 6 948 | 11 100 / 12 518 |
| connection100 | async-graphql, schema kept | 79 966 / 88 220 | 106 343 / 127 174 | 155 888 / 173 110 |
| | async-graphql, schema built per request | 107 374 / 118 252 | 135 702 / 186 682 | 187 775 / 214 373 |
| | psio text, schema kept | 29 856 / 33 148 | 46 352 / 60 764 | 76 254 / 84 345 |
| | psio text, schema built per request | 33 820 / 38 570 | 54 959 / 64 735 | 82 339 / 97 134 |
| | psio text, compiled query kept (no such cache) | 27 305 / 29 479 | 45 039 / 50 473 | 71 454 / 74 635 |
| | **pql**, values in the query | 7 820 / 8 431 | 13 331 / 14 804 | 23 016 / 25 468 |
| | **pql**, prepared, parameter values | 7 910 / 8 488 | 12 973 / 16 762 | 22 287 / 25 128 |
| nested100x10 | async-graphql, schema kept | 289 804 / 326 398 | 404 728 / 463 634 | 709 006 / 842 580 |
| | async-graphql, schema built per request | 321 509 / 355 833 | 415 252 / 481 966 | 752 750 / 859 482 |
| | psio text, schema kept | 72 252 / 78 247 | 155 037 / 182 812 | 396 889 / 472 311 |
| | psio text, schema built per request | 74 934 / 85 792 | 163 073 / 184 999 | 407 773 / 450 438 |
| | psio text, compiled query kept (no such cache) | 69 817 / 75 461 | 157 738 / 180 555 | 390 967 / 427 984 |
| | **pql**, values in the query | 13 442 / 14 652 | 23 619 / 28 158 | 66 901 / 73 879 |
| | **pql**, prepared, parameter values | 13 427 / 14 676 | 24 695 / 29 727 | 60 127 / 70 248 |

Building the schema alone (once per request in a service that keeps
nothing): psio `schema_of` 4 469 / 4 885 native, 5 881 / 7 186 psizam,
5 947 / 6 840 wasmtime; async-graphql `Schema::build(..).finish()`
22 776 / 26 042 native, 27 327 / 35 227 psizam, 32 167 / 35 224 wasmtime.
A pql service builds no schema to answer.

### Request and answer sizes

Bytes; the same in every run.

| | object | list100 | connection100 | nested100x10 |
|---|---:|---:|---:|---:|
| request: GraphQL text, values in it | 34 | 40 | 115 | 50 |
| request: the same as `{"query":"…"}` | 46 | 52 | 129 | 62 |
| request: `{"query":"…","variables":{…}}`, the query with variables | 86 | 101 | 206 | 111 |
| request: pql, values in the query | 28 | 28 | 55 | 32 |
| request: pql prepared, with its parameter values | 40 | 40 | 71 | 44 |
| … of which constant (signature + prepared query) | 32 | 32 | 56 | 36 |
| … of which the values | 8 | 8 | 15 | 8 |
| answer: GraphQL JSON | 64 | 5 086 | 7 879 | 25 216 |
| answer: pql (code, length, PSSZ data, field errors) | 45 | 3 790 | 5 538 | 14 613 |
| … of which PSSZ data | 40 | 3 785 | 5 533 | 14 608 |

The texts are the single-line texts of the table at the top, as written
there. Nothing is compressed. The published schema (`schema.bin`), which a
pql client needs once, is 3 399 bytes.

### Service code size

The service as a `cdylib` for wasm32-unknown-unknown (`./sizes.sh`):
exports `buffer`, and `pql` and/or `graphql`, which build the rows and
answer one request (the text paths build their schema in the call). Bytes.
`gzip -9 -n`; `wasm-opt -Oz` is Binaryen 133 with the features rustc
emits enabled (bulk-memory, sign-ext, mutable-globals,
nontrapping-float-to-int, multivalue, reference-types).

Profile `size`: `opt-level = "z"`, `lto = true`, `codegen-units = 1`,
`panic = "abort"`, `strip = true` (the flags of
`psio-pql-macros/examples/wasm-client`).

| built with | `.wasm` | gzip | `wasm-opt -Oz` | `-Oz`, gzip |
|---|---:|---:|---:|---:|
| no engine (allocator and `buffer` only) | 16 364 | 6 769 | 13 558 | 6 026 |
| pql only | 120 550 | 46 497 | 97 953 | 50 348 |
| GraphQL text only: async-graphql + serde_json | 881 962 | 225 342 | 716 339 | 238 061 |
| both: pql + async-graphql | 964 438 | 254 411 | 779 221 | 271 003 |
| both: pql + psio text (parser, compiler, JSON writer) | 445 656 | 165 317 | 379 573 | 170 904 |

Profile `release` (the timing profile): `opt-level = 3`, `lto = true`,
`codegen-units = 1`, `panic = "abort"`, not stripped.

| built with | `.wasm` | gzip | `wasm-opt -Oz` | `-Oz`, gzip |
|---|---:|---:|---:|---:|
| no engine | 20 489 | 7 928 | 13 469 | 6 094 |
| pql only | 128 420 | 52 133 | 98 877 | 50 231 |
| GraphQL text only: async-graphql + serde_json | 1 423 283 | 346 915 | 1 003 551 | 310 551 |
| both: pql + async-graphql | 1 508 029 | 383 109 | 1 072 026 | 345 002 |
| both: pql + psio text | 591 679 | 209 693 | 464 644 | 198 756 |

(The `-Oz` module gzips to more bytes than the raw one in the `size`
profile: measured, not a typo.)

**Not isolated: psio's text engine without the pql executor.**
`psio::graphql::run` *is* compile-to-pql, the pql executor, and the
PSSZ-to-JSON writer; there is no text path in Rust psio that does not
execute pql, so "psio text only" would be the "pql + psio text" row with
the `pql` export removed (the request envelope and nothing else). The
"GraphQL text only" row is async-graphql, which shares no code with pql.

### Client side, for context

ns per call, `min / median` as above.

| case | | native | psizam | wasmtime |
|---|---|---:|---:|---:|
| object | decode the PSSZ answer into typed structs (`pql_query!` `read`) | 39 / 42 | 55 / 62 | 73 / 88 |
| | render the PSSZ answer as GraphQL JSON (`Query::response_json`) | 1 999 / 2 231 | 3 050 / 3 629 | 4 230 / 4 857 |
| | parse the GraphQL JSON answer (`serde_json::Value`) | 227 / 249 | 428 / 465 | 508 / 582 |
| | make the typed prepared request (`Variables::request`) | 40 / 44 | 40 / 44 | 38 / 43 |
| | compile the text to a pql request (`Query::new` + `request`) | 861 / 957 | 1 283 / 1 456 | 1 717 / 1 900 |
| list100 | decode into typed structs | 2 781 / 3 206 | 4 040 / 4 608 | 4 138 / 4 430 |
| | render as GraphQL JSON | 10 767 / 11 319 | 17 097 / 20 687 | 29 156 / 32 431 |
| | parse the GraphQL JSON answer | 14 657 / 16 449 | 24 449 / 27 361 | 35 052 / 39 584 |
| | make the typed prepared request | 42 / 48 | 44 / 47 | 41 / 50 |
| | compile the text to a pql request | 877 / 978 | 1 310 / 1 448 | 1 771 / 1 927 |
| connection100 | decode into typed structs | 4 396 / 4 833 | 6 376 / 7 736 | 6 834 / 10 945 |
| | render as GraphQL JSON | 18 900 / 20 479 | 28 399 / 33 764 | 48 649 / 55 248 |
| | parse the GraphQL JSON answer | 24 622 / 26 662 | 39 863 / 44 557 | 60 026 / 64 724 |
| | make the typed prepared request | 70 / 76 | 66 / 78 | 67 / 76 |
| | compile the text to a pql request | 2 590 / 2 843 | 3 556 / 4 241 | 5 028 / 5 590 |
| nested100x10 | decode into typed structs | 4 333 / 4 808 | 6 464 / 7 422 | 6 918 / 7 323 |
| | render as GraphQL JSON | 57 434 / 62 974 | 134 114 / 148 803 | 323 367 / 355 257 |
| | parse the GraphQL JSON answer | 115 035 / 130 064 | 176 165 / 207 009 | 267 978 / 279 966 |
| | make the typed prepared request | 43 / 46 | 43 / 49 | 46 / 52 |
| | compile the text to a pql request | 1 207 / 1 320 | 1 714 / 2 041 | 2 214 / 2 509 |

Reading the client's published schema (`GqlSchema::from_bytes`, once per
schema): 4 057 / 4 450 native, 5 849 / 6 362 psizam, 7 964 / 9 719
wasmtime. `response_json` builds its reader from the schema and the query
on every call; that is in its numbers (it is most of the object case).

## Not measured

* **A psibase service called by a node.** The wasm numbers are a
  wasm32-wasip1 program timing its own loop under `psitest`; a service's
  instantiation, its limits (stack metering), host calls, table reads and
  HTTP are not in them. The rows are in memory in every variant.
* **psizam's other backends.** `psitest` has one engine for a test module
  (psizam's wasmtime backend); nothing else was run.
* **psio's text engine without the pql executor** (code size): see above.
* **A plan cache in a service.** Neither library has one; the "compiled
  query kept" row is the benchmark keeping a `Query`. async-graphql with a
  parsed document kept was not measured.
* **The C++ engine** (`psio::graphql` in C++, docs/graphql.md): this is the
  Rust side only.
* **Decoding the JSON answer into typed structs** on the client: the
  generated structs have no `Deserialize`; parsing into `serde_json::Value`
  is given instead.
* **Compressed requests and answers**, allocations per request, and memory.
* **Code size for wasm32-wasip1**: the size builds are
  wasm32-unknown-unknown.
* **A quiet machine.**

## Running it

```sh
export CARGO_TARGET_DIR=<target dir> CARGO_BUILD_JOBS=4
# The schema file the typed clients are compiled against (checked in; the bench checks it is current):
cargo run --release --features pql --bin write_schema
# Timing: native, and the wasm module under psitest and/or the wasmtime CLI; three runs each.
OUT=<scratch dir> PSITEST=<psibase build>/psitest WASMTIME=$(which wasmtime) ./run.sh
python3 summarize.py <scratch dir>
# Sizes:
OUT=<scratch dir>/sizes WASM_OPT=$(which wasm-opt) ./sizes.sh
```

By hand: `cargo build --release --features pql,text,agql --bin bench
[--target wasm32-wasip1]`, then `bench [batch ms] [batches]`,
`psitest bench.wasm 20 15`, or `wasmtime run bench.wasm 20 15`.

| | |
|---|---|
| `src/lib.rs` | the service: rows, resolvers, the three roots, the wasm exports of the size builds |
| `src/bin/bench.rs` | the queries, the typed clients (`pql_query!`), the checks, the clock |
| `src/bin/write_schema.rs` | writes `schema.bin` |
| `run.sh`, `summarize.py`, `sizes.sh` | the runs above |
