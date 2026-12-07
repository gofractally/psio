//! pql against GraphQL text: the same service, data and queries, answered
//! both ways. Prints tab-separated lines:
//!
//! ```text
//! C  case  check                     ok
//! S  case  what                      bytes
//! T  case  what                      min  median  max  (ns per call; batches, calls per batch)
//! ```
//!
//! Runs natively and as a wasm32-wasip1 module (the clock is
//! `std::time::Instant`: the WASI monotonic clock inside wasm). See
//! README.md for the commands.
//!
//!     bench [batch milliseconds, default 20] [batches, default 15]

use pql_vs_graphql_bench::{ag_schema, now, serve_agql, serve_pql, serve_text, AgQuery, Data, PqlQuery};
use psio::graphql::{schema_of, GqlSchema, Limits, Query, Variables};
use serde_json::{json, Value};
use std::hint::black_box;
use std::sync::Arc;
use std::time::Instant;

// The typed clients: each query prepared when this file is compiled,
// against the schema file the service publishes.

psio_pql_macros::pql_query! {
    mod object,
    schema = "schema.bin",
    query = "query($id: Int!) { row(id: $id) { id name balance } }",
}
psio_pql_macros::pql_query! {
    mod list,
    schema = "schema.bin",
    query = "query($first: Int!) { rows(first: $first) { id name balance } }",
}
psio_pql_macros::pql_query! {
    mod connection,
    schema = "schema.bin",
    query = "query($first: Int, $after: String) { page(first: $first, after: $after) { edges { node { id name balance } cursor } pageInfo { hasNextPage endCursor } } }",
}
psio_pql_macros::pql_query! {
    mod nested,
    schema = "schema.bin",
    query = "query($first: Int!) { groups(first: $first) { id members { id score } } }",
}

struct Case {
    name: &'static str,
    /// The query with its values in it: what both text engines are given,
    /// and what is compiled to the pql request without parameters.
    text: &'static str,
    /// The same query with variables, and their values.
    prepared_text: &'static str,
    variables: &'static str,
    /// The data of the answer, from the service's rows directly.
    expected: Value,
    /// The typed client: the request, and the answer decoded (as JSON, for
    /// the check; and only decoded, for the clock).
    typed_request: Box<dyn Fn() -> Vec<u8>>,
    typed_value: Box<dyn Fn(&[u8]) -> Value>,
    typed_decode: Box<dyn Fn(&[u8]) -> usize>,
}

fn row3(row: &pql_vs_graphql_bench::Row) -> Value {
    json!({"id": row.id, "name": row.name, "balance": row.balance})
}

fn cases(data: &Data) -> Vec<Case> {
    let (page, _, more) = data.page(Some(100), Some("199"));
    vec![
        Case {
            name: "object",
            text: "{ row(id: 7) { id name balance } }",
            prepared_text: object::TEXT,
            variables: r#"{"id":7}"#,
            expected: json!({"row": row3(data.row(7).unwrap())}),
            typed_request: Box::new(|| object::Variables { id: 7 }.request().unwrap()),
            typed_value: Box::new(|answer| {
                let object::Answer::Data { data: Some(data), .. } = object::read(answer).unwrap() else { panic!("refused") };
                json!({"row": data.row.map(|row| json!({"id": row.id, "name": row.name, "balance": row.balance}))})
            }),
            typed_decode: Box::new(|answer| match object::read(answer) {
                Ok(object::Answer::Data { data: Some(data), .. }) => data.row.map_or(0, |row| row.id as usize),
                _ => panic!("refused"),
            }),
        },
        Case {
            name: "list100",
            text: "{ rows(first: 100) { id name balance } }",
            prepared_text: list::TEXT,
            variables: r#"{"first":100}"#,
            expected: json!({"rows": data.rows(100).iter().map(row3).collect::<Vec<_>>()}),
            typed_request: Box::new(|| list::Variables { first: 100 }.request().unwrap()),
            typed_value: Box::new(|answer| {
                let list::Answer::Data { data: Some(data), .. } = list::read(answer).unwrap() else { panic!("refused") };
                json!({"rows": data.rows.iter().map(|row| json!({"id": row.id, "name": row.name, "balance": row.balance})).collect::<Vec<_>>()})
            }),
            typed_decode: Box::new(|answer| match list::read(answer) {
                Ok(list::Answer::Data { data: Some(data), .. }) => data.rows.len(),
                _ => panic!("refused"),
            }),
        },
        Case {
            name: "connection100",
            text: "{ page(first: 100, after: \"199\") { edges { node { id name balance } cursor } pageInfo { hasNextPage endCursor } } }",
            prepared_text: connection::TEXT,
            variables: r#"{"first":100,"after":"199"}"#,
            expected: json!({"page": {
                "edges": page.iter().map(|row| json!({"node": row3(row), "cursor": row.id.to_string()})).collect::<Vec<_>>(),
                "pageInfo": {"hasNextPage": more, "endCursor": page.last().map(|row| row.id.to_string())},
            }}),
            typed_request: Box::new(|| connection::Variables { first: Some(100), after: Some("199".into()) }.request().unwrap()),
            typed_value: Box::new(|answer| {
                let connection::Answer::Data { data: Some(data), .. } = connection::read(answer).unwrap() else { panic!("refused") };
                json!({"page": {
                    "edges": data.page.edges.iter().map(|edge| json!({
                        "node": {"id": edge.node.id, "name": edge.node.name, "balance": edge.node.balance},
                        "cursor": edge.cursor,
                    })).collect::<Vec<_>>(),
                    "pageInfo": {"hasNextPage": data.page.page_info.has_next_page, "endCursor": data.page.page_info.end_cursor},
                }})
            }),
            typed_decode: Box::new(|answer| match connection::read(answer) {
                Ok(connection::Answer::Data { data: Some(data), .. }) => data.page.edges.len(),
                _ => panic!("refused"),
            }),
        },
        Case {
            name: "nested100x10",
            text: "{ groups(first: 100) { id members { id score } } }",
            prepared_text: nested::TEXT,
            variables: r#"{"first":100}"#,
            expected: json!({"groups": data.groups(100).iter().map(|group| json!({
                "id": group.id,
                "members": group.members.iter().map(|member| json!({"id": member.id, "score": member.score})).collect::<Vec<_>>(),
            })).collect::<Vec<_>>()}),
            typed_request: Box::new(|| nested::Variables { first: 100 }.request().unwrap()),
            typed_value: Box::new(|answer| {
                let nested::Answer::Data { data: Some(data), .. } = nested::read(answer).unwrap() else { panic!("refused") };
                json!({"groups": data.groups.iter().map(|group| json!({
                    "id": group.id,
                    "members": group.members.iter().map(|member| json!({"id": member.id, "score": member.score})).collect::<Vec<_>>(),
                })).collect::<Vec<_>>()})
            }),
            typed_decode: Box::new(|answer| match nested::read(answer) {
                Ok(nested::Answer::Data { data: Some(data), .. }) => data.groups.len(),
                _ => panic!("refused"),
            }),
        },
    ]
}

struct Clock {
    batch_ns: u128,
    batches: usize,
}

impl Clock {
    /// ns per call of `f`: the minimum, the median and the maximum over
    /// `batches` batches, each of as many calls as take about `batch_ns`.
    fn time<R>(&self, case: &str, what: &str, mut f: impl FnMut() -> R) {
        let mut calls = 1u64;
        loop {
            let start = Instant::now();
            for _ in 0..calls {
                black_box(f());
            }
            let took = start.elapsed().as_nanos();
            if took >= self.batch_ns / 2 || calls >= 1 << 30 {
                break;
            }
            calls = if took == 0 { calls * 100 } else { (u128::from(calls) * self.batch_ns / took + 1).min(u128::from(calls) * 100) as u64 };
        }
        let mut each: Vec<f64> = (0..self.batches)
            .map(|_| {
                let start = Instant::now();
                for _ in 0..calls {
                    black_box(f());
                }
                start.elapsed().as_nanos() as f64 / calls as f64
            })
            .collect();
        each.sort_by(|a, b| a.total_cmp(b));
        println!("T\t{case}\t{what}\t{:.1}\t{:.1}\t{:.1}\t{}\t{calls}", each[0], each[each.len() / 2], each[each.len() - 1], each.len());
    }
}

fn size(case: &str, what: &str, bytes: usize) {
    println!("S\t{case}\t{what}\t{bytes}");
}

fn check(case: &str, what: &str, holds: bool) {
    println!("C\t{case}\t{what}\t{}", if holds { "ok" } else { "FAILED" });
    assert!(holds, "{case}: {what}");
}

fn main() {
    let mut args = std::env::args().skip(1);
    let batch_ms: u128 = args.next().and_then(|a| a.parse().ok()).unwrap_or(20);
    let batches: usize = args.next().and_then(|a| a.parse().ok()).unwrap_or(15);
    let clock = Clock { batch_ns: batch_ms * 1_000_000, batches };

    let data = Arc::new(Data::new());
    let root = PqlQuery(data.clone());
    let schema: GqlSchema = schema_of::<PqlQuery>().unwrap();
    let ag = ag_schema(data.clone());
    let limits = Limits::default();
    let none = Variables::new();

    // The schema file the typed clients were compiled against is the one
    // the service publishes.
    let published = psio::graphql::service::published_schema::<PqlQuery>().unwrap().0;
    check("-", "schema.bin is the schema the service publishes", published == include_bytes!("../../schema.bin"));
    size("-", "published schema (schema.bin)", published.len());

    // What a service pays before its first query when it keeps nothing
    // between requests.
    clock.time("-", "service: build psio GqlSchema (schema_of)", || schema_of::<PqlQuery>().unwrap());
    clock.time("-", "service: build async-graphql Schema", || ag_schema(data.clone()));
    clock.time("-", "client: read published schema (GqlSchema::from_bytes)", || GqlSchema::from_bytes(&published).unwrap());

    for case in cases(&data) {
        let name = case.name;
        let expected = json!({"data": case.expected});

        // ── The requests ────────────────────────────────────────────────
        let query = Query::new(&schema, case.text, None, &none, None).unwrap();
        let literal = psio::graphql::service::request(&query).unwrap();
        let prepared = Query::prepare(&schema, case.prepared_text, None, &none, None).unwrap();
        let values = psio::graphql::variables_from_json(case.variables).unwrap();
        let with_values = prepared.request(&schema, &values, None).unwrap();
        let typed = (case.typed_request)();
        check(name, "typed request (pql_query!) == schema-driven prepared request", typed == with_values);

        // ── The answers, and that they carry the same data ──────────────
        let ag_json = serve_agql(&ag, case.text);
        let text_json = serve_text(&root, &schema, case.text);
        let answer = serve_pql(&root, &literal);
        let answer_prepared = serve_pql(&root, &with_values);
        let rendered = query.response_json(&schema, None, &answer).unwrap();
        let parse = |text: &str| serde_json::from_str::<Value>(text).unwrap();
        check(name, "async-graphql JSON == the service's rows", parse(&ag_json) == expected);
        check(name, "psio text JSON == the service's rows", parse(&text_json) == expected);
        check(name, "psio text JSON == async-graphql JSON, byte for byte", text_json == ag_json);
        check(name, "pql answer is data (code 0), no field errors", answer[0] == 0 && answer_prepared[0] == 0);
        check(name, "pql answer rendered to JSON == async-graphql JSON, byte for byte", rendered == ag_json);
        check(name, "prepared pql answer == literal pql answer, byte for byte", answer_prepared == answer);
        check(name, "typed decode of the pql answer == the service's rows", json!({"data": (case.typed_value)(&answer_prepared)}) == expected);
        let ag_vars = now(ag.execute(
            async_graphql::Request::new(case.prepared_text).variables(async_graphql::Variables::from_json(parse(case.variables))),
        ));
        check(name, "async-graphql, query with variables == the same JSON", serde_json::to_string(&ag_vars).unwrap() == ag_json);

        // ── Sizes ───────────────────────────────────────────────────────
        size(name, "request: GraphQL text, values in it", case.text.len());
        size(name, "request: GraphQL JSON envelope, values in it", json!({"query": case.text}).to_string().len());
        size(
            name,
            "request: GraphQL JSON envelope, query with variables",
            json!({"query": case.prepared_text, "variables": parse(case.variables)}).to_string().len(),
        );
        size(name, "request: pql, values in it", literal.len());
        size(name, "request: pql prepared, with parameter values", with_values.len());
        size(name, "request: pql prepared, the constant part (signature + query)", 8 + prepared.pql.len());
        size(name, "request: pql prepared, the values", with_values.len() - 8 - prepared.pql.len());
        size(name, "answer: GraphQL JSON", ag_json.len());
        size(name, "answer: pql (envelope + PSSZ data + errors)", answer.len());
        size(name, "answer: pql, PSSZ data only", u32::from_le_bytes(answer[1..5].try_into().unwrap()) as usize);

        // ── Service time per request ────────────────────────────────────
        clock.time(name, "service: async-graphql text -> JSON (schema kept)", || serve_agql(&ag, black_box(case.text)));
        clock.time(name, "service: async-graphql text -> JSON (schema built per request)", || {
            serve_agql(&ag_schema(data.clone()), black_box(case.text))
        });
        clock.time(name, "service: psio text -> JSON (compiled per request; schema kept)", || {
            serve_text(&root, &schema, black_box(case.text))
        });
        clock.time(name, "service: psio text -> JSON (schema built per request)", || {
            serve_text(&root, &schema_of::<PqlQuery>().unwrap(), black_box(case.text))
        });
        clock.time(name, "service: psio text -> JSON with the compiled query kept (no such cache exists)", || {
            let answer = psio::graphql::respond(&root, black_box(&query.pql), &limits);
            query.response_json(&schema, None, &answer).unwrap()
        });
        clock.time(name, "service: pql request -> PSSZ answer (values in the query)", || serve_pql(&root, black_box(&literal)));
        clock.time(name, "service: pql prepared request -> PSSZ answer (parameter values)", || {
            serve_pql(&root, black_box(&with_values))
        });

        // ── Client side, for context ────────────────────────────────────
        clock.time(name, "client: compile text to a pql request (Query::new + request)", || {
            psio::graphql::service::request(&Query::new(&schema, black_box(case.text), None, &none, None).unwrap()).unwrap()
        });
        clock.time(name, "client: typed prepared request (Variables::request)", || (case.typed_request)());
        clock.time(name, "client: decode the PSSZ answer into typed structs (read)", || (case.typed_decode)(black_box(&answer)));
        clock.time(name, "client: render the PSSZ answer as GraphQL JSON (response_json)", || {
            query.response_json(&schema, None, black_box(&answer)).unwrap()
        });
        clock.time(name, "client: parse the GraphQL JSON answer (serde_json::Value)", || {
            serde_json::from_str::<Value>(black_box(&ag_json)).unwrap()
        });
    }
    let _ = AgQuery(data);
}
