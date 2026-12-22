# pql: a compiled GraphQL query, and prepared queries with parameters

pql is a GraphQL query with its names resolved against the schema a service
publishes: each field is the *slot* of its resolver, each argument value the
PSSZ of its type. A service that answers pql parses no text and writes no
JSON; it answers with the PSSZ of the type the query selects. A client
compiles the text and reads the answer.

This document is the wire: the bytes of a query, of a request and of an
answer, and the rules both sides follow. It covers

1. [the query](#1-the-query) and [the request and the answer](#2-the-request-and-the-answer),
   as they were before parameters;
2. [parameters](#3-parameters): a query compiled once whose variables are
   given their values by each request;
3. [what a compiler does](#4-what-a-compiler-does-with-variables) with the
   variables of a text;
4. [the client API](#5-the-client-api) in each language, and
   [preparing ahead of time](#6-preparing-ahead-of-time);
5. [a handle instead of the query](#7-a-handle-instead-of-the-query) (designed, not built);
6. [the conformance corpus](#8-conformance);
7. [what a service guarantees](#9-what-a-service-guarantees): the safety
   rules, in one place;
8. [what a schema says about itself](#10-descriptions) (descriptions,
   which are not on the wire) and [the type of a cursor](#11-the-type-of-a-cursor);
9. [a page](#12-a-page-prepare-send-read): a query prepared when the page is
   built, sent as bytes and read as typed values, start to finish, and
   [what a field that fails does to an answer](#126-a-field-that-can-fail).

The implementations: Rust `psio::graphql` (service and client), C++
`psio/graphql/pql.hpp` (service) and `pql_client.hpp` (client), TypeScript
`js/src/pql.ts` and Python `psio.pql` (clients).

All integers are little-endian. A *unit* is 16 bits.

## 1. The query

```text
header (8 bytes)   'p', 1, op, P, unit count: u16, heap bytes: u16
units              unit count units
parameter table    2 units per parameter (P of them; nothing when P = 0)
heap               heap bytes
```

`op` is 0 for a query and 1 for a mutation. `P` is the number of
parameters, 0 to 255. **A query with `P = 0` is, byte for byte, what a query
was before there were parameters**: the fourth byte of the header was
always 0, and nothing stands between the units and the heap.

### 1.1 Units

```text
field unit      slot: 12 bits | SET 0x1000 | ARGS 0x2000
                slot 0xFFF: __typename (no SET, no ARGS)
  if SET        + 1 unit: how many units the selection set below takes
  if ARGS       + 1 unit per argument given:  last:1 | argument:5 | src:2 | small:8
                  src 0   the value is `small` (an integer 0..=255)
                  src 1   + 1 unit: the heap offset of the value
                  src 2   null
                  src 3   the value of parameter `small`          (section 3)
under a union   per member type selected, in ascending member index:
                ON 0x4000 | member index, 1 unit (the units of that
                member's selection set), then the set
```

`argument` is the index of the argument in the field's definition; the
arguments given are in ascending index, each at most once, and `last` marks
the final one. An argument that is not given has no unit. A service refuses
units in any other order (*arguments out of order or given twice*): no
compiler writes them, and one argument must not have two values.

### 1.2 The heap

An argument value in the heap is the PSSZ of the argument's type
(docs/pssz-spec.md): as it is when the type has a fixed size, else after a
u16 byte count. This is the *heap form* of a value; section 3 uses it again.

## 2. The request and the answer

```text
request   signature: u64, the query, then the values of its parameters
          (section 3.2; nothing when P = 0)

answer    0, data length: u32, data (PSSZ), the PSSZ of the field errors
             (no data bytes: `data` is null)
          1, the reason the request was refused (UTF-8)
          2  the query was compiled for other definitions of the fields it uses
```

The data is the PSSZ value of the type the query selects: each selection set
an extensible record whose members are the selected fields in query order,
a nullable field an optional, a list a list, a union an untagged variant, a
leaf by its own PSSZ. A field error is `{ message: String, path: [u32] }`;
a path element is the unit index of a field, or `0x80000000 | i` for element
`i` of a list.

**The signature.** Every field has a signature: a constant of the service's
code, published in its schema, that changes when the field's name, its type,
or the names and types of its arguments do. A query's signature is the fold
of the signatures of the fields it uses, in unit order (with a constant for
`__typename` and one per type condition). The client folds the ones its copy
of the schema has; the service folds its own while it scans the units; when
the two differ the answer is `2` and nothing runs.

**Refusals.** A request that is not well formed, is over a limit, or gives
an argument a value its type does not have is refused (answer `1`) before
any field runs: a mutation is all of its fields or none. With a signature,
units that do not fit the service's fields at all (a slot that is gone) are
answered `2`.

**The order of the checks** is the same in every service, so that a request
with several faults gets one answer whichever service it is sent to:

1. the header, the sizes it gives, the unit limit, and (with parameters)
   the values' frame and the parameter table: `1`;
2. the units, scanned once: nesting too deep and arguments out of order are
   `1` whatever the signature says (neither is a matter of definitions);
   anything else that does not fit is `2` with a signature, `1` with its
   reason without one;
3. the signature: `2`. A client whose query is for other definitions learns
   that before anything else it could be told about the query (its cost,
   its argument values), because whatever else is true it must compile
   again;
4. the cost limit, when the service has one: `1`;
5. the argument values, the first one in unit order that is not a value of
   its type: `1`. A value that does not decode is *an argument value that
   is not valid* (so is an enum value that has no name: on the wire an
   enum is its integer, and a service takes only the values its schema
   names); one that decodes but has members after the ones its type has is
   *an argument value with fields its type does not have* — an input
   object written by a later version of the type is not passed on with
   its new members dropped;
6. the fields run; the response-size limit holds while they do.

## 3. Parameters

A *prepared* query is compiled once from a text with variables,

```graphql
query($user: AccountNumber!, $first: Int = 25, $after: String) {
  holdings(user: $user, first: $first, after: $after) { ... }
}
```

and used for many requests, each of which carries only the values. The
query is constant bytes for a given schema and text: it can be made when a
client is built, or once per schema, and the client that sends it needs no
GraphQL parser.

### 3.1 In the query

* The header's `P` is the number of parameters.
* An argument whose value is a parameter's has `src 3`, and `small` is the
  parameter's number, `0..P`. Nothing else in the units changes.
* The **parameter table** follows the units: per parameter, two units.

  ```text
  flags     1  REQUIRED  the variable was declared non-null (`$id: Int!`)
            2  DEFAULT   the parameter has a default
            every other bit is 0
  default   the heap offset of the default (heap form, of the type of the
            argument that uses the parameter); 0 without DEFAULT
  ```

A parameter has no type of its own in the query. Its type is that of the
argument it is given to — which the field's signature covers — and when it
is given to several arguments the compiler has made sure they have one wire
type (section 4). The service decodes a parameter's value at each use, as
the type of the argument there.

### 3.2 In the request: the values

After the query (whose length the header gives: `8 + 2·units + 4·P + heap`):

```text
values    count: u16            = P
          P offsets: u16 each   0      no value is given
                                1      null
                                else   the offset, from the start of `values`,
                                       of the value, in heap form
          the values
```

At most 65535 bytes (the offsets are 16 bits, as a query's heap offsets
are). A client writes the values in parameter order with nothing between
them. A service does not ask for that: as in the heap, bytes no parameter
uses are not looked at, and two parameters may share bytes.

A typed client packs a value with the encoder of its type (`PsszPack` in
Rust); a client that has only the schema packs it with the schema-driven
encoder, from the wire type of the argument.

**Why not one PSSZ record of the parameters.** The values of a request are
"the tuple of the parameters", and a PSSZ record would be its natural
encoding. A service, though, knows a parameter's type only where an argument
uses it; to find a field of a record it would need the record's offset width
and the sizes of the fields before it, which depend on every parameter's
type. The query would have to carry that layout, and the service would need
a second way to read an argument (a span between two offsets, optionals in
their two forms) beside the one it has for the heap. With the values in heap
form behind an offset table, a parameter's value is read by the same code
as a value in the query — which is what makes "the same wrong value is
refused the same way" true by construction — and a client with types still
packs each value with its own PSSZ encoder. (This is a fork: see the report
that came with this change.)

### 3.3 What a service does

When it opens a request (before anything is scanned):

| the request | answer |
|---|---|
| `P = 0` and bytes after the heap | `1` the size does not match the header |
| `P > 0` and fewer bytes than the query | `1` the size does not match the header |
| fewer than `2 + 2·P` bytes of values | `1` the parameter values are cut short |
| more than 65535 bytes of values | `1` the parameter values are larger than a request can carry |
| `count` is not `P` | `1` the request does not give one value per parameter |
| a table entry with an unknown flag, a default offset without DEFAULT, or a default offset past the heap | `1` a parameter the service cannot read |

While it scans the units: an argument with `src 3` whose `small` is not
below `P` is not a query of this service (`2` with a signature; `1` *no such
parameter* without one, and *no such argument* in a query with `P = 0`, as
before).

At each argument with `src 3`, for parameter `i` with offset `o`:

| `o` | flags | the argument is |
|---|---|---|
| 0 | DEFAULT | given the default, read from the heap |
| 0 | REQUIRED, no DEFAULT | refused: *a required parameter has no value* |
| 0 | neither | not given (as if the query had no unit for it) |
| 1 | REQUIRED | refused: *null for a parameter that is not nullable* |
| 1 | not REQUIRED | null (as `src 2`) |
| `2 ≤ o < 2 + 2·P`, or `o` past the values | | refused: *a parameter value outside the request's values* |
| else | | given the value at `o`, read as a heap value is (as `src 1`) |

From there on the argument is an ordinary one, and everything that is true
of an argument stays true: the value is decoded strictly as the argument's
type, so a request cannot give an argument a value its type does not have;
null or nothing for a required argument, a value that runs past the bytes
it is in, a string that is not text, a bounded value past its bound are
refused with the reasons they always had; and every argument of the request
is read once before any field runs, so a refused mutation has run nothing.
The same wrong value is refused in the same words whether it is in the
query's heap or in the request's values.

A prepared request is answered as the same text compiled with its values
in it: the same data bytes, the same GraphQL response. (The answers are not
always the same bytes when a field fails: the path of a field error is in
unit indices of the query that was sent, and a value in the heap takes a
unit that a parameter does not.)

A value is read from where it belongs: an argument in the heap is not read
past the heap's end into the values, and a parameter's offset cannot reach
the query's heap.

**Limits apply to the request, with its values.** The response-size limit
is on what this request's answer is. The cost limit (off unless a service
sets it) multiplies by the page size a field's `first` / `last` argument
gives: when that argument is a parameter, by the value this request gives it
(its default when none is given; the assumed list size when it is null or
not given without a default). A page-size argument is one named `first` or
`last` whose type is `Int` (8, 16 or 32 bits, signed or not), and its value
is read at the width it is declared with; a negative one is a page of
nothing. A cap a resolver puts on a page (`first.min(100)`)
is the resolver's, and holds whatever a request asks.

**The signature** is unchanged: the fold of the fields' signatures. A field's
signature covers its arguments' names, types and wire facts, and a
parameter's type is the type of the arguments it is given to, so a prepared
query is refused (`2`) by a service whose definition of any field it uses
differs — including the type of an argument a parameter feeds. A prepared
query and the same text compiled with its values in it have one signature.

### 3.4 Compatibility

* A query without parameters, its request and its answer are byte for byte
  what they were. Nothing a client that does not prepare sends has changed.
* A service from before parameters checks that the fourth header byte is 0.
  Given a query with parameters it answers `1` *not a pql query*: it refuses
  cleanly and does not misread the request. (It also could not: the size it
  expects from the header would not match.)
* No new answer code. No new version byte: `'p', 1` still.

## 4. What a compiler does with variables

Compiling for one request (`Query::new`, `compile`): every variable is
replaced by the value the request gives it, or its default, and the query
has no parameters. A variable given to an argument as its whole value is
held to rule 3 below exactly as a parameter is, and refused in the same
words: a text is accepted or refused the same way whether it is compiled
for one request or prepared, so an adaptor may take either path. (Rules 1,
2 and 4 are about parameters only: a text they stop from being prepared
still compiles for one request.)

*Preparing* (`Query::prepare`, `prepare`): a variable given a value at that
moment (the *bound* variables, usually none) is replaced as before; every
other variable an argument uses is a parameter. The rules:

1. **A parameter is a whole argument value.** A variable inside a list or
   an input object (`tags: [$tag]`, `filter: {min: $min}`) cannot be one: an
   argument value is one PSSZ value in the heap, and a service that
   assembled it from parts would allocate and re-encode per request. The
   compiler refuses with *Variable "$tag" is inside a list or an input
   object: a parameter is a whole argument value…*; pass the whole list or
   object as one variable (`tags: $tags`), or bind the variable.
2. **A variable that `@skip` / `@include` test cannot be a parameter**: it
   decides what is selected, and so the type of the answer. Bind it.
3. **The declared type is the argument's.** `$id: Int!` may be given to an
   argument whose GraphQL type is `Int` (the outer `!` aside); anything else
   is refused (*Variable "$id" is declared "String" and argument "id" of
   field "item" takes "Int".*). A non-null variable may feed a nullable
   argument. A nullable variable may feed a required argument only if it
   has a default (*Variable "$id" may be null and argument "id" of field
   "item" is required: declare it "Int!" or give it a default.*). This is
   asked of every variable given to an argument whole — a parameter, one
   bound when the query is prepared, one whose value is compiled in — and
   not of a variable inside a list or an input object, whose value is
   judged where it is encoded.
4. **One parameter, one wire type.** Given to several arguments, they must
   have the same wire type (`Int` is the name of six: a `u8` argument and a
   `u32` argument cannot share a parameter).
5. **Defaults are compiled in**: the default, encoded as the first argument
   that uses the parameter takes it, goes in the heap where that argument's
   value would (so heap order is unit order). `= null` is no default.
6. **Numbering.** The parameters are the variables an argument uses, in the
   order they are defined. A variable no argument uses (after directives
   are decided) is not a parameter.
7. At most 255 parameters.

**An input object has the members of its type and no others.** A member the
type does not have is refused wherever a value is turned into bytes — a
literal, a default, a variable's value, a request's value — and not dropped:
*Argument "filter" of field "items" has a member "limit" that its type does
not have.* when compiling, *Variable "$f" has a member "limit" that its
type does not have.* when making a request. A request cannot carry data the
service does not understand without the sender being told.

**Making a request** from named values (`request(values)`): for each
parameter, a name that is absent is *not given* (refused by the client when
the parameter is REQUIRED without a default), `null` is null (refused when
the parameter is REQUIRED, or any argument it feeds is required), anything
else is encoded as the parameter's wire type (refused when it is not a value
of it). Names the query does not have are ignored.

A query with parameters has no request without their values: the function
that makes the request of a compiled query from the query alone (Rust
`service::request`, C++ `compiled_query::request()`, TypeScript
`query.request`, Python `PqlQuery.request()`) refuses one, in every
language with *the query has parameters: a request needs their values*.

**Back to text** (`to_graphql`): a prepared query is written with its
variables again — `query($first: Int = 25, $after: String) {…}` — each with
the type of the argument that uses it, `!` when REQUIRED, and its default
decoded from the heap. Preparing that text gives the same query bytes. The
names are the ones it was prepared with, or `$p0`, `$p1`, … when only the
bytes are at hand.

A value is written as the literal GraphQL has for its type, so that the
text is one a GraphQL service of the same schema takes: an enum's value as
its name (`color: GREEN`, not `"GREEN"`), an integer as an integer whatever
its size (`18446744073709551615`, not the string I-JSON has for it), an
input object with its member names bare. A value with members its type
does not have has no text (*an argument value with fields its type does
not have*).

## 5. The client API

| | prepare | one request | read |
|---|---|---|---|
| Rust | `Query::prepare(&schema, text, op, &bound, handlers)` → `Query` with `.parameters` | `query.request(&schema, &values, handlers)`; typed: `prepared::Values` + `prepared::request(signature, pql, &values)`; without parameters: `service::request(&query)` → `Result` | `query.response_json(..)`; typed: `prepared::read::<T>(answer)` |
| C++ | `pql::prepare(schema, text, {.variables = bound})` → `compiled_query` with `.parameters` | `pql::request(schema, query, values_json)` (`pql::parameter_values` for the values alone); without parameters: `query.request()` → `std::expected` | `pql::read_answer(..)` |
| TypeScript | `prepareQuery(schema, text, { bound })` → `PqlQuery` with `.parameters` | `preparedRequest(schema, query, values)`; ahead of time: `loadPrepared(artifact).request(values)`; typed: `pqlQuery(artifact).request(variables)` | `readAnswer(schema, query, answer)`; ahead of time: `.readAnswer(answer)` / `.read(answer)`; typed: `pqlQuery(artifact).read(answer)` (section 12) |
| Python | `pql.prepare(schema, text, bound)` → `PqlQuery` with `.parameters` | `pql.prepared_request(schema, query, values)` | `pql.read_answer(schema, query, answer)` |



## 6. Preparing ahead of time

A client that ships a prepared query needs, at run time, only: the query
bytes and signature; a way to pack its values; a way to read the answer.
None of that is a GraphQL parser or compiler.

**Rust.** `psio_pql_macros::pql_query!` compiles a query text against the
schema *bytes* a service publishes, when the client is compiled:

```rust
psio_pql_macros::pql_query! {
    pub mod holdings,
    schema = "../tokens-query/schema.bin",            // from CARGO_MANIFEST_DIR
    scalars(AccountNumber = crate::AccountNumber),
    query = r#"
        query($user: AccountNumber!, $first: Int = 25, $after: String) {
          holdings(user: $user, first: $first, after: $after) {
            edges { node { token { id precision } balance } cursor }
            pageInfo { hasNextPage endCursor }
          }
        }"#,
}

let body = holdings::Variables { user, first: None, after: None }.request()?;
match holdings::read(&post(&body))? {
    holdings::Answer::Data { data: Some(data), errors } => /* data.holdings.edges[0].node.balance */,
    holdings::Answer::Data { data: None, errors } => /* a field that cannot be null failed */,
    holdings::Answer::Refused(why) => /* the request was not run */,
    holdings::Answer::OtherDefinitions => /* the service changed: rebuild against its schema */,
}
```

It expands to a module with the query as a constant (`PQL`, `SIGNATURE`),
a `Variables` struct with one field per parameter (`Option` unless the
parameter is required and has no default; `None` is *not given*) whose
`request()` is the request body, and `Data` and one struct per selection
set (one enum per union) that mirror the selection and decode the answer
with `#[derive(PsszUnpack)]`, a nullable position an `Option`. `read()`
handles the envelope: the data, the field errors (`path(&error)` writes
where one is in response keys), a refusal, other definitions.

A scalar that is not an integer, a float, a boolean, a string or a list of
those needs the Rust type it is in the service's code (`scalars(..)`): its
PSSZ is what is on the wire. The same generator is a function
(`psio::graphql::codegen::rust_module`) for a build script or a checked-in
file.

*Where the schema comes from* is the one real choice here. The schema is a
value of the service's Rust types (`published_schema::<Query>()`), which a
macro cannot evaluate. The options were:

| | parser in the client | fails when the schema changes | cost |
|---|---|---|---|
| the macro takes the service's root type and compiles on first use | yes | at run time | the plugin links the parser (about 270 KB of wasm) |
| a build script that links the service crate and calls `rust_module` | no | at build time | the client's build depends on, and compiles, the service |
| a checked-in generated module, compared by a test | no | when the test runs | generated code in review; a stale file compiles |
| **the macro reads the schema bytes from a file the service publishes** | **no** | **at build time** | **a schema file to keep current** |

The last is what `pql_query!` does. The file is what a client in another
repository or another language has anyway; a test in the service's crate
compares it with `published_schema::<Query>()` so it cannot go stale
unnoticed (`rust/psio-pql-macros/tests/holdings_schema.rs` is that test);
the macro makes the file an input of the client's build (`include_bytes!`),
so the client is compiled again when it changes and does not build if the
text no longer fits; and a client built against a schema the service no
longer has is answered `2`. The macro crate depends on `psio` *for the
host*; the client's own `psio` is used for packing and decoding only. It is
a crate of its own (`psio-pql-macros`), not `psio::pql_query!`: a macro that
runs psio's compiler cannot live in a crate psio depends on.

A minimal `wasm32-unknown-unknown` client with one prepared query
(`rust/psio-pql-macros/examples/wasm-client`) is 31.8 KB (27.8 KB after
`wasm-opt -Oz`, 12.8 KB gzipped) and holds none of the parser; the same
client compiling its text at run time is 298.9 KB.

Limits of the typed path: a literal of a scalar with a custom text form
(an account name written as text *inside* the query) cannot be encoded when
the macro runs, which has no handler for it: pass such values as
parameters. `Variables` cannot say an explicit null (only *not given*);
`prepared::Values` can.

**TypeScript.** `js/tools/pql-prepare.mjs` (and `prepareArtifact()`) turns
a schema and a text into a JSON artifact:

```sh
node js/tools/pql-prepare.mjs schema.bin holdings.graphql --name Holdings \
     -o holdings.pql.json --types holdings.pql.d.ts
```

```text
{ format: "pql-prepared", version: 1,
  query (hex), signature (hex, as sent), keys, units, positions,
  parameters: [{ name, type, required, nullable, hasDefault, wire }],
  responseType,                  // the type of the answer's data (Schema IR, as I-JSON)
  schema,                        // the named wire types the above refer to, and no others
  schemaHash }
```

and `--types` writes `HoldingsVariables` and `HoldingsData` interfaces
(a nullable position `| null`, a list an array, an enum the union of its
names, a 64-bit integer `number | string`). At run time,

```ts
import { loadPrepared } from 'psio/pql-prepared';
const holdings = loadPrepared<HoldingsVariables, HoldingsData>(artifact);
const body = holdings.request({ user: 'alice', first: 10 });
const { data, errors } = holdings.read(await post(body));
```

`pql-prepared.ts` makes requests from and reads answers with an artifact
using the PSSZ codec only: it imports neither the GraphQL parser nor the
compiler, nor the introspection or text modules (a test walks the import
graph of the built module). Summed over the modules each needs, unminified,
a client with one prepared query is 368 KB (85 KB gzipped) against 437 KB
(100 KB) for one that compiles at run time; the PSSZ codec is most of both.

This reader goes through JSON text: a list of bytes is a list of numbers, a
64-bit integer a number or a string. A page that wants the values
themselves, and a run time small enough to state, uses the typed one:
[section 12](#12-a-page-prepare-send-read).

When the service's schema changes: the build fails if the text no longer
compiles against the new schema file; a client built against the old file
is answered `2` and must be rebuilt (or prepare again at run time).

## 7. A handle instead of the query

*Designed, not built.*

A prepared query is constant per (schema, text). A request could name it
instead of carrying it:

```text
request   signature: u64, 'h', 1, hash: 16 bytes, the values
answer    3  the service does not have that query: send it whole
```

* **The hash** is of the query bytes (header, units, table, heap): 128 bits
  of a collision-resistant hash (the first 16 bytes of SHA-256). It must be
  collision resistant: a service that ran another query than the one a
  client named would answer bytes the client then decodes as its own type.
  The signature is no substitute: it identifies field definitions, not a
  query.
* **The cache** is the service's: `hash → (query bytes, the scan's result)`.
  A request that sends the whole query (as now) is how an entry is made; a
  service may keep entries per connection, per process, or persisted. An
  entry is valid only for the field definitions it was scanned against, so
  it is dropped when the service's code changes, and the request's signature
  is still compared (against the fold kept with the entry).
* **Unknown hash** → answer `3`, a new code a client must expect only if it
  sends handles. The client sends the whole query once and the handle again
  afterwards. An old service answers a handle request `1` *not a pql query*
  (its first byte is not `'p'`), and the client falls back for good.
* **What it saves.** Bytes: a typical prepared query is 40–150 bytes, a
  handle 18. Work: the scan (one pass over the units, a multiplication per
  field) can be kept with the entry, leaving only the argument checks and
  the emit. Against that: a cache with an eviction policy in every service,
  state that must be invalidated on upgrade, a second request on a miss,
  and a new answer code. For a query service behind HTTP, where the request
  line and headers already outweigh the query, it is not worth having; for
  a high-rate connection with many small requests it may be.

It is left out because it is not small (the cache and its invalidation are
service policy, not codec) and nothing measured asks for it yet. Nothing in
the format above has to change to add it: `'h'` is not a first byte any
request has today.

## 8. Conformance

`conformance/pql/`:

* `schema.bin`, `cases.json`, `text.json`, `introspection.json`: queries
  compiled per request (unchanged by parameters).
* `prepared-schema.bin` (`prepared-schema.graphql` is its SDL) and
  `prepared.json`, recorded from the Rust service by
  `rust/psio/tests/graphql_prepared.rs` (`PSIO_WRITE_FIXTURES=1` rewrites
  them):

  ```text
  queries[]   name, text, bound (JSON: the variables bound when it is prepared)
              prepares: false                    — it cannot be prepared:
                message                          — why, in the words every
                                                   client has for it
                inline?                          — variables (JSON) with
                                                   which compiling the text
                                                   for one request is refused
                                                   too, with that message; or
              query (hex), signature (hex, 8 bytes), graphql (the text it is
              written back as), parameters[] { name, type, required,
              nullable, default: bool },
              calls[] { variables (JSON),
                        sent: false              — the client refuses the values; or
                        request (hex), answer (hex), response (the GraphQL JSON),
                        max_complexity?          — the cost limit the service had }
  requests[]  name, query (the name of the prepared query it was made from),
              request (hex), answer (hex), response, max_complexity? —
              requests no client writes: values cut short, offsets that
              point nowhere, values that are not of their type, a table that
              is not one, arguments out of order or given twice, an input
              object with members its type does not have
  ```

  Every client prepares each text and must get the same query bytes,
  signature and parameters, write the same text back, make the same request
  bytes from each call's variables (or refuse them), and read the same
  response from each answer. A service of the same schema must give the
  same answers.

  The corpus holds a query for every kind of value written in the text and
  one for every kind as a default: each is written back as the literal
  GraphQL has for it, and that text prepares to the same bytes.

* `typed-schema.bin` (`typed-schema.graphql` is the service's SDL, with its
  descriptions) and `typed.json`: what the Rust client READS, recorded by
  `rust/psio-pql-macros/tests/typed_read.rs` from queries prepared by
  `pql_query!` (`PSIO_WRITE_FIXTURES=1` rewrites them; the schema files
  first, by `tests/typed_schema.rs`, since the queries are compiled against
  them):

  ```text
  queries[]   name, text, query (hex), signature (hex, as sent),
              calls[] { variables, request (hex), answer (hex), read }
  requests[]  name, query, request (hex), answer (hex), read — requests no
              client writes: one cut short, one for other definitions
  read        { kind: "data", data, errors: [{ message, path }] }
              { kind: "refused", reason }  |  { kind: "otherDefinitions" }
  a value     an integer of 32 bits or fewer: a JSON number;
              of 64 bits or more: { "$big": "its decimal digits" } ("0x…" for 256 bits);
              a float: { "$float": "the 16 hex digits of its bits as an f64" };
              bytes: { "$bytes": "hex" }; an enum: its name;
              null, true, false, text, a list, a record: as JSON has them
  ```

  The corpus holds every scalar at its largest and smallest value, 64-bit
  integers on both sides of 2^53, bytes that are not text, lists, optionals
  present and absent (also as the last member of a record, where a writer
  leaves them out), records in records, a union, a connection whose cursor
  is a `UInt64` beyond 2^53 paged to its end, fields that fail (one that can
  be null, one in a list, one that cannot), a refusal and an answer for
  other definitions. A typed client makes each request from `variables` and
  must read each answer to exactly these values, with these types: the
  TypeScript one does (`js/src/test/pql-typed.test.ts`); the Python and C++
  clients are not held to it yet.

* **Two services, one answer.** The C++ test
  `cpp/tests/graphql_pql_differential_tests.cpp` has the corpus's service
  written again in C++. It gives every request of `prepared.json` the
  recorded answer, byte for byte. Both it and the Rust test then make the
  same seeded mutants of every request (bytes overwritten, bits flipped,
  the request cut or extended, units swapped, the signature changed),
  answer each under three sets of limits, and must agree on a digest of the
  answers per request (`rust/psio/tests/fixtures/pql_differential.tsv`):
  the data, the field errors, and every refusal with its reason. (A field's
  signature is a constant of each service's own code, so each service is
  sent its own signature for the query; everything after it is the same.)

## 9. What a service guarantees

The safety rules of the sections above, in one place. They hold for every
request, whoever wrote its bytes, and in every implementation.

1. **Nothing in a request makes a service read outside the request.** Every
   unit, heap offset, parameter number, value offset and byte count is
   checked against the size of what it is in before it is used. An
   argument value in the heap is not read past the heap's end into the
   values; a parameter's value cannot reach the query's heap or the offset
   table. Bytes that nothing refers to are not looked at.
2. **Every argument is read and validated before any field runs.** The scan
   decodes each argument of the request once, exactly as the field will be
   given it: strictly a value of the argument's type (a string is text, a
   boolean is 0 or 1, a bounded value is within its bound, an enum's value
   is one the schema names, an input object has the members of its type and
   no others), given at most once, required ones present and not null. A
   request with one wrong argument is refused whole, so a refused mutation
   has run nothing.
3. **A query is run only against the definitions it was compiled for.** The
   signature is checked before the cost limit and before any argument's
   value; a mismatch is answer `2` and nothing runs.
4. **The same request gets the same bytes from every implementation**: the
   same data, the same field errors, or the same refusal with the same
   reason, the checks made in the same order (section 2). The differential
   test of section 8 holds the C++ and the Rust service to it.
5. **Limits.** At most 8192 units (by default) and 32 levels of selection
   sets in a query, 255 parameters, 65535 bytes of heap and 65535 of
   values, 32 arguments to a field. The answer — data and field errors —
   is at most the service's response limit (8 MiB by default), checked
   while it is written. A service that sets a cost limit refuses, before
   anything runs, a query that costs more by the estimate of section 3.3,
   which uses the page sizes this request gives, each read at its own
   width. A resolver's own caps hold whatever a request asks.
6. **A client is told.** What a compiler will not send, it refuses with a
   reason at compile time or when the request is made (a value that is not
   of its type, a member the type does not have, a query with parameters
   and no values); what a service will not run, it answers `1` with the
   reason or `2`. Nothing is dropped silently on either side.

## 10. Descriptions

A service's schema can say what its types, fields, arguments and scalars
are, that a field is deprecated and why, and where a scalar is specified.
In Rust these are the doc comments of the service's types
(`#[derive(GraphqlObject)]`, `#[psio::graphql_object]`: see the macros'
documentation for the convention that describes an argument), and
`#[graphql(deprecated = "..")]`, `graphql_scalar!(T, doc = "..",
specified_by = "..")`.

**None of it is on the wire or in the schema a query is compiled against.**
The published schema (`GqlSchema::to_bytes`) is the same bytes with and
without descriptions, a field's signature does not see them, and so a
prepared query, its signature and its requests are the same too. A test
holds this (`rust/psio/tests/graphql_descriptions.rs`: the same service
written twice, with and without).

Descriptions travel in two places only:

* **The SDL text.** `to_sdl` writes them as GraphQL has them: a description
  before the type, field, argument or scalar it describes (`"text"` for one
  line with no quote or backslash, else a `"""` block string, a `"""`
  inside it written `\"""`; a text a block string would change, such as
  one that starts with a blank line, is a string with escapes), then
  `@deprecated(reason: "..")` after a field and `@specifiedBy(url: "..")`
  after a scalar. The arguments of a field are one per line when one of
  them is described. A schema that says nothing is written as before.
* **Introspection**: `description`, `isDeprecated`, `deprecationReason`
  (a deprecated field is listed only with `fields(includeDeprecated:
  true)`), `specifiedByURL`.

A client that loaded a schema from bytes gets the descriptions from the
service's SDL: `GqlSchema::describe(sdl)` (Rust), `describeSchema(schema,
sdl)` (TypeScript). Both parse the text with their own SDL parser
(`parser::parse_schema`, `parseGraphqlSchema`) and match by name; `to_sdl`
of the result is the text again. The TypeScript type generator then writes
them as JSDoc comments (`pql-prepare.mjs --sdl schema.graphql`): each member
of `<Name>Data` has the description of the field it answers, each variable
that of the argument it is given to. The artifact carries them in an
optional `descriptions` member (and `description` per parameter) that only
the generator reads.

The model has enums and input records only as scalars, so an enum's values
and an input record's members have no description of their own; the scalar
has one.

| | SDL with descriptions | introspection | reads them from SDL | generated types |
|---|---|---|---|---|
| Rust | yes | yes | `GqlSchema::describe` | (Rust doc comments: not yet) |
| TypeScript | yes | yes | `describeSchema` | JSDoc (both generators: `artifactTypes` and, for the typed reader, `typedTypes`) |
| C++ `pql_client.hpp` | no: writes none | answers `null` | no | n/a |
| Python `psio.pql` | no: writes none | answers `null` | no | n/a |

(C++ and Python read the described schema's bytes as any schema: Python is
tested against `described-schema.bare.graphql`.)

(The C++ GraphQL engine, `docs/graphql.md`, has descriptions of its own
from `psio::graphql::doc`; what is missing in C++ is carrying them through
the pql client, and a published schema has none to carry.)

Vectors: `conformance/pql/described-schema.bin` (the bytes, which say
nothing), `described-schema.bare.graphql` (the SDL of the bytes alone),
`described-schema.graphql` (the service's SDL) and
`described-introspection.json` (answers once the schema has that text).

## 11. The type of a cursor

A connection's cursor is a value of the type the schema gives it. It was
always `String`; with compiled queries and packed answers it need not be
text, and a service can make it the key of the row: eight bytes for a
`UInt64` where an encoded string was, a `before` / `after` argument of the
same type (so a malformed cursor is refused when the query is compiled or
the request made, not by the service), and a value a client can compute.

Rust: `Connection<T, C>`, `Edge<T, C>`, `PageInfo<C>`, `C` any scalar;
`String` is the default. The GraphQL names say the cursor, since two
connections of one node type with different cursors are different types:

```text
Connection<Balance>            BalanceConnection            BalanceEdge            PageInfo
Connection<Transfer, u64>      TransferConnectionByUInt64   TransferEdgeByUInt64   PageInfoByUInt64
Connection<Transfer, Key>      TransferConnectionByKey      TransferEdgeByKey      PageInfoByKey
```

`By` and the cursor's scalar name, after the name the type has with a text
cursor; nothing for `String`. A connection with a `String` cursor is byte
for byte what it was: the same type names, field signatures, schema bytes
and answers (`rust/psio/tests/graphql_typed_cursors.rs` holds it against
bytes recorded before the change and against `prepared-schema.bin`).

Nothing on the wire is new: a cursor is a leaf like any other, and a client
that reads a schema's leaves by their wire types packs and reads it without
knowing it is a cursor. Vectors: `conformance/pql/cursor-schema.bin`,
`cursor-schema.graphql` and `cursors.json` (rows as in `prepared.json`): an
integer cursor paged to the end and past it, a cursor that is a scalar of
the service's own, and a text cursor beside them. The Rust, TypeScript and
Python clients are tested against them (the TypeScript generator of the
reader through JSON types a `UInt64` cursor `number | string`, as any
64-bit integer; the typed reader of section 12 reads it as the `bigint` it
is, and takes it back as one); the C++ client
is not yet (its corpus test reads `prepared.json` only), and the C++
service's `psio::graphql::connection` builds `String` cursors only.

`PageInfo` has one member order in every implementation: `hasPreviousPage`,
`hasNextPage`, `startCursor`, `endCursor` (a member's place is its slot in a
compiled query and part of the schema's bytes).
`conformance/pql/page-info.graphql` is the type with a text cursor; the C++
service (`cpp/tests/graphql_pql_tests.cpp`) and the Rust service
(`rust/psio/tests/graphql_typed_cursors.rs`) are each held to it.

## 12. A page: prepare, send, read

A page that shows a service's data has three moments: it is BUILT (the
query is prepared against the schema the service publishes), it SENDS (the
prepared bytes and this request's values) and it READS (the answer's packed
bytes, as typed values). Nothing is parsed or compiled in the page, no
answer passes through JSON text, and no type is written by hand.

The parts, all in `js/`:

| | | ships in the page |
|---|---|---|
| `psio/pql-runtime` (`src/pql-runtime.ts`) | `pqlQuery(artifact)` → `PqlTypedQuery`: `.request(variables)`, `.read(answer)`, `.readJson(answer)` | yes: all of it |
| `psio/pql-prepare` (`src/pql-prepare.ts`), and the command `pql-prepare` (`tools/pql-prepare.mjs`) | a schema and a query text → the artifact, its types, a module | no: build time |

The run-time entry imports its four error classes and nothing else: no
GraphQL parser, no compiler, no PSSZ codec, no schema. Minified as one
module (`dist/pql-runtime.min.js`, which `npm run build` makes with esbuild)
it is **11,418 bytes minified (4,765 gzipped)**; a test holds the build to that
number within a tenth (`src/test/pql-runtime-size.test.ts`,
`tools/pql-runtime-size.json`). The reader through JSON (section 6) needs
the PSSZ codec: 368 KB before minifying.

### 12.1 What a value is

`read` builds the data straight from the packed answer, by a plan made when
the query was prepared (every offset width and fixed size is decided then:
the run time computes none).

| in the schema | in the page | |
|---|---|---|
| `Int` (8, 16, 32 bits) | `number` | |
| `UInt64`, `Int64`, `UInt256`, any integer of 64 bits or more | `bigint` | exact, whatever its value; a typed cursor (section 11) is its scalar's, so a `UInt64` cursor is a `bigint` |
| `Float` | `number` | a 32-bit one is the double nearest to it |
| `Boolean`, `String` | `boolean`, `string` | |
| bytes: a list of unsigned bytes (`[Int!]!` of a Rust `Vec<u8>`), a raw string | `Uint8Array` | a **view** into the answer, not a copy: it shares the answer's memory, so the answer must stay as it is while the bytes are used, and it keeps the whole answer alive. `read(answer, { copy: true })` makes each its own |
| an enum | the name of its value: `"RED" \| "GREEN" \| number` | a value the schema does not name (a service newer than the page) is its number |
| a nullable position | `T \| null` | an optional of an optional is null when either is absent |
| a list | a plain array | built when the answer is read (not a lazy view) |
| a selection set | an object | its members in the order the query selects them |
| a union | what is selected on the member type it is | `__typename`, when selected there, is typed as that member's name, which tells the alternatives apart |
| a scalar of the service's own | what it is on the wire (an account number: `bigint`) | or what the page's own function makes of it: `pqlQuery(artifact, { scalars: { AccountNumber: { read, write } } })`, typed by `--scalar AccountNumber=string` |

A bit list, a map and a set have no value here (the reader would have to
check a map's order, and has no codec to do it with): a query that selects
or takes one is refused when it is prepared, in so many words, and is read
with the reader of section 6.

What `read` returns is the three cases of Rust's `Answer`:

```ts
type PqlAnswer<Data> =
  | { kind: 'data'; data: Data | null; errors: PqlFieldError[] }   // it ran (12.6)
  | { kind: 'refused'; reason: string }                            // nothing ran: why
  | { kind: 'otherDefinitions' };                                  // build the page again

interface PqlFieldError { message: string; path: (string | number)[]; locations?: { line: number; column: number }[] }
```

A field that failed is null in `data`, and its reason is in `errors` beside
it, its `path` in response keys and list indices (`['rows', 'edges', 2,
'node']`). An answer that is not a value of the type the query selects
throws a `PqlAnswerError`: every check the PSSZ reader makes is made. Two
tests hold the plan-driven reader to the codec it does not link: every type
and frame of the shared PSSZ fixture, the malformed ones included, is read
and written back as the codec does (`js/src/test/pql-typed-pssz.test.ts`),
and both readers are given 22,600 damaged answers and agree on each
(`pql-typed.test.ts`).

**A caller that wants JSON** has `readJson(answer)`: the GraphQL response
(`{ data, errors }`) as an object, built from the typed values, in which
**every integer of 64 bits or more is its decimal digits in a string**,
whatever its value, and bytes are a list of numbers. The older reader
(`loadPrepared(..).read`, `.readAnswer`) is unchanged, and so is its
default: I-JSON, where a 64-bit integer is a number while a double holds it
exactly and a string beyond. Neither ever writes a number that lost digits;
the corpus's recorded responses are in the older form, which is why that
default stays.

Variables are typed the same way, and checked when the request is made: a
64-bit variable takes a `bigint` (or a `number`, when it is an integer a
double holds exactly: one past 2^53 is refused, not rounded), bytes a
`Uint8Array`, an enum its name. A variable that is `undefined` or left out
is *not given* (its default, or no argument); `null` is null. A member an
input object's type does not have is refused, as everywhere (section 4).

### 12.2 The service

The corpus's service (`rust/psio-pql-macros/tests/typed_service`), as far
as this example uses it: a table read by pages, whose cursor is the row's
key.

```rust
/// A row of the table `rows` pages through.
#[derive(Clone, Debug, PartialEq, GraphqlObject)]
pub struct Row {
    /// The row's key, and its cursor: beyond 2^53.
    pub id: u64,
    pub name: String,
    /// The row's bytes; empty for the first.
    pub payload: Vec<u8>,
    /// Null for every other row.
    pub note: Option<String>,
    // …
}

pub struct Query;

#[psio::graphql_object]
impl Query {
    /// The table, by pages. The cursor of a row is its id: a number, not
    /// text.
    ///
    /// - `first`: how many rows (2 unless said).
    /// - `after`: the cursor of the row before the first one wanted.
    pub fn rows(&self, first: Option<i32>, after: Option<u64>) -> Connection<Row, u64> { /* … */ }
}
```

It publishes its schema as bytes, and as SDL for what it says about itself
(a test of its crate keeps both files its own: `tests/typed_schema.rs`):

```rust
let (bytes, _hash) = psio::graphql::service::published_schema::<Query>()?;   // typed-schema.bin
let sdl = psio::graphql::to_sdl(&psio::graphql::schema_of::<Query>()?);      // typed-schema.graphql
```

```graphql
type Query {
  rows(first: Int, after: UInt64): RowConnectionByUInt64!
  # …
}
type RowEdgeByUInt64 { node: Row!  cursor: UInt64! }
type Row { id: UInt64!  name: String!  payload: [Int!]!  note: String  # …
}
```

### 12.3 Preparing: when the page is built

The query, in a file of the page (`page.graphql`):

```graphql
query($first: Int = 2, $after: UInt64) {
  rows(first: $first, after: $after) {
    edges { cursor node { id name payload note } }
    pageInfo { hasNextPage endCursor }
  }
}
```

```sh
pql-prepare typed-schema.bin page.graphql --sdl typed-schema.graphql --out-dir src/generated
#   src/generated/page.pql.ts   the types, and the query (base64 inside)
#   src/generated/page.pql      the same query as a binary file
```

(`pql-prepare` is the package's command, `node js/tools/pql-prepare.mjs` in
this repository; several query files may be given at once. `--module`,
`--binary` and `--typed-types` name single outputs; `--name` the types;
`--runtime` what the module imports, `psio/pql-runtime` unless said. A build
script calls `prepareTyped(schema, text, options)` of `psio/pql-prepare`
instead, which returns the same four things.) A text that does not fit the
schema stops the build with the compiler's words.

`page.pql.ts` begins with the types, which say exactly what `request` takes
and what `read` gives. The comments are the service's own descriptions:

```ts
/** The variables of the query: what `request` takes. */
export interface PageVariables {
  /**
   * how many rows (2 unless said).
   *
   * `$first: Int` (has a default)
   */
  first?: number | null;
  /**
   * the cursor of the row before the first one wanted.
   *
   * `$after: UInt64`
   */
  after?: bigint | number | null;
}

/** The data of the answer: what `read` gives as `data`. */
export interface PageData {
  /**
   * The table, by pages. The cursor of a row is its id: a number, not
   * text.
   */
  rows: {
    edges: {
      cursor: bigint;
      node: {
        /** The row's key, and its cursor: beyond 2^53. */
        id: bigint;
        name: string;
        /** The row's bytes; empty for the first. */
        payload: Uint8Array;
        /** Null for every other row. */
        note: string | null;
      };
    }[];
    pageInfo: {
      hasNextPage: boolean;
      endCursor: bigint | null;
    };
  };
}

```

and ends with the query:

```ts
export const pageArtifact =
  "cHFsYQE2AAAAcAEAAhEABAACMA0AAAMBhwAQBwABAAAQBAAAAAEAAwAEAAEQAgABAAMAAgAAAAAAAAACAAAAFp3xY6tDGkLb…";

export const pageQuery: PqlTypedQuery<PageVariables, PageData> = /* @__PURE__ */ pqlQuery(pageArtifact);
```

**The artifact is bytes.** Its layout (all integers little-endian):

```text
'p' 'q' 'l' 'a', 1                   what it is, and its version
query length: u32, the query         the bytes a service executes (section 1)
signature: u64                       as a request begins with it
plan length: u32, the plan           the response keys, the parameters and the
                                     types selected and taken, as UTF-8 JSON
```

`page.pql` is exactly that. The module holds the same bytes as base64,
which `pqlQuery` turns into a `Uint8Array` once, when the module is loaded:
no page decodes hex, and a request is one `Uint8Array.set` of the query and
the packing of its values. A bundler that imports binary files can use the
file instead, with the types from `--typed-types`:

```ts
import bytes from './generated/page.pql?arraybuffer';     // however the bundler spells it
const pageQuery = pqlQuery<PageVariables, PageData>(new Uint8Array(bytes));
```

The plan is the one part that is text. It is read once per query, holds no
schema (only the widths, sizes and names of what this query uses), and is
what keeps the run time free of a codec for it. For this query the artifact
is 806 bytes, 54 of them the query.

### 12.4 Sending and reading: the page

```ts
import { pageQuery, type PageData } from './generated/page.pql.js';

/** Sends a request body to the service, and gives its answer's bytes. */
type Post = (body: Uint8Array) => Promise<Uint8Array>;

/** Every row of the table, a page at a time. */
async function allRows(post: Post): Promise<PageData['rows']['edges']> {
  const rows: PageData['rows']['edges'] = [];
  // A cursor is the number the service gave: a bigint, sent back as it came.
  let after: bigint | undefined;
  for (;;) {
    const answer = pageQuery.read(await post(pageQuery.request({ after })));
    if (answer.kind === 'refused') throw new Error(answer.reason);
    if (answer.kind === 'otherDefinitions') throw new Error('the service changed: build the page again');
    // A field that failed is null in the data; why is beside it.
    for (const { message, path } of answer.errors) console.warn(`${path.join('.')}: ${message}`);
    if (answer.data === null) throw new Error('a field that cannot be null failed');
    const { edges, pageInfo } = answer.data.rows;
    rows.push(...edges);
    if (!pageInfo.hasNextPage || pageInfo.endCursor === null) return rows;
    after = pageInfo.endCursor;
  }
}
```

`post` is the page's own transport (a `fetch` with the body as it is, a
call into a client plugin). The code above is compiled and run against the
recorded service by `js/src/test/pql-typed-types.test.ts`, which also holds
this document to it and to the generated types, to the letter; the same
file is the compile-time test that the generated types and the reader
agree: `edge.cursor` passed where a `number` is wanted, a member the query
did not select, `data` used without looking whether it is null, each is a
line marked `@ts-expect-error` that must fail to compile.

### 12.5 The same query in Rust

```rust
psio_pql_macros::pql_query! {
    mod page,
    schema = "../../conformance/pql/typed-schema.bin",
    query = "query($first: Int = 2, $after: UInt64) {
      rows(first: $first, after: $after) {
        edges { cursor node { id name payload note } }
        pageInfo { hasNextPage endCursor }
      }
    }",
}

let mut after: Option<u64> = None;
loop {
    let body = page::Variables { first: None, after }.request()?;
    let page::Answer::Data { data: Some(data), errors } = page::read(&post(&body))? else { /* refused, or other definitions */ };
    for edge in &data.rows.edges {
        let (id, payload, note): (u64, &Vec<u8>, &Option<String>) = (edge.node.id, &edge.node.payload, &edge.node.note);
    }
    if !data.rows.page_info.has_next_page { break; }
    after = data.rows.page_info.end_cursor;      // a u64, as it came
}
```

No `scalars(..)`: the scalars psio has built in need no declaration. `Int`
is the integer of its width, `UInt64` and `Int64` are `u64` and `i64`,
`UInt256` is `psio::pssz::Uint256`, bytes given as an argument are
`Vec<u8>`, a bounded list is `psio::pssz::BoundedList<T, N>`. (Until
gofractally/psio#32 the generator did not know the last two and asked for a
declaration: a `Vec<u8>` argument could not be prepared without
`scalars(Int = ..)`. `scalars(UInt64 = u64)`, which some clients wrote, is
not needed and still compiles, to the same types.) `scalars(..)` names the service's own scalars only: a type with a
text form, a record, an enum the client wants as its Rust enum.

`rust/psio-pql-macros/tests/typed_read.rs` is this client, for every query
of the corpus: what it reads is what `conformance/pql/typed.json` records,
and what the TypeScript reader is held to.

### 12.6 A field that can fail

A field whose resolver fails is null in the data, with its reason in
`errors`, **when its position can be null**. When it cannot, GraphQL's rule
applies (the Rust and the C++ service follow it): the failure rises to
the nearest position above that can be null, and that whole value is null
instead. When nothing above can be null, there is no data at all: the
answer has no data bytes, `data` is null (`Answer::Data { data: None, errors
}`, `{ kind: 'data', data: null, errors }`), and what every other root
field answered is lost with it, although each of them ran (and, in a
mutation, took effect).

For a root field that is one field's failure costing the page everything it
asked for in that request. So: **a root field that can fail should be
nullable**, and so should whatever a page asks for beside other things.

In a Rust service that is how a fallible field is written anyway: a
resolver that can fail returns `Result<T, E>`, and a `Result` is a nullable
position (`fragile(fail: Boolean!): Int`, not `Int!`), in a list too
(`[Inner]!` for `Vec<Result<Inner, String>>`: the element that failed is
null). What cannot be null and can still fail is a value that has no
representation: a `Float!` that is not a number (`strict` in the corpus:
one such field as a root, and the answer has no data).

So the macros do not warn. `#[psio::graphql_object]` cannot see a failure
that is not in a resolver's return type, and one that is in it has already
made the field nullable; `pql_query!` shows a root field that cannot be
null as a member that is not an `Option`, which is the note there is to
give.
