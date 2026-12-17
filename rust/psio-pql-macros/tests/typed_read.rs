//! The typed-read corpus: `conformance/pql/typed.json`.
//!
//! Every query here is prepared by `pql_query!` against
//! `conformance/pql/typed-schema.bin`, sent to the service of
//! `tests/typed_service`, and its answer read with the types the macro
//! made. What was read is recorded beside the bytes, value for value and
//! type for type:
//!
//! ```text
//! queries[]   name, text, query (hex), signature (hex, as sent),
//!             calls[] { variables, request (hex), answer (hex), read }
//! requests[]  name, query, request (hex), answer (hex), read: requests no
//!             client writes (one cut short, one for other definitions)
//!
//! read        { kind: "data", data, errors: [{ message, path }] }
//!             { kind: "refused", reason } | { kind: "otherDefinitions" }
//!
//! a value     an integer of 32 bits or fewer   a JSON number
//!             an integer of 64 bits or more    { "$big": "decimal digits" } (256 bits: "0x…")
//!             a float                          { "$float": "the 16 hex digits of its f64 bits" }
//!             bytes                            { "$bytes": "hex" }
//!             an enum                          its name
//!             null, true, false, text, a list, a record: as JSON has them
//! ```
//!
//! A client in another language makes each request from `variables` and
//! reads each answer: it must get these bytes and these values
//! (`js/src/test/pql-typed.test.ts`). `PSIO_WRITE_FIXTURES=1` rewrites the
//! file.
//!
//! The faults this catches: a reader in another language that gives another
//! value than Rust reads from the same bytes (a 64-bit integer through a
//! double, bytes as a list of numbers, a cursor as text, a null that is not
//! one), and a generated Rust type that no longer decodes what the service
//! writes.

mod typed_service;

use psio::graphql::service::answer;
use psio::graphql::{FieldError, Limits};
use serde_json::{json, Map, Value};
use typed_service::{AccountNumber, Color, FIRST_ROW, PAST_DOUBLE};

// (No `scalars(UInt64 = u64)`, no `scalars(Int64 = i64)`: the scalars psio
// has built in are known. Only the service's own are named.)

psio_pql_macros::pql_query! {
    mod scalars,
    schema = "../../conformance/pql/typed-schema.bin",
    scalars(Color = crate::typed_service::Color, AccountNumber = crate::typed_service::AccountNumber),
    query = "query($which: Int!) {\n  scalars(which: $which) {\n    u8Value u16Value u32Value u64Value i8Value i16Value i32Value i64Value\n    f32Value f64Value flag text raw wide bytes color account\n  }\n}",
}

psio_pql_macros::pql_query! {
    mod echo,
    schema = "../../conformance/pql/typed-schema.bin",
    scalars(Color = crate::typed_service::Color, AccountNumber = crate::typed_service::AccountNumber),
    query = "query($id: UInt64!, $signed: Int64!, $bytes: [Int!]!, $maybe: UInt64, $color: Color, $words: [String!]!, $ids: [UInt64!]!, $account: AccountNumber!, $ratio: Float!, $small: Int!, $on: Boolean!) {\n  echo(id: $id, signed: $signed, bytes: $bytes, maybe: $maybe, color: $color, words: $words, ids: $ids, account: $account, ratio: $ratio, small: $small, on: $on) {\n    id signed bytes maybe color words ids account ratio small on\n  }\n}",
}

psio_pql_macros::pql_query! {
    mod rows,
    schema = "../../conformance/pql/typed-schema.bin",
    query = "query($first: Int = 2, $after: UInt64) {\n  rows(first: $first, after: $after) {\n    edges {\n      cursor\n      node {\n        id name tags payload note\n        inner { depth weights label }\n        maybeInner { label depth }\n        amounts maybeList listOfMaybe title\n      }\n    }\n    pageInfo { hasPreviousPage hasNextPage startCursor endCursor }\n    nodes { id }\n  }\n}",
}

// The query of the worked example in docs/pql.md, section 12.
psio_pql_macros::pql_query! {
    mod page,
    schema = "../../conformance/pql/typed-schema.bin",
    query = "query($first: Int = 2, $after: UInt64) {\n  rows(first: $first, after: $after) {\n    edges { cursor node { id name payload note } }\n    pageInfo { hasNextPage endCursor }\n  }\n}",
}

psio_pql_macros::pql_query! {
    mod row,
    schema = "../../conformance/pql/typed-schema.bin",
    query = "query($id: UInt64!) {\n  row(id: $id) { id name }\n  missing: row(id: 5) { id }\n}",
}

psio_pql_macros::pql_query! {
    mod shapes,
    schema = "../../conformance/pql/typed-schema.bin",
    query = "{\n  shapes {\n    ... on Circle { __typename radius }\n    ... on Square { __typename side area }\n  }\n  circles: shapes {\n    ... on Circle { radius }\n  }\n}",
}

psio_pql_macros::pql_query! {
    mod fragile,
    schema = "../../conformance/pql/typed-schema.bin",
    query = "query($fail: Boolean!) {\n  before: fragile(fail: false)\n  fragile(fail: $fail)\n  someFail { depth label }\n}",
}

psio_pql_macros::pql_query! {
    mod strict,
    schema = "../../conformance/pql/typed-schema.bin",
    query = "query($fail: Boolean!) {\n  fragile(fail: false)\n  strict(fail: $fail)\n}",
}

// ── A value, as the corpus writes it ────────────────────────────────────────

fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}
fn big(value: impl ToString) -> Value {
    json!({ "$big": value.to_string() })
}
fn wide(value: &psio::pssz::Uint256) -> Value {
    json!({ "$big": format!("0x{:016x}{:016x}{:016x}{:016x}", value.limb[3], value.limb[2], value.limb[1], value.limb[0]) })
}
fn float(value: f64) -> Value {
    json!({ "$float": format!("{:016x}", value.to_bits()) })
}
fn bytes(value: &[u8]) -> Value {
    json!({ "$bytes": hex(value) })
}
fn color(value: Color) -> Value {
    Value::from(match value {
        Color::Red => "RED",
        Color::Green => "GREEN",
        Color::Blue => "BLUE",
    })
}
fn maybe<T>(value: &Option<T>, write: impl Fn(&T) -> Value) -> Value {
    value.as_ref().map_or(Value::Null, write)
}
fn list<T>(values: &[T], write: impl Fn(&T) -> Value) -> Value {
    Value::Array(values.iter().map(write).collect())
}

/// What a client read, from Rust's `Answer`: `data` writes the data.
fn read_value<T>(
    read: Result<psio::graphql::prepared::Answer<T>, &'static str>,
    fields: &[(u32, &str)],
    data: impl Fn(&T) -> Value,
) -> Value {
    match read.expect("an answer") {
        psio::graphql::prepared::Answer::Data { data: read, errors } => json!({
            "kind": "data",
            "data": maybe(&read, data),
            "errors": list(&errors, |error: &FieldError| json!({
                "message": error.message,
                // In response keys and list indices, as GraphQL writes a path.
                "path": error.path.iter().map(|segment| {
                    if segment & 0x8000_0000 != 0 {
                        Value::from(segment & 0x7fff_ffff)
                    } else {
                        Value::from(fields.iter().find(|(unit, _)| unit == segment).map_or("?", |(_, key)| key))
                    }
                }).collect::<Vec<_>>(),
            })),
        }),
        psio::graphql::prepared::Answer::Refused(reason) => json!({ "kind": "refused", "reason": reason }),
        psio::graphql::prepared::Answer::OtherDefinitions => json!({ "kind": "otherDefinitions" }),
    }
}

fn post(body: &[u8]) -> Vec<u8> {
    answer(&typed_service::Query, body, &Limits::default())
}

struct Recorded {
    name: &'static str,
    text: &'static str,
    pql: &'static [u8],
    signature: u64,
    calls: Vec<Value>,
}

fn call(variables: Value, body: Vec<u8>, read: impl Fn(&[u8]) -> Value) -> Value {
    let answered = post(&body);
    json!({ "variables": variables, "request": hex(&body), "answer": hex(&answered), "read": read(&answered) })
}

// ── The queries ─────────────────────────────────────────────────────────────

fn scalars_calls() -> Recorded {
    let one = |which: u8| {
        call(json!({ "which": which }), scalars::Variables { which }.request().unwrap(), |answered| {
            read_value(scalars::read(answered), scalars::FIELDS, |data| {
                let s = &data.scalars;
                json!({ "scalars": {
                    "u8Value": s.u8_value, "u16Value": s.u16_value, "u32Value": s.u32_value, "u64Value": big(s.u64_value),
                    "i8Value": s.i8_value, "i16Value": s.i16_value, "i32Value": s.i32_value, "i64Value": big(s.i64_value),
                    "f32Value": float(f64::from(s.f32_value)), "f64Value": float(s.f64_value), "flag": s.flag, "text": s.text,
                    "raw": bytes(&s.raw.0), "wide": wide(&s.wide), "bytes": bytes(&s.bytes), "color": color(s.color),
                    "account": big(s.account.value),
                } })
            })
        })
    };
    Recorded { name: "Scalars", text: scalars::TEXT, pql: scalars::PQL, signature: scalars::SIGNATURE, calls: vec![one(0), one(1), one(2)] }
}

fn echo_calls() -> Recorded {
    let one = |given: echo::Variables| {
        let mut variables = Map::new();
        variables.insert("id".into(), big(given.id));
        variables.insert("signed".into(), big(given.signed));
        variables.insert("bytes".into(), bytes(&given.bytes));
        if let Some(value) = given.maybe {
            variables.insert("maybe".into(), big(value));
        }
        if let Some(value) = given.color {
            variables.insert("color".into(), color(value));
        }
        variables.insert("words".into(), json!(given.words));
        variables.insert("ids".into(), list(&given.ids, |id| big(*id)));
        variables.insert("account".into(), big(given.account.value));
        variables.insert("ratio".into(), float(given.ratio));
        variables.insert("small".into(), json!(given.small));
        variables.insert("on".into(), json!(given.on));
        call(Value::Object(variables), given.request().unwrap(), |answered| {
            read_value(echo::read(answered), echo::FIELDS, |data| {
                let e = &data.echo;
                // What was read is what was given.
                assert_eq!((e.id, e.signed, &e.bytes, e.maybe, e.color), (given.id, given.signed, &given.bytes, given.maybe, given.color));
                assert_eq!((&e.words, &e.ids, e.account, e.small, e.on), (&given.words, &given.ids, given.account, given.small, given.on));
                assert_eq!(e.ratio.to_bits(), given.ratio.to_bits());
                json!({ "echo": {
                    "id": big(e.id), "signed": big(e.signed), "bytes": bytes(&e.bytes), "maybe": maybe(&e.maybe, |v| big(*v)),
                    "color": maybe(&e.color, |c| color(*c)), "words": e.words, "ids": list(&e.ids, |id| big(*id)),
                    "account": big(e.account.value), "ratio": float(e.ratio), "small": e.small, "on": e.on,
                } })
            })
        })
    };
    let calls = vec![
        one(echo::Variables {
            id: u64::MAX,
            signed: i64::MIN,
            bytes: vec![0, 1, 127, 128, 255],
            maybe: Some(PAST_DOUBLE),
            color: Some(Color::Blue),
            words: vec!["a".into(), String::new(), "\u{00e9}\u{4e16}\u{1f600}".into()],
            ids: vec![0, PAST_DOUBLE, u64::MAX],
            account: AccountNumber { value: PAST_DOUBLE + 2 },
            ratio: -0.0,
            small: i16::MIN,
            on: true,
        }),
        one(echo::Variables {
            id: 0,
            signed: 0,
            bytes: Vec::new(),
            maybe: None,
            color: None,
            words: Vec::new(),
            ids: Vec::new(),
            account: AccountNumber { value: 0 },
            ratio: 1.0e300,
            small: 0,
            on: false,
        }),
        one(echo::Variables {
            id: (1 << 53) - 1,
            signed: -1,
            bytes: (0..=255).rev().collect(),
            maybe: Some(0),
            color: Some(Color::Red),
            words: vec!["one".into()],
            ids: vec![7],
            account: AccountNumber { value: 7 },
            ratio: 0.1,
            small: 300,
            on: true,
        }),
    ];
    Recorded { name: "Echo", text: echo::TEXT, pql: echo::PQL, signature: echo::SIGNATURE, calls }
}

fn inner_value(depth: u8, weights: Option<&[f64]>, label: &Option<String>) -> Value {
    let mut out = Map::new();
    out.insert("depth".into(), json!(depth));
    if let Some(weights) = weights {
        out.insert("weights".into(), list(weights, |w| float(*w)));
    }
    out.insert("label".into(), json!(label));
    Value::Object(out)
}

fn rows_data(data: &rows::Data) -> Value {
    let page = &data.rows;
    json!({ "rows": {
        "edges": list(&page.edges, |edge| {
            let node = &edge.node;
            json!({
                "cursor": big(edge.cursor),
                "node": {
                    "id": big(node.id), "name": node.name, "tags": node.tags, "payload": bytes(&node.payload), "note": node.note,
                    "inner": inner_value(node.inner.depth, Some(&node.inner.weights), &node.inner.label),
                    "maybeInner": maybe(&node.maybe_inner, |inner| inner_value(inner.depth, None, &inner.label)),
                    "amounts": list(&node.amounts, |amount| big(*amount)),
                    "maybeList": maybe(&node.maybe_list, |items| json!(items)),
                    "listOfMaybe": node.list_of_maybe, "title": node.title,
                },
            })
        }),
        "pageInfo": {
            "hasPreviousPage": page.page_info.has_previous_page, "hasNextPage": page.page_info.has_next_page,
            "startCursor": maybe(&page.page_info.start_cursor, |cursor| big(*cursor)),
            "endCursor": maybe(&page.page_info.end_cursor, |cursor| big(*cursor)),
        },
        "nodes": list(&page.nodes, |node| json!({ "id": big(node.id) })),
    } })
}

fn rows_calls() -> (Recorded, Vec<Value>) {
    let one = |given: rows::Variables| {
        let mut variables = Map::new();
        if let Some(first) = given.first {
            variables.insert("first".into(), json!(first));
        }
        if let Some(after) = given.after {
            variables.insert("after".into(), big(after));
        }
        call(Value::Object(variables), given.request().unwrap(), |answered| read_value(rows::read(answered), rows::FIELDS, rows_data))
    };
    // The first page, then the next one by the cursor the first one ended
    // with: a number, given back as the number it is.
    let first = rows::Variables { first: None, after: None };
    let rows::Answer::Data { data: Some(page), .. } = rows::read(&post(&first.request().unwrap())).unwrap() else { panic!("refused") };
    let end = page.rows.page_info.end_cursor.expect("a cursor");
    assert_eq!(end, FIRST_ROW + 1);
    assert!(end > 1 << 53, "the cursor is beyond what a double holds");
    let calls = vec![
        one(first),
        one(rows::Variables { first: Some(3), after: Some(end) }),
        one(rows::Variables { first: Some(10), after: Some(FIRST_ROW + 4) }),
        one(rows::Variables { first: Some(0), after: None }),
    ];

    // Requests no client writes, from the first page's.
    let body = rows::Variables { first: None, after: None }.request().unwrap();
    let cut = &body[..body.len() - 1];
    let mut other = body.clone();
    other[0] ^= 1;
    let unsent = |name: &str, body: &[u8]| {
        let answered = post(body);
        json!({
            "name": name, "query": "Rows", "request": hex(body), "answer": hex(&answered),
            "read": read_value(rows::read(&answered), rows::FIELDS, rows_data),
        })
    };
    let requests = vec![unsent("cut short", cut), unsent("other definitions", &other)];
    assert_eq!(requests[0]["read"]["kind"], "refused");
    assert_eq!(requests[1]["read"]["kind"], "otherDefinitions");
    (Recorded { name: "Rows", text: rows::TEXT, pql: rows::PQL, signature: rows::SIGNATURE, calls }, requests)
}

/// The worked example of docs/pql.md, section 12: a page, then the next
/// one by the cursor the first ended with.
fn page_calls() -> Recorded {
    let one = |given: page::Variables| {
        let mut variables = Map::new();
        if let Some(first) = given.first {
            variables.insert("first".into(), json!(first));
        }
        if let Some(after) = given.after {
            variables.insert("after".into(), big(after));
        }
        call(Value::Object(variables), given.request().unwrap(), |answered| {
            read_value(page::read(answered), page::FIELDS, |data| {
                json!({ "rows": {
                    "edges": list(&data.rows.edges, |edge| json!({
                        "cursor": big(edge.cursor),
                        "node": { "id": big(edge.node.id), "name": edge.node.name, "payload": bytes(&edge.node.payload), "note": edge.node.note },
                    })),
                    "pageInfo": {
                        "hasNextPage": data.rows.page_info.has_next_page,
                        "endCursor": maybe(&data.rows.page_info.end_cursor, |cursor| big(*cursor)),
                    },
                } })
            })
        })
    };
    // As a client has it: a page, then the next by the cursor the last one
    // ended with, to the end of the table.
    let mut calls = Vec::new();
    let mut after: Option<u64> = None;
    let mut seen = 0;
    loop {
        let given = page::Variables { first: None, after };
        let page::Answer::Data { data: Some(data), errors } = page::read(&post(&given.request().unwrap())).unwrap() else { panic!("refused") };
        assert!(errors.is_empty());
        calls.push(one(given));
        seen += data.rows.edges.len() as u64;
        if !data.rows.page_info.has_next_page {
            break;
        }
        after = data.rows.page_info.end_cursor;
        assert!(after.is_some_and(|cursor| cursor > 1 << 53), "the cursor is beyond what a double holds");
    }
    assert_eq!((seen, calls.len()), (typed_service::ROWS, 3));
    Recorded { name: "Page", text: page::TEXT, pql: page::PQL, signature: page::SIGNATURE, calls }
}

fn row_calls() -> Recorded {
    let one = |id: u64| {
        call(json!({ "id": big(id) }), row::Variables { id }.request().unwrap(), |answered| {
            read_value(row::read(answered), row::FIELDS, |data| {
                json!({
                    "row": maybe(&data.row, |found| json!({ "id": big(found.id), "name": found.name })),
                    "missing": maybe(&data.missing, |found| json!({ "id": big(found.id) })),
                })
            })
        })
    };
    Recorded { name: "Row", text: row::TEXT, pql: row::PQL, signature: row::SIGNATURE, calls: vec![one(FIRST_ROW + 3), one(3)] }
}

fn shapes_calls() -> Recorded {
    let one = call(json!({}), shapes::Variables {}.request().unwrap(), |answered| {
        read_value(shapes::read(answered), shapes::FIELDS, |data| {
            json!({
                "shapes": list(&data.shapes, |shape| match shape {
                    shapes::DataShapes::Circle(circle) => json!({ "__typename": circle.typename, "radius": float(circle.radius) }),
                    shapes::DataShapes::Square(square) => json!({ "__typename": square.typename, "side": square.side, "area": big(square.area) }),
                }),
                "circles": list(&data.circles, |shape| match shape {
                    shapes::DataCircles::Circle(circle) => json!({ "radius": float(circle.radius) }),
                    // Nothing is selected on a square: an empty record.
                    shapes::DataCircles::Square(_) => json!({}),
                }),
            })
        })
    });
    Recorded { name: "Shapes", text: shapes::TEXT, pql: shapes::PQL, signature: shapes::SIGNATURE, calls: vec![one] }
}

fn fragile_calls() -> Recorded {
    let one = |fail: bool| {
        call(json!({ "fail": fail }), fragile::Variables { fail }.request().unwrap(), |answered| {
            read_value(fragile::read(answered), fragile::FIELDS, |data| {
                json!({
                    "before": data.before, "fragile": data.fragile,
                    "someFail": list(&data.some_fail, |item| maybe(item, |inner| json!({ "depth": inner.depth, "label": inner.label }))),
                })
            })
        })
    };
    Recorded { name: "Fragile", text: fragile::TEXT, pql: fragile::PQL, signature: fragile::SIGNATURE, calls: vec![one(false), one(true)] }
}

fn strict_calls() -> Recorded {
    let one = |fail: bool| {
        call(json!({ "fail": fail }), strict::Variables { fail }.request().unwrap(), |answered| {
            read_value(strict::read(answered), strict::FIELDS, |data| json!({ "fragile": data.fragile, "strict": float(data.strict) }))
        })
    };
    Recorded { name: "Strict", text: strict::TEXT, pql: strict::PQL, signature: strict::SIGNATURE, calls: vec![one(false), one(true)] }
}

#[test]
fn the_corpus_is_what_the_rust_client_reads() {
    let (rows, requests) = rows_calls();
    let recorded = [scalars_calls(), echo_calls(), rows, row_calls(), shapes_calls(), fragile_calls(), strict_calls(), page_calls()];
    let queries: Vec<Value> = recorded
        .iter()
        .map(|query| {
            json!({
                "name": query.name, "text": query.text, "query": hex(query.pql),
                "signature": hex(&query.signature.to_le_bytes()), "calls": query.calls,
            })
        })
        .collect();
    let corpus = json!({ "queries": queries, "requests": requests });
    let text = format!("{}\n", serde_json::to_string_pretty(&corpus).unwrap());
    let path = concat!(env!("CARGO_MANIFEST_DIR"), "/../../conformance/pql/typed.json");
    if std::env::var_os("PSIO_WRITE_FIXTURES").is_some() {
        std::fs::write(path, &text).unwrap();
    }
    assert_eq!(
        std::fs::read_to_string(path).expect("conformance/pql/typed.json (PSIO_WRITE_FIXTURES=1 writes it)"),
        text,
        "what the Rust client reads changed: PSIO_WRITE_FIXTURES=1 writes the corpus again"
    );
    // Every kind of answer is there.
    let kinds: Vec<&str> = recorded.iter().flat_map(|query| &query.calls).chain(&requests).map(|call| call["read"]["kind"].as_str().unwrap()).collect();
    for kind in ["data", "refused", "otherDefinitions"] {
        assert!(kinds.contains(&kind), "{kind}");
    }
}

/// The built-in 64-bit scalars need no declaration, and one that is
/// declared all the same (as clients written before did) still compiles to
/// the same types. The fault this catches: `pql_query!` asking for
/// `scalars(UInt64 = u64)` again.
mod declared {
    psio_pql_macros::pql_query! {
        pub mod row,
        schema = "../../conformance/pql/typed-schema.bin",
        scalars(UInt64 = u64, Int64 = i64),
        query = "query($id: UInt64!) {\n  row(id: $id) { id name }\n  missing: row(id: 5) { id }\n}",
    }
}

#[test]
fn the_built_in_scalars_need_no_declaration() {
    assert_eq!(row::PQL, declared::row::PQL);
    assert_eq!(row::SIGNATURE, declared::row::SIGNATURE);
    let body = row::Variables { id: FIRST_ROW }.request().unwrap();
    assert_eq!(body, declared::row::Variables { id: FIRST_ROW }.request().unwrap());
    let row::Answer::Data { data: Some(plain), .. } = row::read(&post(&body)).unwrap() else { panic!("refused") };
    let declared::row::Answer::Data { data: Some(named), .. } = declared::row::read(&post(&body)).unwrap() else { panic!("refused") };
    // A u64 either way: the same value, of the same type.
    let (id, same): (u64, u64) = (plain.row.as_ref().unwrap().id, named.row.as_ref().unwrap().id);
    assert_eq!((id, same), (FIRST_ROW, FIRST_ROW));
    // In an argument, in a list of them, as a cursor, signed: none declared.
    let _: (u64, i64, Vec<u64>, Option<u64>) = {
        let given = echo::Variables {
            id: 1, signed: -1, bytes: Vec::new(), maybe: None, color: None, words: Vec::new(), ids: vec![2],
            account: AccountNumber { value: 0 }, ratio: 0.0, small: 0, on: false,
        };
        (given.id, given.signed, given.ids.clone(), given.maybe)
    };
    let _: Option<u64> = rows::Variables { first: None, after: None }.after;
}
